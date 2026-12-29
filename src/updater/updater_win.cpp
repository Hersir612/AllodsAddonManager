// SPDX-License-Identifier: GPL-3.0-or-later
// aam-updater.exe — the standalone Windows update applier.
//
// A faithful, minimal analogue of Telegram Desktop's `updater_win.cpp`. The main
// app stages the verified new files into `--src`, then spawns this helper and
// exits. This process:
//   1. waits for the parent (`--pid`) to terminate so its files unlock,
//   2. replaces files at `--dst` with the main EXE last, rolling back on failure,
//   3. optionally relaunches `--dst\<--exe>` after success or a clean rollback.
//
// Pure Win32 + wide paths, no Qt — it must keep running while the app it replaces
// is gone, and stay tiny and dependency-free. Trust boundary: signatures were
// already verified before staging; this helper only moves bytes.

#ifndef UNICODE
#    define UNICODE
#endif
#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <cwchar>
#include <expected>
#include <functional>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {

// --- Owning wrappers for the Win32 handles used here (R.1) -------------------

struct HandleCloser {
    static void operator()(HANDLE h) noexcept { CloseHandle(h); }
};
using Handle = std::unique_ptr<void, HandleCloser>; // a kernel object handle (null = none)

struct RegKeyCloser {
    static void operator()(HKEY k) noexcept { RegCloseKey(k); }
};
using RegKey = std::unique_ptr<HKEY__, RegKeyCloser>;

struct LocalFreer {
    static void operator()(wchar_t **p) noexcept { LocalFree(p); }
};
using ArgvPtr = std::unique_ptr<wchar_t *, LocalFreer>;

// A FindFirstFile enumeration. Its "no handle" value is INVALID_HANDLE_VALUE,
// not null, so it gets a class of its own rather than a unique_ptr.
class FileFind {
public:
    explicit FileFind(const std::wstring &pattern) noexcept
        : m_handle(FindFirstFileW(pattern.c_str(), &m_data))
    {
    }
    ~FileFind()
    {
        if (valid())
            FindClose(m_handle);
    }
    FileFind(const FileFind &) = delete("owns the find handle");
    FileFind &operator=(const FileFind &) = delete("owns the find handle");
    FileFind(FileFind &&) = delete("owns the find handle");
    FileFind &operator=(FileFind &&) = delete("owns the find handle");

    [[nodiscard]] bool valid() const noexcept { return m_handle != INVALID_HANDLE_VALUE; }
    [[nodiscard]] const WIN32_FIND_DATAW &entry() const noexcept { return m_data; }
    [[nodiscard]] std::expected<bool, DWORD> next() noexcept
    {
        if (FindNextFileW(m_handle, &m_data))
            return true;
        const DWORD error = GetLastError();
        if (error == ERROR_NO_MORE_FILES)
            return false;
        return std::unexpected(error);
    }

private:
    WIN32_FIND_DATAW m_data{};
    HANDLE m_handle;
};

// --- Command line --------------------------------------------------------------

using Args = std::span<wchar_t *const>;

[[nodiscard]] bool sameOption(const wchar_t *arg, std::wstring_view key) noexcept
{
    return CompareStringOrdinal(arg, -1, key.data(), static_cast<int>(key.size()), TRUE) == CSTR_EQUAL;
}

// The value following `key`, or empty. args[0] is the program name.
[[nodiscard]] std::wstring argValue(Args args, std::wstring_view key)
{
    for (std::size_t i = 1; i + 1 < args.size(); ++i)
        if (sameOption(args[i], key))
            return args[i + 1];
    return {};
}

[[nodiscard]] bool hasFlag(Args args, std::wstring_view key) noexcept
{
    for (const wchar_t *arg : args.subspan(args.empty() ? 0 : 1))
        if (sameOption(arg, key))
            return true;
    return false;
}

// --- File operations -----------------------------------------------------------

void waitForProcess(DWORD pid)
{
    constexpr DWORD kParentExitTimeoutMs = 20000;
    if (!pid)
        return;
    const Handle process(OpenProcess(SYNCHRONIZE, FALSE, pid));
    if (!process)
        return; // already gone
    // Proceed whatever the outcome: after the timeout the copy loop's own
    // retries deal with files the parent still holds.
    std::ignore = WaitForSingleObject(process.get(), kParentExitTimeoutMs);
}

[[nodiscard]] std::wstring join(const std::wstring &a, const std::wstring &b)
{
    if (a.empty())
        return b;
    std::wstring r = a;
    if (r.back() != L'\\' && r.back() != L'/')
        r += L'\\';
    r += b;
    return r;
}

[[nodiscard]] bool isDirectory(const std::wstring &path) noexcept
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// The failures that mean "the exiting app still has this file open" and are
// worth waiting out. Everything else (no such path, disk full, a directory in
// the way) will not get better by waiting.
[[nodiscard]] bool isTransientLock(DWORD error, const std::wstring &to) noexcept
{
    switch (error) {
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_USER_MAPPED_FILE:
        return true;
    case ERROR_ACCESS_DENIED:
        // A loaded executable image reports this too — but so does a directory
        // where the file should go, which is permanent.
        return !isDirectory(to);
    default:
        return false;
    }
}

[[nodiscard]] bool isDotEntry(std::wstring_view name) noexcept { return name == L"." || name == L".."; }

// Discover the entire payload before changing any installed file. A failed
// enumeration must never publish an EXE claiming the update is complete.
using Files = std::vector<std::wstring>;
[[nodiscard]] std::expected<void, DWORD> collect(const std::wstring &src, const std::wstring &relative, Files &files)
{
    FileFind find(join(join(src, relative), L"*"));
    if (!find.valid())
        return std::unexpected(GetLastError());
    for (;;) {
        const auto &entry = find.entry();
        const std::wstring name = entry.cFileName;
        if (!isDotEntry(name) && name != L".aam-ready") {
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                return std::unexpected(ERROR_INVALID_DATA);
            const auto path = join(relative, name);
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (auto result = collect(src, path, files); !result)
                    return result;
            } else {
                files.push_back(path);
            }
        }
        const auto more = find.next();
        if (!more)
            return std::unexpected(more.error());
        if (!*more)
            return {};
    }
}

// Keep the Add/Remove-Programs version in sync after a self-update — NSIS wrote
// it at install time and never runs again, so without this it would show the
// install-time version forever. Per-user hive (HKCU), matching the .nsi.
void writeDisplayVersion(const std::wstring &version)
{
    if (version.empty())
        return;
    constexpr const wchar_t *kUninstallKey =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\AllodsAddonManager";
    RegKey key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, KEY_SET_VALUE, std::out_ptr(key))
        != ERROR_SUCCESS)
        return; // not installed via the installer (e.g. portable) → nothing to update
    // The size is in bytes and includes the terminator; a version string is a few
    // characters, and the saturating conversion keeps a hostile one from wrapping.
    const std::size_t bytes = std::saturating_mul(version.size() + 1, sizeof(wchar_t));
    // Cosmetic: a failure leaves the old version shown, nothing else.
    std::ignore = RegSetValueExW(key.get(), L"DisplayVersion", 0, REG_SZ,
                                 reinterpret_cast<const BYTE *>(version.c_str()),
                                 std::saturating_cast<DWORD>(bytes));
}

void removeTree(const std::wstring &dir)
{
    {
        FileFind find(join(dir, L"*"));
        if (find.valid()) {
            do {
                const WIN32_FIND_DATAW &fd = find.entry();
                const std::wstring name = fd.cFileName;
                if (isDotEntry(name))
                    continue;
                const std::wstring p = join(dir, name);
                const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                // A junction is removed as the link it is — never descended into:
                // that would delete whatever it points at.
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                    if (isDir)
                        RemoveDirectoryW(p.c_str());
                    else
                        DeleteFileW(p.c_str());
                } else if (isDir) {
                    removeTree(p);
                } else {
                    DeleteFileW(p.c_str());
                }
            } while (find.next().value_or(false));
        }
    } // the enumeration is closed before its directory is removed
    RemoveDirectoryW(dir.c_str());
}

[[nodiscard]] std::expected<void, DWORD> ensureDirectory(const std::wstring &path)
{
    if (isDirectory(path))
        return {};
    const auto slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0 && path.at(slash - 1) != L':') {
        if (auto parent = ensureDirectory(path.substr(0, slash)); !parent)
            return parent;
    }
    if (CreateDirectoryW(path.c_str(), nullptr))
        return {};
    const DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS && isDirectory(path))
        return {};
    return std::unexpected(error);
}

[[nodiscard]] std::expected<void, DWORD> retryLocked(const std::wstring &path, std::function_ref<BOOL()> operation)
{
    constexpr int kLockRetries = 100;
    constexpr DWORD kLockRetryDelayMs = 100; // Allow ten seconds for loaded files to unlock.
    for (int attempt = 0;; ++attempt) {
        if (operation())
            return {};
        const DWORD error = GetLastError();
        if (attempt == kLockRetries || !isTransientLock(error, path))
            return std::unexpected(error);
        Sleep(kLockRetryDelayMs);
    }
}

[[nodiscard]] std::expected<void, DWORD> replaceFile(const std::wstring &from, const std::wstring &to)
{
    return retryLocked(to, [&] {
        return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    });
}

enum class ApplyState { Applied, Unchanged, RecoveryRequired };

// Originals stay in a private directory on the destination volume until the
// last rename succeeds. A failed rollback retains them for manual recovery.
class Replacement {
public:
    explicit Replacement(std::wstring scratch) : m_scratch(std::move(scratch)) {}
    Replacement(const Replacement &) = delete;
    Replacement &operator=(const Replacement &) = delete;
    Replacement(Replacement &&) = delete;
    Replacement &operator=(Replacement &&) = delete;
    ~Replacement()
    {
        if (m_cleanup)
            removeTree(m_scratch);
    }

    [[nodiscard]] std::expected<void, DWORD> install(const std::wstring &from, const std::wstring &to,
                                                     const std::wstring &relative)
    {
        if (auto parent = ensureDirectory(to.substr(0, to.find_last_of(L"\\/"))); !parent)
            return parent;
        const auto incoming = join(m_scratch, L"incoming");
        if (!CopyFileW(from.c_str(), incoming.c_str(), TRUE))
            return std::unexpected(GetLastError());

        const DWORD attrs = GetFileAttributesW(to.c_str());
        std::optional<std::wstring> original;
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
                return std::unexpected(ERROR_INVALID_DATA);
            original = join(join(m_scratch, L"original"), relative);
            if (auto parent = ensureDirectory(original->substr(0, original->find_last_of(L"\\/"))); !parent)
                return parent;
            const auto saved = retryLocked(to, [&] { return CopyFileW(to.c_str(), original->c_str(), TRUE); });
            if (!saved)
                return saved;
        } else {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND)
                return std::unexpected(error);
        }
        m_journal.push_back({.target = to, .original = std::move(original)});
        const auto result = replaceFile(incoming, to);
        if (!result)
            m_journal.pop_back();
        return result;
    }

    [[nodiscard]] ApplyState rollback()
    {
        for (const auto &entry : m_journal | std::views::reverse) {
            if (entry.original) {
                if (!replaceFile(*entry.original, entry.target))
                    m_cleanup = false;
            } else if (!DeleteFileW(entry.target.c_str())) {
                m_cleanup = false;
            }
        }
        return m_cleanup ? ApplyState::Unchanged : ApplyState::RecoveryRequired;
    }

private:
    struct Change {
        std::wstring target;
        std::optional<std::wstring> original;
    };
    std::wstring m_scratch;
    std::vector<Change> m_journal;
    bool m_cleanup = true;
};

[[nodiscard]] ApplyState applyFiles(const std::wstring &src, const std::wstring &dst,
                                    const std::wstring &exe, bool relaunch)
{
    Files files;
    if (!collect(src, {}, files) || files.empty())
        return ApplyState::Unchanged;
    std::ranges::sort(files);
    const auto mainExe = std::ranges::find_if(files, [&exe](const auto &path) {
        return CompareStringOrdinal(path.c_str(), -1, exe.c_str(), -1, TRUE) == CSTR_EQUAL;
    });
    if (mainExe != files.end())
        std::rotate(mainExe, std::next(mainExe), files.end());
    else if (relaunch)
        return ApplyState::Unchanged;

    const auto scratch = join(dst, L".aam-rollback-" + std::to_wstring(GetCurrentProcessId()));
    if (!ensureDirectory(dst) || !CreateDirectoryW(scratch.c_str(), nullptr))
        return ApplyState::Unchanged;
    Replacement transaction(scratch);
    for (const auto &path : files) {
        if (!transaction.install(join(src, path), join(dst, path), path))
            return transaction.rollback();
    }
    return ApplyState::Applied;
}

// "1234" → 1234; anything that is not a plain decimal number → 0 (no process to wait for).
[[nodiscard]] DWORD parsePid(const std::wstring &text) noexcept
{
    if (text.empty())
        return 0;
    wchar_t *end = nullptr;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    return (end && *end == L'\0') ? std::saturating_cast<DWORD>(value) : 0;
}

} // namespace

// GUI subsystem (no console window flashes during the swap); args come from the
// command line, parsed with CommandLineToArgvW.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    enum class ExitCode : int { Applied = 0, Failed = 1, BadArguments = 2 };

    int argc = 0;
    const ArgvPtr argv(CommandLineToArgvW(GetCommandLineW(), &argc));
    if (!argv || argc < 1)
        return std::to_underlying(ExitCode::Failed);
    const Args args(argv.get(), static_cast<std::size_t>(argc));

    if (!hasFlag(args, L"--apply"))
        return std::to_underlying(ExitCode::Failed);

    const DWORD pid = parsePid(argValue(args, L"--pid"));
    const std::wstring src = argValue(args, L"--src");
    const std::wstring dst = argValue(args, L"--dst");
    const std::wstring exe = argValue(args, L"--exe");
    const std::wstring version = argValue(args, L"--version");
    const bool relaunch = hasFlag(args, L"--relaunch");

    if (src.empty() || dst.empty())
        return std::to_underlying(ExitCode::BadArguments);

    waitForProcess(pid);
    const auto state = applyFiles(src, dst, exe, relaunch);
    // Only restart a coherent installation. On a clean rollback the old EXE
    // can still see the newer staged version and offer to retry.
    if (state == ApplyState::Applied) {
        removeTree(src);              // best-effort cleanup of the staged tree
        writeDisplayVersion(version); // keep Add/Remove Programs in sync
    }

    if (relaunch && !exe.empty() && state != ApplyState::RecoveryRequired) {
        const std::wstring target = join(dst, exe);
        ShellExecuteW(nullptr, L"open", target.c_str(), L"", dst.c_str(), SW_SHOWNORMAL);
    }
    return std::to_underlying(state == ApplyState::Applied ? ExitCode::Applied : ExitCode::Failed);
}

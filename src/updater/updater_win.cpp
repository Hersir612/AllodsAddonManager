// SPDX-License-Identifier: GPL-3.0-or-later
// aam-updater.exe — the standalone Windows update applier.
//
// A faithful, minimal analogue of Telegram Desktop's `updater_win.cpp`. The main
// app stages the verified new files into `--src`, then spawns this helper and
// exits. This process:
//   1. waits for the parent (`--pid`) to terminate so its files unlock,
//   2. copies every staged file over the install tree at `--dst` (retrying on the
//      file lock, like tdesktop's CopyFile loop),
//   3. optionally relaunches `--dst\<--exe>` and exits.
//
// Pure Win32 + wide paths, no Qt — it must keep running while the app it replaces
// is gone, and stay tiny and dependency-free. Trust boundary: signatures were
// already verified before staging; this helper only moves bytes.

#ifndef UNICODE
#    define UNICODE
#endif
#include <windows.h>

#include <shellapi.h>

#include <cwchar>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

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
    [[nodiscard]] bool next() noexcept { return FindNextFileW(m_handle, &m_data) != 0; }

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

void ensureDir(const std::wstring &path)
{
    // Create every component of `path` (a directory).
    std::wstring acc;
    for (std::size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == L'\\' || path[i] == L'/') {
            if (!acc.empty() && acc.back() != L':')
                CreateDirectoryW(acc.c_str(), nullptr);
            if (i < path.size())
                acc += L'\\';
        } else {
            acc += path[i];
        }
    }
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

// Returns false if the file could not be copied even after the retry window.
[[nodiscard]] bool copyFileRetry(const std::wstring &from, const std::wstring &to)
{
    constexpr int kLockRetries = 100;
    constexpr DWORD kLockRetryDelayMs = 100; // 100 × 100 ms = 10 s for the app to let go
    ensureDir(to.substr(0, to.find_last_of(L"\\/")));
    for (int attempt = 0; attempt < kLockRetries; ++attempt) {
        if (CopyFileW(from.c_str(), to.c_str(), FALSE))
            return true;
        if (!isTransientLock(GetLastError(), to))
            return false;
        Sleep(kLockRetryDelayMs);
    }
    return false;
}

[[nodiscard]] bool isDotEntry(std::wstring_view name) noexcept { return name == L"." || name == L".."; }

// Recursively copy `src` → `dst`, skipping the staging marker / helper scratch.
//
// Returns false if ANY file could not be copied. The walk still continues past a
// failure (a partly-updated tree is more likely to start than one abandoned at
// the first locked DLL), but the caller must treat the whole apply as failed:
// keeping the staging tree is the only way a later attempt can retry.
[[nodiscard]] bool copyTree(const std::wstring &src, const std::wstring &dst)
{
    FileFind find(join(src, L"*"));
    if (!find.valid())
        return false;
    bool ok = true;
    do {
        const WIN32_FIND_DATAW &fd = find.entry();
        const std::wstring name = fd.cFileName;
        if (isDotEntry(name))
            continue;
        if (name == L".aam-ready")
            continue; // internal marker, not part of the bundle
        // The staged tree is written by the app from a verified package and holds
        // plain files and directories only. A junction or symlink there was put
        // by someone else and would make this walk read from outside the tree.
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            ok = false;
            continue;
        }
        const std::wstring from = join(src, name);
        const std::wstring to = join(dst, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ensureDir(to);
            ok = copyTree(from, to) && ok;
        } else {
            ok = copyFileRetry(from, to) && ok;
        }
    } while (find.next());
    return ok;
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
            } while (find.next());
        }
    } // the enumeration is closed before its directory is removed
    RemoveDirectoryW(dir.c_str());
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
    enum ExitCode : int { Applied = 0, Failed = 1, BadArguments = 2 };

    int argc = 0;
    const ArgvPtr argv(CommandLineToArgvW(GetCommandLineW(), &argc));
    if (!argv || argc < 1)
        return Failed;
    const Args args(argv.get(), static_cast<std::size_t>(argc));

    if (!hasFlag(args, L"--apply"))
        return Failed;

    const DWORD pid = parsePid(argValue(args, L"--pid"));
    const std::wstring src = argValue(args, L"--src");
    const std::wstring dst = argValue(args, L"--dst");
    const std::wstring exe = argValue(args, L"--exe");
    const std::wstring version = argValue(args, L"--version");
    const bool relaunch = hasFlag(args, L"--relaunch");

    if (src.empty() || dst.empty())
        return BadArguments;

    waitForProcess(pid);
    const bool copied = copyTree(src, dst);

    // A partial copy must not look like a successful update. Keeping the staging
    // tree preserves the only copy of the verified package, and leaving the
    // Add/Remove-Programs version alone stops a half-applied install from
    // claiming the new one. The staging marker survives too, so the relaunched
    // app still sees a staged update and re-offers "Restart to update" — that is
    // the retry path, which is why we relaunch even on failure.
    if (copied) {
        removeTree(src);              // best-effort cleanup of the staged tree
        writeDisplayVersion(version); // keep Add/Remove Programs in sync
    }

    if (relaunch && !exe.empty()) {
        const std::wstring target = join(dst, exe);
        ShellExecuteW(nullptr, L"open", target.c_str(), L"", dst.c_str(), SW_SHOWNORMAL);
    }
    return copied ? Applied : Failed;
}

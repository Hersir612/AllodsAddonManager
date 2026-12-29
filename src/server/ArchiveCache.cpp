// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/ArchiveCache.h"
#include "core/AlloderProtocol.h"

#include "core/CHandle.h"

#include <archive.h>
#include <archive_entry.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <utility>
#include <vector>

namespace aam::server {
namespace {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    constexpr std::size_t kVerifyBlockBytes = 32UZ * 1024;
    constexpr std::size_t kReadBlockBytes = 10UZ * 1024;
    constexpr auto kIdle = 24h * 7;

    // Check CRCs once, without extracting anything to the filesystem. Cap
    // both work and memory for a malformed or excessively large archive.
    bool validContents(archive *reader)
    {
        constexpr std::size_t kMaxExpanded = 256UZ * 1024 * 1024;
        constexpr int kMaxEntries = 16384;
        std::array<char, kVerifyBlockBytes> block{};
        std::size_t total = 0;
        archive_entry *entry = nullptr;
        for (int i = 0; i <= kMaxEntries; ++i) {
            const auto code = archive_read_next_header(reader, &entry);
            if (code == ARCHIVE_EOF)
                return i != 0;
            // The C locale can leave a UTF-8 pathname unrepresentable. We
            // never extract entries here and still read every byte for CRC.
            const bool missingName
                = code == ARCHIVE_WARN && entry != nullptr && archive_entry_pathname(entry) == nullptr;
            if ((code != ARCHIVE_OK && !missingName) || i == kMaxEntries)
                return false;
            for (;;) {
                const auto n = archive_read_data(reader, block.data(), block.size());
                if (n == 0)
                    break;
                if (n < 0 || std::cmp_greater(n, kMaxExpanded - total))
                    return false;
                total += static_cast<std::size_t>(n);
            }
        }
        return false;
    }

    bool isArchive(const fs::path& path)
    {
        // Reject redirects, HTML and truncated ZIP files before atomic publication.
        std::ifstream input(path, std::ios::binary);
        std::array<char, 4> magic{ };
        if (!input.read(magic.data(), magic.size()) || std::string_view(magic.data(), magic.size()) != "PK\x03\x04")
            return false;
        const CHandle<archive, archive_read_free> reader(archive_read_new());
        if (!reader || archive_read_support_format_zip_seekable(reader.get()) != ARCHIVE_OK
            || archive_read_open_filename(reader.get(), path.c_str(), kReadBlockBytes) != ARCHIVE_OK)
            return false;
        return validContents(reader.get());
    }

    void removeFile(const fs::path& path) noexcept
    {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
} // namespace

bool validRevision(std::string_view revision)
{
    return revision.size() == alloder::kDigestHexLength
        && revision.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::string fileRevision(std::string_view url)
{
    const std::vector<unsigned char> bytes(url.begin(), url.end());
    std::array<unsigned char, SHA256_DIGEST_LENGTH> hash{ };
    if (!SHA256(bytes.data(), bytes.size(), hash.data()))
        return { };
    std::string result;
    result.reserve(hash.size() * 2);
    for (const auto byte : hash)
        std::format_to(std::back_inserter(result), "{:02x}", byte);
    return result;
}

ArchiveCache::ArchiveCache(fs::path directory, Limits limits)
    : m_directory(std::move(directory))
    , m_limits(limits)
{
    prune();
}

std::shared_ptr<const fs::path> ArchiveCache::find(const std::string &revision)
{
    if (!validRevision(revision))
        return {};
    auto path = m_directory / std::format("{}.pak", revision);
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)) || error)
        return {};
    const auto now = fs::file_time_type::clock::now();
    const auto last = fs::last_write_time(path, error);
    if (error)
        return {};
    const auto size = fs::file_size(path, error);
    if (error)
        return {};
    auto &checked = m_checked[revision];
    if (auto lease = checked.readers.lock())
        return lease;
    if (last <= now - kIdle || last > now || size > kMaxFile ||
        ((checked.modified != last || checked.size != size || size == 0) && !isArchive(path))) {
        removeFile(path);
        m_checked.erase(revision);
        return {};
    }
    fs::last_write_time(path, now, error);
    if (error)
        return {};
    checked.modified = fs::last_write_time(path, error);
    if (error)
        return {};
    checked.size = size;
    auto lease = std::make_shared<const fs::path>(std::move(path));
    checked.readers = lease;
    return lease;
}

std::optional<fs::path> ArchiveCache::reserve(std::string_view revision)
{
    if (!validRevision(revision) || m_pending.contains(revision) || !trim(m_pending.size() + 1))
        return { };
    auto path = m_directory / std::format("{}.part", revision);
    m_pending.emplace(revision, path);
    return path;
}

std::expected<void, ArchiveCache::Error> ArchiveCache::publish(std::string_view revision)
{
    const auto pending = m_pending.find(revision);
    if (pending == m_pending.end())
        return std::unexpected(Error::Invalid);
    const auto &path = pending->second;
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(path, error)) || error)
        return std::unexpected(Error::Io);
    const auto size = fs::file_size(path, error);
    if (error)
        return std::unexpected(Error::Io);
    if (size > kMaxFile || !isArchive(path))
        return std::unexpected(Error::Invalid);
    const auto last = fs::last_write_time(path, error);
    if (error)
        return std::unexpected(Error::Io);
    fs::rename(path, m_directory / std::format("{}.pak", revision), error);
    if (error)
        return std::unexpected(Error::Io);
    m_checked[pending->first] = {.modified = last, .size = size, .readers = {}};
    return {};
}

void ArchiveCache::discard(std::string_view revision) noexcept
{
    const auto pending = m_pending.find(revision);
    if (pending == m_pending.end())
        return;
    removeFile(pending->second);
    m_pending.erase(pending);
}

void ArchiveCache::prune()
{
    (void)trim(m_pending.size());
}

bool ArchiveCache::trim(std::size_t reserved)
{
    if (reserved > m_limits.files || reserved > m_limits.bytes / kMaxFile)
        return false;
    struct Entry {
        fs::path path;
        fs::file_time_type last;
        std::uintmax_t size = 0;
    };
    const auto now = fs::file_time_type::clock::now();
    std::vector<Entry> files;
    auto bytes = kMaxFile * reserved;
    auto count = reserved;
    for (const auto& file : fs::directory_iterator(m_directory)) {
        const auto& path = file.path();
        const auto key = path.stem().string();
        if (!validRevision(key) || !fs::is_regular_file(file.symlink_status()))
            continue;
        if (path.extension() == ".part" && !m_pending.contains(key))
            fs::remove(path);
        if (path.extension() != ".pak")
            continue;
        const auto last = file.last_write_time();
        const auto size = file.file_size();
        const auto checked = m_checked.find(key);
        const bool active = checked != m_checked.end() && !checked->second.readers.expired();
        if (!active && (last <= now - kIdle || last > now || size > kMaxFile)) {
            fs::remove(path);
            m_checked.erase(key);
            continue;
        }
        if (!active)
            files.push_back({ .path = path, .last = last, .size = size });
        bytes += size;
        ++count;
    }
    std::ranges::sort(files, { }, &Entry::last);
    for (const auto& entry : files) {
        if (count <= m_limits.files && bytes <= m_limits.bytes)
            break;
        fs::remove(entry.path);
        m_checked.erase(entry.path.stem().string());
        bytes -= entry.size;
        --count;
    }
    return count <= m_limits.files && bytes <= m_limits.bytes;
}
} // namespace aam::server

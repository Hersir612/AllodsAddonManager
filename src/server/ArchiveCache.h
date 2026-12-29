// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace aam::server {

// A revision is the SHA-256 of the full validated URL, which includes the addon ID.
[[nodiscard]] bool validRevision(std::string_view revision);
[[nodiscard]] std::string fileRevision(std::string_view url);

class ArchiveCache
{
public:
    // Reserve room for up to eight parallel fills within the disk budget.
    static constexpr std::uintmax_t kMaxFile = 64UZ * 1024 * 1024;
    static constexpr std::uintmax_t kBudget = 8 * kMaxFile;
    // Keep scanning and sorting bounded even with many tiny archives.
    static constexpr std::size_t kFileCount = 512;
    struct Limits {
        std::uintmax_t bytes = kBudget;
        std::size_t files = kFileCount;
    };

    ArchiveCache(std::filesystem::path directory, Limits limits);
    [[nodiscard]] std::shared_ptr<const std::filesystem::path> find(const std::string &revision);
    [[nodiscard]] std::optional<std::filesystem::path> reserve(std::string_view revision);
    enum class Error { Invalid, Io };
    [[nodiscard]] std::expected<void, Error> publish(std::string_view revision);
    void discard(std::string_view revision) noexcept;
    void prune();

private:
    [[nodiscard]] bool trim(std::size_t reserved);
    std::filesystem::path m_directory;
    Limits m_limits;
    struct Checked {
        std::filesystem::file_time_type modified;
        std::uintmax_t size = 0;
        std::weak_ptr<const std::filesystem::path> readers;
    };
    std::map<std::string, Checked> m_checked;
    std::map<std::string, std::filesystem::path, std::less<>> m_pending;
};
} // namespace aam::server

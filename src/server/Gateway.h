// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "server/ArchiveCache.h"
#include "core/HttpStatus.h"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/json.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aam::server {
namespace asio = boost::asio;
namespace json = boost::json;
using Clock = std::chrono::steady_clock;

// Boost.Beast encodes the major and minor HTTP version as one integer.
inline constexpr unsigned kHttp11 = 11;

struct Reply {
    unsigned status = httpStatus::kServiceUnavailable;
    std::string body;
    unsigned retryAfter = 0;
    std::shared_ptr<const std::filesystem::path> archive = nullptr;
};

[[nodiscard]] Reply failure(unsigned status, unsigned retryAfter = 0);
using Fetch = std::move_only_function<asio::awaitable<Reply>(std::string)>;

using Download = std::move_only_function<asio::awaitable<Reply>(std::string, std::filesystem::path)>;

// Only a validated route can become a gateway request. No client headers,
// scheme, authority, arbitrary query strings or filesystem paths are forwarded.
class Route
{
public:
    enum class Kind { Catalog, Card, Versions };
    [[nodiscard]] static std::optional<Route> parse(std::string_view target);

    [[nodiscard]] Kind kind() const { return m_kind; }

    [[nodiscard]] const std::vector<int> &ids() const { return m_ids; }

    [[nodiscard]] std::string path() const;

private:
    Route(Kind kind, std::vector<int> ids)
        : m_kind(kind)
        , m_ids(std::move(ids))
    {
    }

    Kind m_kind;
    std::vector<int> m_ids;
};

// One io_context thread owns all state. Waiters share an in-flight reply,
// never a client connection, and never extend a cache entry's lifetime.
class Gateway
{
public:
    using Now = std::move_only_function<Clock::time_point() const>;

    explicit Gateway(Fetch fetch, Now now = Clock::now)
        : m_fetch(std::move(fetch))
        , m_now(std::move(now))
    {
    }

    Gateway(Fetch fetch, Download download, ArchiveCache cache, Now now = Clock::now)
        : Gateway(std::move(fetch), std::move(now))
    {
        m_download = std::move(download);
        m_archives = std::make_shared<ArchiveCache>(std::move(cache));
    }

    [[nodiscard]] asio::awaitable<Reply> request(std::string target);
    [[nodiscard]] asio::awaitable<void> refresh();

private:
    // A missing requested ID is a negative observation. Only a single-page
    // catalog can also speak for IDs absent from that page.
    struct Versions {
        std::map<int, std::optional<std::string>> byId;
        std::map<int, std::string> files;
        bool complete = false;

        [[nodiscard]] bool conflicts(const Versions &other) const;
    };

    struct Cached {
        Clock::time_point expires;
        std::string body;
        Versions versions;
        std::uint64_t generation = 0;
        std::string archivePath;
    };

    struct Flight {
        explicit Flight(const asio::any_io_executor &executor)
            : done(executor, Clock::time_point::max())
        {
        }

        asio::steady_timer done;
        std::optional<Reply> result;
    };

    [[nodiscard]] asio::awaitable<Reply> resolve(Route route);
    [[nodiscard]] Reply filter(const Route &route, const Reply &raw, std::uint64_t started);
    [[nodiscard]] Reply filterVersions(const Route &route, const json::value &root, std::uint64_t started);
    [[nodiscard]] Reply filterCatalog(const Route &route, const json::value &root, std::uint64_t started);
    [[nodiscard]] bool reconcile(const Versions &observed, std::uint64_t started);
    [[nodiscard]] Reply versionReply(const Route &route) const;
    void remember(std::string key, Cached value);
    [[nodiscard]] std::optional<Reply> reserveCall();
    [[nodiscard]] Reply rateLimited(unsigned retry);
    [[nodiscard]] std::string currentFile(int id) const;
    [[nodiscard]] asio::awaitable<Reply> loadCard(int id);
    void forgetFile(int id, std::string_view revision);
    [[nodiscard]] std::string sourcePath(int id, std::string_view revision) const;
    [[nodiscard]] asio::awaitable<Reply> download(int id, std::string revision);
    [[nodiscard]] asio::awaitable<Reply> fill(int id, std::string revision, std::string path);
    [[nodiscard]] Reply cachedArchive(int id, const std::string &revision) const;
    Fetch m_fetch;
    Download m_download;
    std::shared_ptr<ArchiveCache> m_archives;
    // IDs observed in client checks, for catalogs which omit file information.
    std::set<int> m_followed;
    struct CatalogVersion {
        std::string version;
        bool hasFile = false;
    };
    [[nodiscard]] asio::awaitable<Reply> versions(Route route);
    [[nodiscard]] asio::awaitable<void> refreshVersions(std::map<int, CatalogVersion> known);
    Now m_now;
    std::map<std::string, Cached> m_cache;
    // A response must agree with observations made while it was on the wire.
    // Eviction retires old generations without an unbounded per-ID log.
    std::uint64_t m_generation = 0;
    std::uint64_t m_retired = 0;
    std::map<std::string, std::shared_ptr<Flight>> m_running;
    std::deque<Clock::time_point> m_calls;
    Clock::time_point m_blockedUntil;
};
} // namespace aam::server

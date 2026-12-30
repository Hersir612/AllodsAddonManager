// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Gateway.h"
#include "core/AlloderProtocol.h"
#include "core/HttpStatus.h"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/scope/scope_exit.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <iostream>
#include <iterator>
#include <memory>
#include <ranges>

namespace aam::server {
namespace {
using namespace std::chrono_literals;
// These are independent expiry and throttling policies, even if they coincide.
constexpr auto kVersionLifetime = 60s;
constexpr auto kCardLifetime = 1h;
constexpr auto kRequestWindow = 60s;
constexpr unsigned kDefaultRetrySeconds = 60;
constexpr unsigned kMaxRetrySeconds = 3600;
// A metadata request must fit the largest allowed batch of decimal IDs.
// The file URL also includes a host and a percent-encoded filename.
constexpr std::size_t kMaxTargetBytes = 1024;
constexpr std::size_t kMaxFileUrlBytes = 2048;
constexpr char kLastVisibleAscii = '~';
constexpr unsigned kAsciiCount = 128;
constexpr int kHexRadix = 16;
constexpr std::size_t kEscapeDigits = 2;
constexpr std::size_t kEscapeBytes = 1 + kEscapeDigits;
// Cache at most one short version string per page member or individual ID.
constexpr std::size_t kMaxVersionBytes = 256;
constexpr std::size_t kMaxCalls = 270;
constexpr std::size_t kMaxFlights = 8;
constexpr std::size_t kMaxEntries = 4096;
// Retain at most one ID for each position in a full catalog.
constexpr auto kMaxFollowed = static_cast<std::size_t>(alloder::kMaxPages) * alloder::kPageSize;
constexpr std::size_t kCacheBytes = 32UZ * 1024 * 1024;
constexpr std::string_view kPrefix = "/v1/alloder/addons";

// Keep accepting 50 IDs from deployed clients. Alloder limits the comma-separated
// segment itself to 100 characters and recommends groups of at most 20 IDs.
constexpr std::size_t kUpstreamGroupSize = 20;
constexpr std::size_t kUpstreamIdChars = 100;

[[nodiscard]] std::optional<Route> nextVersionBatch(const std::ranges::input_range auto &ids)
{
    std::string list;
    std::size_t count = 0;
    for (const int id : ids) {
        const auto digits = std::to_string(id);
        if (count == kUpstreamGroupSize || list.size() + 1 + digits.size() > kUpstreamIdChars)
            break;
        if (!list.empty())
            list += ',';
        list += digits;
        ++count;
    }
    return Route::parse(std::format("{}/info/{}", kPrefix, list));
}

std::optional<int> positive(std::string_view input)
{
    if (input.empty() || input.starts_with('0'))
        return { };
    int id { };
    const auto *last = std::to_address(input.end());
    const auto [end, error] = std::from_chars(std::to_address(input.begin()), last, id);
    if (error != std::errc { } || end != last || id <= 0)
        return { };
    return id;
}

std::optional<int> catalogPage(std::string_view query)
{
    constexpr std::string_view pageKey = "page=";
    constexpr std::string_view sizeKey = "pageSize=";
    const auto separator = query.find('&');
    if (separator == std::string_view::npos)
        return {};
    auto page = query.substr(0, separator);
    auto size = query.substr(separator + 1);
    if (size.starts_with(pageKey))
        std::swap(page, size);
    if (!page.starts_with(pageKey) || !size.starts_with(sizeKey)
        || positive(size.substr(sizeKey.size())) != alloder::kPageSize)
        return {};
    return positive(page.substr(pageKey.size()));
}

std::string field(const json::object &obj, std::string_view key)
{
    const auto *v = obj.if_contains(key);
    return v && v->is_string() ? std::string(v->as_string()) : std::string { };
}

std::optional<int> number(const json::object &obj, std::string_view key)
{
    const auto *v = obj.if_contains(key);
    if (v && v->is_int64() && v->as_int64() > 0 && std::in_range<int>(v->as_int64()))
        return static_cast<int>(v->as_int64());
    return { };
}

const json::array *arrayOf(const json::value &v)
{
    if (v.is_array())
        return v.if_array();
    const auto *data = v.is_object() ? v.as_object().if_contains("data") : nullptr;
    return data ? data->if_array() : nullptr;
}

void copyFields(json::object &out, const json::object &in, std::initializer_list<std::string_view> names)
{
    for (const auto key : names)
        if (const auto *v = in.if_contains(key); v && (v->is_string() || v->is_int64()))
            out.emplace(key, *v);
}

void copyObject(
    json::object &out, const json::object &in, std::string_view key, std::initializer_list<std::string_view> names)
{
    const auto *v = in.if_contains(key);
    if (!v || !v->is_object())
        return;
    json::object data;
    copyFields(data, v->as_object(), names);
    out.emplace(key, std::move(data));
}

void copyFile(json::object &out, const json::object &in, int id)
{
    const auto *file = in.if_contains("file");
    if (!file || !file->is_object())
        return;
    const auto url = field(file->as_object(), "url");
    const auto prefix = std::format("https://gateway.alloder.ru/upload/addons/{}/", id);
    if (!url.starts_with(prefix) || url.size() > kMaxFileUrlBytes)
        return;
    const auto name = url.substr(prefix.size());
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/?#\\") != std::string::npos
        || !std::ranges::all_of(name, [](unsigned char ch) { return ch > ' ' && ch <= kLastVisibleAscii; }))
        return;
    // Allow percent-encoded non-ASCII names and spaces, never escaped path separators.
    for (auto pos = name.find('%'); pos != std::string::npos; pos = name.find('%', pos + kEscapeBytes)) {
        if (name.size() - pos < kEscapeBytes)
            return;
        unsigned value{};
        const auto digits = std::string_view(name).substr(pos + 1, kEscapeDigits);
        const auto *last = std::to_address(digits.end());
        const auto [end, error] = std::from_chars(std::to_address(digits.begin()), last, value, kHexRadix);
        if (error != std::errc{} || end != last || (value < kAsciiCount && value != ' '))
            return;
    }
    const auto revision = fileRevision(url);
    if (!revision.empty())
        out.emplace("file", json::object { { "name", name }, { "revision", revision } });
}

std::string revisionOf(const json::object &item)
{
    const auto *file = item.if_contains("file");
    return file && file->is_object() ? field(file->as_object(), "revision") : std::string{};
}

void copyList(
    json::object &out, const json::object &in, std::string_view key, std::initializer_list<std::string_view> names,
    std::optional<int> fileOwner = std::nullopt)
{
    const auto *item = in.if_contains(key);
    if (!item)
        return;
    const auto *list = arrayOf(*item);
    if (!list) {
        if (key == "picture")
            copyObject(out, in, key, names);
        return;
    }
    json::array data;
    for (const auto &entry : *list) {
        if (!entry.is_object())
            continue;
        json::object projected;
        copyFields(projected, entry.as_object(), names);
        if (fileOwner)
            copyFile(projected, entry.as_object(), *fileOwner);
        data.emplace_back(std::move(projected));
    }
    out.emplace(key, json::object { { "data", std::move(data) } });
}

std::optional<json::object> addon(const json::value &v, std::optional<int> expected)
{
    const auto *obj = v.if_object();
    if (!obj)
        return { };
    const auto id = number(*obj, "id");
    const auto version = field(*obj, "version");
    if (!id || (expected && id != expected) || version.empty() || version.size() > kMaxVersionBytes
        || field(*obj, "title").empty())
        return { };
    json::object result;
    copyFields(result, *obj,
        {
            "id",
            "title",
            "body",
            "preview_body",
            "game_version",
            "version",
            "createdAt",
            "updatedAt",
            "license",
        });
    copyObject(result, *obj, "license", { "name", "title", "url", "text", "description" });
    copyObject(result, *obj, "author", { "name" });
    copyObject(result, *obj, "downloads", { "today", "week", "month", "total" });
    copyFile(result, *obj, *id);
    copyList(result, *obj, "picture", { "url" });
    copyList(result, *obj, "addon_tags", { "title" });
    copyList(result, *obj, "addon_files", { "version", "game_version", "description", "publishedAt" }, id);
    return result;
}
} // namespace

Reply failure(unsigned status, unsigned retryAfter)
{
    return {
        .status = status,
        .body = R"({"error":"request failed"})",
        .retryAfter = retryAfter,
    };
}

std::optional<Route> Route::parse(std::string_view target)
{
    if (!target.starts_with(kPrefix) || target.size() > kMaxTargetBytes)
        return { };
    target.remove_prefix(kPrefix.size());
    if (target.starts_with('?')) {
        target.remove_prefix(1);
        const auto page = catalogPage(target);
        if (!page || *page > alloder::kMaxPages)
            return { };
        return Route(Kind::Catalog, { *page });
    }
    if (!target.starts_with('/'))
        return { };
    target.remove_prefix(1);
    constexpr std::string_view infoPrefix = "info/";
    if (!target.starts_with(infoPrefix)) {
        if (auto id = positive(target))
            return Route(Kind::Card, { *id });
        return { };
    }
    target.remove_prefix(infoPrefix.size());
    std::vector<int> ids;
    for (const auto part : target | std::views::split(',')) {
        const auto id = positive(std::string_view(part));
        if (!id || ids.size() >= alloder::kIdsPerCheck)
            return { };
        ids.push_back(*id);
    }
    if (ids.empty())
        return { };
    std::ranges::sort(ids);
    const auto [first, last] = std::ranges::unique(ids);
    ids.erase(first, last);
    return Route(Kind::Versions, std::move(ids));
}

std::string Route::path() const
{
    if (m_kind == Kind::Catalog)
        return std::format("/addons?page={}&pageSize={}", m_ids.front(), alloder::kPageSize);
    if (m_kind == Kind::Card)
        return std::format("/addons/{}", m_ids.front());
    std::string path = "/addons/info/";
    for (const int id : m_ids) {
        if (path.back() != '/')
            path += ',';
        path += std::to_string(id);
    }
    return path;
}

bool Gateway::Versions::conflicts(const Versions &other) const
{
    for (const auto &[id, revision] : files) {
        const auto found = other.files.find(id);
        if (found != other.files.end() && found->second != revision)
            return true;
    }
    const auto differs = [](const Versions &left, const Versions &right) {
        return std::ranges::any_of(left.byId, [&right](const auto &entry) {
            const auto found = right.byId.find(entry.first);
            if (found != right.byId.end())
                return found->second != entry.second;
            return right.complete && entry.second.has_value();
        });
    };
    if (complete && other.complete)
        return differs(*this, other) || differs(other, *this);
    if (complete)
        return differs(other, *this);
    if (other.complete)
        return differs(*this, other);
    return byId.size() < other.byId.size() ? differs(*this, other) : differs(other, *this);
}

bool Gateway::reconcile(const Versions &observed, std::uint64_t started)
{
    // Reject a late contradictory reply before touching any cache entry.
    // Versions are opaque strings and may legitimately roll back.
    if (started < m_retired || std::ranges::any_of(m_cache, [&](const auto &entry) {
            return entry.second.generation > started && observed.conflicts(entry.second.versions);
        }))
        return false;
    ++m_generation;
    std::erase_if(m_cache, [&](const auto &entry) {
        if (!observed.conflicts(entry.second.versions))
            return false;
        m_retired = std::max(m_retired, entry.second.generation);
        return true;
    });
    return true;
}

void Gateway::remember(std::string key, Cached value)
{
    const auto now = m_now();
    std::erase_if(m_cache, [&](const auto &entry) {
        if (entry.second.expires > now)
            return false;
        m_retired = std::max(m_retired, entry.second.generation);
        return true;
    });
    // Identical overlapping version batches must not extend each other's TTL.
    if (const auto it = m_cache.find(key); it != m_cache.end()) {
        // A fresh confirmation supersedes older in-flight observations even
        // when it must preserve the original expiry time.
        it->second.generation = m_generation;
        return;
    }
    std::size_t bytes = value.body.size();
    for (const auto &[name, entry] : m_cache)
        bytes += entry.body.size();
    while (!m_cache.empty() && (m_cache.size() >= kMaxEntries || bytes > kCacheBytes)) {
        const auto oldest = std::ranges::min_element(m_cache, { }, [](const auto &e) { return e.second.expires; });
        bytes -= oldest->second.body.size();
        m_retired = std::max(m_retired, oldest->second.generation);
        m_cache.erase(oldest);
    }
    value.generation = m_generation;
    m_cache.emplace(std::move(key), std::move(value));
}

Reply Gateway::filterVersions(const Route &route, const json::value &root, std::uint64_t started)
{
    const auto *items = root.if_array();
    if (!items || items->size() > route.ids().size())
        return failure(httpStatus::kBadGateway);
    Versions versions;
    for (int id : route.ids())
        versions.byId.emplace(id, std::nullopt);
    for (const auto &v : *items) {
        if (!v.is_object())
            return failure(httpStatus::kBadGateway);
        const auto id = number(v.as_object(), "id");
        auto version = field(v.as_object(), "lastVersion");
        if (!id || version.empty() || version.size() > kMaxVersionBytes)
            return failure(httpStatus::kBadGateway);
        const auto found = versions.byId.find(*id);
        if (found == versions.byId.end() || found->second)
            return failure(httpStatus::kBadGateway);
        found->second = std::move(version);
    }
    if (!reconcile(versions, started))
        return failure(httpStatus::kServiceUnavailable, 1);
    const auto expires = m_now() + kVersionLifetime;
    for (const auto &[id, version] : versions.byId)
        remember(std::format("v{}", id),
            { .expires = expires, .body = { }, .versions = { .byId = { { id, version } }, .files = {} }, .archivePath = {} });
    return versionReply(route);
}

Reply Gateway::filter(const Route &route, const Reply &raw, std::uint64_t started)
{
    const auto now = m_now();
    if (raw.status == httpStatus::kTooManyRequests)
        return rateLimited(raw.retryAfter);
    if (raw.status == httpStatus::kNotFound && route.kind() == Route::Kind::Card) {
        const int id = route.ids().front();
        Versions missing { .byId = { { id, std::nullopt } }, .files = {} };
        if (!reconcile(missing, started))
            return failure(httpStatus::kServiceUnavailable, 1);
        remember(std::format("v{}", id), { .expires = now + kVersionLifetime, .body = { },
                                            .versions = std::move(missing), .archivePath = {}, });
        return failure(httpStatus::kNotFound);
    }
    if (raw.status != httpStatus::kOk)
        return failure(raw.status == httpStatus::kNotFound ? httpStatus::kNotFound : httpStatus::kBadGateway);
    boost::system::error_code error;
    const auto root = json::parse(raw.body, error);
    if (error)
        return failure(httpStatus::kBadGateway);
    if (route.kind() == Route::Kind::Versions)
        return filterVersions(route, root, started);
    if (route.kind() == Route::Kind::Catalog)
        return filterCatalog(route, root, started);
    const int id = route.ids().front();
    const auto item = addon(root, id);
    if (!item)
        return failure(httpStatus::kBadGateway);
    Versions version { .byId = { { id, field(*item, "version") } }, .files = {} };
    const auto revision = revisionOf(*item);
    version.files.emplace(id, revision);
    std::string path;
    if (!revision.empty()) {
        const auto url = field(root.at("file").as_object(), "url");
        path = url.substr(std::string_view("https://gateway.alloder.ru").size());
    }
    if (!reconcile(version, started))
        return failure(httpStatus::kServiceUnavailable, 1);
    if (m_followed.size() < kMaxFollowed)
        m_followed.insert(id);
    auto body = json::serialize(*item);
    remember(route.path(), { .expires = now + kCardLifetime, .body = body, .versions = std::move(version),
                             .archivePath = std::move(path), });
    return { .status = httpStatus::kOk, .body = std::move(body) };
}

Reply Gateway::filterCatalog(const Route &route, const json::value &root, std::uint64_t started)
{
    if (!root.is_object())
        return failure(httpStatus::kBadGateway);
    const auto *pages = root.as_object().if_contains("pagination");
    const auto *items = root.as_object().if_contains("data");
    if (!pages || !pages->is_object() || !items || !items->is_array() || items->as_array().size() > alloder::kPageSize)
        return failure(httpStatus::kBadGateway);
    const auto count = number(pages->as_object(), "pageCount");
    if (!count || *count > alloder::kMaxPages)
        return failure(httpStatus::kBadGateway);
    Versions versions;
    versions.complete = *count == 1 && route.ids().front() == 1;
    json::array data;
    for (const auto &entry : items->as_array()) {
        auto projected = addon(entry, { });
        if (!projected)
            return failure(httpStatus::kBadGateway);
        const auto id = number(*projected, "id");
        if (!id || !versions.byId.emplace(*id, field(*projected, "version")).second)
            return failure(httpStatus::kBadGateway);
        if (const auto revision = revisionOf(*projected); !revision.empty())
            versions.files.emplace(*id, revision);
        data.emplace_back(std::move(*projected));
    }
    if (!reconcile(versions, started))
        return failure(httpStatus::kServiceUnavailable, 1);
    auto body = json::serialize(json::object {
        { "pagination", json::object { { "pageCount", *count } } },
        { "data", std::move(data) },
    });
    remember(route.path(), { .expires = m_now() + alloder::kCatalogLifetime, .body = body,
                             .versions = std::move(versions), .archivePath = {}, });
    return { .status = httpStatus::kOk, .body = std::move(body) };
}

asio::awaitable<Reply> Gateway::resolve(Route route)
{
    const auto key = route.path();
    const auto now = m_now();
    if (const auto it = m_cache.find(key); it != m_cache.end() && it->second.expires > now)
        co_return Reply { .status = httpStatus::kOk, .body = it->second.body };
    if (const auto it = m_running.find(key); it != m_running.end()) {
        const auto flight = it->second;
        co_await flight->done.async_wait(asio::as_tuple(asio::use_awaitable));
        if (!flight->result || flight->result->status != httpStatus::kOk || route.kind() == Route::Kind::Versions)
            co_return flight->result.value_or(failure(httpStatus::kServiceUnavailable));
        // A conflicting check can complete between the wakeup and resumption.
        const auto current = m_cache.find(key);
        if (current == m_cache.end() || current->second.expires <= m_now())
            co_return failure(httpStatus::kServiceUnavailable, 1);
        co_return Reply { .status = httpStatus::kOk, .body = current->second.body };
    }
    if (const auto denied = reserveCall())
        co_return *denied;
    auto flight = std::make_shared<Flight>(co_await asio::this_coro::executor);
    m_running.emplace(key, flight);
    try {
        const auto started = m_generation;
        const auto raw = co_await m_fetch(key);
        flight->result = filter(route, raw, started);
    } catch (const std::exception &) {
        // Third-party transport failure: always release waiters, never log
        // exception details.
        flight->result = failure(httpStatus::kBadGateway);
    }
    m_running.erase(key);
    flight->done.cancel();
    co_return *flight->result;
}

std::optional<Reply> Gateway::reserveCall()
{
    const auto now = m_now();
    while (!m_calls.empty() && m_calls.front() + kRequestWindow <= now)
        m_calls.pop_front();
    if (m_calls.size() >= kMaxCalls)
        m_blockedUntil = std::max(m_blockedUntil, m_calls.front() + kRequestWindow);
    if (m_blockedUntil > now)
        return failure(httpStatus::kTooManyRequests,
            static_cast<unsigned>(std::chrono::ceil<std::chrono::seconds>(m_blockedUntil - now).count()));
    if (m_running.size() >= kMaxFlights)
        return failure(httpStatus::kServiceUnavailable, 2);
    m_calls.push_back(now);
    return {};
}

Reply Gateway::rateLimited(unsigned retry)
{
    retry = retry == 0 ? kDefaultRetrySeconds : std::min(retry, kMaxRetrySeconds);
    m_blockedUntil = std::max(m_blockedUntil, m_now() + std::chrono::seconds(retry));
    return failure(httpStatus::kTooManyRequests, retry);
}

std::string Gateway::currentFile(int id) const
{
    const auto now = m_now();
    for (const auto &[key, item] : m_cache) {
        if (item.expires <= now)
            continue;
        const auto found = item.versions.files.find(id);
        if (found != item.versions.files.end())
            return found->second;
    }
    return {};
}

Reply Gateway::versionReply(const Route &route) const
{
    json::array result;
    const auto now = m_now();
    for (int id : route.ids()) {
        const auto cached = m_cache.find(std::format("v{}", id));
        if (cached == m_cache.end() || cached->second.expires <= now)
            return failure(httpStatus::kServiceUnavailable, 1);
        const auto &version = cached->second.versions.byId.at(id);
        if (version) {
            json::object entry { { "id", id }, { "lastVersion", *version } };
            if (const auto file = currentFile(id); !file.empty())
                entry.emplace("revision", file);
            result.emplace_back(std::move(entry));
        }
    }
    return { .status = httpStatus::kOk, .body = json::serialize(result) };
}

asio::awaitable<Reply> Gateway::request(std::string target)
{
    if (target == "/health")
        co_return Reply { .status = httpStatus::kOk, .body = R"({"ok":true})" };
    constexpr std::string_view marker = "/download?revision=";
    constexpr std::string_view accepted = "&tnc_read=true";
    if (const auto pos = target.find(marker); pos != std::string::npos) {
        const auto card = Route::parse(std::string_view(target).substr(0, pos));
        if (!card || card->kind() != Route::Kind::Card || !target.ends_with(accepted))
            co_return failure(httpStatus::kBadRequest);
        const auto revision = target.substr(pos + marker.size(), alloder::kDigestHexLength);
        if (!validRevision(revision) || pos + marker.size() + revision.size() + accepted.size() != target.size())
            co_return failure(httpStatus::kBadRequest);
        co_return co_await download(card->ids().front(), revision);
    }
    const auto route = Route::parse(target);
    if (!route)
        co_return failure(httpStatus::kBadRequest);
    if (route->kind() != Route::Kind::Versions)
        co_return co_await resolve(*route);
    for (const int id : route->ids()) {
        if (m_followed.size() < kMaxFollowed)
            m_followed.insert(id);
    }
    auto pending = route->ids();
    while (!pending.empty()) {
        // Another request may have populated later groups while we waited.
        // Keep the original route intact for the final consistency check.
        const auto now = m_now();
        std::erase_if(pending, [this, now](int id) {
            const auto cached = m_cache.find(std::format("v{}", id));
            return cached != m_cache.end() && cached->second.expires > now;
        });
        if (pending.empty())
            break;
        const auto missing = nextVersionBatch(pending);
        if (!missing)
            co_return failure(httpStatus::kBadRequest);
        pending.erase(pending.begin(), std::next(pending.begin(), std::ssize(missing->ids())));
        const auto reply = co_await resolve(*missing);
        if (reply.status != httpStatus::kOk)
            co_return reply;
    }
    co_return co_await versions(*route);
}

asio::awaitable<Reply> Gateway::versions(Route route)
{
    // Read every ID after the suspension. A card or another batch may have
    // invalidated earlier hits while the missing versions were in flight.
    const auto result = versionReply(route);
    if (!m_archives || result.status != httpStatus::kOk)
        co_return result;
    std::set<int> unknown;
    const auto rows = json::parse(result.body);
    for (const auto &row : rows.as_array()) {
        const auto &obj = row.as_object();
        if (const auto id = number(obj, "id"); id && !obj.contains("revision"))
            unknown.insert(*id);
    }
    if (unknown.empty())
        co_return result;
    // A cold check may beat the first poll, or a change may have retired an
    // entire page. Recover shared file identities before requesting any cards.
    int count = 1;
    for (int page = 1; page <= count && !unknown.empty(); ++page) {
        const auto pageRoute = Route::parse(std::format("{}?page={}&pageSize={}", kPrefix, page, alloder::kPageSize));
        if (!pageRoute)
            co_return failure(httpStatus::kBadGateway);
        const auto catalog = co_await resolve(*pageRoute);
        if (catalog.status != httpStatus::kOk)
            co_return catalog;
        const auto root = json::parse(catalog.body);
        count = number(root.at("pagination").as_object(), "pageCount").value_or(1);
        std::erase_if(unknown, [this](int id) { return !currentFile(id).empty(); });
    }
    for (const int id : unknown) {
        const auto card = co_await loadCard(id);
        if (card.status != httpStatus::kOk && card.status != httpStatus::kNotFound)
            co_return card;
    }
    co_return versionReply(route);
}

std::string Gateway::sourcePath(int id, std::string_view revision) const
{
    const auto card = m_cache.find(std::format("/addons/{}", id));
    if (card == m_cache.end() || card->second.expires <= m_now())
        return {};
    if (card->second.versions.files.at(id) != revision)
        return {};
    return card->second.archivePath;
}

asio::awaitable<Reply> Gateway::loadCard(int id)
{
    const auto card = Route::parse(std::format("{}/{}", kPrefix, id));
    if (!card)
        co_return failure(httpStatus::kBadRequest);
    co_return co_await resolve(*card);
}

void Gateway::forgetFile(int id, std::string_view revision)
{
    // A missing archive is a new observation, not an eviction. A page
    // requested before this point must not republish the missing file.
    m_retired = ++m_generation;
    std::erase_if(m_cache, [&](const auto &entry) {
        const auto &files = entry.second.versions.files;
        const auto file = files.find(id);
        return file != files.end() && file->second == revision;
    });
}

Reply Gateway::cachedArchive(int id, const std::string &revision) const
{
    if (sourcePath(id, revision).empty())
        return failure(httpStatus::kConflict);
    if (const auto path = m_archives->find(revision))
        return {.status = httpStatus::kOk, .body = {}, .archive = path};
    return failure(httpStatus::kServiceUnavailable, 1);
}

asio::awaitable<Reply> Gateway::fill(int id, std::string revision, std::string path)
{
    const auto temp = m_archives->reserve(revision);
    if (!temp)
        co_return failure(httpStatus::kServiceUnavailable, 2);
    const boost::scope::scope_exit reservation([cache = m_archives, &revision] noexcept { cache->discard(revision); });
    const auto raw = co_await m_download(path + "?tnc_read=true", *temp);
    if (raw.status == httpStatus::kTooManyRequests)
        co_return rateLimited(raw.retryAfter);
    if (raw.status == httpStatus::kServiceUnavailable)
        co_return failure(httpStatus::kServiceUnavailable, 2);
    if (raw.status == httpStatus::kNotFound) {
        forgetFile(id, revision);
        co_return failure(httpStatus::kNotFound);
    }
    if (raw.status != httpStatus::kOk)
        co_return failure(httpStatus::kBadGateway);
    // A concurrent version change or replacement invalidates the consented card.
    if (sourcePath(id, revision) != path) {
        // An expired card is not evidence that the file changed. Recheck
        // only if no newer observation has already identified a replacement.
        const auto current = currentFile(id);
        if (!current.empty() && current != revision)
            co_return failure(httpStatus::kConflict);
        const auto card = co_await loadCard(id);
        if (card.status != httpStatus::kOk)
            co_return card;
        if (sourcePath(id, revision) != path)
            co_return failure(httpStatus::kConflict);
    }
    if (const auto published = m_archives->publish(revision); !published)
        co_return published.error() == ArchiveCache::Error::Io ? failure(httpStatus::kServiceUnavailable, 2)
                                                               : failure(httpStatus::kBadGateway);
    co_return cachedArchive(id, revision);
}

asio::awaitable<Reply> Gateway::download(int id, std::string revision)
{
    if (!m_archives || !m_download)
        co_return failure(httpStatus::kServiceUnavailable);
    const auto key = std::format("archive/{}", revision);
    const auto card = co_await loadCard(id);
    if (card.status != httpStatus::kOk)
        co_return card;
    const auto path = sourcePath(id, revision);
    if (path.empty())
        co_return failure(httpStatus::kConflict);
    if (const auto cached = m_archives->find(revision))
        co_return Reply{.status = httpStatus::kOk, .body = {}, .archive = cached};
    if (const auto it = m_running.find(key); it != m_running.end()) {
        const auto flight = it->second;
        co_await flight->done.async_wait(asio::as_tuple(asio::use_awaitable));
        if (!flight->result || flight->result->status != httpStatus::kOk)
            co_return flight->result.value_or(failure(httpStatus::kServiceUnavailable));
        co_return cachedArchive(id, revision);
    }
    if (const auto denied = reserveCall())
        co_return *denied;
    auto flight = std::make_shared<Flight>(co_await asio::this_coro::executor);
    m_running.emplace(key, flight);
    try {
        flight->result = co_await fill(id, revision, path);
    } catch (const std::filesystem::filesystem_error &) {
        flight->result = failure(httpStatus::kServiceUnavailable, 2);
    } catch (const std::exception &) {
        flight->result = failure(httpStatus::kBadGateway);
    }
    m_running.erase(key);
    flight->done.cancel();
    co_return *flight->result;
}

asio::awaitable<void> Gateway::refresh()
{
    if (m_archives) {
        try {
            m_archives->prune();
        } catch (const std::filesystem::filesystem_error &) {
            // Metadata checks remain useful while the disk is unavailable.
            // New reservations retry cleanup and report a local I/O error.
            std::cerr << "Archive cache cleanup failed\n";
        }
    }
    // Read shared catalog pages to learn the IDs. Never fetch an archive on a timer.
    std::map<int, CatalogVersion> known;
    int count = 1;
    for (int page = 1; page <= count; ++page) {
        const auto reply = co_await request(std::format("{}?page={}&pageSize={}", kPrefix, page, alloder::kPageSize));
        if (reply.status != httpStatus::kOk)
            co_return;
        const auto root = json::parse(reply.body);
        count = number(root.at("pagination").as_object(), "pageCount").value_or(1);
        for (const auto &item : root.at("data").as_array()) {
            const auto &obj = item.as_object();
            if (const auto id = number(obj, "id"))
                known.emplace(*id, CatalogVersion{.version = field(obj, "version"), .hasFile = obj.contains("file")});
        }
    }
    std::erase_if(m_followed, [&known](int id) { return !known.contains(id); });
    co_await refreshVersions(std::move(known));
}

asio::awaitable<void> Gateway::refreshVersions(std::map<int, CatalogVersion> known)
{
    // Use value copies across suspension. Reconciliation may discard entire pages.
    std::vector<int> cards;
    auto remaining = std::ranges::subrange(known | std::views::keys);
    while (!remaining.empty()) {
        const auto route = nextVersionBatch(remaining);
        if (!route)
            co_return;
        remaining.advance(std::ssize(route->ids()));
        // A previous response may have arrived less than a minute ago. Poll
        // on schedule and share in-flight requests, bypassing the client TTL.
        const auto reply = co_await resolve(*route);
        if (reply.status == httpStatus::kTooManyRequests)
            co_return;
        if (reply.status != httpStatus::kOk)
            continue;
        const auto rows = json::parse(reply.body);
        for (const auto &row : rows.as_array()) {
            const auto id = number(row.as_object(), "id");
            if (!id)
                continue;
            const auto &snapshot = known.at(*id);
            const bool missingFile
                = !snapshot.hasFile && m_followed.contains(*id) && !row.as_object().contains("revision");
            if (snapshot.version != field(row.as_object(), "lastVersion") || missingFile)
                cards.push_back(*id);
        }
    }
    // Slow card lookups must not hold up the remaining version batches.
    for (const int id : cards) {
        const auto changed = co_await loadCard(id);
        if (changed.status == httpStatus::kTooManyRequests)
            co_return;
    }
}
} // namespace aam::server

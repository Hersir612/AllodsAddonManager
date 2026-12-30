// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Gateway.h"
#include "core/HttpStatus.h"

#include "core/CHandle.h"

#include <archive.h>
#include <archive_entry.h>
#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace aam::server;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr unsigned kRetrySeconds = 17;
constexpr auto kRoot = "/v1/alloder/addons/";
constexpr auto kFile = "https://gateway.alloder.ru/upload/addons/1/test.pak";
constexpr auto kOther = "https://gateway.alloder.ru/upload/addons/1/updated.pak";

std::string target(std::string_view url)
{
    return std::string(kRoot) + "1/download?revision=" + fileRevision(url) + "&tnc_read=true";
}

void writeZip(const fs::path& path, bool unicode = false)
{
    aam::CHandle<archive, archive_write_free> writer(archive_write_new());
    REQUIRE(writer);
    REQUIRE(archive_write_set_format_zip(writer.get()) == ARCHIVE_OK);
    REQUIRE(archive_write_zip_set_compression_store(writer.get()) == ARCHIVE_OK);
    if (unicode)
        REQUIRE(archive_write_set_format_option(writer.get(), "zip", "hdrcharset", "UTF-8") == ARCHIVE_OK);
    REQUIRE(archive_write_open_filename(writer.get(), path.c_str()) == ARCHIVE_OK);
    aam::CHandle<archive_entry, archive_entry_free> entry(archive_entry_new());
    REQUIRE(entry);
    if (unicode)
        archive_entry_set_pathname_utf8(entry.get(), "Example/Пример.txt");
    else
        archive_entry_set_pathname(entry.get(), "Example/AddonDesc.(UIAddon).xdb");
    archive_entry_set_size(entry.get(), 4);
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    const int header = archive_write_header(writer.get(), entry.get());
    REQUIRE((header == ARCHIVE_OK || (unicode && header == ARCHIVE_WARN)));
    REQUIRE(archive_write_data(writer.get(), "test", 4) == 4);
    REQUIRE(archive_write_close(writer.get()) == ARCHIVE_OK);
}

struct Directory {
    std::string path = (fs::temp_directory_path() / "aam-downloads-XXXXXX").string();
    bool keep = false;
    Directory() { REQUIRE(mkdtemp(path.data()) != nullptr); }
    ~Directory()
    {
        std::error_code ignored;
        if (!keep)
            fs::remove_all(path, ignored);
    }
    Directory(const Directory&) = delete;
    Directory(Directory&&) = delete;
    Directory& operator=(const Directory&) = delete;
    Directory& operator=(Directory&&) = delete;
};

void writeFixture(const fs::path& path, std::string_view contents)
{
    std::ofstream output(path, std::ios::binary);
    output << contents;
    output.close();
    REQUIRE(output);
}

struct Downloads {
    Directory dir;
    asio::io_context loop;
    Clock::time_point now;
    asio::steady_timer gate{ loop, Clock::time_point::max() };
    bool pageHasFile = true;
    std::string delayed;
    std::string url = kFile;
    std::string version = "1";
    std::vector<std::string> calls;
    std::vector<std::string> transfers;
    enum class Mode { Archive, Delay, Html, Truncated, Interrupt, Throttle, Refuse, Missing, Unavailable };
    Mode mode = Mode::Archive;

    asio::awaitable<Reply> fetch(std::string path)
    {
        calls.push_back(path);
        json::object card{ { "id", 1 }, { "version", version }, { "title", "Test" },
            { "file", json::object{ { "url", url } } }, };
        json::value result;
        if (!pageHasFile && path.starts_with("/addons?"))
            card.erase("file");
        if (path == "/addons/1")
            result = card;
        else if (path == "/addons?page=1&pageSize=100")
            result
                = json::object{ { "data", json::array{ card } }, { "pagination", json::object{ { "pageCount", 1 } } } };
        else if (path == "/addons/info/1")
            result = json::array{ json::object{ { "id", 1 }, { "lastVersion", version } } };
        else
            co_return failure(aam::httpStatus::kNotFound);
        if (path == delayed)
            co_await gate.async_wait(asio::as_tuple(asio::use_awaitable));
        co_return Reply{ .status = aam::httpStatus::kOk, .body = json::serialize(result) };
    }

    asio::awaitable<Reply> transfer(std::string path, fs::path destination)
    {
        transfers.push_back(std::move(path));
        if (mode == Mode::Delay) {
            writeFixture(destination, "partial");
            co_await gate.async_wait(asio::as_tuple(asio::use_awaitable));
        }
        if (mode == Mode::Unavailable)
            co_return failure(aam::httpStatus::kServiceUnavailable);
        if (mode == Mode::Missing)
            co_return failure(aam::httpStatus::kNotFound);
        if (mode == Mode::Throttle)
            co_return failure(aam::httpStatus::kTooManyRequests, kRetrySeconds);
        if (mode == Mode::Refuse)
            co_return Reply{ .status = aam::httpStatus::kUnauthorized, .body = "private upstream response" };
        if (mode == Mode::Truncated) {
            writeZip(destination);
            constexpr auto kPartialHeaderBytes = 32;
            fs::resize_file(destination, kPartialHeaderBytes);
        } else if (mode == Mode::Archive || mode == Mode::Delay) {
            writeZip(destination);
        } else {
            writeFixture(destination, "<html>redirect</html>");
        }
        if (mode == Mode::Interrupt)
            throw std::runtime_error("transfer interrupted");
        co_return Reply{ .status = aam::httpStatus::kOk, .body = { } };
    }

    Gateway gateway{
        [this](std::string path) { return fetch(std::move(path)); },
        [this](std::string path, fs::path dest) { return transfer(std::move(path), std::move(dest)); },
        ArchiveCache(dir.path, { }),
        [this] { return now; },
    };

    std::future<Reply> start(std::string path)
    {
        if (loop.stopped())
            loop.restart();
        return asio::co_spawn(loop, gateway.request(std::move(path)), asio::bind_executor(loop, asio::use_future));
    }

    Reply get(std::string path)
    {
        auto result = start(std::move(path));
        loop.poll();
        if (result.wait_for(0s) != std::future_status::ready)
            throw std::runtime_error("unexpected pending request");
        return result.get();
    }

    void refresh()
    {
        if (loop.stopped())
            loop.restart();
        auto done = asio::co_spawn(loop, gateway.refresh(), asio::bind_executor(loop, asio::use_future));
        loop.poll();
        REQUIRE(done.wait_for(0s) == std::future_status::ready);
        done.get();
    }
};

TEST_CASE("Only a consented, pinned archive request can start a transfer")
{
    Downloads f;
    const auto path = target(kFile);
    REQUIRE(f.get(path.substr(0, path.find('&'))).status == 400);
    REQUIRE(f.get(path + "&extra=1").status == 400);
    REQUIRE(f.get(std::string(kRoot) + "1/download?revision=bad&tnc_read=true").status == 400);
    REQUIRE(f.calls.empty());
    REQUIRE(f.get(target(kOther)).status == 409);
    REQUIRE(f.transfers.empty());
    const auto reply = f.get(path);
    REQUIRE(reply.status == 200);
    REQUIRE(reply.body.empty());
    REQUIRE(reply.archive);
    REQUIRE(fs::is_regular_file(*reply.archive));
    REQUIRE(f.transfers == std::vector<std::string>{ "/upload/addons/1/test.pak?tnc_read=true" });
    REQUIRE(f.get(path).archive == reply.archive);
    REQUIRE(f.get(path.substr(0, path.find('&'))).status == 400);
    REQUIRE(f.transfers.size() == 1);
    ArchiveCache reopened(f.dir.path, { });
    const auto onDisk = reopened.find(fileRevision(kFile));
    REQUIRE(onDisk);
    REQUIRE(*onDisk == *reply.archive);
}

TEST_CASE("Concurrent downloads share a fill and reject an obsolete result")
{
    Downloads f;
    f.mode = Downloads::Mode::Delay;
    auto first = f.start(target(kFile));
    auto second = f.start(target(kFile));
    f.loop.poll();
    REQUIRE(f.transfers.size() == 1);
    unsigned expected = aam::httpStatus::kOk;
    SECTION("The file is unchanged")
    {
    }
    SECTION("The same version was reuploaded")
    {
        f.url = kOther;
        f.refresh();
        expected = aam::httpStatus::kConflict;
    }
    f.gate.cancel();
    f.loop.run();
    const auto reply = first.get();
    REQUIRE(reply.status == expected);
    const auto other = second.get();
    REQUIRE(other.status == expected);
    REQUIRE(other.archive == reply.archive);
    REQUIRE(f.transfers.size() == 1);
    if (expected == aam::httpStatus::kConflict) {
        CHECK(fs::is_empty(f.dir.path));
    } else {
        REQUIRE(reply.archive);
        CHECK(fs::is_regular_file(*reply.archive));
    }
}

TEST_CASE("A transfer outliving a card expiration refreshes only the metadata")
{
    Downloads f;
    REQUIRE(f.get(std::string(kRoot) + "1").status == 200);
    f.now += 3599s;
    f.mode = Downloads::Mode::Delay;
    auto pending = f.start(target(kFile));
    f.loop.poll();
    f.now += 2s;
    f.gate.cancel();
    f.loop.run();
    REQUIRE(pending.get().status == 200);
    REQUIRE(f.transfers.size() == 1);
    REQUIRE(f.calls.size() == 2);
}

TEST_CASE("A missing archive removes its identity from the catalog and version reply")
{
    Downloads f;
    f.refresh();
    f.mode = Downloads::Mode::Missing;
    REQUIRE(f.get(target(kFile)).status == 404);
    f.url = kOther;
    const auto info = f.get(std::string(kRoot) + "info/1");
    REQUIRE(!info.body.contains(fileRevision(kFile)));
    f.refresh();
    REQUIRE(f.get(std::string(kRoot) + "info/1").body.contains(fileRevision(kOther)));
}

TEST_CASE("A repeated version observation still supersedes an older card in flight")
{
    Downloads f;
    f.refresh();
    f.now += 59s;
    f.version = "2";
    f.delayed = "/addons/1";
    auto card = f.start(std::string(kRoot) + "1");
    f.loop.poll();
    REQUIRE(card.wait_for(0s) != std::future_status::ready);
    f.version = "1";
    f.refresh();
    REQUIRE(f.calls.back() == "/addons/info/1");
    f.gate.cancel();
    f.loop.run();
    CHECK(card.get().status == 503);
    f.now += 1s;
    const auto previous = f.calls.size();
    REQUIRE(f.get(std::string(kRoot) + "info/1").status == 200);
    CHECK(f.calls.size() == previous + 1);
}

TEST_CASE("A late page cannot restore an archive that just returned 404")
{
    Downloads f;
    REQUIRE(f.get(std::string(kRoot) + "1").status == 200);
    f.delayed = "/addons?page=1&pageSize=100";
    auto page = f.start("/v1/alloder" + f.delayed);
    f.loop.poll();
    REQUIRE(page.wait_for(0s) != std::future_status::ready);
    f.mode = Downloads::Mode::Missing;
    REQUIRE(f.get(target(kFile)).status == 404);
    f.gate.cancel();
    f.loop.run();
    CHECK(page.get().status == 503);
}

TEST_CASE("A local file error is reported as temporary service unavailability")
{
    Downloads f;
    f.mode = Downloads::Mode::Unavailable;
    REQUIRE(f.get(target(kFile)).status == 503);
    CHECK(fs::is_empty(f.dir.path));
}

TEST_CASE("A broken fill never becomes a cache hit")
{
    Downloads f;
    SECTION("A partial response")
    {
        f.mode = Downloads::Mode::Interrupt;
    }
    SECTION("A page returned with success status")
    {
        f.mode = Downloads::Mode::Html;
    }
    SECTION("A partial ZIP with a valid local header")
    {
        f.mode = Downloads::Mode::Truncated;
    }
    SECTION("An upstream authentication failure")
    {
        f.mode = Downloads::Mode::Refuse;
    }
    const auto error = f.get(target(kFile));
    REQUIRE(error.status == 502);
    REQUIRE(!error.body.contains("private"));
    REQUIRE(fs::is_empty(f.dir.path));
    f.mode = Downloads::Mode::Archive;
    REQUIRE(f.get(target(kFile)).status == 200);
    REQUIRE(f.transfers.size() == 2);
}

TEST_CASE("A download throttle also blocks new metadata requests")
{
    Downloads f;
    f.mode = Downloads::Mode::Throttle;
    const auto result = f.get(target(kFile));
    REQUIRE(result.status == 429);
    REQUIRE(result.retryAfter == kRetrySeconds);
    REQUIRE(f.get(std::string(kRoot) + "info/1").status == 429);
    f.now += 17s;
    REQUIRE(f.get(std::string(kRoot) + "info/1").status == 200);
}

TEST_CASE("Polling fetches only changed cards and never preloads packages")
{
    Downloads f;
    f.refresh();
    REQUIRE(f.calls.size() == 2);
    f.now += 60s;
    f.refresh();
    REQUIRE(f.calls.size() == 3);
    REQUIRE(f.calls.back() == "/addons/info/1");
    f.now += 60s;
    f.version = "2";
    f.url = kOther;
    f.refresh();
    REQUIRE(f.calls.size() == 5);
    REQUIRE(f.calls.back() == "/addons/1");
    REQUIRE(f.transfers.empty());
    const auto info = json::parse(f.get(std::string(kRoot) + "info/1").body);
    REQUIRE(info.at(0).at("revision").as_string() == fileRevision(kOther));
    REQUIRE(f.get(target(kFile)).status == 409);
    REQUIRE(f.get(target(kOther)).status == 200);
    REQUIRE(f.transfers.size() == 1);
}

TEST_CASE("An hourly refresh detects a replacement even without a version bump")
{
    Downloads f;
    REQUIRE(f.get(target(kFile)).status == 200);
    f.url = kOther;
    f.now += 1h;
    REQUIRE(f.get(target(kFile)).status == 409);
    REQUIRE(f.get(target(kOther)).status == 200);
    const auto entry = json::parse(f.get(std::string(kRoot) + "info/1").body);
    CHECK(entry.at(0).at("revision").as_string() == fileRevision(kOther));
    REQUIRE(f.transfers.size() == 2);
}

TEST_CASE("A UTF-8 entry name can be verified without a UTF-8 process locale")
{
    Directory directory;
    ArchiveCache cache(directory.path, {});
    const auto key = fileRevision(kFile);
    const auto temp = cache.reserve(key);
    REQUIRE(temp);
    writeZip(*temp, true);
    REQUIRE(cache.publish(key));
    cache.discard(key);
    REQUIRE(cache.find(key));
}

TEST_CASE("The disk budget evicts old files and removes abandoned partials")
{
    Directory directory;
    const auto root = fs::path(directory.path);
    const auto abandoned = root / (fileRevision(kOther) + ".part");
    writeFixture(abandoned, "partial");
    REQUIRE(fs::exists(abandoned));
    ArchiveCache cache(root, { .bytes = ArchiveCache::kMaxFile, .files = 1 });
    REQUIRE(!fs::exists(abandoned));
    const auto key = fileRevision(kFile);
    const auto temp = cache.reserve(key);
    REQUIRE(temp);
    writeZip(*temp);
    REQUIRE(cache.publish(key));
    cache.discard(key);
    auto lease = cache.find(key);
    REQUIRE(lease);
    REQUIRE(!cache.reserve(fileRevision(kOther)));
    lease.reset();
    const auto next = cache.reserve(fileRevision(kOther));
    REQUIRE(next);
    REQUIRE(!cache.find(key));
    cache.discard(fileRevision(kOther));
    REQUIRE(fs::is_empty(root));
}

TEST_CASE("A catalog without file metadata revalidates active cards hourly")
{
    Downloads f;
    f.pageHasFile = false;
    f.refresh();
    REQUIRE(f.calls.size() == 2);
    REQUIRE(f.get(target(kFile)).status == 200);
    f.url = kOther;
    f.now += 1h;
    f.refresh();
    const auto info = json::parse(f.get(std::string(kRoot) + "info/1").body);
    REQUIRE(info.at(0).at("revision").as_string() == fileRevision(kOther));
    REQUIRE(f.transfers.size() == 1);
    REQUIRE(f.get(target(kFile)).status == 409);
}

TEST_CASE("A reused URL survives card expiration and a metadata-only change")
{
    Downloads f;
    const auto first = f.get(target(kFile));
    REQUIRE(first.status == 200);
    f.now += 3599s;
    REQUIRE(f.get(target(kFile)).archive == first.archive);
    REQUIRE(f.calls.size() == 1);
    f.version = "2";
    f.now += 1s;
    REQUIRE(f.get(target(kFile)).archive == first.archive);
    REQUIRE(f.calls.size() == 2);
    REQUIRE(f.transfers.size() == 1);
}

TEST_CASE("An inactive archive expires on disk and a damaged cache hit is replaced")
{
    Downloads f;
    auto first = f.get(target(kFile));
    REQUIRE(first.status == 200);
    REQUIRE(first.archive);
    const auto path = *first.archive;
    first.archive.reset();
    SECTION("A week without access")
    {
        fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::weeks(1));
    }
    SECTION("A corrupt payload with a valid directory")
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        const auto pos = bytes.find("test");
        REQUIRE(pos != std::string::npos);
        file.seekp(static_cast<std::streamoff>(pos));
        file.put('X');
        file.close();
        REQUIRE(file);
        fs::last_write_time(path, fs::file_time_type::clock::now() - 1h);
    }
    SECTION("A truncated entry")
    {
        constexpr auto kTruncatedEntryBytes = 16;
        fs::resize_file(path, kTruncatedEntryBytes);
    }
    REQUIRE(f.get(target(kFile)).status == 200);
    REQUIRE(f.transfers.size() == 2);
}

TEST_CASE("Stopping the event loop with a pending fill releases the reservation")
{
    fs::path directory;
    {
        Downloads f;
        f.mode = Downloads::Mode::Delay;
        auto pending = f.start(target(kFile));
        f.loop.poll();
        REQUIRE(pending.wait_for(0s) != std::future_status::ready);
        REQUIRE(f.transfers.size() == 1);
        directory = f.dir.path;
        REQUIRE(!fs::is_empty(directory));
        f.dir.keep = true;
        f.loop.stop();
    }
    CHECK(fs::is_empty(directory));
    fs::remove_all(directory);
}

TEST_CASE("The first version check resolves a missing file identity before the next poll")
{
    Downloads f;
    f.pageHasFile = false;
    f.url = kOther;
    SECTION("The client reaches a cold service before the first poll")
    {
    }
    SECTION("The first poll already cached a catalog without files")
    {
        f.refresh();
    }
    const auto reply = f.get(std::string(kRoot) + "info/1");
    REQUIRE(reply.status == 200);
    const auto rows = json::parse(reply.body);
    REQUIRE(rows.at(0).at("revision").as_string() == fileRevision(kOther));
    REQUIRE(f.calls.size() == 3);
    REQUIRE(f.calls.back() == "/addons/1");
    REQUIRE(f.get(std::string(kRoot) + "info/1").body == reply.body);
    REQUIRE(f.calls.size() == 3);
    REQUIRE(f.transfers.empty());
}

asio::awaitable<Reply> batchReply(Reply reply)
{
    co_return reply;
}

TEST_CASE("Polling isolates version batches and fetches only the changed card")
{
    Downloads f;
    const std::string page = "/addons?page=1&pageSize=100";
    constexpr std::size_t kGroupSize = 20;
    constexpr std::size_t kCatalogCount = 59;
    constexpr std::size_t kGroupCount = 3;
    std::array<std::string, kGroupCount> paths;
    std::array<json::array, kGroupCount> groups;
    json::array catalog;
    for (std::size_t i = 0; i < kCatalogCount; ++i) {
        const auto id = static_cast<int>(i + 1);
        const auto url = "https://gateway.alloder.ru/upload/addons/" + std::to_string(id) + "/test.pak";
        catalog.emplace_back(json::object{ { "id", id }, { "version", "1" }, { "title", "Test" },
            { "file", json::object{ { "url", url } } }, });
        auto &path = paths.at(i / kGroupSize);
        path += path.empty() ? "/addons/info/" : ",";
        path += std::to_string(id);
        groups.at(i / kGroupSize).emplace_back(json::object{ { "id", id }, { "lastVersion", "1" } });
    }
    const auto &[first, second, third] = paths;
    unsigned firstStatus = aam::httpStatus::kOk;
    f.gateway = Gateway{
        [&](const std::string &path) {
            f.calls.push_back(path);
            if (path == page) {
                const json::object pagination{{"pageCount", 1}};
                const json::object root{{"pagination", pagination}, {"data", catalog}};
                return batchReply({.status = aam::httpStatus::kOk, .body = json::serialize(root)});
            }
            for (std::size_t i = 0; i < paths.size(); ++i) {
                if (path == paths.at(i))
                    return batchReply({ .status = i == 0 ? firstStatus : aam::httpStatus::kOk,
                                        .body = json::serialize(groups.at(i)), });
            }
            if (path == "/addons/1")
                return batchReply({ .status = aam::httpStatus::kOk, .body = json::serialize(catalog.at(0)) });
            return batchReply(failure(aam::httpStatus::kNotFound));
        },
        [&f](std::string path, fs::path dest) { return f.transfer(std::move(path), std::move(dest)); },
        ArchiveCache(f.dir.path, {}),
        [&f] { return f.now; },
    };
    f.refresh();
    REQUIRE(f.get("/v1/alloder" + first).status == 200);
    REQUIRE(f.get("/v1/alloder" + second).status == 200);
    REQUIRE(f.get("/v1/alloder" + third).status == 200);
    REQUIRE(f.calls == std::vector<std::string>{ page, first, second, third });
    f.calls.clear();
    SECTION("Scheduled polling bypasses fresh client cache entries in every group")
    {
        f.refresh();
        REQUIRE(f.calls == std::vector<std::string>{ first, second, third });
    }
    f.now += 60s;
    SECTION("One change invalidates the page before the second batch")
    {
        groups.front().at(0).at("lastVersion") = "2";
        catalog.at(0).at("version") = "2";
        catalog.at(0).at("file").at("url") = kOther;
        f.refresh();
        REQUIRE(f.calls == std::vector<std::string>{ first, second, third, "/addons/1" });
    }
    SECTION("A failure in the first batch leaves later batches reachable")
    {
        firstStatus = aam::httpStatus::kBadGateway;
        f.refresh();
        REQUIRE(f.calls == std::vector<std::string>{ first, second, third });
    }
    SECTION("A shared throttle stops subsequent batches")
    {
        firstStatus = aam::httpStatus::kTooManyRequests;
        f.refresh();
        REQUIRE(f.calls == std::vector<std::string>{ first });
    }
    REQUIRE(f.transfers.empty());
}
} // namespace

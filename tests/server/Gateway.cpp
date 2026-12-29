// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Gateway.h"
#include "core/HttpStatus.h"

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>

#include <future>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace aam::server;
using namespace std::chrono_literals;

constexpr auto kCard = "/v1/alloder/addons/1";
constexpr auto kPage = "/v1/alloder/addons?page=1&pageSize=100";
constexpr auto kInfo = "/v1/alloder/addons/info/1";
constexpr auto kInfoPair = "/v1/alloder/addons/info/1,6";
constexpr auto kFirstCard
    = R"({"id":1,"title":"Meter","version":"1","license":"MIT","private":"hidden","author":{"name":"Alice","key":"hidden"},"file":{"url":"https://gateway.alloder.ru/upload/addons/1/test.pak"}})";
constexpr auto kSecondCard
    = R"({"id":1,"title":"Meter","version":"2","file":{"url":"https://gateway.alloder.ru/upload/addons/1/new.pak"}})";
constexpr auto kFirstPage
    = R"({"pagination":{"pageCount":1},"data":[{"id":1,"title":"T","version":"1","license":{"title":"GPL","key":"hidden"}}]})";
constexpr auto kSecondPage
    = R"({"pagination":{"pageCount":1},"data":[{"id":1,"title":"T","version":"2"}]})";
constexpr auto kFirstVersion = R"([{"id":1,"lastVersion":"1"}])";
constexpr auto kSecondVersion = R"([{"id":1,"lastVersion":"2"}])";

struct Fixture {
    Clock::time_point now;
    asio::io_context loop;
    std::vector<std::string> calls;
    Reply source { .status = 200, .body = kFirstCard };
    // Delay a chosen request while other fetches finish, without wall-clock sleeps.
    std::string held;
    asio::steady_timer gate { loop, Clock::time_point::max() };

    asio::awaitable<Reply> fetch(std::string path)
    {
        calls.push_back(path);
        auto response = source;
        if (held == path)
            co_await gate.async_wait(asio::as_tuple(asio::use_awaitable));
        co_return response;
    }

    Gateway gateway { [this](std::string path) { return fetch(std::move(path)); }, [this] { return now; } };

    std::future<Reply> start(std::string path)
    {
        if (loop.stopped())
            loop.restart();
        return asio::co_spawn(loop, gateway.request(std::move(path)), asio::bind_executor(loop, asio::use_future));
    }

    Reply get(std::string path)
    {
        auto result = start(std::move(path));
        while (result.wait_for(0s) != std::future_status::ready) {
            if (loop.run_one_for(1s) == 0)
                throw std::runtime_error("Fixture did not deliver the expected response");
        }
        return result.get();
    }

    void release()
    {
        held.clear();
        gate.cancel();
        loop.run();
    }
};
} // namespace

TEST_CASE("Health and invalid requests never reach Alloder")
{
    Fixture f;
    REQUIRE(f.get("/health").status == 200);
    for (const auto *const path : {
             "/v1/alloder/addons/-1",
             "/v1/alloder/addons/1?a",
             "/v1/alloder/addons/info/1,",
             "/v1/alloder/addons/0",
             "/v1/alloder/addons?page=201&pageSize=100",
             "/v1/alloder/addons?page=1",
             "/v1/alloder/addons?page=1&page=2",
             "/v1/alloder/addons?pageSize=100&pageSize=100",
             "/v1/alloder/addons?page=1&pageSize=99",
             "/v1/alloder/addons?pageSize=0100&page=1",
             "/v1/alloder/addons?pageSize=100&page=01",
             "/v1/alloder/addons?page=1&pageSize=100&extra=1",
             "/v1/alloder/addons?pageSize=100&page=1&page=2",
             "/v1/alloder/addons/info/1,2,3/",
             "/upload/addons/1/test.pak",
         })
        REQUIRE(f.get(path).status == 400);
    std::string ids = kInfo;
    constexpr int kBatchSize = 50;
    for (int id = 2; id <= kBatchSize; ++id)
        ids += "," + std::to_string(id);
    REQUIRE(f.get(ids + ",51").status == 400);
    REQUIRE(f.calls.empty());
    f.source.body = kFirstVersion;
    REQUIRE(f.get(ids).status == 200);
    REQUIRE(f.calls.size() == 1);
}

TEST_CASE("The last allowed catalog page shares one canonical upstream request in either query order")
{
    Fixture f;
    f.source.body = R"({"pagination":{"pageCount":200},"data":[]})";
    const auto page = f.get("/v1/alloder/addons?pageSize=100&page=200");
    REQUIRE(page.status == 200);
    REQUIRE(f.get("/v1/alloder/addons?page=200&pageSize=100").body == page.body);
    REQUIRE(f.calls.size() == 1);
    REQUIRE(f.calls.front() == "/addons?page=200&pageSize=100");
}

TEST_CASE("Card and catalog responses project public fields and share identical requests")
{
    Fixture f;
    f.held = "/addons/1";
    auto one = f.start(kCard);
    auto two = f.start(kCard);
    f.loop.poll();
    f.release();
    const auto card = one.get();
    REQUIRE(card.status == 200);
    REQUIRE(two.get().body == card.body);
    REQUIRE(f.calls.size() == 1);
    REQUIRE_FALSE(card.body.contains("hidden"));
    REQUIRE(card.body.contains("Alice"));
    REQUIRE(card.body.contains("MIT"));
    f.now += 5s;
    REQUIRE(f.get(kCard).body == card.body);
    REQUIRE(f.calls.size() == 1);
    f.source.body = kFirstPage;
    const auto page = f.get(kPage);
    REQUIRE(page.status == 200);
    REQUIRE_FALSE(page.body.contains("hidden"));
    REQUIRE(page.body.contains("GPL"));
    REQUIRE(f.get("/v1/alloder/addons?pageSize=100&page=1").body == page.body);
    REQUIRE(f.calls.size() == 2);
}

TEST_CASE("Version history exposes file identities without upstream URLs")
{
    Fixture f;
    f.source.body = R"({"id":1,"title":"T","version":"2",
        "file":{"url":"https://gateway.alloder.ru/upload/addons/1/new.pak"},
        "addon_files":{"data":[
          {"version":"2","file":{"url":"https://gateway.alloder.ru/upload/addons/1/new.pak"}},
          {"version":"1","game_version":"10","publishedAt":"2026-01-01","description":"First",
           "file":{"url":"https://gateway.alloder.ru/upload/addons/1/old.pak","private":"hidden"}},
          {"version":"0","file":{"url":"https://gateway.alloder.ru/upload/addons/2/other.pak"}}
        ]}})";
    const auto reply = f.get(kCard);
    REQUIRE(reply.status == 200);
    const auto card = json::parse(reply.body);
    REQUIRE(!reply.body.contains("gateway.alloder.ru"));
    REQUIRE(card.at("file").at("name") == "new.pak");
    REQUIRE(card.at("file").at("revision").as_string().size() == 64);
    const auto &history = card.at("addon_files").at("data").as_array();
    REQUIRE(history.size() == 3);
    REQUIRE(history.at(1).at("file").at("name") == "old.pak");
    REQUIRE(history.at(1).at("publishedAt") == "2026-01-01");
    REQUIRE(history.at(1).at("game_version") == "10");
    REQUIRE(history.at(1).at("description") == "First");
    REQUIRE_FALSE(history.at(2).as_object().contains("file"));
    REQUIRE_FALSE(reply.body.contains("hidden"));
}

TEST_CASE("Version checks invalidate old cards and pages and cache each ID separately")
{
    Fixture f;
    REQUIRE(f.get(kCard).status == 200);
    f.source.body = kFirstPage;
    REQUIRE(f.get(kPage).status == 200);
    f.source.body = R"([{"id":1,"lastVersion":"2"},{"id":6,"lastVersion":"5"}])";
    REQUIRE(f.get("/v1/alloder/addons/info/6,1,6").status == 200);
    REQUIRE(f.calls.back() == "/addons/info/1,6");
    REQUIRE(f.get("/v1/alloder/addons/info/6").status == 200);
    REQUIRE(f.calls.size() == 3);
    f.source.body = kSecondCard;
    REQUIRE(f.get(kCard).body.contains("new.pak"));
    f.source.body = kSecondPage;
    REQUIRE(f.get(kPage).body.contains(R"("version":"2")"));
    REQUIRE(f.calls.size() == 5);
}

TEST_CASE("New catalog and card snapshots invalidate conflicting cached results")
{
    Fixture f;
    f.source.body = kFirstVersion;
    REQUIRE(f.get(kInfo).body == kFirstVersion);
    SECTION("A new catalog invalidates an old file and version")
    {
        f.source.body = kFirstCard;
        REQUIRE(f.get(kCard).body.contains("test.pak"));
        f.source.body = kSecondPage;
        REQUIRE(f.get(kPage).status == 200);
        f.source.body = kSecondCard;
        REQUIRE(f.get(kCard).body.contains("new.pak"));
    }
    SECTION("A new card invalidates an old page and version")
    {
        f.source.body = kFirstPage;
        REQUIRE(f.get(kPage).status == 200);
        f.source.body = kSecondCard;
        REQUIRE(f.get(kCard).body.contains("new.pak"));
        f.source.body = kSecondPage;
        REQUIRE(f.get(kPage).body.contains(R"("version":"2")"));
    }
    f.source.body = kSecondVersion;
    const auto info = json::parse(f.get(kInfo).body);
    REQUIRE(info.at(0).at("lastVersion") == "2");
    REQUIRE(info.at(0).at("revision").as_string() == fileRevision("https://gateway.alloder.ru/upload/addons/1/new.pak"));
}

TEST_CASE("A missing ID invalidates both its page and its archive, then expires")
{
    Fixture f;
    REQUIRE(f.get(kCard).status == 200);
    f.source.body = kFirstPage;
    REQUIRE(f.get(kPage).status == 200);
    f.source.body = R"([{"id":6,"lastVersion":"5"}])";
    REQUIRE(f.get(kInfoPair).body == f.source.body);
    REQUIRE(f.get(kInfo).body == "[]");
    REQUIRE(f.calls.size() == 3);
    f.source = failure(aam::httpStatus::kNotFound);
    REQUIRE(f.get(kCard).status == 404);
    REQUIRE(f.get(kPage).status == 404);
    f.now += 61s;
    f.source = { .status = aam::httpStatus::kOk, .body = kSecondVersion };
    REQUIRE(f.get(kInfo).body == kSecondVersion);
}

TEST_CASE("A complete catalog can remove an ID but a partial page cannot")
{
    Fixture f;
    REQUIRE(f.get(kCard).status == 200);
    SECTION("The only page is empty")
    {
        f.source.body = R"({"pagination":{"pageCount":1},"data":[]})";
        REQUIRE(f.get(kPage).status == 200);
        f.source = failure(aam::httpStatus::kNotFound);
        REQUIRE(f.get(kCard).status == 404);
    }
    SECTION("Other pages may contain the addon")
    {
        f.source.body = R"({"pagination":{"pageCount":2},"data":[{"id":6,"title":"Other","version":"1"}]})";
        REQUIRE(f.get(kPage).status == 200);
        REQUIRE(f.get(kCard).body.contains("test.pak"));
        REQUIRE(f.calls.size() == 2);
    }
}

TEST_CASE("A card returning 404 removes the stale version and page")
{
    Fixture f;
    f.source.body = kFirstVersion;
    REQUIRE(f.get(kInfo).body == kFirstVersion);
    f.source.body = kFirstPage;
    REQUIRE(f.get(kPage).status == 200);
    f.source = failure(aam::httpStatus::kNotFound);
    REQUIRE(f.get(kCard).status == 404);
    REQUIRE(f.get(kInfo).body == "[]");
    REQUIRE(f.get(kPage).status == 404);
}

TEST_CASE("A late card cannot publish an obsolete file to the caller or any waiter")
{
    Fixture f;
    f.held = "/addons/1";
    auto one = f.start(kCard);
    auto two = f.start(kCard);
    f.loop.poll();
    REQUIRE(f.calls.size() == 1);
    SECTION("Version changed")
    {
        f.source.body = kSecondVersion;
        REQUIRE(f.get(kInfo).status == 200);
    }
    SECTION("Removed from the version list")
    {
        f.source.body = "[]";
        REQUIRE(f.get(kInfo).status == 200);
    }
    SECTION("Catalog changed")
    {
        f.source.body = kSecondPage;
        REQUIRE(f.get(kPage).status == 200);
    }
    f.release();
    for (const auto &reply : { one.get(), two.get() }) {
        REQUIRE(reply.status == 503);
        REQUIRE(reply.retryAfter > 0);
        REQUIRE_FALSE(reply.body.contains("test.pak"));
    }
    f.source.body = kSecondCard;
    REQUIRE(f.get(kCard).body.contains("new.pak"));
    REQUIRE(f.calls.size() == 3);
}

TEST_CASE("A late catalog cannot undo a card change")
{
    Fixture f;
    f.held = "/addons?page=1&pageSize=100";
    f.source.body = kFirstPage;
    auto page = f.start(kPage);
    f.loop.poll();
    f.source.body = kSecondCard;
    REQUIRE(f.get(kCard).body.contains("new.pak"));
    f.release();
    REQUIRE(page.get().status == 503);
    REQUIRE(f.get(kCard).body.contains("new.pak"));
    REQUIRE(f.calls.size() == 2);
}

TEST_CASE("Overlapping version batches cannot overwrite a newer check")
{
    Fixture f;
    f.held = "/addons/info/1,6";
    f.source.body = kFirstVersion;
    auto one = f.start(kInfoPair);
    auto two = f.start("/v1/alloder/addons/info/6,1");
    f.loop.poll();
    f.source.body = kSecondVersion;
    REQUIRE(f.get(kInfo).body == kSecondVersion);
    f.release();
    REQUIRE(one.get().status == 503);
    REQUIRE(two.get().status == 503);
    REQUIRE(f.get(kInfo).body == kSecondVersion);
    REQUIRE(f.calls.size() == 2);
}

TEST_CASE("A partial cache hit is rechecked after the other IDs arrive")
{
    Fixture f;
    f.source.body = kFirstVersion;
    REQUIRE(f.get(kInfo).body == kFirstVersion);
    f.held = "/addons/info/6";
    f.source.body = R"([{"id":6,"lastVersion":"3"}])";
    auto pair = f.start(kInfoPair);
    f.loop.poll();
    REQUIRE(f.calls.back() == f.held);
    f.source.body = kSecondCard;
    REQUIRE(f.get(kCard).status == 200);
    f.release();
    REQUIRE(pair.get().status == 503);
    f.source.body = kSecondVersion;
    const auto result = f.get(kInfoPair);
    REQUIRE(result.status == 200);
    const auto entries = json::parse(result.body);
    REQUIRE(entries.at(0).at("revision").as_string() == fileRevision("https://gateway.alloder.ru/upload/addons/1/new.pak"));
    REQUIRE(entries.at(0).at("lastVersion") == "2");
    REQUIRE(entries.at(1).at("id") == 6);
    REQUIRE(entries.at(1).at("lastVersion") == "3");
    REQUIRE(f.calls.back() == "/addons/info/1");
}

TEST_CASE("Malformed batches have no partial effect and failures do not expose upstream data")
{
    Fixture f;
    REQUIRE(f.get(kCard).status == 200);
    f.source.body = R"([{"id":1,"lastVersion":"2"},{"id":1,"lastVersion":"3"}])";
    REQUIRE(f.get(kInfoPair).status == 502);
    REQUIRE(f.get(kCard).body.contains("test.pak"));
    f.source.body = kSecondVersion;
    REQUIRE(f.get(kInfo).status == 200);
    f.source = { .status = aam::httpStatus::kUnauthorized, .body = "hidden" };
    const auto error = f.get(kCard);
    REQUIRE(error.status == 502);
    REQUIRE_FALSE(error.body.contains("hidden"));
    f.source = { .status = aam::httpStatus::kOk, .body = "{}" };
    REQUIRE(f.get(kCard).status == 502);
    REQUIRE(f.calls.size() == 5);
}

TEST_CASE("Retry-After blocks new upstream calls until the deadline")
{
    Fixture f;
    constexpr unsigned kRetrySeconds = 12;
    f.source = { .status = aam::httpStatus::kTooManyRequests, .body = "hidden", .retryAfter = kRetrySeconds };
    REQUIRE(f.get(kCard).retryAfter == kRetrySeconds);
    REQUIRE(f.get(kPage).status == 429);
    REQUIRE(f.calls.size() == 1);
    f.now += std::chrono::seconds(kRetrySeconds);
    f.source = { .status = aam::httpStatus::kOk, .body = kFirstPage };
    REQUIRE(f.get(kPage).status == 200);
}

TEST_CASE("Failures count against the rolling quota")
{
    Fixture f;
    f.source = failure(aam::httpStatus::kNotFound);
    constexpr int kRollingQuota = 270;
    for (int i = 0; i < kRollingQuota; ++i)
        REQUIRE(f.get(kCard).status == 404);
    REQUIRE(f.get(kCard).status == 429);
    REQUIRE(f.calls.size() == kRollingQuota);
    f.now += 60s;
    REQUIRE(f.get(kCard).status == 404);
}

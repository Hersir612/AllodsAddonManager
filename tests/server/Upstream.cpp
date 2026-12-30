// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Upstream.h"
#include "server/UpstreamResponse.h"
#include "core/HttpStatus.h"

#include <boost/asio.hpp>
#include <boost/scope/scope_exit.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace aam::server;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

UpstreamResolver::Endpoints localEndpoints()
{
    const asio::ip::tcp::endpoint local(asio::ip::address_v4::loopback(), 443);
    return UpstreamResolver::Endpoints::create(local, "example.invalid", "443");
}

TEST_CASE("Alloder errors log the original status without the request path", "[upstream]")
{
    std::ostringstream log;
    logUpstreamStatus(log, aam::httpStatus::kOk, "/addons/info/1");
    REQUIRE(log.str().empty());
    constexpr unsigned kUriTooLong = 414;
    logUpstreamStatus(log, kUriTooLong, "/addons/info/12,345,6789");
    logUpstreamStatus(log, aam::httpStatus::kTooManyRequests, "/addons?page=1&pageSize=100");
    logUpstreamStatus(log, aam::httpStatus::kUnauthorized, "/addons/987");
    logUpstreamStatus(log, aam::httpStatus::kNotFound, "/upload/addons/1/private.pak?tnc_read=true");
    CHECK(log.str() == "Alloder status=414 operation=versions ids=3 chars=11\n"
                       "Alloder status=429 operation=catalog\n"
                       "Alloder status=401 operation=card\n"
                       "Alloder status=404 operation=archive\n");
}

// A local socket pair exercises the service's async reader, including read-ahead
// across response boundaries. The peer sends only the bytes in the fixture.
[[nodiscard]] Reply readWire(std::string_view wire, std::ostream &log, fs::path destination = {})
{
    asio::io_context loop(1);
    using Protocol = asio::local::stream_protocol;
    boost::beast::basic_stream<Protocol> stream(loop);
    Protocol::socket peer(loop);
    asio::local::connect_pair(stream.socket(), peer);
    asio::write(peer, asio::buffer(wire));
    peer.shutdown(Protocol::socket::shutdown_send);
    const auto *const path = destination.empty() ? "/addons/info/12,345" : "/upload/addons/1/private.pak?tnc_read=true";
    auto read = readUpstreamResponse(std::move(stream), path, std::move(destination), std::ref(log));
    auto result = asio::co_spawn(loop, std::move(read), asio::bind_executor(loop, asio::use_future));
    loop.run_for(1s);
    REQUIRE(result.wait_for(0s) == std::future_status::ready);
    return result.get();
}

TEST_CASE("Error headers survive the metadata body limit", "[upstream][wire]")
{
    std::ostringstream log;
    SECTION("The size limit only governs successful bodies")
    {
        const auto reply = readWire("HTTP/1.1 414 URI Too Long\r\nContent-Length: 4194305\r\n\r\n", log);
        CHECK(reply.status == 502);
        CHECK(log.str() == "Alloder status=414 operation=versions ids=2 chars=6\n");
    }
    SECTION("A large error body cannot hide the retry delay")
    {
        const auto reply = readWire("HTTP/1.1 429 Too Many Requests\r\nContent-Length: 4194305\r\n"
                                    "Retry-After: 30\r\n\r\nprivate", log);
        CHECK(reply.status == 429);
        CHECK(reply.retryAfter == 30);
        CHECK_FALSE(reply.body.contains("private"));
        CHECK(log.str() == "Alloder status=429 operation=versions ids=2 chars=6\n");
    }
    SECTION("A large successful response is still rejected")
    {
        const auto reply = readWire("HTTP/1.1 200 OK\r\nContent-Length: 4194305\r\n\r\n", log);
        CHECK(reply.status == 502);
        CHECK(log.str().empty());
    }
}

TEST_CASE("Informational responses leave the final response intact", "[upstream][wire]")
{
    std::ostringstream log;
    const std::string hints = "HTTP/1.1 103 Early Hints\r\nLink: <private>\r\nRetry-After: 99\r\n\r\n";
    const std::string ok = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n[]";
    SECTION("Only the final Retry-After controls throttling")
    {
        const auto reply = readWire(
            hints + "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 30\r\nContent-Length: 0\r\n\r\n", log);
        CHECK(reply.status == 429);
        CHECK(reply.retryAfter == 30);
        CHECK(log.str() == "Alloder status=103 operation=versions ids=2 chars=6\n"
                           "Alloder status=429 operation=versions ids=2 chars=6\n");
    }
    SECTION("Multiple interim responses can precede JSON in the same read")
    {
        const auto reply = readWire("HTTP/1.1 100 Continue\r\n\r\n" + hints + ok, log);
        CHECK(reply.status == 200);
        CHECK(reply.body == "[]");
        CHECK(log.str() == "Alloder status=100 operation=versions ids=2 chars=6\n"
                           "Alloder status=103 operation=versions ids=2 chars=6\n");
    }
    SECTION("A switch to another protocol is never followed")
    {
        CHECK(readWire("HTTP/1.1 101 Switching Protocols\r\n\r\n" + ok, log).status == 502);
        CHECK(log.str() == "Alloder status=101 operation=versions ids=2 chars=6\n");
    }
    SECTION("The service accepts at most eight interim responses")
    {
        std::string repeated;
        constexpr int kAllowed = 8;
        for (int i = 0; i < kAllowed; ++i)
            repeated += hints;
        CHECK(readWire(repeated + ok, log).status == 200);
        repeated += hints;
        CHECK(readWire(repeated + ok, log).status == 502);
    }
    SECTION("An interim response alone is not a successful final response")
    {
        CHECK(readWire(hints, log).status == 502);
        CHECK(log.str() == "Alloder status=103 operation=versions ids=2 chars=6\n");
    }
}

TEST_CASE("Only a successful bounded final response creates the archive file", "[upstream][wire]")
{
    auto directory = (fs::temp_directory_path() / "aam-response-XXXXXX").string();
    REQUIRE(mkdtemp(directory.data()) != nullptr);
    const boost::scope::scope_exit cleanup([&directory] {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    });
    const auto destination = fs::path(directory) / "download";
    std::ostringstream log;
    SECTION("The file contains only the final body")
    {
        const auto reply = readWire("HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\n"
                                    "Content-Length: 4\r\n\r\ndata", log, destination);
        REQUIRE(reply.status == 200);
        CHECK(reply.body.empty());
        std::ifstream input(destination, std::ios::binary);
        std::string contents;
        REQUIRE(std::getline(input, contents));
        CHECK(contents == "data");
        CHECK(log.str() == "Alloder status=103 operation=archive\n");
    }
    SECTION("An oversized error preserves 404 without opening the destination")
    {
        const auto reply = readWire("HTTP/1.1 404 Not Found\r\nContent-Length: 67108865\r\n\r\n", log, destination);
        CHECK(reply.status == 404);
        CHECK_FALSE(fs::exists(destination));
        CHECK(log.str() == "Alloder status=404 operation=archive\n");
    }
    SECTION("The 64 MiB archive limit still applies after early hints")
    {
        const auto reply = readWire("HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\n"
                                    "Content-Length: 67108865\r\n\r\n", log, destination);
        CHECK(reply.status == 502);
        CHECK_FALSE(fs::exists(destination));
        CHECK(log.str() == "Alloder status=103 operation=archive\n");
    }
}

TEST_CASE("A stalled DNS lookup releases all callers without queueing retries", "[upstream]")
{
    asio::io_context loop(1);
    int calls = 0;
    UpstreamResolver::Completion delayed;
    UpstreamResolver resolver(5ms, [&](UpstreamResolver::Completion done) {
        ++calls;
        if (calls == 1)
            delayed = std::move(done);
        else
            done({}, localEndpoints());
    });

    auto first = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    auto second = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    loop.run_for(1s);
    REQUIRE(calls == 1);
    REQUIRE(delayed);
    for (auto *waiter : { &first, &second }) {
        REQUIRE(waiter->wait_for(1s) == std::future_status::ready);
        const auto result = waiter->get();
        REQUIRE_FALSE(result);
        CHECK(result.error() == asio::error::timed_out);
    }

    loop.restart();
    auto retry = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    loop.run_for(1s);
    REQUIRE(calls == 1);
    REQUIRE(retry.wait_for(1s) == std::future_status::ready);
    CHECK_FALSE(retry.get());

    // A late success is discarded. The next call must start a fresh lookup.
    delayed({}, localEndpoints());
    delayed = nullptr;
    loop.restart();
    auto next = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    loop.run_for(1s);
    REQUIRE(calls == 2);
    REQUIRE(next.wait_for(1s) == std::future_status::ready);
    CHECK(next.get().has_value());
}

TEST_CASE("A DNS reply wakes all waiters before their deadline", "[upstream]")
{
    asio::io_context loop(1);
    int calls = 0;
    UpstreamResolver resolver(1min, [&](UpstreamResolver::Completion done) {
        ++calls;
        asio::post(loop, [reply = std::move(done)] mutable { reply({}, localEndpoints()); });
    });
    auto first = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    auto second = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    loop.run_for(1s);
    REQUIRE(calls == 1);
    for (auto *waiter : { &first, &second }) {
        REQUIRE(waiter->wait_for(1s) == std::future_status::ready);
        const auto result = waiter->get();
        REQUIRE(result);
        REQUIRE(result->size() == 1);
        CHECK(result->begin()->endpoint().address().is_loopback());
    }
}

TEST_CASE("DNS failures remain distinct from the deadline", "[upstream]")
{
    asio::io_context loop(1);
    UpstreamResolver resolver(1min, [](UpstreamResolver::Completion done) { done(asio::error::host_not_found, {}); });
    auto failed = asio::co_spawn(loop, resolver.resolve(), asio::use_future);
    loop.run_for(1s);
    REQUIRE(failed.wait_for(1s) == std::future_status::ready);
    const auto result = failed.get();
    REQUIRE_FALSE(result);
    CHECK(result.error() == asio::error::host_not_found);
}

TEST_CASE("The service reads only a private two-line credential file", "[upstream]")
{
    auto directory = (fs::temp_directory_path() / "aam-upstream-XXXXXX").string();
    REQUIRE(mkdtemp(directory.data()) != nullptr);
    const boost::scope::scope_exit cleanup([&directory] {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    });
    const auto file = fs::path(directory) / "alloder";
    const auto load = [&directory] { return loadAuthorization(directory.c_str()); };
    const auto write = [&file](const std::string &contents) {
        std::ofstream output(file, std::ios::binary);
        output << contents;
        output.close();
        REQUIRE(output);
        fs::permissions(file, fs::perms::owner_read);
    };
    CHECK_FALSE(loadAuthorization(nullptr));
    CHECK_FALSE(load());
    for (const auto *contents : { "a\n", "a\n\n", "\nb\n", "a:b\nc\n", "a\nb\nc\n", "a\nb\r\n" }) {
        write(contents);
        CHECK_FALSE(load());
        fs::remove(file);
    }
    constexpr std::size_t kOversizedField = 1024;
    write("a\n" + std::string(kOversizedField, 'b'));
    CHECK_FALSE(load());
    fs::remove(file);
    write("a\nb\n");
    CHECK(load() == "Basic YTpi");
    fs::permissions(file, fs::perms::group_read, fs::perm_options::add);
    CHECK_FALSE(load());
    fs::permissions(file, fs::perms::owner_read);
    const auto other = file.parent_path() / "other";
    fs::rename(file, other);
    fs::create_symlink(other, file);
    CHECK_FALSE(load());
}
} // namespace

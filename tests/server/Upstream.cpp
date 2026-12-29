// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Upstream.h"

#include <boost/asio.hpp>
#include <boost/scope/scope_exit.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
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

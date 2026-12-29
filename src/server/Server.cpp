// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Upstream.h"
#include "core/HttpStatus.h"

#include <boost/asio.hpp>
#include <boost/beast.hpp>

#include <csignal>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <iostream>
#include <span>

namespace aam::server {
namespace {
namespace beast = boost::beast;
namespace http = beast::http;
using asio::ip::tcp;
using namespace std::chrono_literals;
constexpr auto kHeaderTimeout = 5s;
constexpr auto kFileWriteTimeout = 90s;
constexpr auto kMetadataWriteTimeout = 8s;
constexpr auto kPollPeriod = 60s;
constexpr unsigned short kListenPort = 8080;
// The proxy supplies only the request target and a small set of headers.
constexpr std::uint32_t kMaxHeaderBytes = 8 * 1024;

asio::awaitable<void> serve(tcp::socket socket, std::reference_wrapper<Gateway> gateway)
{
    beast::tcp_stream stream(std::move(socket));
    stream.expires_after(kHeaderTimeout);
    beast::flat_buffer buffer;
    http::request_parser<http::empty_body> parser;
    parser.header_limit(kMaxHeaderBytes);
    parser.body_limit(0);
    co_await http::async_read(stream, buffer, parser, asio::use_awaitable);
    const auto &req = parser.get();
    Reply answer = failure(httpStatus::kMethodNotAllowed);
    if (req.method() == http::verb::get)
        answer = co_await gateway.get().request(std::string(req.target()));
    if (answer.archive) {
        beast::error_code error;
        http::response<http::file_body> file{http::status::ok, kHttp11};
        file.body().open(answer.archive->c_str(), beast::file_mode::scan, error);
        if (!error) {
            file.set(http::field::content_type, "application/octet-stream");
            file.set(http::field::cache_control, "no-store");
            file.keep_alive(false);
            file.prepare_payload();
            stream.expires_after(kFileWriteTimeout);
            co_await http::async_write(stream, file, asio::use_awaitable);
            co_return;
        }
        answer = failure(httpStatus::kServiceUnavailable, 1);
    }
    http::response<http::string_body> response { static_cast<http::status>(answer.status), kHttp11 };
    response.set(http::field::content_type, "application/json; charset=utf-8");
    response.set(http::field::cache_control, "no-store");
    if (answer.retryAfter != 0)
        response.set(http::field::retry_after, std::to_string(answer.retryAfter));
    response.keep_alive(false);
    response.body() = std::move(answer.body);
    response.prepare_payload();
    stream.expires_after(kMetadataWriteTimeout);
    co_await http::async_write(stream, response, asio::use_awaitable);
}

asio::awaitable<void> listen(
    tcp::acceptor listener, std::reference_wrapper<Gateway> gateway, std::reference_wrapper<std::size_t> active)
{
    constexpr std::size_t kMaxConnections = 32;
    const auto executor = listener.get_executor();
    for (;;) {
        auto socket = co_await listener.async_accept(asio::use_awaitable);
        if (active.get() >= kMaxConnections)
            continue;
        ++active.get();
        asio::co_spawn(
            executor, serve(std::move(socket), gateway), [active](const std::exception_ptr &) { --active.get(); });
    }
}

// Own the timer for the entire loop. A long poll never overlaps the next one.
class CatalogTimer
{
public:
    CatalogTimer(asio::io_context &context, Gateway &gateway)
        : m_timer(context)
        , m_gateway(gateway)
    {
    }

    void start()
    {
        m_timer.expires_after(kPollPeriod);
        asio::co_spawn(m_timer.get_executor(), m_gateway.get().refresh(), [this](const std::exception_ptr &error) {
            if (error)
                std::cerr << "Catalog refresh failed\n";
            if (m_timer.expiry() <= Clock::now())
                m_timer.expires_after(kPollPeriod);
            m_timer.async_wait([this](const beast::error_code &ec) {
                if (!ec)
                    start();
            });
        });
    }

private:
    asio::steady_timer m_timer;
    std::reference_wrapper<Gateway> m_gateway;
};

int run(const char *directory, const char *cache)
{
    auto authorization = loadAuthorization(directory);
    if (!authorization) {
        std::cerr << "Cannot load Alloder credential\n";
        return EXIT_FAILURE;
    }
    asio::io_context context(1);
    Upstream upstream(context.get_executor(), std::move(*authorization));
    Gateway gateway(
        [&upstream](std::string path) { return upstream.fetch(std::move(path)); },
        [&upstream](std::string path, std::filesystem::path destination) {
            return upstream.fetch(std::move(path), std::move(destination));
        },
        ArchiveCache(cache, {}));
    std::size_t active = 0;
    asio::signal_set signals(context, SIGINT, SIGTERM);
    signals.async_wait([&context](auto, int) { context.stop(); });
    int result = EXIT_SUCCESS;
    tcp::acceptor listener(context, { tcp::v4(), kListenPort });
    asio::co_spawn(context, listen(std::move(listener), gateway, active), [&](const std::exception_ptr &error) {
        if (error) {
            std::cerr << "Listener failed\n";
            result = EXIT_FAILURE;
        }
        context.stop();
    });
    CatalogTimer poll(context, gateway);
    poll.start();
    context.run();
    return result;
}
} // namespace
} // namespace aam::server

int main(int argc, char **argv)
{
    try {
        const std::span<char *> args(argv, static_cast<std::size_t>(argc));
        if (args.size() != 3 || std::string_view(args.back()).empty())
            return EXIT_FAILURE;
        return aam::server::run(args.subspan(1).front(), args.back());
    } catch (const std::exception &) {
        std::cerr << "Cannot start AAM service\n";
        return EXIT_FAILURE;
    }
}

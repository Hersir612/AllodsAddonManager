// SPDX-License-Identifier: GPL-3.0-or-later
#include "server/Upstream.h"
#include "core/AlloderProtocol.h"
#include "core/HttpStatus.h"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <openssl/evp.h>
#include <sys/stat.h>

#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace aam::server {
namespace {
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using asio::ip::tcp;
using namespace std::chrono_literals;
constexpr auto kHost = "gateway.alloder.ru";
constexpr auto kResolveTimeout = 5s;
constexpr std::size_t kMaxCredential = 1024;
constexpr auto kMetadataTimeout = 12s;
constexpr auto kArchiveTimeout = 60s;
constexpr mode_t kGroupOrOtherAccess = S_IRWXG | S_IRWXO;
constexpr std::string_view kBasicPrefix = "Basic ";
} // namespace

std::optional<std::string> loadAuthorization(const char *directory)
{
    if (!directory)
        return { };
    const auto path = std::filesystem::path(directory) / "alloder";
    struct stat info { };
    if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || (info.st_mode & kGroupOrOtherAccess) != 0U
        || info.st_size < 3 || std::cmp_greater(info.st_size, kMaxCredential))
        return { };
    std::ifstream input(path);
    std::string user;
    std::string password;
    if (!std::getline(input, user) || !std::getline(input, password) || input.peek() != std::char_traits<char>::eof()
        || user.empty() || password.empty() || user.contains(':'))
        return { };
    const auto pair = user + ":" + password;
    if (!std::ranges::all_of(pair, [](char ch) { return ch >= ' ' && ch <= '~'; }))
        return { };
    std::array<unsigned char, (4 * ((kMaxCredential + 2) / 3)) + 1> encoded { };
    const std::vector<unsigned char> data(std::from_range, pair);
    if (data.size() > kMaxCredential)
        return { };
    const auto length = EVP_EncodeBlock(encoded.data(), data.data(), static_cast<int>(data.size()));
    if (length <= 0 || !std::in_range<std::ptrdiff_t>(length) || static_cast<std::size_t>(length) >= encoded.size())
        return { };
    const auto payload = std::span(encoded).first(static_cast<std::size_t>(length));
    return std::string(kBasicPrefix) + std::string(payload.begin(), payload.end());
}

struct UpstreamResolver::Pending {
    Pending(const asio::any_io_executor &executor, Clock::duration timeout)
        : deadline(executor, timeout)
    {
    }

    asio::steady_timer deadline;
    Resolution result = std::unexpected(asio::error::make_error_code(asio::error::timed_out));
};

UpstreamResolver::UpstreamResolver(Clock::duration timeout, Start start)
    : m_timeout(timeout)
    , m_start(std::move(start))
{
}

asio::awaitable<UpstreamResolver::Resolution> UpstreamResolver::resolve()
{
    auto pending = m_pending.lock();
    if (!pending) {
        pending = std::make_shared<Pending>(co_await asio::this_coro::executor, m_timeout);
        m_pending = pending;
        // The resolver callback may outlive all waiters. It owns only the
        // lookup state, never the upstream or the awaiting coroutine frames.
        m_start([pending](boost::system::error_code error, Endpoints endpoints) {
            const auto now = Clock::now();
            if (now >= pending->deadline.expiry())
                return;
            if (error)
                pending->result = std::unexpected(error);
            else
                pending->result = std::move(endpoints);
            pending->deadline.expires_at(now);
        });
    }
    // Waiting on the timer directly bounds the wait even if getaddrinfo
    // ignores cancellation. While it is still blocked, new callers fail fast.
    if (Clock::now() < pending->deadline.expiry())
        co_await pending->deadline.async_wait(asio::as_tuple(asio::use_awaitable));
    co_return pending->result;
}

Upstream::Upstream(asio::any_io_executor executor, std::string authorization)
    : m_executor(std::move(executor))
    , m_resolver(kResolveTimeout, [resolver = tcp::resolver(m_executor)](UpstreamResolver::Completion done) mutable {
        resolver.async_resolve(kHost, "443", std::move(done));
    })
    , m_authorization(std::move(authorization))
{
    m_tls.set_default_verify_paths();
    m_tls.set_verify_mode(ssl::verify_peer);
}

asio::awaitable<Reply> Upstream::fetch(std::string path, std::filesystem::path destination)
{
    const auto endpoints = co_await m_resolver.resolve();
    if (!endpoints)
        co_return failure(httpStatus::kBadGateway);
    beast::ssl_stream<beast::tcp_stream> socket(m_executor, m_tls);
    // The OpenSSL SNI macro uses a C-style cast. Provide mutable storage to
    // SSL_ctrl.
    std::string name(kHost);
    if (SSL_ctrl(socket.native_handle(), SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, name.data()) != 1)
        co_return failure(httpStatus::kBadGateway);
    socket.set_verify_callback(ssl::host_name_verification(kHost));
    beast::get_lowest_layer(socket).expires_after(kMetadataTimeout);
    co_await beast::get_lowest_layer(socket).async_connect(*endpoints, asio::use_awaitable);
    co_await socket.async_handshake(ssl::stream_base::client, asio::use_awaitable);
    http::request<http::empty_body> req { http::verb::get, path, kHttp11 };
    req.set(http::field::host, kHost);
    req.set(http::field::user_agent, "allods-addon-manager");
    req.set(http::field::authorization, m_authorization);
    req.set(http::field::accept, destination.empty() ? "application/json" : "*/*");
    req.keep_alive(false);
    co_await http::async_write(socket, req, asio::use_awaitable);
    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(destination.empty() ? alloder::kMetadataBytes : ArchiveCache::kMaxFile);
    co_await http::async_read_header(socket, buffer, parser, asio::use_awaitable);
    auto &res = parser.get();
    // Never follow redirects, forward upstream headers or relay upstream errors.
    if (res.result() == http::status::too_many_requests) {
        const auto it = res.find(http::field::retry_after);
        if (it == res.end())
            co_return failure(httpStatus::kTooManyRequests);
        const auto text = it->value();
        unsigned seconds { };
        if (!text.empty()) {
            const auto *end = std::to_address(text.end());
            const auto [pos, error] = std::from_chars(text.data(), end, seconds);
            if (error != std::errc{} || pos != end)
                co_return failure(httpStatus::kTooManyRequests);
        }
        co_return failure(httpStatus::kTooManyRequests, seconds);
    }
    if (res.result() != http::status::ok)
        co_return failure(res.result() == http::status::not_found ? httpStatus::kNotFound : httpStatus::kBadGateway);
    if (!destination.empty()) {
        beast::get_lowest_layer(socket).expires_after(kArchiveTimeout);
        http::response_parser<http::file_body> archive(std::move(parser));
        beast::error_code error;
        auto &body = archive.get().body();
        body.open(destination.c_str(), beast::file_mode::write_new, error);
        if (error)
            co_return failure(httpStatus::kServiceUnavailable);
        co_await http::async_read(socket, buffer, archive, asio::use_awaitable);
        body.file().close(error);
        if (error)
            co_return failure(httpStatus::kServiceUnavailable);
        co_return Reply{.status = httpStatus::kOk, .body = {}};
    }
    co_await http::async_read(socket, buffer, parser, asio::use_awaitable);
    if (res.body().contains(m_authorization.substr(kBasicPrefix.size())))
        co_return failure(httpStatus::kBadGateway);
    co_return Reply { .status = httpStatus::kOk, .body = std::move(res.body()) };
}
} // namespace aam::server

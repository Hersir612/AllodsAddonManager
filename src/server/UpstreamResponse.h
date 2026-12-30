// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "server/Upstream.h"
#include "core/AlloderProtocol.h"
#include "core/HttpStatus.h"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <string>
#include <utility>

namespace aam::server {
[[nodiscard]] Reply upstreamFailure(const boost::beast::http::response_header<> &res);

template<class Stream>
concept TimedReadStream = boost::beast::is_async_read_stream<Stream>::value && requires(Stream &stream) {
    boost::beast::get_lowest_layer(stream).expires_after(Clock::duration{});
};

template<TimedReadStream Stream>
[[nodiscard]] asio::awaitable<Reply> readUpstreamResponse(Stream socket, std::string path,
    std::filesystem::path destination, std::reference_wrapper<std::ostream> log)
{
    namespace beast = boost::beast;
    namespace http = beast::http;
    using namespace std::chrono_literals;
    constexpr auto kArchiveTimeout = 60s;
    // Bound header processing even when the peer keeps sending early hints.
    // The original socket deadline covers the entire sequence.
    constexpr unsigned kMaxInterimResponses = 8;
    beast::flat_buffer buffer;
    for (unsigned interim = 0; interim <= kMaxInterimResponses; ++interim) {
        // Read-ahead belongs to the connection. Each message needs a new parser.
        http::response_parser<http::string_body> parser;
        parser.body_limit(destination.empty() ? alloder::kMetadataBytes : ArchiveCache::kMaxFile);
        const auto [headerError, _] = co_await http::async_read_header(
            socket, buffer, parser, asio::as_tuple(asio::use_awaitable));
        auto &res = parser.get();
        // Beast reports a large Content-Length after parsing the headers.
        // Error bodies are discarded, so their size must not hide Retry-After.
        if (headerError && (headerError != http::error::body_limit || res.result() == http::status::ok))
            co_return failure(httpStatus::kBadGateway);
        logUpstreamStatus(log.get(), res.result_int(), path);
        if (http::to_status_class(res.result_int()) == http::status_class::informational
            && res.result() != http::status::switching_protocols)
            continue;
        if (res.result() != http::status::ok)
            co_return upstreamFailure(res);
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
        co_return Reply { .status = httpStatus::kOk, .body = std::move(res.body()) };
    }
    co_return failure(httpStatus::kBadGateway);
}
} // namespace aam::server

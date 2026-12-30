// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "server/Gateway.h"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>

#include <expected>
#include <functional>
#include <iosfwd>
#include <memory>
#include <string_view>

namespace aam::server {
// One fixed host, one event loop. The system resolver can stay blocked after
// the deadline, so all callers share a single lookup until its callback runs.
class UpstreamResolver
{
public:
    using Endpoints = asio::ip::tcp::resolver::results_type;
    using Resolution = std::expected<Endpoints, boost::system::error_code>;
    using Completion = std::move_only_function<void(boost::system::error_code, Endpoints)>;
    using Start = std::move_only_function<void(Completion)>;

    UpstreamResolver(Clock::duration timeout, Start start);
    [[nodiscard]] asio::awaitable<Resolution> resolve();

private:
    struct Pending;
    Clock::duration m_timeout;
    Start m_start;
    std::weak_ptr<Pending> m_pending;
};

class Upstream
{
public:
    Upstream(asio::any_io_executor executor, std::string authorization);
    [[nodiscard]] asio::awaitable<Reply> fetch(std::string path, std::filesystem::path destination = {});

private:
    asio::any_io_executor m_executor;
    UpstreamResolver m_resolver;
    asio::ssl::context m_tls { asio::ssl::context::tls_client };
    std::string m_authorization;
};

// Only fixed operation names and numeric diagnostics may reach the service journal.
void logUpstreamStatus(std::ostream &out, unsigned status, std::string_view path);

[[nodiscard]] std::optional<std::string> loadAuthorization(const char *directory);
} // namespace aam::server

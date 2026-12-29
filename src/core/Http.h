// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"

#include <QAnyStringView>
#include <QByteArray>
#include <QByteArrayView>
#include <QList>
#include <QString>
#include <QUrl>

#include <QCoro/QCoroTask>

#include <chrono>
#include <functional>
#include <stop_token>
#include <utility>
#include <variant>

namespace aam {

struct HttpHeader {
    QByteArray name;
    QByteArray value;
};

struct HttpRequest {
    QUrl url;
    QList<HttpHeader> headers;
    // Headers that authenticate the caller (Authorization, PRIVATE-TOKEN). They
    // are bound to `url`'s origin: the client sends them there and to same-origin
    // redirects, and drops them when a redirect leads anywhere else.
    QList<HttpHeader> credentials;
    std::chrono::milliseconds timeout{std::chrono::seconds(30)};
    std::optional<qint64> maxResponseBytes = std::nullopt; // buffered GET only

    bool rejectRedirects = false;

    void setHeader(QByteArray n, QByteArray v) { headers.push_back({.name = std::move(n), .value = std::move(v)}); }
    void setCredential(QByteArray n, QByteArray v)
    {
        credentials.push_back({.name = std::move(n), .value = std::move(v)});
    }
};

// True when `url` is an https URL on exactly `host` — the test a stored token
// must pass before it is attached to a request. Release assets and catalog
// links are URLs chosen by whoever published them and may point anywhere.
[[nodiscard]] inline bool isHttpsOn(const QUrl &url, QAnyStringView host)
{
    return url.scheme().compare(QLatin1StringView("https"), Qt::CaseInsensitive) == 0 && !host.isEmpty()
        && QAnyStringView::compare(url.host(), host, Qt::CaseInsensitive) == 0;
}

// A response the server actually sent. A request that got no response (DNS,
// TLS, connection, a refused redirect, a local file that could not be written)
// is not a response with a special status — it is an Error.
struct HttpResponse {
    int status = 0; // the HTTP status code
    QByteArray body;
    QList<HttpHeader> headers;

    [[nodiscard]] bool ok() const noexcept { return status >= 200 && status < 300; }

    [[nodiscard]] QByteArray header(QByteArrayView name) const
    {
        for (const auto &h : headers)
            if (h.name.compare(name, Qt::CaseInsensitive) == 0)
                return h.value;
        return {};
    }
};

// A local file whose contents are streamed as a request body.
struct UploadFile {
    QString path;
};

// A request with a verb and a body of its own (PUT / PROPFIND / MKCOL / …). The
// body is bytes held in memory or a file streamed from disk — one or the other.
struct HttpSend {
    QByteArray verb;
    HttpRequest request;
    std::variant<QByteArray, UploadFile> body;
};

// Abstraction over HTTP so providers are unit-testable with a fake client that
// returns canned responses (no live network). The production implementation is
// QNetworkClient.
class IHttpClient {
public:
    // Reports transfer progress as (bytes so far, total); total is -1 when unknown.
    using Progress = std::function<void(qint64, qint64)>;

    IHttpClient() = default;
    virtual ~IHttpClient() = default;
    // Polymorphic base: suppress copy/move to prevent slicing (C.67).
    IHttpClient(const IHttpClient &) = delete("an HTTP client is used through its interface");
    IHttpClient &operator=(const IHttpClient &) = delete("an HTTP client is used through its interface");
    IHttpClient(IHttpClient &&) = delete("an HTTP client is used through its interface");
    IHttpClient &operator=(IHttpClient &&) = delete("an HTTP client is used through its interface");

    // All three return the server's response, whatever its status, or an Error
    // when there was none (Kind::Network), a local file failed (Kind::Io) or the
    // transfer was cancelled (Kind::Cancelled).
    //
    // All three follow redirects, except that a redirect from https to http is
    // refused, and one that leaves the request's origin is followed without the
    // request's credentials (a GET) or refused (any other verb).

    // Buffered GET (response body in memory) — used for cancellable API calls.
    [[nodiscard]] virtual QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token = {}) = 0;

    // Streaming GET to a file (body NOT buffered). Aborts the request when
    // `token` is cancelled. Used for downloads.
    [[nodiscard]] virtual QCoro::Task<Result<HttpResponse>>
    download(HttpRequest req, QString destPath, Progress onProgress = {}, std::stop_token token = {}) = 0;

    // A request with an arbitrary verb and body — used by the WebDAV backup
    // storage. The response body is buffered. onProgress reports upload bytes;
    // `token` aborts the transfer.
    [[nodiscard]] virtual QCoro::Task<Result<HttpResponse>>
    send(HttpSend what, Progress onProgress = {}, std::stop_token token = {}) = 0;
};

} // namespace aam

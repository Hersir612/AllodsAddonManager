// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/QNetworkClient.h"

#include <QFile>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QScopeGuard>

#include <QCoro/QCoroNetworkReply>

#include <memory>
#include <stop_token>

namespace aam {

namespace {

// A request is restarted without credentials at most this many times; after the
// first restart there are none left to protect, so Qt follows the rest itself.
constexpr int kMaxCredentialRestarts = 1;

enum class Credentials { Send, Withhold };

QNetworkRequest makeRequest(const HttpRequest &req, Credentials credentials)
{
    QNetworkRequest qreq{req.url};
    qreq.setTransferTimeout(req.timeout);
    // Every redirect is put to watchRedirects() below. Qt's own policies copy
    // all request headers to the redirect target, whatever host that is.
    qreq.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                      QNetworkRequest::UserVerifiedRedirectPolicy);
    for (const auto &h : req.headers)
        qreq.setRawHeader(h.name, h.value);
    if (credentials == Credentials::Send)
        for (const auto &h : req.credentials)
            qreq.setRawHeader(h.name, h.value);
    return qreq;
}

bool sameOrigin(const QUrl &a, const QUrl &b)
{
    const auto port = [](const QUrl &u) {
        return u.port(u.scheme().compare(QLatin1StringView("https"), Qt::CaseInsensitive) == 0 ? 443 : 80);
    };
    return a.scheme().compare(b.scheme(), Qt::CaseInsensitive) == 0
        && a.host().compare(b.host(), Qt::CaseInsensitive) == 0 && port(a) == port(b);
}

bool isHttps(const QUrl &u)
{
    return u.scheme().compare(QLatin1StringView("https"), Qt::CaseInsensitive) == 0;
}

// What the redirect watcher decided while a reply was in flight.
struct RedirectVerdict {
    QUrl restartAt;       // valid: the reply was stopped; ask this URL again without credentials
    bool refused = false; // the reply was stopped and must not be retried
};

// Decide each redirect of `reply`, which was sent to `origin`. `verdict` must
// outlive the reply's event handling (it lives on the awaiting coroutine frame).
void watchRedirects(QNetworkReply *reply, const HttpRequest &request, Credentials sent, RedirectVerdict &verdict)
{
    QObject::connect(reply, &QNetworkReply::redirected, reply,
                     [reply, origin = request.url, reject = request.rejectRedirects, sent, &verdict](const QUrl &to) {
                         if (reject || (isHttps(origin) && !isHttps(to))) {
                             verdict.refused = true;
                             reply->abort();
                         } else if (sent == Credentials::Withhold || sameOrigin(origin, to)) {
                             emit reply->redirectAllowed();
                         } else {
                             verdict.restartAt = to;
                             reply->abort();
                         }
                     });
}

struct DeleteLater {
    static void operator()(QNetworkReply *r)
    {
        if (r)
            r->deleteLater();
    }
};
// QNetworkReply must outlive the co_await and be deleteLater'd (not deleted
// directly) once it has been read.
using ReplyPtr = std::unique_ptr<QNetworkReply, DeleteLater>;

// The response of a finished reply (headers and status, not the body) — or the
// Error when it never produced one.
Result<HttpResponse> responseOf(const QNetworkReply &reply, const RedirectVerdict &verdict,
                                const std::stop_token &token)
{
    if (token.stop_requested())
        return std::unexpected(Error::cancelled());
    if (verdict.refused)
        return std::unexpected(
            Error::network(QStringLiteral("refused an unsafe or unexpected redirect")));
    if (verdict.restartAt.isValid())
        return std::unexpected(Error::network(
            QStringLiteral("refused a redirect to another host (%1)").arg(verdict.restartAt.host())));
    HttpResponse res;
    res.status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    // A successful status can arrive before a transport failure truncates the body.
    if (res.status == 0 || (res.ok() && reply.error() != QNetworkReply::NoError))
        return std::unexpected(Error::network(reply.errorString()));
    const auto &pairs = reply.rawHeaderPairs();
    res.headers.reserve(pairs.size());
    for (const auto &p : pairs)
        res.headers.push_back({.name = p.first, .value = p.second});
    return res;
}

Credentials credentialsOf(const HttpRequest &req)
{
    return req.credentials.isEmpty() ? Credentials::Withhold : Credentials::Send;
}

struct CappedBody {
    QByteArray bytes;
    bool tooLarge = false;

    void read(QNetworkReply &reply, qint64 limit)
    {
        if (tooLarge)
            return;
        if (reply.bytesAvailable() > limit - bytes.size()) {
            tooLarge = true;
            if (!reply.isFinished())
                reply.abort();
            return;
        }
        bytes += reply.readAll();
    }
};

} // namespace

QCoro::Task<Result<HttpResponse>> QNetworkClient::get(HttpRequest req, std::stop_token token)
{
    for (int restarts = 0;; ++restarts) {
        if (token.stop_requested())
            co_return std::unexpected(Error::cancelled());
        const Credentials creds = credentialsOf(req);
        RedirectVerdict verdict;
        CappedBody body;
        const ReplyPtr reply(m_nam.get(makeRequest(req, creds)));
        QNetworkReply *raw = reply.get();
        watchRedirects(raw, req, creds, verdict);

        const auto read = [raw, &body, limit = req.maxResponseBytes] {
            if (limit)
                body.read(*raw, *limit);
        };
        QMetaObject::Connection readyRead;
        if (req.maxResponseBytes) {
            // Bound Qt's pending buffer while the response is accumulated.
            constexpr qint64 kReadBufferBytes = qint64{64} * 1024;
            raw->setReadBufferSize(kReadBufferBytes);
            readyRead = QObject::connect(raw, &QNetworkReply::readyRead, raw, read);
        }
        const auto disconnectRead = qScopeGuard([&readyRead] { QObject::disconnect(readyRead); });

        // Abort on the reply's thread without resuming the search inside request_stop().
        const std::stop_callback abortOnCancel(token, [raw] {
            QMetaObject::invokeMethod(raw, &QNetworkReply::abort, Qt::QueuedConnection);
        });
        co_await qCoro(raw).waitForFinished();

        if (token.stop_requested())
            co_return std::unexpected(Error::cancelled());
        if (verdict.restartAt.isValid() && restarts < kMaxCredentialRestarts) {
            req.url = verdict.restartAt;
            req.credentials.clear();
            continue;
        }
        read(); // bytes that became available alongside finished()
        if (body.tooLarge)
            co_return std::unexpected(Error::parse(QStringLiteral("HTTP response exceeds the size limit")));
        Result<HttpResponse> res = responseOf(*reply, verdict, token);
        if (res)
            res->body = req.maxResponseBytes ? std::move(body.bytes) : raw->readAll();
        co_return res;
    }
}

QCoro::Task<Result<HttpResponse>> QNetworkClient::download(HttpRequest req, QString destPath,
                                                           Progress onProgress, std::stop_token token)
{
    QFile out(destPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        co_return std::unexpected(Error::io(QStringLiteral("cannot open %1 for writing").arg(destPath)));

    for (int restarts = 0;; ++restarts) {
        const Credentials creds = credentialsOf(req);
        RedirectVerdict verdict;
        const ReplyPtr reply(m_nam.get(makeRequest(req, creds)));
        QNetworkReply *raw = reply.get();
        watchRedirects(raw, req, creds, verdict);

        // Stream the body to disk as it arrives (no full-file buffering) and report
        // progress. Both run on this (UI) thread while the coroutine is suspended. A
        // failed write (e.g. disk full) aborts the transfer so it is reported as an
        // error instead of silently producing a truncated file.
        bool writeFailed = false;
        QObject::connect(raw, &QNetworkReply::readyRead, raw, [&out, raw, &writeFailed] {
            const QByteArray chunk = raw->readAll();
            if (out.write(chunk) != chunk.size()) {
                writeFailed = true;
                raw->abort();
            }
        });
        if (onProgress)
            QObject::connect(raw, &QNetworkReply::downloadProgress, raw,
                             [onProgress](qint64 received, qint64 total) { onProgress(received, total); });

        {
            // Abort the transfer when the operation is cancelled. The callback runs on
            // the thread that requests the stop (the UI thread = raw's thread).
            const std::stop_callback abortOnCancel(token, [raw] { raw->abort(); });
            co_await qCoro(raw).waitForFinished();
        }

        if (verdict.restartAt.isValid() && restarts < kMaxCredentialRestarts && !token.stop_requested()) {
            req.url = verdict.restartAt;
            req.credentials.clear();
            if (!out.resize(0) || !out.seek(0)) // drop anything the first answer wrote
                co_return std::unexpected(Error::io(QStringLiteral("failed writing to %1").arg(destPath)));
            continue;
        }

        const QByteArray tail = raw->readAll(); // anything not delivered via readyRead
        if (!writeFailed && out.write(tail) != tail.size())
            writeFailed = true;
        if (!out.flush())
            writeFailed = true;
        out.close();

        // A local write error trumps the HTTP status — the file on disk is bad.
        if (writeFailed && !token.stop_requested())
            co_return std::unexpected(
                Error::io(QStringLiteral("failed writing to %1 (disk full?)").arg(destPath)));
        // The body is intentionally left empty — the bytes are in destPath.
        co_return responseOf(*raw, verdict, token);
    }
}

QCoro::Task<Result<HttpResponse>> QNetworkClient::send(HttpSend what, Progress onProgress,
                                                       std::stop_token token)
{
    const Credentials creds = credentialsOf(what.request);
    const QNetworkRequest qreq = makeRequest(what.request, creds);

    // For a file upload the body is streamed from a QFile that must outlive the
    // co_await — it lives on the coroutine frame here.
    std::unique_ptr<QFile> upload;
    QNetworkReply *rawReply = nullptr;
    if (const auto *file = std::get_if<UploadFile>(&what.body)) {
        upload = std::make_unique<QFile>(file->path);
        if (!upload->open(QIODevice::ReadOnly))
            co_return std::unexpected(Error::io(QStringLiteral("cannot open %1 for upload").arg(file->path)));
        rawReply = m_nam.sendCustomRequest(qreq, what.verb, upload.get());
    } else {
        rawReply = m_nam.sendCustomRequest(qreq, what.verb, std::get<QByteArray>(what.body));
    }

    const ReplyPtr reply(rawReply);
    QNetworkReply *raw = reply.get();
    // A request with a body is never replayed elsewhere: a redirect that leaves
    // the origin while credentials are attached is reported as an error.
    RedirectVerdict verdict;
    watchRedirects(raw, what.request, creds, verdict);
    if (onProgress)
        QObject::connect(raw, &QNetworkReply::uploadProgress, raw,
                         [onProgress](qint64 sent, qint64 total) { onProgress(sent, total); });
    const std::stop_callback abortOnCancel(token, [raw] { raw->abort(); });

    co_await qCoro(raw).waitForFinished();

    Result<HttpResponse> res = responseOf(*raw, verdict, token);
    if (res)
        res->body = raw->readAll();
    co_return res;
}

} // namespace aam

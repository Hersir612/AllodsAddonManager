// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Http.h"

#include <QFile>
#include <QList>
#include <QStringList>

namespace aam {

// Test seam: an IHttpClient that returns canned responses matched by a URL
// substring (rules checked in insertion order). No network, no suspension — the
// coroutine completes synchronously, so QCoro::waitFor returns immediately.
class FakeHttpClient : public IHttpClient {
public:
    struct Rule {
        QString urlContains;
        HttpResponse response;
        QString verb; // empty → match any verb
    };

    QList<Rule> rules;
    QStringList requested;
    QList<QUrl> requestedUrls; // the same GETs, unformatted, for query inspection
    QList<std::pair<QString, QByteArray>> uploads; // (url, sent bytes) captured by send()

    void on(const QString &urlPart, int status, QByteArray body, QList<HttpHeader> headers = {})
    {
        HttpResponse r;
        r.status = status;
        r.body = std::move(body);
        r.headers = std::move(headers);
        rules.push_back({.urlContains = urlPart, .response = std::move(r), .verb = QString()});
    }

    void onVerb(const QString &verb, const QString &urlPart, int status, QByteArray body = {})
    {
        HttpResponse r;
        r.status = status;
        r.body = std::move(body);
        rules.push_back({.urlContains = urlPart, .response = std::move(r), .verb = verb});
    }

    // Make every request whose URL contains `urlPart` fail without a response.
    void failOn(const QString &urlPart) { failing << urlPart; }
    QStringList failing;

    // Called while a GET is "on the wire": after it was recorded, before its
    // response is returned. A test re-enters from here to make a second request
    // finish before the first.
    std::function<void()> duringGet;

    QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token = {}) override
    {
        if (token.stop_requested())
            co_return std::unexpected(Error::cancelled());
        requested << req.url.toString();
        requestedUrls << req.url;
        if (duringGet)
            duringGet();
        if (token.stop_requested())
            co_return std::unexpected(Error::cancelled());
        co_return answer(req.url, QString());
    }

    // Called in the middle of every download, after the first half of the body
    // has been written — the moment a test can cancel or re-enter from.
    std::function<void()> duringDownload;

    QCoro::Task<Result<HttpResponse>> download(HttpRequest req, QString destPath, Progress onProgress = {},
                                               std::stop_token token = {}) override
    {
        Result<HttpResponse> res = co_await get(req);
        if (res && res->ok()) {
            QFile f(destPath);
            const qsizetype half = res->body.size() / 2;
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
                f.write(res->body.first(half));
            if (duringDownload)
                duringDownload();
            // An aborted transfer: the bytes received so far stay on disk and
            // there is no response, exactly as the real client reports it.
            if (token.stop_requested())
                co_return std::unexpected(Error::cancelled());
            if (f.isOpen())
                f.write(res->body.sliced(half));
            if (onProgress)
                onProgress(res->body.size(), res->body.size());
            res->body.clear();
        }
        co_return res;
    }

    QCoro::Task<Result<HttpResponse>> send(HttpSend what, Progress onProgress = {},
                                           std::stop_token /*token*/ = {}) override
    {
        const QString v = QString::fromUtf8(what.verb);
        requested << v + QStringLiteral(" ") + what.request.url.toString();
        QByteArray sent;
        if (const auto *file = std::get_if<UploadFile>(&what.body)) {
            QFile f(file->path);
            if (f.open(QIODevice::ReadOnly))
                sent = f.readAll();
        } else {
            sent = std::get<QByteArray>(what.body);
        }
        uploads.push_back({what.request.url.toString(), sent});
        if (onProgress)
            onProgress(sent.size(), sent.size());
        co_return answer(what.request.url, v);
    }

private:
    // The canned response for `url` (first matching rule; `verb` empty = a GET),
    // a transport failure if the URL was marked with failOn(), else a 404.
    [[nodiscard]] Result<HttpResponse> answer(const QUrl &url, const QString &verb) const
    {
        const QString text = url.toString();
        for (const QString &part : failing)
            if (text.contains(part))
                return std::unexpected(Error::network(QStringLiteral("connection refused")));
        for (const auto &rule : rules)
            if (text.contains(rule.urlContains) && (rule.verb.isEmpty() || rule.verb == verb))
                return rule.response;
        HttpResponse notFound;
        notFound.status = 404;
        return notFound;
    }
};

} // namespace aam

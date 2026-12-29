// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/QNetworkClient.h"
#include "core/HttpStatus.h"

#include "TestHttpServer.h"

#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QtTest>

#include <QCoro/QCoroTask>

using namespace aam;
using aam::test::TestHttpServer;

namespace {

using Request = TestHttpServer::Request;
using Reply = TestHttpServer::Reply;

Reply redirectTo(const QString &url, int status = 302)
{
    return Reply{.status = status, .body = {}, .headers = {{"Location", url.toUtf8()}}};
}

HttpRequest authorised(const QString &url)
{
    HttpRequest req;
    req.url = QUrl(url);
    req.setHeader("X-Plain", "kept");
    req.setCredential("Authorization", "Bearer secret");
    req.setCredential("PRIVATE-TOKEN", "secret");
    return req;
}

} // namespace

class TstNetClient : public QObject {
    Q_OBJECT
private slots:
    void truncatedDownload();
    void strictRequestsRefuseRedirects();
    void credentialsAreSentToTheOrigin();
    void crossOriginRedirectDropsCredentials();
    void sameOriginRedirectKeepsCredentials();
    void uncredentialedRequestFollowsRedirects();
    void cancelsBufferedGetWhileWaitingForResponse();
    void bufferedGetEnforcesTheResponseSizeLimit();
    void downloadFollowsCrossOriginRedirectWithoutCredentials();
    void sendRefusesCrossOriginRedirectWithCredentials();
};

void TstNetClient::strictRequestsRefuseRedirects()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    TestHttpServer other([](const Request &) { return Reply{.status = httpStatus::kOk, .body = "unexpected", .headers = {}}; });
    QVERIFY(other.listen());
    TestHttpServer origin([&other](const Request &) { return redirectTo(other.url(QStringLiteral("/other"))); });
    QVERIFY(origin.listen());
    QNetworkClient client;
    HttpRequest req;
    req.url = QUrl(origin.url(QStringLiteral("/original")));
    req.rejectRedirects = true;
    const auto metadata = QCoro::waitFor(client.get(req));
    QVERIFY(!metadata);
    QCOMPARE(metadata.error().kind, Error::Kind::Network);
    const auto file = QCoro::waitFor(client.download(req, tmp.filePath(QStringLiteral("test.pak"))));
    QVERIFY(!file);
    QCOMPARE(file.error().kind, Error::Kind::Network);
    QCOMPARE(origin.requests().size(), 2);
    QVERIFY(other.requests().empty());
}

void TstNetClient::truncatedDownload()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    QTcpServer origin;
    QVERIFY(origin.listen(QHostAddress::LocalHost));
    connect(&origin, &QTcpServer::newConnection, this, [&origin] {
        auto *socket = origin.nextPendingConnection();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] {
            socket->readAll();
            socket->write("HTTP/1.1 200 OK\r\nContent-Length: 150\r\nConnection: close\r\n\r\nshort");
            socket->disconnectFromHost();
        });
    });
    QNetworkClient client;
    HttpRequest req;
    req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/download").arg(origin.serverPort()));
    const auto res = QCoro::waitFor(client.download(req, tmp.filePath(QStringLiteral("download.part"))));
    QVERIFY(!res);
    QCOMPARE(res.error().kind, Error::Kind::Network);
}

void TstNetClient::credentialsAreSentToTheOrigin()
{
    TestHttpServer origin([](const Request &) { return Reply{.status = 200, .body = "ok", .headers = {}}; });
    QVERIFY(origin.listen());

    QNetworkClient client;
    const auto resE = QCoro::waitFor(client.get(authorised(origin.url(QStringLiteral("/a")))));
    QVERIFY2(resE.has_value(), resE ? "" : qPrintable(resE.error().message));
    const HttpResponse &res = *resE;
    QCOMPARE(res.status, 200);
    QCOMPARE(res.body, QByteArray("ok"));
    QCOMPARE(origin.requests().size(), 1);
    QCOMPARE(origin.requests().at(0).header("Authorization"), QByteArray("Bearer secret"));
    QCOMPARE(origin.requests().at(0).header("PRIVATE-TOKEN"), QByteArray("secret"));
}

void TstNetClient::crossOriginRedirectDropsCredentials()
{
    // Qt copies every request header to a redirect target, whatever host it is.
    // A token must not follow a redirect off the host it was stored for.
    TestHttpServer other([](const Request &) { return Reply{.status = 200, .body = "payload", .headers = {}}; });
    QVERIFY(other.listen());
    TestHttpServer origin([&other](const Request &) { return redirectTo(other.url(QStringLiteral("/final"))); });
    QVERIFY(origin.listen());

    QNetworkClient client;
    const auto resE = QCoro::waitFor(client.get(authorised(origin.url(QStringLiteral("/start")))));
    QVERIFY2(resE.has_value(), resE ? "" : qPrintable(resE.error().message));
    const HttpResponse &res = *resE;
    QCOMPARE(res.status, 200);
    QCOMPARE(res.body, QByteArray("payload"));
    QCOMPARE(other.requests().size(), 1);
    QVERIFY(!other.requests().at(0).has("Authorization"));
    QVERIFY(!other.requests().at(0).has("PRIVATE-TOKEN"));
    QCOMPARE(other.requests().at(0).header("X-Plain"), QByteArray("kept"));
}

void TstNetClient::sameOriginRedirectKeepsCredentials()
{
    TestHttpServer origin([](const Request &r) {
        return r.path == "/start" ? Reply{.status = 302, .body = {}, .headers = {{"Location", "/next"}}} : Reply{.status = 200, .body = "ok", .headers = {}};
    });
    QVERIFY(origin.listen());

    QNetworkClient client;
    const auto resE = QCoro::waitFor(client.get(authorised(origin.url(QStringLiteral("/start")))));
    QVERIFY2(resE.has_value(), resE ? "" : qPrintable(resE.error().message));
    const HttpResponse &res = *resE;
    QCOMPARE(res.status, 200);
    QCOMPARE(origin.requests().size(), 2);
    QCOMPARE(origin.requests().at(1).path, QByteArray("/next"));
    QCOMPARE(origin.requests().at(1).header("PRIVATE-TOKEN"), QByteArray("secret"));
}

void TstNetClient::uncredentialedRequestFollowsRedirects()
{
    TestHttpServer other([](const Request &) { return Reply{.status = 200, .body = "payload", .headers = {}}; });
    QVERIFY(other.listen());
    TestHttpServer origin([&other](const Request &) { return redirectTo(other.url(QStringLiteral("/final"))); });
    QVERIFY(origin.listen());

    QNetworkClient client;
    HttpRequest req;
    req.url = QUrl(origin.url(QStringLiteral("/start")));
    const auto resE = QCoro::waitFor(client.get(req));
    QVERIFY2(resE.has_value(), resE ? "" : qPrintable(resE.error().message));
    const HttpResponse &res = *resE;
    QCOMPARE(res.status, 200);
    QCOMPARE(res.body, QByteArray("payload"));
}

void TstNetClient::cancelsBufferedGetWhileWaitingForResponse()
{
    QTcpServer origin;
    QVERIFY(origin.listen(QHostAddress::LocalHost));
    std::stop_source stop;
    connect(&origin, &QTcpServer::newConnection, this, [&stop] { stop.request_stop(); });

    HttpRequest req;
    req.url = QUrl(QStringLiteral("http://127.0.0.1:%1/wait").arg(origin.serverPort()));
    req.timeout = std::chrono::seconds(5);
    QElapsedTimer elapsed;
    elapsed.start();
    QNetworkClient client;
    const auto result = QCoro::waitFor(client.get(req, stop.get_token()));
    QVERIFY(!result);
    QCOMPARE(result.error().kind, Error::Kind::Cancelled);
    QVERIFY(elapsed.elapsed() < req.timeout.count());
}

void TstNetClient::bufferedGetEnforcesTheResponseSizeLimit()
{
    const QByteArray body(qsizetype{128} * 1024, 'x');
    TestHttpServer origin([&body](const Request &) { return Reply{.body = body, .headers = {}}; });
    QVERIFY(origin.listen());
    QNetworkClient client;
    HttpRequest req;
    req.url = QUrl(origin.url(QStringLiteral("/body")));
    req.maxResponseBytes = body.size();
    const auto withinLimit = QCoro::waitFor(client.get(req));
    QVERIFY(withinLimit.has_value());
    QCOMPARE(withinLimit->body, body);

    req.maxResponseBytes = body.size() - 1;
    const auto oversized = QCoro::waitFor(client.get(req));
    QVERIFY(!oversized);
    QCOMPARE(oversized.error().kind, Error::Kind::Parse);
}

void TstNetClient::downloadFollowsCrossOriginRedirectWithoutCredentials()
{
    TestHttpServer other([](const Request &) { return Reply{.status = 200, .body = "file-bytes", .headers = {}}; });
    QVERIFY(other.listen());
    // The redirect answer has a body of its own; none of it may end up in the file.
    TestHttpServer origin([&other](const Request &) {
        Reply r = redirectTo(other.url(QStringLiteral("/blob")));
        r.body = "<html>moved</html>";
        return r;
    });
    QVERIFY(origin.listen());

    const QTemporaryDir tmp;
    const QString dest = tmp.filePath(QStringLiteral("out.bin"));
    QNetworkClient client;
    const auto resE = QCoro::waitFor(client.download(authorised(origin.url(QStringLiteral("/start"))), dest));
    QVERIFY2(resE.has_value(), resE ? "" : qPrintable(resE.error().message));
    const HttpResponse &res = *resE;
    QCOMPARE(res.status, 200);
    QFile f(dest);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArray("file-bytes"));
    QCOMPARE(other.requests().size(), 1);
    QVERIFY(!other.requests().at(0).has("Authorization"));
}

void TstNetClient::sendRefusesCrossOriginRedirectWithCredentials()
{
    TestHttpServer other([](const Request &) { return Reply{.status = 201, .body = {}, .headers = {}}; });
    QVERIFY(other.listen());
    TestHttpServer origin([&other](const Request &) { return redirectTo(other.url(QStringLiteral("/put")), 307); });
    QVERIFY(origin.listen());

    QNetworkClient client;
    const auto res = QCoro::waitFor(client.send({.verb = "PUT",
                                                 .request = authorised(origin.url(QStringLiteral("/dav/x"))),
                                                 .body = QByteArray("body-bytes"),}));
    QVERIFY(!res.has_value());
    QCOMPARE(res.error().kind, Error::Kind::Network);
    QVERIFY(!res.error().message.isEmpty());
    QVERIFY(other.requests().isEmpty());
}

QTEST_GUILESS_MAIN(TstNetClient)
#include "tst_netclient.moc"

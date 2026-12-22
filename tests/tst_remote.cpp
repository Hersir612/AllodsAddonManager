// SPDX-License-Identifier: GPL-3.0-or-later
#include "FakeHttpClient.h"

#include "core/RemoteStorage.h"

#include <QTemporaryDir>
#include <QTimeZone>
#include <QCoro/QCoroTask>
#include <QtTest>

using namespace aam;

namespace {
RemoteConfig nextcloud()
{
    RemoteConfig c;
    c.kind = RemoteKind::Nextcloud;
    c.baseUrl = QStringLiteral("https://cloud.example.com");
    c.username = QStringLiteral("alice");
    c.password = QStringLiteral("app-pw");
    c.remoteDir = QStringLiteral("AllodsAddonBackups");
    return c;
}
RemoteConfig yandex()
{
    RemoteConfig c;
    c.kind = RemoteKind::YandexDisk;
    c.username = QStringLiteral("bob");
    c.password = QStringLiteral("app-pw");
    c.remoteDir = QStringLiteral("AllodsAddonBackups");
    return c;
}
} // namespace

class TstRemote : public QObject {
    Q_OBJECT
private slots:
    void urlConstruction();
    void urlEncodesNonAscii();
    void tokenHostAndKind();
    void parsePropfindNextcloud();
    void parsePropfindYandexUppercasePrefix();
    void uploadPutsBytes();
    void listFiltersZips();
    void listRejectsBrokenXml();
    void downloadWritesFile();
    void authFailureSurfaced();
    void sanitizesFileName();
};

void TstRemote::sanitizesFileName()
{
    QCOMPARE(WebDavStorage::sanitizedFileName(QStringLiteral("a.zip")), QStringLiteral("a.zip"));
    // Directory parts (both separators) are stripped to the basename.
    QCOMPARE(WebDavStorage::sanitizedFileName(QStringLiteral("../../evil.zip")),
             QStringLiteral("evil.zip"));
    QCOMPARE(WebDavStorage::sanitizedFileName(QStringLiteral("a\\..\\b.zip")),
             QStringLiteral("b.zip"));
    // Degenerate names are rejected.
    QVERIFY(WebDavStorage::sanitizedFileName(QStringLiteral("..")).isEmpty());
    QVERIFY(WebDavStorage::sanitizedFileName(QString()).isEmpty());
    QVERIFY(WebDavStorage::sanitizedFileName(QStringLiteral("sub/")).isEmpty());
}

void TstRemote::urlConstruction()
{
    FakeHttpClient http;
    const WebDavStorage nc(http, nextcloud());
    QCOMPARE(nc.baseCollectionUrl(),
             QStringLiteral("https://cloud.example.com/remote.php/dav/files/alice/AllodsAddonBackups/"));
    QCOMPARE(nc.fileUrl(QStringLiteral("b.zip")),
             QStringLiteral("https://cloud.example.com/remote.php/dav/files/alice/AllodsAddonBackups/b.zip"));

    const WebDavStorage yd(http, yandex());
    QCOMPARE(yd.baseCollectionUrl(),
             QStringLiteral("https://webdav.yandex.ru/AllodsAddonBackups/"));
}

void TstRemote::urlEncodesNonAscii()
{
    FakeHttpClient http;
    const WebDavStorage yd(http, yandex());
    // A Cyrillic addon name must be percent-encoded in the URL.
    const QString url = yd.fileUrl(QString::fromUtf8("Карта-backup.zip"));
    QVERIFY(!url.contains(QString::fromUtf8("Карта")));
    QVERIFY(url.contains(QStringLiteral("%D0%9A"))); // 'К'
    QVERIFY(url.endsWith(QStringLiteral(".zip")));
}

void TstRemote::tokenHostAndKind()
{
    // Legacy (host-only) keys — used only for migrating old stored passwords.
    QCOMPARE(WebDavStorage::legacyTokenKey(yandex()), QStringLiteral("webdav.yandex.ru"));
    QCOMPARE(WebDavStorage::legacyTokenKey(nextcloud()), QStringLiteral("cloud.example.com"));

    // New composite keys: namespaced, and distinct per (kind, host, user) so two
    // accounts on one host don't collide and a bare-host Git token is never hit.
    QCOMPARE(WebDavStorage::tokenKey(yandex()),
             QStringLiteral("webdav:yandex:webdav.yandex.ru:bob"));
    QCOMPARE(WebDavStorage::tokenKey(nextcloud()),
             QStringLiteral("webdav:nextcloud:cloud.example.com:alice"));
    RemoteConfig alice2 = nextcloud();
    alice2.username = QStringLiteral("carol");
    QVERIFY(WebDavStorage::tokenKey(alice2) != WebDavStorage::tokenKey(nextcloud()));
    QVERIFY(!WebDavStorage::tokenKey(nextcloud()).startsWith(QStringLiteral("cloud.example.com")));

    QCOMPARE(remoteKindKey(RemoteKind::YandexDisk), QStringLiteral("yandex"));
    QCOMPARE(remoteKindFromKey(QStringLiteral("nextcloud")), RemoteKind::Nextcloud);
    QCOMPARE(remoteKindFromKey(QStringLiteral("bogus")), RemoteKind::None);
    QCOMPARE(WebDavStorage::defaultBaseUrl(RemoteKind::YandexDisk),
             QStringLiteral("https://webdav.yandex.ru"));
}

void TstRemote::parsePropfindNextcloud()
{
    const QByteArray xml = R"(<?xml version="1.0"?>
<d:multistatus xmlns:d="DAV:">
  <d:response><d:href>/remote.php/dav/files/alice/AllodsAddonBackups/</d:href>
    <d:propstat><d:prop><d:getcontentlength/></d:prop></d:propstat></d:response>
  <d:response><d:href>/remote.php/dav/files/alice/AllodsAddonBackups/AllodsAddons-backup-20260616-0900.zip</d:href>
    <d:propstat><d:prop><d:getlastmodified>Wed, 21 Oct 2015 07:28:00 GMT</d:getlastmodified><d:getcontentlength>1234</d:getcontentlength></d:prop></d:propstat></d:response>
  <d:response><d:href>/remote.php/dav/files/alice/AllodsAddonBackups/ModernUI-backup-20260615-1200.zip</d:href>
    <d:propstat><d:prop><d:getcontentlength>5678</d:getcontentlength></d:prop></d:propstat></d:response>
</d:multistatus>)";
    const auto parsed = WebDavStorage::parsePropfind(xml);
    QVERIFY(parsed.has_value());
    const auto &files = *parsed;
    QCOMPARE(int(files.size()), 2); // the collection entry itself is skipped
    QCOMPARE(files[0].name, QStringLiteral("AllodsAddons-backup-20260616-0900.zip"));
    QCOMPARE(files[0].size, qint64(1234));
    QVERIFY(files[0].modified.has_value());
    QCOMPARE(*files[0].modified, QDateTime(QDate(2015, 10, 21), QTime(7, 28), QTimeZone::UTC));
    QVERIFY(!files[1].modified.has_value());
    QCOMPARE(files[1].name, QStringLiteral("ModernUI-backup-20260615-1200.zip"));
    QCOMPARE(files[1].size, qint64(5678));
}

void TstRemote::parsePropfindYandexUppercasePrefix()
{
    // Yandex uses an absolute href and an uppercase D: prefix; an encoded name.
    const QByteArray xml = R"(<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:">
  <D:response><D:href>https://webdav.yandex.ru/AllodsAddonBackups/</D:href></D:response>
  <D:response><D:href>https://webdav.yandex.ru/AllodsAddonBackups/%D0%9A%D0%B0%D1%80%D1%82%D0%B0.zip</D:href>
    <D:propstat><D:prop><D:getcontentlength>42</D:getcontentlength></D:prop></D:propstat></D:response>
</D:multistatus>)";
    const auto parsed = WebDavStorage::parsePropfind(xml);
    QVERIFY(parsed.has_value());
    const auto &files = *parsed;
    QCOMPARE(int(files.size()), 1);
    QCOMPARE(files[0].name, QString::fromUtf8("Карта.zip")); // percent-decoded
    QCOMPARE(files[0].size, qint64(42));
}

void TstRemote::uploadPutsBytes()
{
    const QTemporaryDir tmp;
    const QString local = tmp.filePath(QStringLiteral("payload.zip"));
    {
        QFile f(local);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("ZIPDATA");
    }

    FakeHttpClient http;
    http.onVerb(QStringLiteral("MKCOL"), QStringLiteral("AllodsAddonBackups/"), 405); // exists
    http.onVerb(QStringLiteral("PUT"), QStringLiteral("payload.zip"), 201);
    WebDavStorage nc(http, nextcloud());

    const auto r = QCoro::waitFor(nc.upload(local, QStringLiteral("payload.zip")));
    QVERIFY2(r.has_value(), r ? "" : qPrintable(r.error().message));

    // The PUT carried the file's bytes to the right URL.
    bool found = false;
    for (const auto &u : http.uploads)
        if (u.first.endsWith(QStringLiteral("AllodsAddonBackups/payload.zip")) && u.second == "ZIPDATA")
            found = true;
    QVERIFY(found);
}

void TstRemote::listFiltersZips()
{
    const QByteArray xml = R"(<?xml version="1.0"?>
<d:multistatus xmlns:d="DAV:">
  <d:response><d:href>/remote.php/dav/files/alice/AllodsAddonBackups/</d:href></d:response>
  <d:response><d:href>/remote.php/dav/files/alice/AllodsAddonBackups/a.zip</d:href>
    <d:propstat><d:prop><d:getcontentlength>10</d:getcontentlength></d:prop></d:propstat></d:response>
  <d:response><d:href>/remote.php/dav/files/alice/AllodsAddonBackups/notes.txt</d:href>
    <d:propstat><d:prop><d:getcontentlength>3</d:getcontentlength></d:prop></d:propstat></d:response>
</d:multistatus>)";
    FakeHttpClient http;
    http.onVerb(QStringLiteral("PROPFIND"), QStringLiteral("AllodsAddonBackups/"), 207, xml);
    WebDavStorage nc(http, nextcloud());

    const auto r = QCoro::waitFor(nc.list());
    QVERIFY(r.has_value());
    QCOMPARE(int(r->size()), 1); // only the .zip, not notes.txt
    QCOMPARE(r->at(0).name, QStringLiteral("a.zip"));
}

void TstRemote::listRejectsBrokenXml()
{
    FakeHttpClient http;
    http.onVerb(QStringLiteral("PROPFIND"), QStringLiteral("AllodsAddonBackups/"), 207,
                R"(<multistatus xmlns="DAV:"><response><href>/a.zip</href></response><response>)");
    WebDavStorage nc(http, nextcloud());
    const auto listed = QCoro::waitFor(nc.list());
    QVERIFY(!listed);
    QCOMPARE(listed.error().kind, Error::Kind::Parse);
    QVERIFY(!WebDavStorage::parsePropfind("<html/>"));
}

void TstRemote::downloadWritesFile()
{
    FakeHttpClient http;
    http.on(QStringLiteral("AllodsAddonBackups/a.zip"), 200, "RESTORED");
    WebDavStorage nc(http, nextcloud());

    const QTemporaryDir tmp;
    const QString out = tmp.filePath(QStringLiteral("got.zip"));
    const auto r = QCoro::waitFor(nc.download(QStringLiteral("a.zip"), out));
    QVERIFY(r.has_value());

    QFile f(out);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArray("RESTORED"));
}

void TstRemote::authFailureSurfaced()
{
    FakeHttpClient http;
    http.onVerb(QStringLiteral("PROPFIND"), QStringLiteral("AllodsAddonBackups/"), 401);
    WebDavStorage nc(http, nextcloud());
    const auto r = QCoro::waitFor(nc.list());
    QVERIFY(!r.has_value());
    QCOMPARE(r.error().kind, Error::Kind::Auth);
}

QTEST_GUILESS_MAIN(TstRemote)
#include "tst_remote.moc"

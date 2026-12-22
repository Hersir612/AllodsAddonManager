// SPDX-License-Identifier: GPL-3.0-or-later
#include "FakeHttpClient.h"

#include "core/TokenStore.h"
#include "core/Types.h"
#include "core/update/UpdateChecker.h"
#include "core/update/UpdateLauncher.h"
#include "core/update/UpdatePackage.h"

#include "providers/GitLabProvider.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

using namespace aam;

namespace {

AssetInfo asset(const QString &name, const QString &url)
{
    AssetInfo a;
    a.name = name;
    a.url = QUrl(url);
    return a;
}

// The generic-package-registry URL GitLab hands out for a release asset.
QString registryUrl(const QString &file)
{
    return QStringLiteral("https://gitlab.timurlyashev.su/api/v4/projects/31/packages/"
                          "generic/allods-addon-manager/0.9.9/")
        + file;
}

} // namespace

// Verifies the signed-package format: a round trip recovers the exact contents,
// and any tampering (payload bytes, signature, magic, wrong key) is rejected —
// the whole security premise of the self-updater. Plus the asset-selection rules,
// which decide whether a shipped client can find its update at all.
namespace {

// CommandLineToArgvW's rules for everything after the program name:
// 2n backslashes + quote → n backslashes, toggles quoting; 2n+1 backslashes +
// quote → n backslashes and a literal quote; other backslashes are literal;
// unquoted whitespace separates arguments.
// The byte with every bit inverted, computed unsigned.
char flipped(char byte)
{
    return static_cast<char>(static_cast<unsigned char>(~static_cast<unsigned>(static_cast<unsigned char>(byte))));
}

QStringList parseWindowsCommandLine(const QString &line)
{
    QStringList out;
    QString cur;
    bool inQuotes = false;
    bool have = false;
    qsizetype i = 0;
    while (i < line.size()) {
        const QChar c = line.at(i);
        if (c == u'\\') {
            qsizetype n = 0;
            while (i < line.size() && line.at(i) == u'\\') {
                ++n;
                ++i;
            }
            if (i < line.size() && line.at(i) == u'"') {
                cur += QString(n / 2, u'\\');
                if (n % 2 == 1) {
                    cur += u'"';
                    ++i;
                }
            } else {
                cur += QString(n, u'\\');
            }
            have = true;
            continue;
        }
        if (c == u'"') {
            inQuotes = !inQuotes;
            have = true;
        } else if (!inQuotes && (c == u' ' || c == u'\t')) {
            if (have)
                out << cur;
            cur.clear();
            have = false;
        } else {
            cur += c;
            have = true;
        }
        ++i;
    }
    if (have)
        out << cur;
    return out;
}

} // namespace

class TestUpdate : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_temp;
    QByteArray m_priv;
    UpdatePackage::PublicKey m_pub{};

    static UpdateContents sample()
    {
        UpdateContents c;
        c.appVersion = QStringLiteral("1.2.3");
        c.files.push_back({.path = QStringLiteral("allods-addon-manager.exe"), .data = QByteArray("MZ\x00\x01binary", 10)});
        c.files.push_back({.path = QStringLiteral("imageformats/qico.dll"), .data = QByteArray(4096, 'x')});
        c.files.push_back({.path = QStringLiteral("README.txt"), .data = QByteArray("hello мир", 12)});
        return c;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_temp.isValid());
        QStandardPaths::setTestModeEnabled(true);
        QCoreApplication::setApplicationName(QDir(m_temp.path()).dirName());
        const auto pair = UpdatePackage::generateKeypair();
        QVERIFY2(pair.has_value(), pair ? "" : qPrintable(pair.error().message));
        m_priv = pair->privatePem;
        m_pub = pair->publicKey;
        QVERIFY(m_priv.contains("PRIVATE KEY"));
    }

    void reenableAutoUpdate()
    {
        const QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto format = QSettings::defaultFormat();
        const auto org = QCoreApplication::organizationName();
        const auto reset = qScopeGuard([&] {
            QSettings::setDefaultFormat(format);
            QCoreApplication::setOrganizationName(org);
        });
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tmp.path());
        QCoreApplication::setOrganizationName(QStringLiteral("AamUpdateTests"));

        FakeHttpClient http;
        TokenStore tokens(TokenStore::Backing::Memory);
        GitLabProvider provider(http, tokens);
        UpdateChecker updater(http, provider, QStringLiteral("gitlab:h/18"), QStringLiteral("1.0.0"));
        updater.setAutoUpdateEnabled(true);
        const auto *timer = updater.findChild<QTimer *>();
        QVERIFY(timer);
        const auto path = QStringLiteral("releases/permalink/latest");
        http.on(path, 200, R"({"tag_name":"v1.0.0"})");
        for (const auto state : {UpdateChecker::State::UpToDate, UpdateChecker::State::Failed}) {
            updater.checkNow();
            QTRY_COMPARE(updater.state(), state);
            QVERIFY(timer->isActive());
            updater.setAutoUpdateEnabled(false);
            QVERIFY(!timer->isActive());
            updater.setAutoUpdateEnabled(true);
            QVERIFY(timer->isActive());
            http.failOn(path);
        }
    }

    void fallback_data()
    {
        QTest::addColumn<int>("primaryStatus");
        QTest::addColumn<QByteArray>("primaryRelease");
        QTest::addColumn<int>("downloadStatus");
        QTest::addColumn<bool>("cancel");
        QTest::addColumn<UpdateChecker::State>("expected");
        QTest::addColumn<bool>("usesMirror");

        using State = UpdateChecker::State;
        const QByteArray current = R"({"tag_name":"v1.0.0"})";
        const QByteArray newer = R"({"tag_name":"v1.1.0"})";
        const QByteArray available = R"({"tag_name":"v1.1.0","assets":{"links":[{"url":)"
            R"("https://gitlab.timurlyashev.su/api/v4/projects/31/packages/generic/allods-addon-manager/1.1.0/allods-addon-manager-1.1.0-windows-x64.aamupd"}]}})";
        QTest::newRow("primary") << 200 << current << 200 << false << State::UpToDate << false;
        QTest::newRow("offline") << 503 << QByteArray{} << 200 << false << State::UpToDate << true;
        QTest::newRow("invalid") << 200 << QByteArray("bad") << 200 << false << State::UpToDate << true;
        QTest::newRow("missing-package") << 200 << newer << 200 << false << State::Failed << true;
        QTest::newRow("stale-mirror") << 200 << available << 503 << false << State::Failed << true;
        QTest::newRow("bad-signature") << 200 << available << 200 << false << State::Failed << false;
        QTest::newRow("cancel") << 200 << available << 200 << true << State::Idle << false;
    }

    void fallback()
    {
        QFETCH(int, primaryStatus);
        QFETCH(QByteArray, primaryRelease);
        QFETCH(int, downloadStatus);
        QFETCH(bool, cancel);
        QFETCH(UpdateChecker::State, expected);
        QFETCH(bool, usesMirror);
        FakeHttpClient http;
        TokenStore tokens(TokenStore::Backing::Memory);
        GitLabProvider provider(http, tokens);
        UpdateChecker updater(http, provider, QStringLiteral("gitlab:h/31"), QStringLiteral("1.0.0"));
        http.on(QStringLiteral("permalink/latest"), primaryStatus, primaryRelease);
        http.on(QStringLiteral(".aamupd"), downloadStatus, UpdatePackage::pack(sample(), m_priv).value());
        const QString mirror = QStringLiteral("https://api.github.com/repos/Hersir612/AllodsAddonManager/releases/latest");
        http.on(mirror, 200, R"({"tag_name":"v1.0.0"})");
        if (cancel)
            http.duringDownload = [&updater] { updater.cancel(); };
        updater.checkNow();
        QTRY_COMPARE(updater.state(), expected);
        QCOMPARE(http.requested.count(mirror), usesMirror ? 1 : 0);
        QVERIFY(!QFile::exists(QFileInfo(UpdateChecker::stagedDir()).dir().filePath(QStringLiteral("download.part"))));
    }

    // Optional end-to-end release gate with a real, production-signed package.
    void signedMirror()
    {
        const auto path = qEnvironmentVariable("AAM_TEST_SIGNED_PACKAGE");
        if (path.isEmpty())
            QSKIP("Set AAM_TEST_SIGNED_PACKAGE to exercise the shipped key");
        QFile package(path);
        QVERIFY(package.open(QIODevice::ReadOnly));
        const auto bytes = package.readAll();
        const auto verified = UpdatePackage::verifyAndUnpack(bytes);
        QVERIFY(verified);
        const auto dir = UpdateChecker::stagedDir();
        QVERIFY(!QDir(dir).exists());
        const auto cleanup = qScopeGuard([&dir] { QDir(dir).removeRecursively(); });
        const auto version = verified->appVersion.toUtf8();
        for (const auto &tag : {QByteArray("9.9.9"), version}) {
            FakeHttpClient http;
            TokenStore tokens(TokenStore::Backing::Memory);
            GitLabProvider provider(http, tokens);
            UpdateChecker updater(http, provider, QStringLiteral("gitlab:h/31"), QStringLiteral("0.0.1"));
            const auto primary = "https://gitlab.timurlyashev.su/api/v4/projects/31/packages/generic/"
                "allods-addon-manager/" + tag + "/allods-addon-manager-" + tag + "-windows-x64.aamupd";
            http.on(QStringLiteral("permalink/latest"), 200, R"({"tag_name":"v)" + tag
                    + R"(","assets":{"links":[{"url":")" + primary + R"("}]}})");
            http.failOn(QString::fromUtf8(primary));
            const auto url = "https://github.com/Hersir612/AllodsAddonManager/releases/download/v" + tag
                + "/allods-addon-manager-" + tag + "-windows-x64.aamupd";
            http.on(QStringLiteral("api.github.com"), 200, R"({"tag_name":"v)" + tag
                    + R"(","assets":[{"browser_download_url":")" + url + R"("}]})");
            http.on(QString::fromUtf8(url), 200, bytes);
            updater.checkNow();
            QTRY_COMPARE(updater.state(), tag == version ? UpdateChecker::State::ReadyToApply
                                                        : UpdateChecker::State::Failed);
            QCOMPARE(http.requested.size(), 4);
            QCOMPARE(updater.hasStagedUpdate(), tag == version);
        }
    }

    void roundTrip()
    {
        const auto pkg = UpdatePackage::pack(sample(), m_priv);
        QVERIFY2(pkg.has_value(), pkg ? "" : qPrintable(pkg.error().message));

        const auto out = UpdatePackage::verifyAndUnpack(*pkg, m_pub);
        QVERIFY2(out.has_value(), out ? "" : qPrintable(out.error().message));
        QCOMPARE(out->appVersion, QStringLiteral("1.2.3"));
        QCOMPARE(out->files.size(), 3);
        QCOMPARE(out->files[0].path, QStringLiteral("allods-addon-manager.exe"));
        QCOMPARE(out->files[0].data, QByteArray("MZ\x00\x01binary", 10));
        QCOMPARE(out->files[1].data.size(), 4096);
        QCOMPARE(out->files[2].data, QByteArray("hello мир", 12));
    }

    void rejectsTamperedPayload()
    {
        auto pkg = UpdatePackage::pack(sample(), m_priv).value();
        pkg[pkg.size() - 1] = flipped(pkg.at(pkg.size() - 1)); // flip a compressed-payload byte
        const auto out = UpdatePackage::verifyAndUnpack(pkg, m_pub);
        QVERIFY(!out.has_value());
        QCOMPARE(out.error().kind, Error::Kind::Integrity);
    }

    void rejectsTamperedSignature()
    {
        auto pkg = UpdatePackage::pack(sample(), m_priv).value();
        pkg[10] = flipped(pkg.at(10)); // a byte inside the 64-byte signature
        const auto out = UpdatePackage::verifyAndUnpack(pkg, m_pub);
        QVERIFY(!out.has_value());
        QCOMPARE(out.error().kind, Error::Kind::Integrity);
    }

    void rejectsWrongKey()
    {
        const auto pkg = UpdatePackage::pack(sample(), m_priv).value();
        const auto other = UpdatePackage::generateKeypair();
        QVERIFY(other.has_value());
        const auto out = UpdatePackage::verifyAndUnpack(pkg, other->publicKey);
        QVERIFY(!out.has_value());
        QCOMPARE(out.error().kind, Error::Kind::Integrity);
    }

    void rejectsBadMagic()
    {
        auto pkg = UpdatePackage::pack(sample(), m_priv).value();
        pkg[0] = 'X';
        const auto out = UpdatePackage::verifyAndUnpack(pkg, m_pub);
        QVERIFY(!out.has_value());
        QCOMPARE(out.error().kind, Error::Kind::Parse);
    }

    void rejectsTruncated()
    {
        const auto pkg = UpdatePackage::pack(sample(), m_priv).value();
        const auto out = UpdatePackage::verifyAndUnpack(pkg.left(40), m_pub);
        QVERIFY(!out.has_value());
    }

    // A GitLab asset "name" is the link's display LABEL, not the filename — it can
    // be renamed in the web UI at any time. Selection must key off the URL, or a
    // rename silently strands every already-shipped client on its old version.
    void picksPackageByUrlNotLabel()
    {
        ReleaseInfo rel;
        rel.version = QStringLiteral("v0.9.9");
        rel.assets.push_back(asset(QStringLiteral("Установщик"),
                                   registryUrl(QStringLiteral("aam-0.9.9-setup.exe"))));
        rel.assets.push_back(
            asset(QStringLiteral("Пакет автообновления"),
                  registryUrl(QStringLiteral("aam-0.9.9-windows-x64.aamupd"))));

        const auto a = UpdateChecker::pickPackage(rel);
        QVERIFY(a.has_value());
        QCOMPARE(a->name, QStringLiteral("Пакет автообновления"));
    }

    // The win/x64 preference must come from the same probe: with labels renamed,
    // the platform tag only survives in the URL.
    void prefersWindowsAssetByUrl()
    {
        ReleaseInfo rel;
        rel.assets.push_back(asset(QStringLiteral("Обновление (Linux)"),
                                   registryUrl(QStringLiteral("aam-0.9.9-linux.aamupd"))));
        rel.assets.push_back(asset(QStringLiteral("Обновление"),
                                   registryUrl(QStringLiteral("aam-0.9.9-windows-x64.aamupd"))));

        const auto a = UpdateChecker::pickPackage(rel);
        QVERIFY(a.has_value());
        QVERIFY(a->url.toString().contains(QStringLiteral("windows-x64")));
    }

    // "darwin" contains "win", and a Linux build is x64 too: neither makes a
    // package the Windows one. Listed first, they used to be picked.
    void otherPlatformsAreNotMistakenForWindows()
    {
        ReleaseInfo rel;
        rel.assets.push_back(asset(QStringLiteral("mac"), registryUrl(QStringLiteral("aam-0.9.9-darwin.aamupd"))));
        rel.assets.push_back(asset(QStringLiteral("linux"), registryUrl(QStringLiteral("aam-0.9.9-linux-x64.aamupd"))));
        rel.assets.push_back(asset(QStringLiteral("pc"), registryUrl(QStringLiteral("aam-0.9.9-windows-x64.aamupd"))));

        const auto a = UpdateChecker::pickPackage(rel);
        QVERIFY(a.has_value());
        QVERIFY2(a->url.toString().contains(QStringLiteral("windows-x64")), qPrintable(a->url.toString()));
    }

    // A package staged from a signed update still names its own files; one that
    // names a path outside the staging directory is not unpacked at all.
    void packageWithUnsafePathIsRejected_data()
    {
        QTest::addColumn<QString>("path");
        QTest::newRow("parent") << QStringLiteral("../evil.dll");
        QTest::newRow("inner-parent") << QStringLiteral("plugins/../../evil.dll");
        QTest::newRow("absolute") << QStringLiteral("/etc/evil");
        QTest::newRow("drive") << QStringLiteral("C:/evil.dll");
        QTest::newRow("backslash") << QStringLiteral("..\\evil.dll");
        QTest::newRow("empty") << QString();
    }
    void packageWithUnsafePathIsRejected()
    {
        QFETCH(QString, path);

        const auto pair = UpdatePackage::generateKeypair();
        QVERIFY(pair.has_value());
        const QByteArray &priv = pair->privatePem;
        const UpdatePackage::PublicKey &pub = pair->publicKey;
        UpdateContents c;
        c.appVersion = QStringLiteral("9.9.9");
        c.files.push_back({.path = QStringLiteral("app.exe"), .data = "bytes"});
        c.files.push_back({.path = path, .data = "evil"});
        const auto pkg = UpdatePackage::pack(c, priv);
        QVERIFY(pkg.has_value());

        const auto out = UpdatePackage::verifyAndUnpack(*pkg, pub);
        QVERIFY(!out.has_value());
        QCOMPARE(out.error().kind, Error::Kind::Parse);
    }

    // The helper's command line is parsed by CommandLineToArgvW; whatever we pass
    // must come out the other side unchanged. The parser below is that function's
    // documented algorithm, so the test is a round trip.
    void windowsArgumentQuotingRoundTrips_data()
    {
        QTest::addColumn<QString>("arg");
        QTest::newRow("plain") << QStringLiteral("--apply");
        QTest::newRow("path") << QStringLiteral("C:\\Games\\Allods");
        QTest::newRow("spaces") << QStringLiteral("C:\\Program Files\\Allods Addon Manager");
        // An install at a drive root, or any path the user typed with a trailing
        // separator: "D:\Games\" used to end in an escaped quote.
        QTest::newRow("trailing-backslash") << QStringLiteral("D:\\My Games\\");
        QTest::newRow("drive-root") << QStringLiteral("D:\\");
        QTest::newRow("two-trailing") << QStringLiteral("D:\\a b\\\\");
        QTest::newRow("quote") << QStringLiteral("1.0 \"beta\"");
        QTest::newRow("backslash-quote") << QStringLiteral("a\\\"b c");
        QTest::newRow("empty") << QString();
        QTest::newRow("tab") << QStringLiteral("a\tb");
        QTest::newRow("cyrillic") << QString::fromUtf8("D:\\Игры\\Аллоды Онлайн\\");
    }
    void windowsArgumentQuotingRoundTrips()
    {
        QFETCH(QString, arg);

        // Sandwiched between two other arguments, as on the real command line.
        const QString line = QStringLiteral("helper.exe --src ") + quoteWindowsArgument(arg)
            + QStringLiteral(" --dst after");
        const QStringList parsed = parseWindowsCommandLine(line);
        QCOMPARE(parsed, QStringList({QStringLiteral("helper.exe"), QStringLiteral("--src"), arg,
                                      QStringLiteral("--dst"), QStringLiteral("after")}));
    }

    // Still works when the label IS the filename (GitHub, and GitLab by default).
    void picksPackageByPlainName()
    {
        ReleaseInfo rel;
        rel.assets.push_back(asset(QStringLiteral("aam-0.9.9-setup.exe"), QString()));
        rel.assets.push_back(asset(QStringLiteral("aam-0.9.9-windows-x64.aamupd"), QString()));

        const auto a = UpdateChecker::pickPackage(rel);
        QVERIFY(a.has_value());
        QCOMPARE(a->name, QStringLiteral("aam-0.9.9-windows-x64.aamupd"));
    }

    // A release with no update package must report "none" — never fall back to
    // handing the installer to the updater.
    void noPackageWhenAbsent()
    {
        ReleaseInfo rel;
        rel.assets.push_back(asset(QStringLiteral("Установщик"),
                                   registryUrl(QStringLiteral("aam-0.9.9-setup.exe"))));
        QVERIFY(!UpdateChecker::pickPackage(rel).has_value());
    }

    // Same failure mode one layer over: addon installs pick their archive the same
    // way, so a renamed GitLab link must not send us to assets.first().
    void picksAddonArchiveByUrl()
    {
        ReleaseInfo rel;
        rel.assets.push_back(asset(QStringLiteral("Скриншот"),
                                   QStringLiteral("https://host/uploads/preview.png")));
        rel.assets.push_back(asset(QStringLiteral("Архив аддона"),
                                   QStringLiteral("https://host/files/ModernUI-1.0.zip")));

        const auto a = rel.pickArchive();
        QVERIFY(a.has_value());
        QCOMPARE(a->name, QStringLiteral("Архив аддона"));
    }

    // The CP1251 preference must survive the URL-based match too: the plain UTF-8
    // archive wins even when both labels are renamed.
    void prefersUtf8ArchiveOverCp1251ByUrl()
    {
        ReleaseInfo rel;
        rel.assets.push_back(asset(QStringLiteral("Архив (windows-1251)"),
                                   QStringLiteral("https://host/files/ModernUI-cp1251.zip")));
        rel.assets.push_back(asset(QStringLiteral("Архив"),
                                   QStringLiteral("https://host/files/ModernUI.zip")));

        const auto a = rel.pickArchive();
        QVERIFY(a.has_value());
        QCOMPARE(a->url.path(), QStringLiteral("/files/ModernUI.zip"));
    }
};

QTEST_GUILESS_MAIN(TestUpdate)
#include "tst_update.moc"

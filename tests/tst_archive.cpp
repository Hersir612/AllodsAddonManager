// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/ArchiveService.h"
#include "core/Deployment.h"

#include "TestZip.h"

#include <QFileInfo>
#include <QTemporaryDir>
#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

namespace {
constexpr QLatin1StringView kManifest("AddonDesc.(UIAddon).xdb");
} // namespace

using aam::test::makeZip;
using aam::test::manifest;

class TstArchive : public QObject {
    Q_OBJECT
private slots:
    void layouts_data();
    void layouts();
    void wrapperFolderNameIsNotExplicit();
    void bundle();
    void noManifestErrors();
    void extractStripsPrefix();
    void extractCancels();
    void unsafeManifestNameRejected_data();
    void unsafeManifestNameRejected();
    void duplicateNamesRejected();
    void manifestNameNeedsPathSeparator();
    void oversizedManifestRejected();
    void extractRefusesUnsafeEntryPaths_data();
    void extractRefusesUnsafeEntryPaths();
    void deploymentManifestEmptyExcludeAllowed();
};

void TstArchive::layouts_data()
{
    QTest::addColumn<QString>("manifestPath");
    QTest::addColumn<QString>("expectedPrefix");
    QTest::addColumn<QString>("expectedName");

    QTest::newRow("alloder") << u"Mods/Addons/Foo/"_s + QString(kManifest) << "Mods/Addons/Foo/" << "Foo";
    QTest::newRow("gitlab") << u"Bar/"_s + QString(kManifest) << "Bar/" << "Bar";
    QTest::newRow("github") << u"repo-sha/src/Baz/"_s + QString(kManifest) << "repo-sha/src/Baz/" << "Baz";
}

void TstArchive::layouts()
{
    QFETCH(QString, manifestPath);
    QFETCH(QString, expectedPrefix);
    QFETCH(QString, expectedName);

    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("a.zip"));
    QVERIFY(makeZip(zip, {{manifestPath, manifest(expectedName)}}));

    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(roots.has_value());
    QCOMPARE(int(roots->size()), 1);
    QCOMPARE(roots->at(0).archivePrefix, expectedPrefix);
    QCOMPARE(roots->at(0).name.toString(), expectedName);
    QVERIFY(roots->at(0).hasExplicitName);
}

void TstArchive::wrapperFolderNameIsNotExplicit()
{
    // A manifest without <Name> gets its name from the wrapper folder; a branch
    // install must not deploy under that guess (hasExplicitName tells it apart).
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("w.zip"));
    QVERIFY(makeZip(zip, {{u"project-01234567/"_s + kManifest, QByteArray("<UIAddon><Version>1</Version></UIAddon>")}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(roots.has_value());
    QCOMPARE(int(roots->size()), 1);
    QCOMPARE(roots->at(0).name.toString(), QStringLiteral("project-01234567"));
    QVERIFY(!roots->at(0).hasExplicitName);
}

void TstArchive::bundle()
{
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("b.zip"));
    QVERIFY(makeZip(zip, {{u"A/"_s + kManifest, manifest(u"A"_s)},
                          {u"B/"_s + kManifest, manifest(u"B"_s)}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(roots.has_value());
    QCOMPARE(int(roots->size()), 2);
}

void TstArchive::noManifestErrors()
{
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("c.zip"));
    QVERIFY(makeZip(zip, {{QStringLiteral("Foo/readme.txt"), "hi"}}));
    QVERIFY(!ArchiveService::inspect(zip).has_value());
}

void TstArchive::extractStripsPrefix()
{
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("d.zip"));
    QVERIFY(makeZip(zip, {{u"Mods/Addons/Foo/"_s + kManifest, manifest(u"Foo"_s)},
                          {QStringLiteral("Mods/Addons/Foo/Scripts/x.lua"), "-- lua"}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(roots.has_value());

    const QString dest = tmp.filePath(QStringLiteral("Foo"));
    QVERIFY(ArchiveService::extractSubtree(zip, roots->at(0), dest).has_value());
    QVERIFY(QFileInfo::exists(dest + u"/"_s + kManifest));
    QVERIFY(QFileInfo::exists(dest + QStringLiteral("/Scripts/x.lua")));
    QVERIFY(!QFileInfo::exists(dest + QStringLiteral("/Mods"))); // prefix stripped
}

void TstArchive::extractCancels()
{
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("e.zip"));
    QVERIFY(makeZip(zip, {{u"Foo/"_s + kManifest, manifest(u"Foo"_s)},
                          {QStringLiteral("Foo/a.lua"), "--"},
                          {QStringLiteral("Foo/b.lua"), "--"},
                          {QStringLiteral("Foo/c.lua"), "--"}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(roots.has_value());

    // A progress callback returning false (as the worker does on QFuture::cancel)
    // must abort extraction with Error::cancelled.
    const auto e = ArchiveService::extractSubtree(zip, roots->at(0), tmp.filePath(QStringLiteral("Foo")),
                                                  [](qint64) { return false; });
    QVERIFY(!e.has_value());
    QCOMPARE(e.error().kind, aam::Error::Kind::Cancelled);
}

void TstArchive::unsafeManifestNameRejected_data()
{
    QTest::addColumn<QString>("name");

    // <Name> is attacker-controlled text from a downloaded archive and becomes a
    // folder under <Addons>; none of these may ever reach a path.
    QTest::newRow("parent") << QStringLiteral("../Configs");
    QTest::newRow("dotdot") << QStringLiteral("..");
    QTest::newRow("nested") << QStringLiteral("Foo/Bar");
    QTest::newRow("backslash") << QStringLiteral("Foo\\Bar");
    QTest::newRow("drive") << QStringLiteral("C:Foo");
    QTest::newRow("hidden") << QStringLiteral(".staging");
    QTest::newRow("reserved") << QStringLiteral("NUL");
    QTest::newRow("trailing-dot") << QStringLiteral("Foo.");
}

void TstArchive::unsafeManifestNameRejected()
{
    QFETCH(QString, name);

    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("u.zip"));
    QVERIFY(makeZip(zip, {{QStringLiteral("Foo/") + QLatin1String(kManifest), manifest(name)}}));

    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(!roots.has_value());
    QCOMPARE(roots.error().kind, aam::Error::Kind::Parse);
}

void TstArchive::duplicateNamesRejected()
{
    // Two addons that would land in the same folder (Windows folds case) cannot
    // both be installed; staging them under one name used to interleave them.
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("dup.zip"));
    QVERIFY(makeZip(zip, {{QStringLiteral("a/") + QLatin1String(kManifest), manifest(QStringLiteral("Foo"))},
                          {QStringLiteral("b/") + QLatin1String(kManifest), manifest(QStringLiteral("foo"))}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(!roots.has_value());
    QCOMPARE(roots.error().kind, aam::Error::Kind::Parse);
}

void TstArchive::manifestNameNeedsPathSeparator()
{
    // "xAddonDesc.(UIAddon).xdb" merely ends like a manifest. Treating it as one
    // gave the prefix "Foo/x", which then also claimed "Foo/xyz/…".
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("s.zip"));
    QVERIFY(makeZip(zip, {{QStringLiteral("Foo/x") + QLatin1String(kManifest), manifest(QStringLiteral("Foo"))}}));
    QVERIFY(!ArchiveService::inspect(zip).has_value());
}

void TstArchive::oversizedManifestRejected()
{
    // The manifest is read into memory before anything is known about the archive.
    QByteArray big = "<UIAddon><Name>Foo</Name><!--";
    big.append(QByteArray(qsizetype{2} * 1024 * 1024, 'x'));
    big.append("--></UIAddon>");
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("big.zip"));
    QVERIFY(makeZip(zip, {{QStringLiteral("Foo/") + QLatin1String(kManifest), big}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(!roots.has_value());
    QCOMPARE(roots.error().kind, aam::Error::Kind::Parse);
}

void TstArchive::extractRefusesUnsafeEntryPaths_data()
{
    QTest::addColumn<QString>("entry");
    QTest::newRow("parent") << QStringLiteral("Foo/../../evil.txt");
    QTest::newRow("trailing-parent") << QStringLiteral("Foo/sub/..");
    QTest::newRow("stream") << QStringLiteral("Foo/a.lua:hidden");
    QTest::newRow("device") << QStringLiteral("Foo/Scripts/NUL.lua");
}

void TstArchive::extractRefusesUnsafeEntryPaths()
{
    QFETCH(QString, entry);

    // An archive that carries a path it has no business carrying is refused as a
    // whole; quietly skipping the entry would install an addon someone tampered with.
    const QTemporaryDir tmp;
    const QString zip = tmp.filePath(QStringLiteral("t.zip"));
    QVERIFY(makeZip(zip, {{QStringLiteral("Foo/") + QLatin1String(kManifest), manifest(QStringLiteral("Foo"))},
                          {entry, "x"}}));
    const auto roots = ArchiveService::inspect(zip);
    QVERIFY(roots.has_value());
    const auto e = ArchiveService::extractSubtree(zip, roots->at(0), tmp.filePath(QStringLiteral("out/Foo")));
    QVERIFY(!e.has_value());
    QCOMPARE(e.error().kind, aam::Error::Kind::Parse);
    QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("evil.txt"))));
}

void TstArchive::deploymentManifestEmptyExcludeAllowed()
{
    const auto emptyExclude = DeploymentManifest::parse(
        R"({"schemaVersion":1,"name":"Foo","addonDir":".","include":["Scripts","AddonDesc.(UIAddon).xdb"],"exclude":[]})");
    QVERIFY(emptyExclude.has_value());
    QCOMPARE(emptyExclude->include, QStringList({u"Scripts"_s, u"AddonDesc.(UIAddon).xdb"_s}));
    QVERIFY(emptyExclude->exclude.isEmpty());

    const auto omittedExclude = DeploymentManifest::parse(
        R"({"schemaVersion":1,"name":"Foo","addonDir":".","include":["Scripts","AddonDesc.(UIAddon).xdb"]})");
    QVERIFY(omittedExclude.has_value());
    QVERIFY(omittedExclude->exclude.isEmpty());

    const auto omittedBoth = DeploymentManifest::parse(
        R"({"schemaVersion":1,"name":"Foo","addonDir":".","exclude":[]})");
    QVERIFY(omittedBoth.has_value());
    QVERIFY(omittedBoth->include.isEmpty());
    QVERIFY(omittedBoth->exclude.isEmpty());

    QVERIFY(!DeploymentManifest::parse(
        R"({"schemaVersion":1,"name":"Foo","addonDir":".","include":[],"exclude":[]})"));
    QVERIFY(!DeploymentManifest::parse(
        R"({"schemaVersion":1,"name":"Foo","addonDir":".","exclude":[],
             "dependencies":[{"project":"group/lib","commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                              "destination":"Scripts/Lib","files":[]}]})"));
}

QTEST_GUILESS_MAIN(TstArchive)
#include "tst_archive.moc"

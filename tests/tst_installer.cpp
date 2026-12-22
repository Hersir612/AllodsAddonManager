// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Database.h"
#include "core/Installer.h"
#include "core/Transcoder.h"

#include "FakeHttpClient.h"
#include "TestZip.h"

#include <QDir>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QtTest>

#include <QCoro/QCoroTask>

#include <algorithm>
#include <stop_token>

using namespace aam;
using aam::test::kManifestFile;
using aam::test::makeZip;
using aam::test::manifest;

namespace {

// One addons root + provenance DB in a scratch directory.
struct Sandbox {
    QTemporaryDir tmp;
    QString addons = tmp.filePath(QStringLiteral("Addons"));
    Database db;
    FakeHttpClient http;
    Installer installer{http, db};
    int servedCount = 0;

    [[nodiscard]] bool init()
    {
        return tmp.isValid() && QDir().mkpath(addons) && db.open(tmp.filePath(QStringLiteral("a.db")));
    }

    // A request for a release whose single asset is `zipEntries`, served by the
    // fake client; `assetName` is the (attacker-controllable) asset label.
    [[nodiscard]] InstallRequest request(const QString &assetName,
                                         const QList<std::pair<QString, QByteArray>> &zipEntries)
    {
        const QString zip = tmp.filePath(QStringLiteral("served.zip"));
        QFile f(zip);
        const QString url = QStringLiteral("https://example.test/dl/addon.zip?n=%1").arg(servedCount++);
        if (makeZip(zip, zipEntries) && f.open(QIODevice::ReadOnly))
            http.on(url, 200, f.readAll());

        InstallRequest req;
        req.ref.type = SourceType::GitHub;
        req.release.version = QStringLiteral("2.0");
        req.release.assets = {{.name = assetName, .url = QUrl(url), .size = 0}};
        req.addonsRoot = addons;
        req.buildDownload = [](const SourceRef &, const AssetInfo &a) {
            HttpRequest r;
            r.url = a.url;
            return r;
        };
        return req;
    }

    [[nodiscard]] QStringList leftovers() const
    {
        return QDir(addons + QStringLiteral("/.staging"))
            .entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
    }

    [[nodiscard]] QByteArray read(const QString &relPath) const
    {
        QFile f(addons + QLatin1Char('/') + relPath);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<unreadable>");
    }

    [[nodiscard]] bool addAddonOnDisk(const QString &folder, const QString &name) const
    {
        const QString dir = addons + QLatin1Char('/') + folder;
        if (!QDir().mkpath(dir))
            return false;
        QFile f(dir + QLatin1Char('/') + QLatin1String(kManifestFile));
        QFile marker(dir + QStringLiteral("/marker.txt"));
        return f.open(QIODevice::WriteOnly) && f.write(manifest(name)) > 0
            && marker.open(QIODevice::WriteOnly) && marker.write("old") > 0;
    }
};

} // namespace

class TstInstaller : public QObject {
    Q_OBJECT
private slots:
    void uninstallDeletesTheScannedFolder();
    void uninstallOfMissingAddonOnlyForgetsIt();
    void installsAndRecordsProvenance();
    void branchAssembly();
    void branchInstallWithoutExplicitNameIsRejected();
    void targetedInstallUpdatesOnlyTheSelectedBundleAddon();
    void targetedInstallRefusesMismatchedArchive();
    void targetedInstallRefusesNearMatchName();
    void targetedInstallWritesIntoTheRowFolder();
    void targetedMissingRowUsesStoredFolder();
    void untargetedInstallRefusesAnotherRowsFolder();
    void trailingSlashRootNormalizesAndReusesRow();
    void brokenSourceRowStillOwnsItsFolder();
    void ownersQueryFailureBlocksInstall();
    void caseOnlyNameChangeUpdatesExistingRow();
    void targetedRowDoesNotFallIntoCaseTwinRow();
    void invalidConfiguration();
    void conflictingFolderBlocksEntireBundle();
    void bundleRestoresFilesAndProvenanceOnDatabaseError_data();
    void bundleRestoresFilesAndProvenanceOnDatabaseError();
    void assetNameIsNotAFileName_data();
    void assetNameIsNotAFileName();
    void cancelDuringExtractionIsReportedAsCancelled();
    void bundleInstallLeavesTheUsersOwnFoldersAlone();
    void downloadFailuresSayWhatTheUserCanDo_data();
    void downloadFailuresSayWhatTheUserCanDo();
    void addonCodeIsFetchedOverHttpsOnly_data();
    void addonCodeIsFetchedOverHttpsOnly();
    void transcodeRusLua();
    void installsPreferredEncoding();
    void progressIsReportedAsData();
};

namespace {
QList<std::pair<QString, QByteArray>> addonEntries(const QString &name)
{
    return {{name + QLatin1Char('/') + QLatin1String(kManifestFile), manifest(name)},
            {name + QStringLiteral("/marker.txt"), "new"},};
}
} // namespace

void TstInstaller::invalidConfiguration()
{
    for (const auto &bad : {"{}", "bad", R"({"schemaVersion":2,"name":"X","addonDir":"."})",
                            R"({"schemaVersion":1,"name":"X","addonDir":"../escape"})",
                            R"({"schemaVersion":1,"name":"X","addonDir":".","include":[]})",
                            R"({"schemaVersion":1,"name":"X","addonDir":".","generate":[{"file":"../x.txt","encoding":"utf8","content":""}]})",})
        QVERIFY(!DeploymentManifest::parse(bad));
}

void TstInstaller::branchAssembly()
{
    using namespace Qt::StringLiterals;
    Sandbox s;
    QVERIFY(s.init());
    const auto config = DeploymentManifest::parse(R"({
        "schemaVersion":1,"name":"Meter","addonDir":".","exclude":["**/tests"],
        "include":["Scripts","AddonDesc.(UIAddon).xdb"],
        "versionStamp":{"manifest":true,"lua":[{"file":"Scripts/Core.lua","assignment":"M.VERSION"}]},
        "dependencies":[{"project":"group/lib","commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "destination":"Scripts/Lib","files":["fw.lua"]}],
        "generate":[{"file":"Widgets/test.txt","encoding":"utf16le-bom","content":"Hi"}]
    })");
    QVERIFY(config);
    const auto xml = QByteArray("<UIAddon>\r\n<Name>Meter</Name>\r\n<Version>1</Version>"
                                "<userAddonInfo><version>1</version><apiVersion>1</apiVersion></userAddonInfo>"
                                "<ScriptFileRefs><Item href=\"Scripts/Lib/fw.lua\"/></ScriptFileRefs></UIAddon>");
    auto req = s.request(u"dev.zip"_s, {{u"repo/"_s + kManifestFile, xml},
        {u"repo/Scripts/Core.lua"_s,"M.VERSION = \"dev\"\n"}, {u"repo/README"_s,"docs"},
        {u"repo/Scripts/tests/test.lua"_s,"test"}, {u"repo/Scripts/tests/"_s + kManifestFile, xml},});
    req.ref.type = SourceType::GitLab;
    req.ref.host = u"example.test"_s;
    req.ref.projectId = u"group/meter"_s;
    req.ref.branch = u"main"_s;
    const auto lib = u"group/lib"_s;
    req.ref.dependencyBranches.insert(lib, u"dev"_s);
    req.release.version = u"dev 01234567"_s;
    auto &plan = req.release.deployment.emplace();
    plan.manifest = *config;
    plan.revision = QString(40, u'a');
    plan.dependencies.insert(lib, DependencyArchive{.revision = QString(40, u'c'),
                                                    .archive = QUrl(u"https://example.test/lib.zip"_s),});
    QVERIFY(s.addAddonOnDisk(u"Meter"_s, u"Meter"_s));
    QVERIFY(!QCoro::waitFor(s.installer.install(req)));
    QCOMPARE(s.read(u"Meter/marker.txt"_s), "old");
    QVERIFY(!s.db.get(u"Meter"_s));
    const auto path = s.tmp.filePath(u"lib.zip"_s);
    QVERIFY(makeZip(path, {{u"lib/fw.lua"_s,"module"}, {u"lib/probe/other.lua"_s,"probe"}}));
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    s.http.on(u"lib.zip"_s, 200, file.readAll());
    const auto result = QCoro::waitFor(s.installer.install(req));
    QVERIFY2(result, result ? "" : qPrintable(result.error().message));
    const auto stored = s.db.get(u"Meter"_s);
    QVERIFY(stored);
    QCOMPARE(stored->sourceRef, req.ref);
    QCOMPARE(stored->revision, plan.revision);
    const Revisions expected{{lib, QString(40, u'c')}};
    QCOMPARE(stored->revisions, expected);
    QCOMPARE(s.read(u"Meter/Scripts/Lib/fw.lua"_s), "module");
    QCOMPARE(s.read(u"Meter/Scripts/Core.lua"_s), "M.VERSION = \"dev 01234567\"\n");
    QCOMPARE(s.read(u"Meter/Widgets/test.txt"_s), QByteArray::fromHex("fffe48006900"));
    const auto desc = s.read(u"Meter/"_s + kManifestFile);
    QCOMPARE(desc.count("dev 01234567"), 2);
    QVERIFY(desc.contains("<apiVersion>1</apiVersion>"));
    QVERIFY(!QFileInfo::exists(s.addons + u"/Meter/README"_s));
    QVERIFY(!QFileInfo::exists(s.addons + u"/Meter/Scripts/tests/test.lua"_s));
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::branchInstallWithoutExplicitNameIsRejected()
{
    using namespace Qt::StringLiterals;
    // A branch archive whose manifest has no <Name>: the root's name is the
    // project-<sha> wrapper folder, which is not an addon identity. The install
    // must be refused before any dependency download or filesystem change.
    Sandbox s;
    QVERIFY(s.init());
    const QByteArray unnamed = QByteArray("<UIAddon><Version>1</Version></UIAddon>");
    auto req = s.request(u"dev.zip"_s, {{u"project-01234567/"_s + QLatin1String(kManifestFile), unnamed},
                                        {u"project-01234567/marker.txt"_s, "new"},});
    req.ref.type = SourceType::GitLab;
    req.ref.host = u"example.test"_s;
    req.ref.projectId = u"group/meter"_s;
    req.ref.branch = u"main"_s;
    auto &plan = req.release.deployment.emplace();
    plan.revision = QString(40, u'a');
    plan.dependencies.insert(u"group/lib"_s, DependencyArchive{.revision = QString(40, u'c'),
                                                               .archive = QUrl(u"https://example.test/lib.zip"_s),});

    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY(!out);
    QCOMPARE(out.error().kind, Error::Kind::Parse);
    QVERIFY(std::ranges::none_of(s.http.requested, [](const QString &url) { return url.contains(u"lib.zip"_s); }));
    QVERIFY(!QFileInfo::exists(s.addons + u"/project-01234567"_s));
    QVERIFY(s.db.all().isEmpty());
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::targetedInstallUpdatesOnlyTheSelectedBundleAddon()
{
    // Installing one row from a two-addon release bundle updates only that
    // addon: the sibling's folder and its DB row are left byte-identical.
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("A"), QStringLiteral("A")));
    QVERIFY(s.addAddonOnDisk(QStringLiteral("B"), QStringLiteral("B")));
    for (const QString &name : {QStringLiteral("A"), QStringLiteral("B")}) {
        InstalledAddon row;
        row.name = name;
        row.folderName = name;
        row.path = s.addons + QLatin1Char('/') + name;
        row.trackedVersion = QStringLiteral("1.0");
        row.sourceRef.type = SourceType::GitHub;
        QVERIFY(s.db.upsert(row));
    }

    auto entries = addonEntries(QStringLiteral("A"));
    entries.append(addonEntries(QStringLiteral("B")));
    auto req = s.request(QStringLiteral("bundle.zip"), entries);
    req.target = InstallTarget{.name = QStringLiteral("A"), .folder = std::nullopt};
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY2(out, out ? "" : qPrintable(out.error().message));
    QCOMPARE(int(out->installed.size()), 1);
    QCOMPARE(out->installed.front().name, QStringLiteral("A"));
    QCOMPARE(s.read(QStringLiteral("A/marker.txt")), QByteArray("new"));
    QCOMPARE(s.read(QStringLiteral("B/marker.txt")), QByteArray("old"));
    const auto a = s.db.get(QStringLiteral("A"));
    const auto b = s.db.get(QStringLiteral("B"));
    QVERIFY(a && b);
    QCOMPARE(a->trackedVersion, QStringLiteral("2.0"));
    QCOMPARE(b->trackedVersion, QStringLiteral("1.0"));
}

void TstInstaller::targetedInstallRefusesMismatchedArchive()
{
    // The archive holds only B but the row asked for A: refuse before any
    // write; both folders and both DB rows stay as they were.
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("A"), QStringLiteral("A")));
    QVERIFY(s.addAddonOnDisk(QStringLiteral("B"), QStringLiteral("B")));
    for (const QString &name : {QStringLiteral("A"), QStringLiteral("B")}) {
        InstalledAddon row;
        row.name = name;
        row.folderName = name;
        row.path = s.addons + QLatin1Char('/') + name;
        row.trackedVersion = QStringLiteral("1.0");
        row.sourceRef.type = SourceType::GitHub;
        QVERIFY(s.db.upsert(row));
    }

    auto req = s.request(QStringLiteral("b.zip"), addonEntries(QStringLiteral("B")));
    req.target = InstallTarget{.name = QStringLiteral("A"), .folder = std::nullopt};
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY(!out);
    QCOMPARE(out.error().kind, Error::Kind::Parse);
    QCOMPARE(s.read(QStringLiteral("A/marker.txt")), QByteArray("old"));
    QCOMPARE(s.read(QStringLiteral("B/marker.txt")), QByteArray("old"));
    const auto a = s.db.get(QStringLiteral("A"));
    const auto b = s.db.get(QStringLiteral("B"));
    QVERIFY(a && b);
    QCOMPARE(a->trackedVersion, QStringLiteral("1.0"));
    QCOMPARE(b->trackedVersion, QStringLiteral("1.0"));
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::targetedInstallWritesIntoTheRowFolder()
{
    // A hand-installed addon lives in "A-main" while its manifest (and the DB
    // row) say "A". A targeted install writes into A-main and updates the
    // existing row instead of creating a duplicate "A" folder.
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("A-main"), QStringLiteral("A")));
    InstalledAddon row;
    row.name = QStringLiteral("A");
    row.folderName = QStringLiteral("A-main");
    row.path = s.addons + QStringLiteral("/A-main");
    row.trackedVersion = QStringLiteral("1.0");
    row.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(row));

    auto req = s.request(QStringLiteral("a.zip"), addonEntries(QStringLiteral("A")));
    const auto folder = FolderName::parse(QStringLiteral("A-main"));
    QVERIFY(folder.has_value());
    req.target = InstallTarget{.name = QStringLiteral("A"), .folder = folder};
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY2(out, out ? "" : qPrintable(out.error().message));
    QCOMPARE(int(out->installed.size()), 1);
    QCOMPARE(s.read(QStringLiteral("A-main/marker.txt")), QByteArray("new"));
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/A")));
    const auto stored = s.db.get(QStringLiteral("A"));
    QVERIFY(stored);
    QCOMPARE(stored->folderName, QStringLiteral("A-main"));
    QCOMPARE(stored->path, s.addons + QStringLiteral("/A-main"));
    QCOMPARE(stored->trackedVersion, QStringLiteral("2.0"));
}

void TstInstaller::untargetedInstallRefusesAnotherRowsFolder()
{
    // A standalone branch/catalog choice with no resolved row (target unset)
    // must not land in a folder already recorded for a different addon name.
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("A"), QStringLiteral("Other")));
    InstalledAddon row;
    row.name = QStringLiteral("Other");
    row.folderName = QStringLiteral("A");
    row.path = s.addons + QStringLiteral("/A");
    row.trackedVersion = QStringLiteral("1.0");
    row.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(row));

    const auto out = QCoro::waitFor(
        s.installer.install(s.request(QStringLiteral("a.zip"), addonEntries(QStringLiteral("A")))));
    QVERIFY(!out);
    QCOMPARE(out.error().kind, Error::Kind::Io);
    QCOMPARE(s.read(QStringLiteral("A/marker.txt")), QByteArray("old"));
    const auto stored = s.db.get(QStringLiteral("Other"));
    QVERIFY(stored);
    QCOMPARE(stored->trackedVersion, QStringLiteral("1.0"));
    QVERIFY(!s.db.get(QStringLiteral("A")).has_value());
}

void TstInstaller::targetedInstallRefusesNearMatchName()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo_Bar"), QStringLiteral("Foo_Bar")));
    InstalledAddon row;
    row.name = QStringLiteral("Foo_Bar");
    row.folderName = QStringLiteral("Foo_Bar");
    row.path = s.addons + QStringLiteral("/Foo_Bar");
    row.trackedVersion = QStringLiteral("1.0");
    row.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(row));

    auto req = s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo Bar")));
    req.target = InstallTarget{.name = QStringLiteral("Foo_Bar"), .folder = std::nullopt};
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY(!out);
    QCOMPARE(out.error().kind, Error::Kind::Parse);
    QCOMPARE(s.read(QStringLiteral("Foo_Bar/marker.txt")), QByteArray("old"));
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/Foo Bar")));
    QCOMPARE(s.db.all().size(), 1);
    const auto stored = s.db.get(QStringLiteral("Foo_Bar"));
    QVERIFY(stored.has_value());
    QCOMPARE(stored->trackedVersion, QStringLiteral("1.0"));
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::targetedMissingRowUsesStoredFolder()
{
    Sandbox s;
    QVERIFY(s.init());
    InstalledAddon row;
    row.name = QStringLiteral("Foo");
    row.folderName = QStringLiteral("Foo-main");
    row.path = s.addons + QStringLiteral("/Foo-main");
    row.trackedVersion = QStringLiteral("1.0");
    row.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(row));

    auto req = s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo")));
    req.target = InstallTarget{.name = QStringLiteral("Foo"), .folder = std::nullopt};
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY2(out.has_value(), out ? "" : qPrintable(out.error().message));
    QCOMPARE(s.read(QStringLiteral("Foo-main/marker.txt")), QByteArray("new"));
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/Foo")));
    QCOMPARE(s.db.all().size(), 1);
    const auto stored = s.db.get(QStringLiteral("Foo"));
    QVERIFY(stored.has_value());
    QCOMPARE(stored->folderName, QStringLiteral("Foo-main"));
    QCOMPARE(stored->path, s.addons + QStringLiteral("/Foo-main"));
    QCOMPARE(stored->trackedVersion, QStringLiteral("2.0"));
}

void TstInstaller::trailingSlashRootNormalizesAndReusesRow()
{
    Sandbox s;
    QVERIFY(s.init());
    const auto first = QCoro::waitFor(
        s.installer.install(s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo")))));
    QVERIFY2(first.has_value(), first ? "" : qPrintable(first.error().message));
    QCOMPARE(s.db.all().size(), 1);

    auto req = s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo")));
    req.addonsRoot = s.addons + QLatin1Char('/');
    const auto again = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY2(again.has_value(), again ? "" : qPrintable(again.error().message));
    QCOMPARE(s.db.all().size(), 1);
    const auto row = s.db.get(QStringLiteral("Foo"));
    QVERIFY(row.has_value());
    QCOMPARE(row->path, s.addons + QStringLiteral("/Foo"));

    QVERIFY(s.addAddonOnDisk(QStringLiteral("Bar"), QStringLiteral("Other")));
    InstalledAddon other;
    other.name = QStringLiteral("Other");
    other.folderName = QStringLiteral("Bar");
    other.path = s.addons + QStringLiteral("/Bar");
    other.trackedVersion = QStringLiteral("1.0");
    other.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(other));

    auto conflict = s.request(QStringLiteral("bar.zip"), addonEntries(QStringLiteral("Bar")));
    conflict.addonsRoot = s.addons + QLatin1Char('/');
    const auto refused = QCoro::waitFor(s.installer.install(std::move(conflict)));
    QVERIFY(!refused.has_value());
    QCOMPARE(refused.error().kind, Error::Kind::Io);
    QCOMPARE(s.read(QStringLiteral("Bar/marker.txt")), QByteArray("old"));
    QCOMPARE(s.db.all().size(), 2);
}

void TstInstaller::brokenSourceRowStillOwnsItsFolder()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo"), QStringLiteral("Foo")));
    const QString ownedPath = s.addons + QStringLiteral("/Foo");
    const QString connName = QStringLiteral("installer-broken-source-test");
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
        raw.setDatabaseName(s.tmp.filePath(QStringLiteral("a.db")));
        QVERIFY(raw.open());
        {
            QSqlQuery q(raw);
            q.prepare(QStringLiteral(
                "INSERT INTO addons (name, folder_name, install_path, source_ref) VALUES (?, ?, ?, ?)"));
            q.addBindValue(QStringLiteral("BrokenOwner"));
            q.addBindValue(QStringLiteral("Foo"));
            q.addBindValue(ownedPath);
            q.addBindValue(QStringLiteral("not json"));
            QVERIFY(q.exec());
        }
        raw.close();
    }
    QSqlDatabase::removeDatabase(connName);

    QVERIFY(s.db.all().isEmpty());
    QVERIFY(!s.db.get(QStringLiteral("BrokenOwner")).has_value());
    const auto owners = s.db.installPathOwners();
    QVERIFY(owners.has_value());
    QCOMPARE(owners->size(), 1);
    QCOMPARE(owners->constFirst().second, ownedPath);

    const auto out = QCoro::waitFor(
        s.installer.install(s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo")))));
    QVERIFY(!out.has_value());
    QCOMPARE(out.error().kind, Error::Kind::Io);
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
    QVERIFY(!s.db.get(QStringLiteral("Foo")).has_value());
    const auto after = s.db.installPathOwners();
    QVERIFY(after.has_value());
    QCOMPARE(after->size(), 1);
}

void TstInstaller::ownersQueryFailureBlocksInstall()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo"), QStringLiteral("Foo")));
    const QString connName = QStringLiteral("installer-drop-addons-test");
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
        raw.setDatabaseName(s.tmp.filePath(QStringLiteral("a.db")));
        QVERIFY(raw.open());
        {
            QSqlQuery q(raw);
            QVERIFY(q.exec(QStringLiteral("DROP TABLE addons")));
        }
        raw.close();
    }
    QSqlDatabase::removeDatabase(connName);

    const auto out = QCoro::waitFor(
        s.installer.install(s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo")))));
    QVERIFY(!out.has_value());
    QCOMPARE(out.error().kind, Error::Kind::Io);
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
}

void TstInstaller::caseOnlyNameChangeUpdatesExistingRow()
{
    Sandbox s;
    QVERIFY(s.init());
    const auto first = QCoro::waitFor(
        s.installer.install(s.request(QStringLiteral("foo.zip"), addonEntries(QStringLiteral("Foo")))));
    QVERIFY2(first.has_value(), first ? "" : qPrintable(first.error().message));

    auto lowerEntries = addonEntries(QStringLiteral("foo"));
    lowerEntries.last().second = QByteArray("newer");
    auto req = s.request(QStringLiteral("foo-lower.zip"), lowerEntries);
    req.release.version = QStringLiteral("3.0");
    const auto second = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY2(second.has_value(), second ? "" : qPrintable(second.error().message));

#ifdef Q_OS_WIN
    QCOMPARE(s.db.all().size(), 1);
    const auto stored = s.db.get(QStringLiteral("Foo"));
    QVERIFY(stored.has_value());
    QCOMPARE(stored->name, QStringLiteral("Foo"));
    QCOMPARE(stored->trackedVersion, QStringLiteral("3.0"));
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("newer"));
#else
    QCOMPARE(s.db.all().size(), 2);
    const auto upper = s.db.get(QStringLiteral("Foo"));
    QVERIFY(upper.has_value());
    QCOMPARE(upper->trackedVersion, QStringLiteral("2.0"));
    const auto lower = s.db.get(QStringLiteral("foo"));
    QVERIFY(lower.has_value());
    QCOMPARE(lower->trackedVersion, QStringLiteral("3.0"));
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("new"));
    QCOMPARE(s.read(QStringLiteral("foo/marker.txt")), QByteArray("newer"));
#endif
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::targetedRowDoesNotFallIntoCaseTwinRow()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo"), QStringLiteral("Foo")));
    QVERIFY(s.addAddonOnDisk(QStringLiteral("foo-main"), QStringLiteral("foo")));

    InstalledAddon upper;
    upper.name = QStringLiteral("Foo");
    upper.folderName = QStringLiteral("Foo");
    upper.path = s.addons + QStringLiteral("/Foo");
    upper.trackedVersion = QStringLiteral("1.0");
    upper.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(upper));

    InstalledAddon lower = upper;
    lower.name = QStringLiteral("foo");
    lower.folderName = QStringLiteral("foo-main");
    lower.path = s.addons + QStringLiteral("/foo-main");
    QVERIFY(s.db.upsert(lower));

    auto req = s.request(QStringLiteral("lower.zip"), addonEntries(QStringLiteral("foo")));
    req.target = InstallTarget{.name = QStringLiteral("foo"), .folder = std::nullopt};
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY2(out.has_value(), out ? "" : qPrintable(out.error().message));
    QCOMPARE(s.read(QStringLiteral("foo-main/marker.txt")), QByteArray("new"));
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
    QCOMPARE(s.db.all().size(), 2);
    const auto upperAfter = s.db.get(QStringLiteral("Foo"));
    const auto lowerAfter = s.db.get(QStringLiteral("foo"));
    QVERIFY(upperAfter.has_value() && lowerAfter.has_value());
    QCOMPARE(upperAfter->trackedVersion, QStringLiteral("1.0"));
    QCOMPARE(lowerAfter->trackedVersion, QStringLiteral("2.0"));

#ifndef Q_OS_WIN
    InstalledAddon exact = lower;
    exact.folderName = QStringLiteral("foo");
    exact.path = s.addons + QStringLiteral("/foo");
    QVERIFY(s.addAddonOnDisk(QStringLiteral("foo"), QStringLiteral("foo")));
    QVERIFY(s.db.upsert(exact));

    auto exactReq = s.request(QStringLiteral("foo-exact.zip"), addonEntries(QStringLiteral("foo")));
    exactReq.target = InstallTarget{.name = QStringLiteral("foo"), .folder = std::nullopt};
    const auto exactOut = QCoro::waitFor(s.installer.install(std::move(exactReq)));
    QVERIFY2(exactOut.has_value(), exactOut ? "" : qPrintable(exactOut.error().message));
    QCOMPARE(s.read(QStringLiteral("foo/marker.txt")), QByteArray("new"));
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
    const auto upperFinal = s.db.get(QStringLiteral("Foo"));
    const auto lowerFinal = s.db.get(QStringLiteral("foo"));
    QVERIFY(upperFinal.has_value() && lowerFinal.has_value());
    QCOMPARE(upperFinal->path, s.addons + QStringLiteral("/Foo"));
    QCOMPARE(lowerFinal->path, s.addons + QStringLiteral("/foo"));
#endif
}

void TstInstaller::installsAndRecordsProvenance()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo"), QStringLiteral("Foo")));

    const auto out = QCoro::waitFor(
        s.installer.install(s.request(QStringLiteral("Foo.zip"), addonEntries(QStringLiteral("Foo")))));
    QVERIFY2(out.has_value(), out ? "" : qPrintable(out.error().message));
    QCOMPARE(int(out->installed.size()), 1);
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("new"));
    const auto rec = s.db.get(QStringLiteral("Foo"));
    QVERIFY(rec.has_value());
    QCOMPARE(rec->trackedVersion, QStringLiteral("2.0"));
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/Foo.bak")));
    QVERIFY2(s.leftovers().isEmpty(), qPrintable(s.leftovers().join(QLatin1Char(','))));
}

void TstInstaller::conflictingFolderBlocksEntireBundle()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo"), QStringLiteral("Duplicate")));
    auto entries = addonEntries(QStringLiteral("New"));
    entries.append(addonEntries(QStringLiteral("Foo")));
    auto req = s.request(QStringLiteral("Bundle.zip"), entries);
    req.conflictingFolders.insert(QStringLiteral("foo"));
    const auto out = QCoro::waitFor(s.installer.install(std::move(req)));
    QVERIFY(!out);
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/New")));
    QVERIFY(s.db.all().isEmpty());
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::bundleRestoresFilesAndProvenanceOnDatabaseError_data()
{
    QTest::addColumn<QString>("sqliteAction");
    QTest::newRow("explicit rollback") << QStringLiteral("ABORT");
    QTest::newRow("already rolled back by SQLite") << QStringLiteral("ROLLBACK");
}

void TstInstaller::bundleRestoresFilesAndProvenanceOnDatabaseError()
{
    QFETCH(QString, sqliteAction);
    Sandbox s;
    QVERIFY(s.init());
    const QString foo = QStringLiteral("Foo");
    const QString zed = QStringLiteral("Zed");
    QVERIFY(s.addAddonOnDisk(foo, foo));
    InstalledAddon old;
    old.name = foo;
    old.folderName = foo;
    old.trackedVersion = QStringLiteral("1.0");
    old.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(old));

    {
        const QString name = QStringLiteral("installer-trigger-test");
        const auto cleanup = qScopeGuard([&name] { QSqlDatabase::removeDatabase(name); });
        auto connection = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        connection.setDatabaseName(s.tmp.filePath(QStringLiteral("a.db")));
        QVERIFY(connection.open());
        QSqlQuery query(connection);
        // Fail the second write only after the new Foo record is visible in the transaction.
        QVERIFY(query.exec(QStringLiteral(
            "CREATE TRIGGER reject_zed BEFORE INSERT ON addons WHEN NEW.name = 'Zed' AND "
            "EXISTS(SELECT 1 FROM addons WHERE name = 'Foo' AND tracked_version = '2.0') "
            "BEGIN SELECT RAISE(%1, 'reject Zed'); END").arg(sqliteAction)));
    }

    const auto entries = addonEntries(foo) + addonEntries(zed);
    const auto out = QCoro::waitFor(s.installer.install(s.request(QStringLiteral("bundle.zip"), entries)));
    QVERIFY(!out);
    QVERIFY2(out.error().message.contains(QStringLiteral("reject Zed")), qPrintable(out.error().message));
    QCOMPARE(out.error().message.contains(QStringLiteral("rollback could not be confirmed")),
             sqliteAction == QStringLiteral("ROLLBACK"));
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/Zed")));
    const auto record = s.db.get(foo);
    QVERIFY(record.has_value());
    QCOMPARE(record->trackedVersion, old.trackedVersion);
    QVERIFY(!s.db.get(zed));
    QVERIFY(s.db.upsert(old)); // the connection remains usable after either rollback path
    QVERIFY(s.leftovers().isEmpty());
}

void TstInstaller::assetNameIsNotAFileName_data()
{
    QTest::addColumn<QString>("assetName");
    // On GitLab the asset "name" is a free-text link label; GitHub/GitLab branch
    // archives are named after a tag or branch, which may contain '/'.
    QTest::newRow("branch") << QStringLiteral("release/1.0");
    QTest::newRow("traversal") << QStringLiteral("../../escaped");
    QTest::newRow("label") << QString::fromUtf8("Архив: аддон?");
}

void TstInstaller::assetNameIsNotAFileName()
{
    QFETCH(QString, assetName);

    Sandbox s;
    QVERIFY(s.init());
    const auto out =
        QCoro::waitFor(s.installer.install(s.request(assetName, addonEntries(QStringLiteral("Foo")))));
    QVERIFY2(out.has_value(), out ? "" : qPrintable(out.error().message));
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("new"));
    // Nothing may be written outside <Addons>.
    const QStringList expected{QStringLiteral("Addons"), QStringLiteral("a.db"), QStringLiteral("a.db-shm"),
                               QStringLiteral("a.db-wal"), QStringLiteral("served.zip"),};
    for (const QString &e : QDir(s.tmp.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot))
        QVERIFY2(expected.contains(e), qPrintable(e));
    QCOMPARE(QDir(s.addons).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
             QStringList({QStringLiteral(".staging"), QStringLiteral("Foo")}));
    QVERIFY2(s.leftovers().isEmpty(), qPrintable(s.leftovers().join(QLatin1Char(','))));
}

void TstInstaller::cancelDuringExtractionIsReportedAsCancelled()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo"), QStringLiteral("Foo")));

    // Cancel exactly when extraction is announced: the download is complete and
    // the worker thread is about to start.
    std::stop_source stop;
    const auto out = QCoro::waitFor(s.installer.install(
        s.request(QStringLiteral("Foo.zip"), addonEntries(QStringLiteral("Foo"))),
        [&stop](const InstallProgress &progress) {
            if (progress.phase == InstallPhase::Extracting)
                stop.request_stop();
        },
        stop.get_token()));
    QVERIFY(!out.has_value());
    QCOMPARE(out.error().kind, Error::Kind::Cancelled);
    QCOMPARE(s.read(QStringLiteral("Foo/marker.txt")), QByteArray("old"));
    QVERIFY2(s.leftovers().isEmpty(), qPrintable(s.leftovers().join(QLatin1Char(','))));
}

void TstInstaller::bundleInstallLeavesTheUsersOwnFoldersAlone()
{
    // Replacing "A" used to park the old copy in a sibling "A.bak" — after
    // deleting whatever was there. "A.bak" is an ordinary folder name, and a
    // common way for a user to keep an addon aside.
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("A"), QStringLiteral("A")));
    QVERIFY(s.addAddonOnDisk(QStringLiteral("A.bak"), QStringLiteral("A")));
    QVERIFY(s.addAddonOnDisk(QStringLiteral("B"), QStringLiteral("B")));

    auto entries = addonEntries(QStringLiteral("A"));
    entries.append(addonEntries(QStringLiteral("B")));
    const auto out = QCoro::waitFor(s.installer.install(s.request(QStringLiteral("bundle.zip"), entries)));
    QVERIFY2(out.has_value(), out ? "" : qPrintable(out.error().message));
    QCOMPARE(int(out->installed.size()), 2);
    QCOMPARE(s.read(QStringLiteral("A/marker.txt")), QByteArray("new"));
    QCOMPARE(s.read(QStringLiteral("B/marker.txt")), QByteArray("new"));
    QCOMPARE(s.read(QStringLiteral("A.bak/marker.txt")), QByteArray("old")); // untouched
    // Nothing of ours is left next to the addons, visible or hidden.
    QCOMPARE(QDir(s.addons).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
             QStringList({QStringLiteral(".staging"), QStringLiteral("A"), QStringLiteral("A.bak"), QStringLiteral("B")}));
    QVERIFY2(s.leftovers().isEmpty(), qPrintable(s.leftovers().join(QLatin1Char(','))));
}

void TstInstaller::downloadFailuresSayWhatTheUserCanDo_data()
{
    QTest::addColumn<int>("status");
    QTest::addColumn<Error::Kind>("kind");
    QTest::newRow("unauthorised") << 401 << Error::Kind::Auth;
    QTest::newRow("forbidden") << 403 << Error::Kind::Auth;
    QTest::newRow("gone") << 404 << Error::Kind::NotFound;
    QTest::newRow("rate-limit") << 429 << Error::Kind::RateLimited;
    QTest::newRow("server") << 503 << Error::Kind::Http;
}

void TstInstaller::downloadFailuresSayWhatTheUserCanDo()
{
    QFETCH(int, status);
    QFETCH(Error::Kind, kind);

    Sandbox s;
    QVERIFY(s.init());
    InstallRequest req = s.request(QStringLiteral("Foo.zip"), addonEntries(QStringLiteral("Foo")));
    s.http.rules.clear();
    s.http.on(QStringLiteral("/dl/addon.zip"), status, "nope");
    const auto out = QCoro::waitFor(s.installer.install(req));
    QVERIFY(!out.has_value());
    QCOMPARE(out.error().kind, kind);
    QCOMPARE(out.error().httpStatus.value_or(0), status);
    QVERIFY2(s.leftovers().isEmpty(), qPrintable(s.leftovers().join(QLatin1Char(','))));
}

void TstInstaller::addonCodeIsFetchedOverHttpsOnly_data()
{
    QTest::addColumn<QString>("url");
    QTest::newRow("http") << QStringLiteral("http://example.test/dl/addon.zip");
    QTest::newRow("file") << QStringLiteral("file:///etc/passwd");
    QTest::newRow("data") << QStringLiteral("data:application/zip;base64,UEsDBA==");
    QTest::newRow("relative") << QStringLiteral("dl/addon.zip");
}

void TstInstaller::addonCodeIsFetchedOverHttpsOnly()
{
    QFETCH(QString, url);

    Sandbox s;
    QVERIFY(s.init());
    InstallRequest req = s.request(QStringLiteral("Foo.zip"), addonEntries(QStringLiteral("Foo")));
    req.release.assets = {{.name = QStringLiteral("Foo.zip"), .url = QUrl(url), .size = 0}};
    const auto out = QCoro::waitFor(s.installer.install(req));
    QVERIFY(!out.has_value());
    QCOMPARE(out.error().kind, Error::Kind::Parse);
    QVERIFY(s.http.requested.isEmpty()); // nothing was asked of the network
}

void TstInstaller::uninstallDeletesTheScannedFolder()
{
    // A hand-installed addon: folder "Foo-main", manifest name "Foo". The DB and
    // the UI row are keyed by "Foo"; the folder to delete is "Foo-main".
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Foo-main"), QStringLiteral("Foo")));
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Other"), QStringLiteral("Other")));
    InstalledAddon rec;
    rec.name = QStringLiteral("Foo");
    rec.folderName = QStringLiteral("Foo-main");
    rec.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(rec).has_value());

    const auto e = s.installer.uninstall(QStringLiteral("Foo"),
                                         FolderName::parse(QStringLiteral("Foo-main")), s.addons);
    QVERIFY(e.has_value());
    QVERIFY(!QFileInfo::exists(s.addons + QStringLiteral("/Foo-main")));
    QVERIFY(QFileInfo::exists(s.addons + QStringLiteral("/Other")));
    QVERIFY(!s.db.get(QStringLiteral("Foo")).has_value());
}

void TstInstaller::uninstallOfMissingAddonOnlyForgetsIt()
{
    Sandbox s;
    QVERIFY(s.init());
    QVERIFY(s.addAddonOnDisk(QStringLiteral("Gone"), QStringLiteral("Unrelated")));
    InstalledAddon rec;
    rec.name = QStringLiteral("Gone");
    rec.sourceRef.type = SourceType::GitHub;
    QVERIFY(s.db.upsert(rec).has_value());

    // The tracked folder is gone; a folder that merely shares the name must stay.
    QVERIFY(s.installer.uninstall(QStringLiteral("Gone"), std::nullopt, s.addons).has_value());
    QVERIFY(QFileInfo::exists(s.addons + QStringLiteral("/Gone")));
    QVERIFY(!s.db.get(QStringLiteral("Gone")).has_value());
}

void TstInstaller::transcodeRusLua()
{
    const QTemporaryDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("Addon"));
    const QString path = dir + QStringLiteral("/Scripts/Locales/rus.lua");
    QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
    const auto write = [&path](const QByteArray &bytes) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size();
    };
    const auto read = [&path] {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };

    // Absent file: nothing to do.
    QCOMPARE(Transcoder::transcodeRusLua(tmp.filePath(QStringLiteral("None")), TextEncoding::Utf8).value_or(true), false);

    QVERIFY(write(QString::fromUtf8("x = \"Привет\"").toUtf8()));
    QCOMPARE(Transcoder::transcodeRusLua(dir, TextEncoding::Cp1251).value_or(false), true);
    QCOMPARE(read(), QByteArray("x = \"\xCF\xF0\xE8\xE2\xE5\xF2\""));
    // Running again leaves the CP1251 bytes alone.
    QCOMPARE(Transcoder::transcodeRusLua(dir, TextEncoding::Cp1251).value_or(true), false);
    QCOMPARE(read(), QByteArray("x = \"\xCF\xF0\xE8\xE2\xE5\xF2\""));

    QCOMPARE(Transcoder::transcodeRusLua(dir, TextEncoding::Utf8).value_or(false), true);
    QCOMPARE(read(), QStringLiteral("x = \"Привет\"").toUtf8());
    QCOMPARE(Transcoder::transcodeRusLua(dir, TextEncoding::Utf8).value_or(true), false);

    const auto punctuation = QStringLiteral("«Ёж» №1 — 50%… Ёё Ії є Ґ").toUtf8();
    QVERIFY(write(punctuation));
    QVERIFY(Transcoder::transcodeRusLua(dir, TextEncoding::Cp1251).value_or(false));
    QCOMPARE(read(), QByteArray::fromHex("aba8e6bb20b9312097203530258520a8b820b2bf20ba20a5"));
    QVERIFY(Transcoder::transcodeRusLua(dir, TextEncoding::Utf8).value_or(false));
    QCOMPARE(read(), punctuation);

    QVERIFY(write("x = 1"));
    QCOMPARE(Transcoder::transcodeRusLua(dir, TextEncoding::Cp1251).value_or(true), false);
    QVERIFY(QDir(QFileInfo(path).absolutePath()).entryList(QDir::Files | QDir::Hidden).size() == 1);
}

void TstInstaller::installsPreferredEncoding()
{
    using namespace Qt::StringLiterals;
    Sandbox s;
    QVERIFY(s.init());
    const QString locale = u"Foo/Scripts/Locales/rus.lua"_s;
    const auto utf8 = u"Привет"_s.toUtf8();
    const auto cp = QByteArray::fromHex("cff0e8e2e5f2");
    auto entries = addonEntries(u"Foo"_s);
    entries.emplaceBack(locale, cp);
    auto req = s.request(u"Foo.zip"_s, entries);
    // Only the plain archive is served. Selecting the wrong variant fails the download.
    req.release.assets.prepend({.name = u"Foo-utf8.zip"_s, .url = QUrl(u"https://example.test/other.zip"_s)});
    req.localeEncoding = TextEncoding::Cp1251;
    QVERIFY(QCoro::waitFor(s.installer.install(req)));
    QCOMPARE(s.read(locale), cp);
    req.release.assets.removeFirst();
    req.localeEncoding = TextEncoding::Utf8;
    QVERIFY(QCoro::waitFor(s.installer.install(req)));
    QCOMPARE(s.read(locale), utf8);
}

void TstInstaller::progressIsReportedAsData()
{
    Sandbox s;
    QVERIFY(s.init());
    QList<InstallProgress> seen;
    const auto out = QCoro::waitFor(s.installer.install(
        s.request(QStringLiteral("Foo.zip"), addonEntries(QStringLiteral("Foo"))),
        [&seen](const InstallProgress &p) { seen.push_back(p); }));
    QVERIFY(out.has_value());

    // Phases arrive in order and never go back; the subject is data, not a sentence.
    QVERIFY(!seen.isEmpty());
    QCOMPARE(seen.first().phase, InstallPhase::Downloading);
    QCOMPARE(seen.first().subject, QStringLiteral("Foo.zip"));
    QCOMPARE(seen.last().phase, InstallPhase::Finalizing);
    QCOMPARE(seen.last().subject, QStringLiteral("Foo"));
    QVERIFY(std::ranges::is_sorted(seen, {}, &InstallProgress::phase));
    QVERIFY(std::ranges::any_of(seen, [](const InstallProgress &p) { return p.phase == InstallPhase::Extracting; }));
    for (const InstallProgress &p : std::as_const(seen))
        QVERIFY(!p.percent || (*p.percent >= 0 && *p.percent <= 100));
}

QTEST_GUILESS_MAIN(TstInstaller)
#include "tst_installer.moc"

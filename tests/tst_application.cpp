// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/AddonEncoding.h"
#include "application/BackupService.h"
#include "application/InstallService.h"
#include "application/InventoryService.h"
#include "application/ProfileService.h"
#include "core/FsUtil.h"
#include "core/InstalledScanner.h"

#include "FakeHttpClient.h"
#include "TestZip.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

namespace {
bool execute(const QString &path, const QStringList &sql)
{
    const auto connection = u"fixture"_s;
    const auto cleanup = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    auto raw = QSqlDatabase::addDatabase(u"QSQLITE"_s, connection);
    raw.setDatabaseName(path);
    if (!raw.open())
        return false;
    QSqlQuery query(raw);
    return std::ranges::all_of(sql, [&query](const QString &statement) { return query.exec(statement); });
}

InstalledAddon meter(const QString &root)
{
    InstalledAddon item;
    item.name = u"Meter"_s;
    item.folderName = u"Meter-main"_s;
    item.path = root + u"/Meter-main";
    item.trackedVersion = u"2.0"_s;
    item.sourceRef.type = SourceType::GitHub;
    item.sourceRef.owner = u"Team"_s;
    item.sourceRef.repo = item.name;
    item.revision = QString(40, u'a');
    item.revisions.insert(u"team/lib"_s, QString(40, u'b'));
    return item;
}

QByteArray read(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void writeFolder(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly))
        file.write(bytes);
}
} // namespace

class TstApplication : public QObject {
    Q_OBJECT
private slots:
    void automaticEncodingUsesCurrentCodePage()
    {
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        const auto detected = AddonEncoding::resolve(EncodingMode::Automatic, AddonEncoding::detect());
        const auto opposite = detected == TextEncoding::Utf8 ? TextEncoding::Cp1251 : TextEncoding::Utf8;
        QVERIFY(db.setSetting(u"cp1251"_s, opposite == TextEncoding::Utf8 ? u"0"_s : u"1"_s));
        const auto manual = ProfileService::current(db);
        QVERIFY(manual);
        QCOMPARE(manual->encoding, opposite);
        QVERIFY(db.setSetting(u"autoAddonEncoding"_s, u"1"_s));
        const auto automatic = ProfileService::current(db);
        QVERIFY(automatic);
        QCOMPARE(automatic->encoding, detected);
    }

    void clientsAreIndependent()
    {
        QTemporaryDir tmp;
        const auto path = tmp.filePath(u"db"_s);
        const auto live = tmp.filePath(u"live/Addons"_s);
        const auto test = tmp.filePath(u"test/Addons"_s);
        Database db;
        QVERIFY(db.open(path));
        QVERIFY(db.selectProfile(live, ProfileSelection::Remember));
        const auto first = db.profileId();
        QVERIFY(db.renameProfile(first, u"Live"_s));
        QVERIFY(db.upsert(meter(live)));
        QVERIFY(db.setSettings({{u"cp1251"_s, u"0"_s}, {u"backupRoot"_s, live}, {u"language"_s, u"ru"_s}}));
        QVERIFY(db.selectProfile(test, ProfileSelection::Remember));
        const auto second = db.profileId();
        QVERIFY(first != second);
        QVERIFY(!db.get(u"Meter"_s));
        QVERIFY(db.installPathOwners()->isEmpty());
        QVERIFY(db.setting(u"backupRoot"_s).isEmpty());
        QCOMPARE(db.setting(u"language"_s), u"ru"_s);
        auto other = meter(test);
        other.trackedVersion = u"3.0"_s;
        other.sourceRef.owner = u"Other"_s;
        QVERIFY(db.upsert(other));
        QVERIFY(db.setSetting(u"cp1251"_s, u"1"_s));
        QVERIFY(FsUtil::writeFileAtomic(other.path + u"/file", "test"));
        QVERIFY(db.selectProfile(live + u"/./"));
        QCOMPARE(db.profileId(), first);
        QCOMPARE(db.profiles().size(), 2);
        QCOMPARE(db.get(other.name)->trackedVersion, u"2.0"_s);
        QCOMPARE(db.get(other.name)->sourceRef.owner, u"Team"_s);
        QCOMPARE(db.setting(u"backupRoot"_s), live);
        QCOMPARE(db.setting(u"cp1251"_s), u"0"_s);
        Database reopened;
        QVERIFY(reopened.open(path));
        QCOMPARE(reopened.profileId(), second); // session selection did not change the default
        QCOMPARE(reopened.get(other.name)->sourceRef.owner, u"Other"_s);
        QVERIFY(reopened.remove(other.name));
        QVERIFY(db.get(other.name));
        QVERIFY(reopened.selectProfile(live, ProfileSelection::Remember));
        QVERIFY(reopened.deleteProfile(second));
        QCOMPARE(read(other.path + u"/file"), "test");
    }

    void migratesV092()
    {
        QTemporaryDir tmp;
        const auto file = tmp.filePath(u"v092.db"_s);
        const auto root = tmp.filePath(u"live/Addons"_s);
        const auto other = tmp.filePath(u"test/Addons"_s);
        const auto json = QString::fromUtf8(QJsonDocument(meter(root).sourceRef.toJson()).toJson(QJsonDocument::Compact));
        QVERIFY(execute(file, {
            u"CREATE TABLE addons(name TEXT PRIMARY KEY,folder_name TEXT,source_type TEXT,source_ref TEXT,"
            "tracked_version TEXT,install_path TEXT,pinned INTEGER DEFAULT 0,installed_at TEXT,updated_at TEXT)"_s,
            u"CREATE TABLE settings(key TEXT PRIMARY KEY,value TEXT)"_s,
            u"INSERT INTO settings VALUES('addonsRoot','%1'),('cp1251','0'),('backupRoot','old')"_s.arg(root),
            u"INSERT INTO addons(name,folder_name,source_ref,tracked_version,install_path) VALUES"
            "('Meter','Meter-main','%1','2','%2/Meter-main'),('Other','Other','%1','3','%3/Other'),"
            "('Lost','Lost','%1','4',''),('Relative','Foo','%1','5','../Addons/Foo')"_s.arg(json, root, other)}));
        Database db;
        QVERIFY(db.open(file));
        QVERIFY(QFileInfo::exists(file + u".pre-profiles.bak"));
        QCOMPARE(db.profiles().size(), 2);
        QCOMPARE(db.all().size(), 1);
        QCOMPARE(db.get(u"Meter"_s)->trackedVersion, u"2"_s);
        QCOMPARE(db.setting(u"backupRoot"_s), u"old"_s);
        QCOMPARE(db.unassigned(), QStringList({u"Lost"_s, u"Relative"_s}));
        QVERIFY(db.selectProfile(other));
        QVERIFY(!db.get(u"Meter"_s));
        QVERIFY(db.get(u"Other"_s));
        QVERIFY(!db.assign(u"Lost"_s, u"../outside"_s));
        QVERIFY(db.assign(u"Lost"_s, u"Found"_s));
        QCOMPARE(db.get(u"Lost"_s)->path, other + u"/Found");
        QCOMPARE(db.unassigned(), QStringList{u"Relative"_s});
    }

    void restoreAndRemovalRollBack()
    {
        QTemporaryDir tmp;
        const auto file = tmp.filePath(u"db"_s);
        const auto root = tmp.filePath(u"Addons"_s);
        const auto zip = tmp.filePath(u"backup.zip"_s);
        Database db;
        QVERIFY(db.open(file));
        QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
        const auto old = meter(root);
        auto second = old;
        second.name = second.folderName = u"Zed"_s;
        second.path = root + u"/Zed";
        QVERIFY(db.upsert(old));
        QVERIFY(db.upsert(second));
        const auto cfg = tmp.filePath(u"Configs/Meter-main/cfg"_s);
        QVERIFY(FsUtil::writeFileAtomic(old.path + u"/file", "old"));
        QVERIFY(FsUtil::writeFileAtomic(cfg, "old"));
        QVERIFY(test::makeZip(zip, {{u"Addons/Meter-main/file"_s, "new"}, {u"Configs/Meter-main/cfg"_s, "new"},
                                    {u"Addons/Zed/file"_s, "new"}}));
        QVERIFY(execute(file, {
            u"CREATE TRIGGER reject_update BEFORE INSERT ON addons WHEN NEW.name='Zed' "
            "BEGIN SELECT RAISE(ABORT,'reject'); END"_s,
            u"CREATE TRIGGER reject_delete BEFORE DELETE ON addons BEGIN SELECT RAISE(ABORT,'reject'); END"_s}));
        QVERIFY(!BackupService::restoreTracked(db, zip, root));
        QCOMPARE(db.get(old.name)->revision, old.revision);
        QCOMPARE(read(old.path + u"/file"), "old");
        QCOMPARE(read(cfg), "old");
        QVERIFY(!QFileInfo::exists(second.path));
        FakeHttpClient http;
        Installer installer(http, db);
        QVERIFY(!installer.uninstall(old.name, FolderName::parse(old.folderName), root));
        QCOMPARE(read(old.path + u"/file"), "old");
        QVERIFY(db.get(old.name));
        QVERIFY(db.recoverFiles());
    }

    void interruptedTransaction_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("remove") << u"remove"_s;
        QTest::newRow("restore") << u"restore"_s;
        QTest::newRow("install") << u"install"_s;
    }

    void interruptedTransaction()
    {
        QFETCH(QString, action);
        const bool remove = action == u"remove";
        const auto expectedConfig = action == u"restore" ? "new settings"_ba : "settings"_ba;
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto file = tmp.filePath(u"db"_s);
        const auto root = tmp.filePath(u"Addons"_s);
        const auto old = meter(root);
        const auto installed = old.path + u"/file";
        const auto config = tmp.filePath(u"Configs/Meter-main/cfg"_s);
        {
            Database db;
            QVERIFY(db.open(file));
            QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
            QVERIFY(db.upsert(old));
        }
        QVERIFY(FsUtil::writeFileAtomic(installed, "original"));
        QVERIFY(FsUtil::writeFileAtomic(config, "settings"));
        QVERIFY(test::makeZip(tmp.filePath(u"backup.zip"_s), {
            {u"Addons/Meter-main/file"_s, "replacement"}, {u"Configs/Meter-main/cfg"_s, "new settings"},
        }));
        if (action == u"install") {
            QVERIFY(test::makeZip(tmp.filePath(u"install.zip"_s), {
                {u"Meter/"_s + test::kManifestFile, test::manifest(old.name)}, {u"Meter/file"_s, "replacement"},
            }));
        }
        // Keep the child inside the real commit path after the renames. The
        // bounded query only runs in this temporary database. No sleeps or
        // test-only hooks are needed in the application.
        QVERIFY(execute(file, {
            u"CREATE TRIGGER delay_commit BEFORE DELETE ON file_operations BEGIN "
            "SELECT sum(i) FROM (WITH RECURSIVE n(i) AS (VALUES(0) UNION ALL "
            "SELECT i+1 FROM n WHERE i<100000000) SELECT i FROM n); END"_s,
        }));
        QProcess child;
        child.setWorkingDirectory(tmp.path());
        child.start(QCoreApplication::applicationFilePath(), {u"--file-worker"_s, action});
        QVERIFY2(child.waitForStarted(), qPrintable(child.errorString()));
        const auto swapped = [&] {
            return remove ? !QFileInfo::exists(old.path)
                          : read(installed) == "replacement" && read(config) == expectedConfig;
        };
        QTRY_VERIFY(swapped() || child.state() == QProcess::NotRunning);
        QVERIFY2(swapped(), child.readAllStandardError().constData());
        child.kill();
        QVERIFY(child.waitForFinished());
        QVERIFY(execute(file, {u"DROP TRIGGER delay_commit"_s}));

        Database reopened;
        QVERIFY(reopened.open(file));
        if (!remove) {
            const auto pending = reopened.recoverFiles();
            QVERIFY(!pending);
            QCOMPARE(pending.error().kind, Error::Kind::RecoveryRequired);
            QCOMPARE(read(installed), "replacement");
            QCOMPARE(read(config), expectedConfig);
        }
        QVERIFY(reopened.recoverFiles(remove ? ConfirmRecovery::No : ConfirmRecovery::Yes));
        QCOMPARE(read(installed), "original");
        QCOMPARE(read(config), "settings");
        const auto restored = reopened.get(old.name);
        QVERIFY(restored);
        QCOMPARE(restored->trackedVersion, old.trackedVersion);
        QCOMPARE(restored->revision, old.revision);
        QCOMPARE(restored->revisions, old.revisions);
        QVERIFY(QDir(root).entryList({u".aam-swap-*"_s}, QDir::Dirs | QDir::Hidden).isEmpty());
        QVERIFY(reopened.recoverFiles());
        if (!remove) {
            const auto replacements = QDir(root).entryList({u".aam-recovered-*"_s}, QDir::Dirs | QDir::Hidden);
            QCOMPARE(replacements.size(), 1);
            QCOMPARE(read(root + u'/' + replacements.first() + u"/file"), "replacement");
        }
        // A stale journal or lock would block the next transaction.
        FakeHttpClient http;
        Installer installer(http, reopened);
        QVERIFY(installer.uninstall(old.name, FolderName::parse(old.folderName), root));
        QVERIFY(!QFileInfo::exists(installed));
        QVERIFY(!reopened.get(old.name));
    }

    void recoverInterruptedSwap()
    {
        QTemporaryDir tmp;
        const auto file = tmp.filePath(u"db"_s);
        const auto root = tmp.filePath(u"Addons"_s);
        const auto target = root + u"/Meter";
        const auto original = root + u"/.aam-swap-xyz/0";
        {
            Database db;
            QVERIFY(db.open(file));
            QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
            QVERIFY(FsUtil::writeFileAtomic(original + u"/file", "original"));
            QVERIFY(FsUtil::writeFileAtomic(target + u"/file", "replacement"));
            const QJsonArray plan{QJsonArray{target, original}};
            const auto paths = QString::fromUtf8(QJsonDocument(plan).toJson(QJsonDocument::Compact));
            QVERIFY(execute(file, {u"INSERT INTO file_operations VALUES(1,'%1')"_s.arg(paths)}));
        }
        Database db;
        QVERIFY(db.open(file));
        auto recovery = db.recoverFiles();
        QVERIFY(!recovery);
        QCOMPARE(recovery.error().kind, Error::Kind::RecoveryRequired);
        QCOMPARE(read(target + u"/file"), "replacement");
        QVERIFY(db.recoverFiles(ConfirmRecovery::Yes));
        QCOMPARE(read(target + u"/file"), "original");
        QVERIFY(db.recoverFiles());
    }

    void catalogPreservesFolder()
    {
        QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        const auto item = meter(root);
        QVERIFY(FsUtil::writeFileAtomic(item.path + u'/' + test::kManifestFile, test::manifest(item.name)));
        const auto inventory = InstalledScanner::scan(root);
        const auto target = InstallService::catalogTarget(inventory, item.sourceRef, u"Me ter"_s);
        QVERIFY(target);
        QCOMPARE(target->value_or(QString()), item.name);
        InstallRequest request;
        request.ref = item.sourceRef;
        QVERIFY(InstallService::plan(request, inventory, *target));
        QCOMPARE(request.target->folder->toString(), item.folderName);
        QVERIFY(!InstallService::catalogTarget({item, item}, item.sourceRef, item.name));
        QVERIFY(!InstallService::catalogTarget({}, item.sourceRef, item.name)->has_value());
    }

    void profileEncodingSurvivesSessionOnlySelection()
    {
        QTemporaryDir tmp;
        const auto file = tmp.filePath(u"db"_s);
        const auto root = tmp.filePath(u"live/data/Mods/Addons"_s);
        QVERIFY(QDir().mkpath(root));
        {
            Database db;
            QVERIFY(db.open(file));
            // Initial encoding chosen on the still-unconfigured profile 1.
            QVERIFY(db.setSettings({{u"autoAddonEncoding"_s, u"0"_s}, {u"cp1251"_s, u"0"_s}}));
            const auto session = ProfileService::select(db, root, ProfileService::Selection::Session);
            QVERIFY(session);
            QCOMPARE(session->root, QFileInfo(root).canonicalFilePath());
        }
        Database gui;
        QVERIFY(gui.open(file));
        QVERIFY(gui.setting(u"addonsRoot"_s).isEmpty());
        const auto selected = ProfileService::select(gui, root, ProfileService::Selection::Remember);
        QVERIFY(selected);
        QCOMPARE(selected->encoding, TextEncoding::Utf8);
        QVERIFY(!selected->automatic);
    }

    void mergeAndAssignMatchFolderAndManifest()
    {
        QTemporaryDir tmp;
        const auto file = tmp.filePath(u"db"_s);
        const auto root = tmp.filePath(u"Addons"_s);
        writeFolder(QDir(root).filePath(u"Other/"_s) + test::kManifestFile, test::manifest(u"Meter"_s));
        writeFolder(QDir(root).filePath(u"Special/"_s) + test::kManifestFile, test::manifest(u"Meter"_s));
        writeFolder(QDir(root).filePath(u"Mismatch/"_s) + test::kManifestFile, test::manifest(u"Other"_s));

        InstalledAddon record;
        record.name = u"Meter"_s;
        record.folderName = u"Special"_s;
        record.path = QDir(root).filePath(u"Special"_s);
        record.trackedVersion = u"9.0"_s;
        record.sourceRef.type = SourceType::GitHub;
        record.sourceRef.owner = u"Team"_s;
        record.sourceRef.repo = u"Meter"_s;
        const auto merged = InventoryService::merge(InstalledScanner::scan(root), {record});
        const auto inFolder = [&merged](const QString &folder) {
            return std::ranges::find_if(merged, [&folder](const InstalledAddon &item) {
                return QFileInfo(item.path).fileName() == folder || (item.path.isEmpty() && item.folderName == folder);
            });
        };
        const auto other = inFolder(u"Other"_s);
        QVERIFY(other != merged.end());
        QVERIFY(!other->managed);
        const auto special = inFolder(u"Special"_s);
        QVERIFY(special != merged.end());
        QVERIFY(special->managed);
        QCOMPARE(special->trackedVersion, u"9.0"_s);

        Database db;
        QVERIFY(db.open(file));
        QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
        const auto json = QString::fromUtf8(QJsonDocument(record.sourceRef.toJson()).toJson(QJsonDocument::Compact));
        QVERIFY(execute(file, {
            u"INSERT INTO unassigned_addons(name,folder_name,source_type,source_ref,tracked_version,install_path) "
            "VALUES('Meter','Meter','github','%1','9.0','')"_s.arg(json),
        }));
        QVERIFY(!db.assign(u"Meter"_s, u"Mismatch"_s)); // Mismatch holds manifest Other
        QCOMPARE(db.unassigned(), QStringList({u"Meter"_s}));
        QVERIFY(db.assign(u"Meter"_s, u"Other"_s)); // Other holds manifest Meter
        QVERIFY(db.unassigned().isEmpty());
        QCOMPARE(db.get(u"Meter"_s)->folderName, u"Other"_s);
    }

    void missingInstallDoesNotOverwriteOccupiedFolder()
    {
        QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        writeFolder(QDir(root).filePath(u"Foo/"_s) + test::kManifestFile, test::manifest(u"Bar"_s));
        writeFolder(QDir(root).filePath(u"Foo/payload"_s), "original");

        Database db;
        QVERIFY(db.open(tmp.filePath(u"db"_s)));
        QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
        InstalledAddon gone = meter(root);
        gone.name = u"Foo"_s;
        gone.folderName = u"Foo"_s;
        gone.path = QDir(root).filePath(u"Foo"_s);
        QVERIFY(db.upsert(gone));
        const auto inventory = InventoryService::merge(InstalledScanner::scan(root), db.all());

        const auto zip = tmp.filePath(u"pkg.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Foo/"_s + test::kManifestFile, test::manifest(u"Foo"_s)},
                                   {u"Foo/payload"_s, QByteArray("overwrite")}}));
        FakeHttpClient http;
        const auto url = u"https://example.test/Foo.zip"_s;
        http.on(url, 200, read(zip));
        Installer installer(http, db);
        InstallRequest request;
        request.addonsRoot = root;
        request.ref = gone.sourceRef;
        request.release.version = u"3.0"_s;
        request.release.assets = {{.name = u"Foo.zip"_s, .url = QUrl(url), .size = 0}};
        request.buildDownload = [](const SourceRef &, const AssetInfo &asset) {
            HttpRequest download;
            download.url = asset.url;
            return download;
        };
        QVERIFY(InstallService::plan(request, inventory, {}));
        QVERIFY(request.conflictingFolders.contains(u"foo"_s));
        const auto result = QCoro::waitFor(installer.install(std::move(request)));
        QVERIFY(!result);
        QCOMPARE(read(QDir(root).filePath(u"Foo/payload"_s)), QByteArray("original"));
    }

    void fileLockSerializesAcrossProcesses()
    {
        QTemporaryDir tmp;
        const auto file = tmp.filePath(u"db"_s);
        const auto root = tmp.filePath(u"Addons"_s);
        QVERIFY(QDir().mkpath(root));
        Database db;
        QVERIFY(db.open(file));
        QVERIFY(db.selectProfile(root, ProfileSelection::Remember));

        const auto dirPath = tmp.path();
        const auto worker = [dirPath](const QString &action) {
            QProcess child;
            child.setWorkingDirectory(dirPath);
            child.start(QCoreApplication::applicationFilePath(), {u"--file-worker"_s, action});
            if (!child.waitForFinished(15000))
                return -1;
            return child.exitCode();
        };

        QVERIFY(db.lockFiles());
        QVERIFY(db.lockFiles()); // idempotent
        QCOMPARE(worker(u"lock"_s), 3);
        QCOMPARE(worker(u"recover"_s), 1);
        // The same Database reuses its held lock for an inner operation and
        // does not release the outer lock afterwards.
        QVERIFY(db.recoverFiles(ConfirmRecovery::Yes));
        QCOMPARE(worker(u"lock"_s), 3);
        db.unlockFiles();
        QCOMPARE(worker(u"lock"_s), 0);
        QCOMPARE(worker(u"recover"_s), 0);
    }

#ifndef Q_OS_WIN
    void symlinkAddonsRootUsesOneCanonicalTree()
    {
        QTemporaryDir tmp;
        const auto liveAddons = tmp.filePath(u"B/data/Mods/Addons"_s);
        const auto liveConfigs = tmp.filePath(u"B/data/Mods/Configs"_s);
        QVERIFY(QDir().mkpath(liveAddons));
        QVERIFY(QDir().mkpath(liveConfigs));
        writeFolder(QDir(liveAddons).filePath(u"Foo/"_s) + test::kManifestFile, test::manifest(u"Foo"_s));
        writeFolder(QDir(liveAddons).filePath(u"Foo/f"_s), "payload");
        writeFolder(QDir(liveConfigs).filePath(u"Foo/user.cfg"_s), "real-cfg");
        const auto linkRoot = tmp.filePath(u"A"_s);
        QVERIFY(QDir().mkpath(linkRoot));
        QVERIFY(QFile::link(liveAddons, linkRoot + u"/Addons"_s));
        writeFolder(QDir(linkRoot).filePath(u"Configs/Foo/user.cfg"_s), "wrong-cfg");

        Database db;
        QVERIFY(db.open(tmp.filePath(u"db"_s)));
        const auto context = ProfileService::select(db, linkRoot + u"/Addons"_s, ProfileService::Selection::Session);
        QVERIFY(context);
        const auto root = db.setting(u"addonsRoot"_s);
        QCOMPARE(root, QFileInfo(liveAddons).canonicalFilePath());
        QVERIFY(QDir().mkpath(liveConfigs));

        const auto items = BackupService::itemsFor(db, InstalledScanner::scan(root), {});
        QVERIFY(items);
        const auto zip = tmp.filePath(u"backup.zip"_s);
        QVERIFY(BackupService::backup(root, *items, zip, u"test"_s));
        writeFolder(QDir(liveConfigs).filePath(u"Foo/user.cfg"_s), "changed");
        QVERIFY(BackupService::restoreTracked(db, zip, root));
        QCOMPARE(read(QDir(liveConfigs).filePath(u"Foo/user.cfg"_s)), QByteArray("real-cfg"));
        QCOMPARE(read(QDir(linkRoot).filePath(u"Configs/Foo/user.cfg"_s)), QByteArray("wrong-cfg"));
    }
#endif

    void packagePlanKeepsAllComponentsAndExistingFolders()
    {
        QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        InstalledAddon a = meter(root);
        a.name = u"CompA"_s;
        a.folderName = u"CompA-main"_s;
        a.path = QDir(root).filePath(u"CompA-main"_s);
        a.sourceRef.repo = a.name;
        writeFolder(QDir(root).filePath(u"CompA-main/"_s) + test::kManifestFile, test::manifest(a.name));
        writeFolder(QDir(root).filePath(u"CompA-main/a"_s), "old-a");
        const auto inventory = InventoryService::merge(InstalledScanner::scan(root), {a});

        const auto zip = tmp.filePath(u"bundle.zip"_s);
        QVERIFY(test::makeZip(zip, {
            {u"CompA/"_s + test::kManifestFile, test::manifest(u"CompA"_s)}, {u"CompA/a"_s, "new-a"},
            {u"CompB/"_s + test::kManifestFile, test::manifest(u"CompB"_s)}, {u"CompB/b"_s, "new-b"},
        }));
        FakeHttpClient http;
        const auto url = u"https://example.test/bundle.zip"_s;
        http.on(url, 200, read(zip));
        Database db;
        QVERIFY(db.open(tmp.filePath(u"db"_s)));
        QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
        Installer installer(http, db);
        InstallRequest request;
        request.addonsRoot = root;
        request.ref = a.sourceRef;
        request.release.version = u"4.0"_s;
        request.release.assets = {{.name = u"bundle.zip"_s, .url = QUrl(url), .size = 0}};
        request.buildDownload = [](const SourceRef &, const AssetInfo &asset) {
            HttpRequest download;
            download.url = asset.url;
            return download;
        };
        // Untargeted package install (what Browse catalog install now plans)
        // installs both components and reuses CompA's actual folder.
        QVERIFY(InstallService::plan(request, inventory, {}));
        const auto result = QCoro::waitFor(installer.install(std::move(request)));
        QVERIFY(result);
        QCOMPARE(result->installed.size(), 2);
        QCOMPARE(read(QDir(root).filePath(u"CompA-main/a"_s)), QByteArray("new-a"));
        QCOMPARE(read(QDir(root).filePath(u"CompB/b"_s)), QByteArray("new-b"));
    }

#ifndef Q_OS_WIN
    void symlinkTargetRefusedBeforeJournalAndLegacyJournalRestored()
    {
        QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        const auto realDir = tmp.filePath(u"RealDir"_s);
        QVERIFY(QDir().mkpath(root));
        writeFolder(QDir(realDir).filePath(u"f"_s), "data");

        Database db;
        QVERIFY(db.open(tmp.filePath(u"db"_s)));
        QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
        const auto canonicalRoot = db.setting(u"addonsRoot"_s);
        const auto link = QDir(canonicalRoot).filePath(u"Link"_s);
        QVERIFY(QFile::link(realDir, link));

        const auto refused = db.applyFiles({FsUtil::FileSwap{.staging = std::nullopt, .target = link}}, {});
        QVERIFY(!refused);
        QVERIFY(QFileInfo(link).isSymLink());
        QVERIFY(db.recoverFiles(ConfirmRecovery::Yes)); // no journal was written

        // A journal written before the refusal rule may still point at a symlink
        // original inside .aam-swap-*: restore it by rename rather than wedging.
        const auto swapDir = QDir(canonicalRoot).filePath(u".aam-swap-legacy"_s);
        QVERIFY(QDir().mkpath(swapDir));
        const auto saved = QDir(swapDir).filePath(u"0"_s);
        const auto target = QDir(canonicalRoot).filePath(u"Link2"_s);
        QVERIFY(QFile::link(realDir, saved));
        const QJsonArray plan{QJsonArray{target, saved}};
        const auto json = QString::fromUtf8(QJsonDocument(plan).toJson(QJsonDocument::Compact));
        QVERIFY(execute(tmp.filePath(u"db"_s), {
            u"INSERT INTO file_operations(profile_id, plan) VALUES(%1, '%2')"_s.arg(db.profileId()).arg(json),
        }));
        QVERIFY(db.recoverFiles(ConfirmRecovery::No));
        QVERIFY(QFileInfo(target).isSymLink());
        QCOMPARE(QFileInfo(target).symLinkTarget(), QFileInfo(realDir).canonicalFilePath());
        QVERIFY(!QFileInfo(swapDir).exists() || QDir(swapDir).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }
#endif
};

namespace {
int runFileWorker(const QString &action)
{
    const auto dir = QDir::current();
    Database db;
    const auto root = dir.filePath(u"Addons"_s);
    const auto file = dir.filePath(u"db"_s);
    if (!QFileInfo::exists(file) || !db.open(file))
        return 1;
    if (action == u"lock") {
        if (const auto locked = db.lockFiles(); !locked)
            return 3;
        db.unlockFiles();
        return 0;
    }
    if (action == u"recover")
        return db.recoverFiles(ConfirmRecovery::Yes) ? 0 : 1;
    if (db.setting(u"addonsRoot"_s) != root)
        return 1;
    if (action == u"restore")
        return BackupService::restoreTracked(db, dir.filePath(u"backup.zip"_s), root) ? 0 : 1;
    const auto old = meter(root);
    FakeHttpClient http;
    Installer installer(http, db);
    if (action == u"remove")
        return installer.uninstall(old.name, FolderName::parse(old.folderName), root) ? 0 : 1;
    if (action != u"install")
        return 1;
    const auto url = u"https://example.test/Meter.zip"_s;
    http.on(url, 200, read(dir.filePath(u"install.zip"_s)));
    InstallRequest request;
    request.addonsRoot = root;
    request.ref = old.sourceRef;
    request.release.version = u"3.0"_s;
    request.release.assets = {{.name = u"Meter.zip"_s, .url = QUrl(url), .size = 0}};
    request.buildDownload = [](const SourceRef &, const AssetInfo &asset) {
        HttpRequest download;
        download.url = asset.url;
        return download;
    };
    if (!InstallService::plan(request, {old}, std::optional<QString>(old.name)))
        return 1;
    return QCoro::waitFor(installer.install(std::move(request))) ? 0 : 1;
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto args = QCoreApplication::arguments();
    if (args.size() == 3 && args.at(1) == u"--file-worker")
        return runFileWorker(args.at(2));
    TstApplication suite;
    return QTest::qExec(&suite, argc, argv);
}

#include "tst_application.moc"

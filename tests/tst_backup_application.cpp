// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/BackupService.h"
#include "core/Database.h"
#include "core/FsUtil.h"

#include "FakeHttpClient.h"
#include "TestZip.h"

#include <QFile>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

namespace {
QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

RemoteConfig cloud()
{
    RemoteConfig remote;
    remote.kind = RemoteKind::YandexDisk;
    remote.username = u"client"_s;
    remote.password = u"app-password"_s;
    return remote;
}
} // namespace

class TstBackupApplication : public QObject {
    Q_OBJECT
private slots:
    void automaticCopiesKeepEveryVersion()
    {
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        const auto copy = tmp.filePath(u"restore/Addons"_s);
        const std::vector<BackupService::Item> items{{.name = u"Alpha"_s, .version = {}, .source = {}}};
        QStringList paths;
        for (int i = 0; i < 4; ++i) {
            QVERIFY(FsUtil::writeFileAtomic(root + u"/Alpha/file", QByteArray::number(i)));
            const auto saved = QCoro::waitFor(BackupService::createAsync(root, items, tmp.path(), {}));
            QVERIFY(saved);
            const auto stamp = QFileInfo(saved->path).completeBaseName().right(15);
            QVERIFY(QDateTime::fromString(stamp, u"yyyyMMdd-HHmmss"_s).isValid());
            QVERIFY(!paths.contains(saved->path));
            paths << saved->path;
        }
        for (int i = 0; i < 4; ++i) {
            QVERIFY(BackupService::restore(paths.at(i), copy));
            QCOMPARE(readFile(copy + u"/Alpha/file"), QByteArray::number(i));
        }
    }

    void automaticCopyOfLongName()
    {
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        const QString name(216, u'A');
        const std::vector<BackupService::Item> items{{.name = name, .version = {}, .source = {}}};
        const auto path = root + u'/' + name + u"/file";
        QVERIFY(FsUtil::writeFileAtomic(path, "old"));
        const auto saved = QCoro::waitFor(BackupService::createAsync(root, items, tmp.path(), {}));
        QVERIFY(saved);
        QVERIFY(FsUtil::writeFileAtomic(path, "new"));
        QVERIFY(BackupService::restore(saved->path, root));
        QCOMPARE(readFile(path), "old");
    }

    void selectionUsesFoldersAndRecordedProvenance()
    {
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        QVERIFY(db.selectProfile(root));
        InstalledAddon live;
        live.name = u"Meter"_s;
        live.folderName = u"Meter-main"_s;
        live.path = root + u"/Meter-main";
        live.manifestVersion = u"1"_s;
        live.trackedVersion = u"2"_s;
        live.sourceRef.type = SourceType::GitHub;
        live.sourceRef.owner = u"team"_s;
        live.sourceRef.repo = live.name;
        QVERIFY(db.upsert(live));
        auto other = live;
        other.path = root + u"/Other";
        other.folderName = u"Other"_s;
        const QList<InstalledAddon> inventory{live, other};
        const auto all = BackupService::itemsFor(db, inventory);
        QVERIFY(all);
        QCOMPARE(all->size(), 2U);
        QCOMPARE(all->front().version, u"2"_s);
        QCOMPARE(all->front().source, live.sourceRef);
        QCOMPARE(all->back().version, u"1"_s);
        QVERIFY(!all->back().source.isValid());
        QVERIFY(!BackupService::itemsFor(db, inventory, {u"Meter"_s}));
        QVERIFY(!BackupService::itemsFor(db, inventory, {u"Other"_s, u"missing"_s}));
        const auto one = BackupService::itemsFor(db, inventory, {u"METER-MAIN"_s});
        QVERIFY(one);
        QCOMPARE(one->size(), 1U);
        QCOMPARE(one->front().name, live.folderName);
        QVERIFY(FsUtil::writeFileAtomic(live.path + u"/file", "before"));
        const auto created = QCoro::waitFor(BackupService::createAsync(root, *one, tmp.path(), {}));
        QVERIFY(created);
        const auto inspected = BackupService::inspect(created->path);
        QVERIFY(inspected);
        QCOMPARE(inspected->entries.size(), 1U);
        QCOMPARE(inspected->entries.front().source, live.sourceRef);
        QCOMPARE(inspected->entries.front().version, u"2"_s);
    }

    void restoreRetainsDownloadedArchive()
    {
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        QVERIFY(db.selectProfile(root));
        const auto zip = tmp.filePath(u"fixture.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Addons/A/file"_s, "new"}, {u"Configs/A/cfg"_s, "new"}}));
        FakeHttpClient http;
        http.on(u"copy.zip"_s, 200, readFile(zip));
        auto preview = QCoro::waitFor(BackupService::downloadPreview({http, cloud()}, u"copy.zip"_s, {}, {}));
        QVERIFY(preview);
        const auto path = preview->path;
        QVERIFY(QFileInfo::exists(path));
        QVERIFY(FsUtil::writeFileAtomic(root + u"/A/file", "old"));
        const BackupService::Selection settings{{u"A"_s, BackupService::Parts::Settings}};
        auto pending = BackupService::restoreAsync(this, &db, *preview, root, settings, {});
        preview->scratch.reset();
        const auto restored = QCoro::waitFor(std::move(pending));
        QVERIFY(restored);
        QCOMPARE(http.requested.size(), 1);
        QCOMPARE(readFile(root + u"/A/file"), "old");
        QCOMPARE(readFile(tmp.filePath(u"Configs/A/cfg"_s)), "new");
        QTRY_VERIFY(!QFileInfo::exists(path));
    }

    void settingsOnlyForMissingInstallation()
    {
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        QVERIFY(db.selectProfile(root));
        InstalledAddon missing;
        missing.name = u"Meter"_s;
        missing.folderName = u"Meter-main"_s;
        missing.path = root + u"/Meter-main";
        missing.sourceRef.type = SourceType::GitHub;
        missing.trackedVersion = u"3"_s;
        missing.revision = QString(40, u'a');
        QVERIFY(db.upsert(missing));
        const auto zip = tmp.filePath(u"settings.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Configs/Meter-main/cfg"_s, "settings"}}));
        const BackupService::Archive archive{.path = zip, .scratch = {}};
        const auto restored = QCoro::waitFor(BackupService::restoreAsync(this, &db, archive, root, {}, {}));
        QVERIFY(restored);
        QCOMPARE(restored->size(), 1);
        QVERIFY(!restored->first().hasFiles);
        QVERIFY(restored->first().hasConfig);
        QVERIFY(!QFileInfo::exists(missing.path));
        QCOMPARE(readFile(tmp.filePath(u"Configs/Meter-main/cfg"_s)), "settings");
        const auto tracked = db.get(missing.name);
        QVERIFY(tracked);
        QCOMPARE(tracked->sourceRef, missing.sourceRef);
        QCOMPARE(tracked->trackedVersion, missing.trackedVersion);
        QCOMPARE(tracked->revision, missing.revision);
    }

    void ambiguousFolderKeepsBothRecords()
    {
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        QVERIFY(db.selectProfile(root));
        InstalledAddon item;
        item.name = u"Meter"_s;
        item.folderName = u"Meter-main"_s;
        item.path = root + u"/Meter-main";
        item.sourceRef.type = SourceType::GitHub;
        item.revision = QString(40, u'a');
        QVERIFY(db.upsert(item));
        auto other = item;
        other.name = u"Other"_s;
        other.folderName = u"meter-main"_s;
        other.path = root + u"/meter-main";
        QVERIFY(db.upsert(other));
        const auto zip = tmp.filePath(u"fixture.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Addons/METER-MAIN/file"_s, "new"}}));
        QVERIFY(BackupService::restoreTracked(db, zip, root));
        QCOMPARE(db.get(item.name)->revision, item.revision);
        QCOMPARE(db.get(other.name)->revision, other.revision);
        QVERIFY(db.remove(other.name));
        QVERIFY(BackupService::restoreTracked(db, zip, root));
        if (FsUtil::kPathCaseSensitivity == Qt::CaseSensitive) {
            // On Linux METER-MAIN is a third directory; Meter-main's files were
            // never replaced, so its version and revision must stay intact.
            QCOMPARE(db.get(item.name)->revision, item.revision);
            const auto exact = tmp.filePath(u"exact.zip"_s);
            QVERIFY(test::makeZip(exact, {{u"Addons/Meter-main/file"_s, "exact"}}));
            QVERIFY(BackupService::restoreTracked(db, exact, root));
            QVERIFY(db.get(item.name)->revision.isEmpty());
        } else {
            QVERIFY(db.get(item.name)->revision.isEmpty());
        }
    }

    void cancellationStopsCloudPreview()
    {
        FakeHttpClient http;
        http.on(u"copy.zip"_s, 200, "partial");
        std::stop_source stop;
        http.duringDownload = [&stop] { stop.request_stop(); };
        QVERIFY(!QCoro::waitFor(BackupService::downloadPreview({http, cloud()}, u".."_s, {}, {})));
        QVERIFY(http.requested.isEmpty());
        const auto cancelled = QCoro::waitFor(
            BackupService::downloadPreview({http, cloud()}, u"copy.zip"_s, {}, stop.get_token()));
        QVERIFY(!cancelled);
        QCOMPARE(cancelled.error().kind, Error::Kind::Cancelled);
    }

    void discardedRestore_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("cancel") << u"cancel"_s;
        QTest::newRow("switch profile") << u"switch"_s;
        QTest::newRow("destroy owner and database") << u"destroy"_s;
    }

    void discardedRestore()
    {
        QFETCH(QString, action);
        const QTemporaryDir tmp;
        const auto root = tmp.filePath(u"Addons"_s);
        const auto zip = tmp.filePath(u"fixture.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Addons/A/file"_s, "new"}}));
        QVERIFY(FsUtil::writeFileAtomic(root + u"/A/file", "old"));
        auto owner = std::make_unique<QObject>();
        auto db = std::make_unique<Database>();
        QVERIFY(db->open(u":memory:"_s));
        QVERIFY(db->selectProfile(root));

        // Queue the restore behind a blocked worker so all three interruptions
        // happen before the commit, independently of machine speed.
        auto *pool = QThreadPool::globalInstance();
        const int threads = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        QSemaphore started;
        QSemaphore resume;
        pool->start([&] {
            started.release();
            resume.acquire();
        });
        const auto cleanup = qScopeGuard([&] {
            resume.release();
            pool->waitForDone();
            pool->setMaxThreadCount(threads);
        });
        QVERIFY(started.tryAcquire(1, 5000));
        std::stop_source stop;
        auto pending = BackupService::restoreAsync(owner.get(), db.get(), {.path = zip, .scratch = {}}, root, {}, stop.get_token());
        if (action == u"switch") {
            QVERIFY(db->selectProfile(tmp.filePath(u"other/Addons"_s)));
        } else if (action == u"destroy") {
            owner.reset();
            db.reset();
        } else {
            stop.request_stop();
        }
        resume.release();
        const auto result = QCoro::waitFor(std::move(pending));
        QVERIFY(!result);
        QCOMPARE(result.error().kind, Error::Kind::Cancelled);
        QCOMPARE(readFile(root + u"/A/file"), "old");
        QVERIFY(!QFileInfo::exists(tmp.filePath(u"other/Addons/A/file"_s)));
    }
};

QTEST_GUILESS_MAIN(TstBackupApplication)
#include "tst_backup_application.moc"

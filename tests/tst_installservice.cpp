// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/InstallService.h"
#include "core/Database.h"
#include "core/TokenStore.h"
#include "providers/ProviderRegistry.h"

#include "FakeHttpClient.h"
#include "TestZip.h"

#include <QTemporaryDir>
#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

namespace {
SourceRef github(const QString &name)
{
    SourceRef ref;
    ref.type = SourceType::GitHub;
    ref.owner = u"Team"_s;
    ref.repo = name;
    ref.host = u"github.com"_s;
    return ref;
}

UpdateService::Target target(const QString &name)
{
    return {.name = name, .ref = github(name), .path = name + u"-main"};
}

QCoro::Task<InstallService::Outcome> updated()
{
    co_return InstallService::Outcome::Updated;
}
} // namespace

class TstInstallService : public QObject {
    Q_OBJECT
private slots:
    void removingLastDependencyRequiresUpdate()
    {
        InstalledAddon installed;
        installed.trackedVersion = u"1.0"_s;
        installed.revision = QString(40, u'a');
        installed.revisions.insert(u"team/lib"_s, QString(40, u'b'));
        UpdateStatus status;
        status.latestVersion = installed.trackedVersion;
        ReleaseInfo release;
        release.version = status.latestVersion;
        const auto source = github(u"Meter"_s);
        const auto ordinary = UpdateService::checkedOffer(source, release);
        QVERIFY(!ordinary.revisions);
        QVERIFY(!status.available(installed, &ordinary));

        release.deployment.emplace().revision = installed.revision;
        const auto changed = UpdateService::checkedOffer(source, release);
        QVERIFY(changed.revisions);
        QVERIFY(changed.revisions->isEmpty());
        QVERIFY(status.available(installed, &changed));
        installed.revisions.clear();
        QVERIFY(!status.available(installed, &changed));
    }

    void retriesBelongToOneInstallation()
    {
        InstallService::RetryChoices choices;
        const auto row = target(u"Meter"_s);
        auto branch = row.ref;
        branch.branch = u"feature"_s;
        ReleaseInfo release;
        release.version = u"1.0"_s;
        choices.record(row, branch, release, InstallService::Outcome::Failed);
        const auto retry = choices.lookup(row);
        QVERIFY(retry);
        QCOMPARE(retry->ref, branch);
        QCOMPARE(retry->preview.version, release.version);
        auto moved = row;
        moved.path = u"Meter"_s;
        QVERIFY(!choices.lookup(moved));
        QVERIFY(!choices.lookup(row));
        choices.record(row, branch, release, InstallService::Outcome::Failed);
        choices.record(row, branch, release, InstallService::Outcome::Cancelled);
        QVERIFY(!choices.lookup(row));
    }

    void overlappingInstalls()
    {
        OperationManager manager;
        InstallRequest first;
        first.ref = github(u"Meter"_s);
        first.target = InstallTarget{.name = u"Meter"_s, .folder = FolderName::parse(u"Custom"_s)};
        {
            const InstallService::Reservation running(manager, first);
            QVERIFY(running.acquired());
            auto other = first;
            other.ref = github(u"Other"_s);
            other.target->name = u"Other"_s;
            other.target->folder = FolderName::parse(u"custom"_s);
            QVERIFY(!InstallService::Reservation(manager, other).acquired());
            other.target->folder.reset();
            QVERIFY(InstallService::Reservation(manager, other).acquired());
            other.ref = first.ref;
            other.ref.branch = u"next"_s;
            QVERIFY(!InstallService::Reservation(manager, other).acquired());
            other.target.reset();
            QVERIFY(!InstallService::Reservation(manager, other).acquired());
        }
        QVERIFY(!manager.mutating());
    }

    void batchCountsStaleAndCancelled()
    {
        const auto first = target(u"First"_s);
        const auto second = target(u"Second"_s);
        const auto last = target(u"Last"_s);
        const QStringList selected{first.name, second.name, second.name, last.name, u"Missing"_s};
        std::stop_source stop;
        QStringList started;
        const auto start = [&](const UpdateService::Target &item, qsizetype, qsizetype)
            -> std::optional<QCoro::Task<InstallService::Outcome>> {
            started << item.name;
            if (item.name == first.name)
                return std::nullopt;
            stop.request_stop();
            return updated();
        };
        const auto counts = QCoro::waitFor(InstallService::updateBatch({first, second, last}, selected, stop.get_token(), start));
        QCOMPARE(started, QStringList({first.name, second.name}));
        QCOMPARE(counts.updated, 1);
        QCOMPARE(counts.skipped, 2);
        QCOMPARE(counts.cancelled, 1);
        QCOMPARE(counts.failed, 0);
        QVERIFY(counts.needsRescan());
    }

    void pinnedReleaseSkipsLatestLookup()
    {
        QTemporaryDir tmp;
        FakeHttpClient http;
        TokenStore tokens(TokenStore::Backing::Memory);
        ProviderRegistry registry(http, tokens);
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        InstallRequest request;
        request.ref = github(u"Meter"_s);
        request.addonsRoot = tmp.filePath(u"Addons"_s);
        auto *provider = registry.forType(request.ref.type);
        QVERIFY(provider);
        Installer installer(http, db);
        const auto failed = QCoro::waitFor(InstallService::execute(installer, provider, request, {}, {}));
        QVERIFY(!failed);
        QCOMPARE(failed.error().stage, InstallService::Stage::Fetch);
        http.requested.clear();

        QFile zip(tmp.filePath(u"archive.zip"_s));
        QVERIFY(test::makeZip(zip.fileName(), {{u"Meter/"_s + test::kManifestFile, test::manifest(u"Meter"_s)}}));
        QVERIFY(zip.open(QIODevice::ReadOnly));
        const auto url = u"https://x/Meter.zip"_s;
        http.on(url, 200, zip.readAll());
        ReleaseInfo release;
        release.version = u"v2"_s;
        release.assets.append({.name = u"Meter.zip"_s, .url = QUrl(url)});
        QString resolved;
        InstallService::Events events;
        events.resolved = [&resolved](const ReleaseInfo &info) { resolved = info.version; };
        const auto result = QCoro::waitFor(InstallService::execute(installer, provider, request, release, std::move(events)));
        QVERIFY(result);
        QCOMPARE(resolved, release.version);
        QCOMPARE(http.requested, QStringList{url});
        const auto saved = db.get(u"Meter"_s);
        QVERIFY(saved);
        QCOMPARE(saved->trackedVersion, release.version);
    }
};

QTEST_GUILESS_MAIN(TstInstallService)
#include "tst_installservice.moc"

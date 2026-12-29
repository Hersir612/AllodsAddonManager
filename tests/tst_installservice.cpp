// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/InstallService.h"
#include "core/HttpStatus.h"
#include "core/Database.h"
#include "core/TokenStore.h"
#include "providers/ProviderRegistry.h"
#include "providers/AlloderProvider.h"
#include <QJsonArray>
#include <QJsonDocument>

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

    void alloderBatchById();
    void alloderConsentAndProxyDownload();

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

void TstInstallService::alloderBatchById()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    std::vector<UpdateService::Target> targets;
    QJsonArray rows;
    constexpr int kBatchSize = 50;
    constexpr int kAddonCount = kBatchSize + 1;
    for (int id = 1; id <= kAddonCount; ++id) {
        const QString name = QString::number(id);
        auto ref = registry.alloder().parseRef(u"alloder:"_s + name);
        QVERIFY(ref);
        targets.push_back({.name = name, .ref = *ref, .path = name});
        rows.push_back(QJsonObject{{u"id"_s, id}, {u"lastVersion"_s, name}});
    }
    targets.push_back(targets.front());
    const auto batch = u"https://aam.timurlyashev.su/v1/alloder/addons/info/"_s;
    for (int offset : {0, kBatchSize}) {
        QJsonArray reply;
        QStringList ids;
        for (int j = offset; j < std::min(offset + kBatchSize, kAddonCount); ++j) {
            const auto row = rows.at(j);
            ids << QString::number(row.toObject().value(u"id"_s).toInt());
            reply.prepend(row);
        }
        http.on(batch + ids.join(u','), httpStatus::kOk, QJsonDocument(reply).toJson());
    }
    int count = 0;
    QCoro::waitFor(UpdateService::check(&registry, std::move(targets), {}, std::nullopt,
                                        [&count](const auto &row, const Result<ReleaseInfo> &reply) {
                                            QVERIFY(reply);
                                            QCOMPARE(row.name, reply->version);
                                            ++count;
                                        }));
    QCOMPARE(count, kAddonCount + 1);
    QCOMPARE(http.requested.size(), 2);
}

void TstInstallService::alloderConsentAndProxyDownload()
{
    QTemporaryDir tmp;
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    auto &provider = registry.alloder();
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    const auto page = QStringLiteral("<main><h1>Пользовательское соглашение</h1><p>First "
                                     "<strong>text</strong></p><p>Редакция от 25.12.2026</p></main>")
                          .toUtf8();
    http.on(u"https://alloder.ru/terms"_s, httpStatus::kOk, page);
    const auto terms = QCoro::waitFor(AlloderTerms::fetch(&http));
    QVERIFY(terms);
    QCOMPARE(terms->text, u"First text"_s);
    QVERIFY(!AlloderApproval::check(db, *terms));
    QVERIFY(!AlloderTerms::parse("<main>empty</main>"));
    auto partial = page;
    QVERIFY(!AlloderTerms::parse(partial.replace("</h1>", "</h1><div>additional clause</div>")));
    QVERIFY(terms->accept(db));
    const auto same = AlloderTerms::parse("<header>new</header>" + page);
    QVERIFY(same);
    QVERIFY(AlloderApproval::check(db, *same));
    auto changedPage = page;
    const auto changed = AlloderTerms::parse(changedPage.replace("First", "Updated"));
    QVERIFY(changed);
    QVERIFY(!AlloderApproval::check(db, *changed));
    const auto approval = AlloderApproval::check(db, *terms);
    QVERIFY(approval);
    InstallRequest request;
    const auto parsedRef = provider.parseRef(u"alloder:1"_s);
    QVERIFY(parsedRef);
    request.ref = *parsedRef;
    request.addonsRoot = tmp.filePath(u"Addons"_s);
    http.on(
        u"/v1/alloder/addons/1"_s, httpStatus::kOk,
        R"({"id":1,"title":"Meter","version":"1.0","author":{"name":"Alice"},"license":{"name":"MIT","text":"Full license"},"file":{"name":"Meter.pak","revision":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}})");
    auto release = QCoro::waitFor(provider.fetchLatest(request.ref));
    QVERIFY(release && release->alloder);
    QCOMPARE(release->alloder->license, u"MIT\nFull license"_s);
    QCOMPARE(release->alloder->author, u"Alice"_s);
    QVERIFY(!http.requested.isEmpty());
    QVERIFY(!release->assets.isEmpty());
    const auto path = http.requested.last() + u"/download?revision="_s + QString(64, u'a') + u"&tnc_read=true"_s;
    const auto download = provider.buildDownload(request.ref, release->assets.first());
    QVERIFY(download.credentials.isEmpty());
    QVERIFY(download.rejectRedirects);
    QCOMPARE(download.url.toString(), path);
    Installer installer(http, db);
    http.requested.clear();
    QVERIFY(!QCoro::waitFor(InstallService::execute(installer, &provider, request, *release, {}, {})));
    QVERIFY(http.requested.empty());
    QFile zip(tmp.filePath(u"archive.zip"_s));
    QVERIFY(test::makeZip(zip.fileName(), {{u"Meter/"_s + test::kManifestFile, test::manifest(u"Meter"_s)}}));
    QVERIFY(zip.open(QIODevice::ReadOnly));
    http.rules.clear();
    http.on(path, httpStatus::kOk, zip.readAll());
    InstallService::Events approved;
    approved.alloder = *approval;
    QVERIFY(QCoro::waitFor(InstallService::execute(installer, &provider, request, *release, std::move(approved))));
    QCOMPARE(http.requested, QStringList{path});
    QVERIFY(db.get(u"Meter"_s));
    http.rules.clear();
    http.on(path, httpStatus::kUnauthorized, "denied");
    release->version = u"2.0"_s;
    InstallService::Events again;
    again.alloder = *approval;
    const auto failed =
        QCoro::waitFor(InstallService::execute(installer, &provider, request, *release, std::move(again)));
    QVERIFY(!failed);
    QCOMPARE(failed.error().error.httpStatus, 401);
    const auto previous = db.get(u"Meter"_s);
    QVERIFY(previous);
    QCOMPARE(previous->trackedVersion, u"1.0"_s);
    QVERIFY(QFileInfo::exists(request.addonsRoot + u"/Meter/"_s + test::kManifestFile));
    QVERIFY(AlloderTerms::revoke(db));
    QVERIFY(!AlloderApproval::check(db, *terms));
}

QTEST_GUILESS_MAIN(TstInstallService)
#include "tst_installservice.moc"

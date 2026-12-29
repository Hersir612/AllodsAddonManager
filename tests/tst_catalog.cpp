// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/CatalogService.h"
#include "core/HttpStatus.h"

#include "core/TokenStore.h"
#include "core/Database.h"
#include "core/InstalledScanner.h"
#include "core/FsUtil.h"
#include "providers/Catalog.h"
#include "providers/GitHubProvider.h"
#include "providers/GitLabProvider.h"
#include "ui/InstallCoordinator.h"
#include "ui/InstalledRows.h"
#include "providers/ProviderRegistry.h"
#include "application/OperationManager.h"
#include "ui/BackupCoordinator.h"
#include "ui/CatalogRows.h"

#include "FakeHttpClient.h"
#include "TestZip.h"

#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <QCoro/QCoroTimer>

#include <memory>
#include <utility>

using namespace aam;
using namespace Qt::StringLiterals;

namespace {

// A catalog service over the fake client, with a scratch screenshot cache.
struct Fixture {
    QTemporaryDir cache;
    FakeHttpClient http;
    TokenStore tokens{TokenStore::Backing::Memory};
    ProviderRegistry registry{http, tokens};
    AddonTableModel installed;
    OperationManager busy;
    CatalogService service{registry, http, &installed, &busy, cache.path()};

    Fixture()
    {
        // Longest URL first: rules match by substring, in insertion order.
        http.on(QStringLiteral("content.alloder.ru/one.png"), httpStatus::kOk, "0123456789abcdef");
        http.on(
            QStringLiteral("/addons/1"), httpStatus::kOk,
            R"({"author":{"name":"Alice"},"license":"MIT","picture":{"data":[{"url":"https://content.alloder.ru/one.png"}]}})");
        http.on(QStringLiteral("/addons/2"), 200, R"({"picture":{"data":[]}})");
    }

    void serveCatalog(const QByteArray &titles)
    {
        http.rules.removeIf([](const FakeHttpClient::Rule &r) { return r.urlContains == QStringLiteral("/addons?"); });
        http.on(QStringLiteral("/addons?"), 200,
                R"({"data":[)" + titles + R"(],"pagination":{"page":1,"pageSize":100,"pageCount":1}})");
    }

    [[nodiscard]] QStringList cachedFiles() const
    {
        return QDir(cache.path()).entryList(QDir::Files | QDir::Hidden);
    }
};

QByteArray twoAddons()
{
    return QByteArrayLiteral(R"({"id":1,"title":"One"},{"id":2,"title":"Two"})");
}

} // namespace

class TstCatalog : public QObject {
    Q_OBJECT
private slots:
    void screenshotIsCachedOnce();
    void cancelledScreenshotIsNotCached();
    void failedScreenshotIsNotCached();
    void cacheNameNeverComesFromTheUrl_data();
    void cacheNameNeverComesFromTheUrl();
    void supersededSearchDoesNotReplaceTheNewerOne();
    void pendingSearchCanOutliveItsServiceAndOperationManager();
    void pendingChecksAndUpdatesSurviveCoordinatorDestruction();
    void cancellingCheckRetryPreservesFailure();
    void duplicateNamesAreNotTargets();
    void batchRescansOnce();
    void sameAddonFromSeveralSourcesIsOneRow();
    void installedAddonsAreMarked();
    void seedAndSettingsPersist();
    void manualCheckRefreshesCatalog();
    void queuedRowChecks();
    void gitlabWarningKeepsOtherSources();
    void manualUniverseFromDisk();
    void lateSearchKeepsCheckedRelease();
    void checkedReleaseUpdatesWholeBundle();
    void checkedReleaseKeepsCatalogMetadata();
    void cancelledSearchKeepsReplacementNotice();
    void versionOriginsFollowSource();
    void githubPriorityAndAlloderDetails();
    void globalSearchScopedAndFiltered();
    void manualInstallAmbiguity();
    void selectedDoesNotReinstallAndCheckRetryDoesNotInstall();
    void previewKeepsSourceChoice();
    void globalSearchReportsPartialFailure();
    void changedAuthorsInvalidatePendingCheck();
    void cancelReplacementCheck();
    void invalidAuthorSettingsRequireConfirmation();
};

void TstCatalog::screenshotIsCachedOnce()
{
    Fixture f;
    f.serveCatalog(twoAddons());
    f.service.loadCatalog({});
    QCOMPARE(f.service.model()->rowCount(), 2);

    const QSignalSpy ready(&f.service, &CatalogService::catalogDetailsReady);
    f.service.fetchCatalogDetails(0);
    QCOMPARE(ready.size(), 1);
    const QStringList shots = ready.at(0).at(1).toStringList();
    QCOMPARE(shots.size(), 1);
    QFile shot(shots.at(0));
    QVERIFY(shot.open(QIODevice::ReadOnly));
    QCOMPARE(shot.readAll(), QByteArray("0123456789abcdef"));
    QCOMPARE(f.cachedFiles().size(), 1); // no temporary left beside it

    // Re-selecting is served from the session cache: no further requests.
    const qsizetype requests = f.http.requested.size();
    f.service.fetchCatalogDetails(0);
    QCOMPARE(ready.size(), 2);
    QCOMPARE(f.http.requested.size(), requests);
}

void TstCatalog::cancelledScreenshotIsNotCached()
{
    Fixture f;
    f.serveCatalog(twoAddons());
    f.service.loadCatalog({});

    // The user moves to another row while the screenshot of the first is half
    // downloaded. The half must not stay behind under the cached name, where it
    // would pass for the picture on every later visit.
    QSignalSpy ready(&f.service, &CatalogService::catalogDetailsReady);
    f.http.duringDownload = [&f] {
        f.http.duringDownload = nullptr;
        f.service.fetchCatalogDetails(1);
    };
    f.service.fetchCatalogDetails(0);
    QVERIFY2(f.cachedFiles().isEmpty(), qPrintable(f.cachedFiles().join(QLatin1Char(' '))));
    for (const auto &emission : ready)
        QVERIFY(emission.at(0).toString() != QStringLiteral("One")); // the stale result is dropped

    // Coming back fetches it again, whole.
    f.service.fetchCatalogDetails(0);
    QCOMPARE(ready.last().at(0).toString(), QStringLiteral("One"));
    QCOMPARE(ready.last().at(1).toStringList().size(), 1);
    QCOMPARE(QFileInfo(ready.last().at(1).toStringList().at(0)).size(), 16);
}

void TstCatalog::failedScreenshotIsNotCached()
{
    Fixture f;
    HttpResponse serverError;
    serverError.status = 500;
    f.http.rules.prepend(
        {.urlContains = QStringLiteral("content.alloder.ru/one.png"), .response = serverError, .verb = QString()});
    f.serveCatalog(twoAddons());
    f.service.loadCatalog({});

    const QSignalSpy ready(&f.service, &CatalogService::catalogDetailsReady);
    f.service.fetchCatalogDetails(0);
    QCOMPARE(ready.size(), 1);
    QVERIFY(ready.at(0).at(1).toStringList().isEmpty());
    QVERIFY(f.cachedFiles().isEmpty());
}

void TstCatalog::cacheNameNeverComesFromTheUrl_data()
{
    QTest::addColumn<QString>("url");
    QTest::addColumn<QString>("suffix");
    QTest::newRow("png") << QStringLiteral("https://h/a/b.png") << QStringLiteral("png");
    QTest::newRow("upper") << QStringLiteral("https://h/a/b.JPG") << QStringLiteral("jpg");
    QTest::newRow("none") << QStringLiteral("https://h/a/b") << QStringLiteral("img");
    QTest::newRow("exe") << QStringLiteral("https://h/a/b.exe") << QStringLiteral("img");
    QTest::newRow("stream") << QStringLiteral("https://h/a/b.png:evil") << QStringLiteral("img");
    QTest::newRow("slash") << QStringLiteral("https://h/a/b.p%2F..%2Fng") << QStringLiteral("img");
}

void TstCatalog::cacheNameNeverComesFromTheUrl()
{
    QFETCH(QString, url);
    QFETCH(QString, suffix);
    const QString path = CatalogService::screenshotCachePath(QStringLiteral("/cache"), QUrl(url));
    const static QRegularExpression shape(QStringLiteral("^/cache/[0-9a-f]{40}\\.[a-z]+$"));
    QVERIFY2(shape.match(path).hasMatch(), qPrintable(path));
    QCOMPARE(QFileInfo(path).suffix(), suffix);
}

void TstCatalog::supersededSearchDoesNotReplaceTheNewerOne()
{
    // Search "one" is still waiting for its source when the user searches "two".
    // "two" finishes first and is on screen; "one" must not overwrite it when it
    // finally lands.
    Fixture f;
    f.serveCatalog(twoAddons());
    f.http.duringGet = [&f] {
        f.http.duringGet = nullptr;
        f.service.loadCatalog(QStringLiteral("two"));
    };
    f.service.loadCatalog(QStringLiteral("one"));

    QCOMPARE(f.service.model()->rowCount(), 1);
    QCOMPARE(f.service.model()->nameAt(0), QStringLiteral("Two"));
}

namespace {
class DeferredHttpClient : public FakeHttpClient {
public:
    explicit DeferredHttpClient(QString deferredPart = {}) : m_deferredPart(std::move(deferredPart)) {}

    QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token) override
    {
        if (!req.url.toString().contains(m_deferredPart))
            co_return co_await FakeHttpClient::get(std::move(req), token);
        QTimer timer;
        timer.setSingleShot(true);
        timer.start(0);
        co_await qCoro(timer).waitForTimeout();
        m_finished = true;
        co_return co_await FakeHttpClient::get(std::move(req), token);
    }

    [[nodiscard]] bool finished() const { return m_finished; }

private:
    QString m_deferredPart;
    bool m_finished = false;
};
} // namespace

void TstCatalog::pendingSearchCanOutliveItsServiceAndOperationManager()
{
    DeferredHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    AddonTableModel installed;
    auto busy = std::make_unique<OperationManager>();
    auto service = std::make_unique<CatalogService>(registry, http, &installed, busy.get(), QString());
    service->loadCatalog({});
    QVERIFY(busy->isBusy());
    service.reset();
    busy.reset();
    QTRY_VERIFY(http.finished());
    QVERIFY(http.requested.isEmpty()); // destruction cancelled the pending search
}

namespace {
AddonInfo offer(const QString &name, SourceType type, const QString &version, const QString &description = {})
{
    AddonInfo info;
    info.name = name;
    info.latestVersion = version;
    info.description = description;
    info.sourceRef.type = type;
    return info;
}
} // namespace

void TstCatalog::sameAddonFromSeveralSourcesIsOneRow()
{
    // The same addon under slightly different spellings, offered three times.
    const QList<AddonRow> rows = buildCatalogRows(
        {offer(QStringLiteral("Modern UI"), SourceType::GitHub, QStringLiteral("3.0")),
         offer(QStringLiteral("ModernUI"), SourceType::Alloder, QStringLiteral("3.1"), QStringLiteral("from alloder")),
         offer(QStringLiteral("modernui"), SourceType::GitLab, QStringLiteral("3.2")),
         offer(QStringLiteral("Other"), SourceType::Alloder, QStringLiteral("1.0")),},
        {});
    QCOMPARE(rows.size(), 2);
    const AddonRow &merged = rows.at(0);
    QCOMPARE(merged.name(), QStringLiteral("Modern UI")); // the first spelling seen names the row
    QCOMPARE(merged.sources.size(), 3);
    // Own GitLab first, then alloder.ru, then GitHub — whatever order they came in.
    QCOMPARE(merged.sources.all().at(0).ref.type, SourceType::GitLab);
    QCOMPARE(merged.sources.all().at(1).ref.type, SourceType::Alloder);
    QCOMPARE(merged.sources.all().at(2).ref.type, SourceType::GitHub);
    QCOMPARE(merged.sources.activeIndex(), 0);
    QCOMPARE(merged.source(), merged.sources.all().at(0).ref);
    QCOMPARE(merged.update.latestVersion, QStringLiteral("3.2"));
    QVERIFY(merged.catalog);
    QCOMPARE(merged.catalog->description, QStringLiteral("from alloder")); // first non-empty description
    QCOMPARE(merged.operation.phase, RowPhase::NotInstalled);
}

void TstCatalog::installedAddonsAreMarked()
{
    AddonRow managed;
    managed.installed.name = QStringLiteral("ModernUI");
    managed.installed.trackedVersion = QStringLiteral("3.0");
    managed.installed.managed = true;
    AddonRow unmanaged = managed;
    unmanaged.installed.name = QStringLiteral("Loose");
    unmanaged.installed.managed = false;
    AddonRow missing = managed;
    missing.installed.name = QStringLiteral("Gone");
    missing.missing = true;

    const QList<AddonRow> rows = buildCatalogRows(
        {offer(QStringLiteral("Modern UI"), SourceType::Alloder, QStringLiteral("3.1")),
         offer(QStringLiteral("Loose"), SourceType::Alloder, QStringLiteral("1.0")),
         offer(QStringLiteral("Gone"), SourceType::Alloder, QStringLiteral("1.0")),},
        {managed, unmanaged, missing});
    QCOMPARE(rows.size(), 3);
    QCOMPARE(rows.at(0).operation.phase, RowPhase::UpdateAvailable);
    QVERIFY(rows.at(0).update.hasUpdate);
    QCOMPARE(rows.at(0).installed.version(), QStringLiteral("3.0"));
    QCOMPARE(rows.at(1).operation.phase, RowPhase::NotInstalled); // on disk but not ours to manage
    QCOMPARE(rows.at(2).operation.phase, RowPhase::NotInstalled); // tracked, but its folder is gone

    AddonRow universe;
    universe.installed.name = u"Universe"_s;
    universe.installed.author = u"OLDodin"_s;
    universe.installed.trackedVersion = u"3.4.11"_s;
    auto latest = offer(universe.installed.name, SourceType::GitHub, u"3.4.12"_s);
    latest.sourceRef.owner = latest.author = universe.installed.author;
    latest.sourceRef.repo = universe.installed.name;
    const auto match = buildCatalogRows({latest}, {universe}, {universe.installed.author});
    QCOMPARE(match.first().installed.version(), universe.installed.version());
    QCOMPARE(match.first().operation.phase, RowPhase::UpdateAvailable);
    QVERIFY(!match.first().installed.managed);
    const auto duplicate = buildCatalogRows({latest}, {universe, universe}, {universe.installed.author});
    QCOMPARE(duplicate.first().operation.phase, RowPhase::NotInstalled);
    const auto global = buildCatalogRows({latest}, {universe}, {});
    QCOMPARE(global.first().operation.phase, RowPhase::NotInstalled);
    auto translated = offer(u"Интерфейс"_s, SourceType::Alloder, u"3.4.10"_s);
    translated.fileName = u"Universe.pak"_s;
    const auto grouped = buildCatalogRows({translated, latest}, {universe}, {universe.installed.author});
    QCOMPARE(grouped.size(), 1);
    QCOMPARE(grouped.first().installed.version(), universe.installed.version());
    universe.installed.author = u"Other"_s;
    QCOMPARE(buildCatalogRows({latest}, {universe}, {latest.author}).first().operation.phase, RowPhase::NotInstalled);

    SourceRef old;
    old.type = SourceType::GitLab;
    old.host = u"gitlab.timurlyashev.su"_s;
    old.projectId = u"18"_s;
    managed.installed.sourceRef = old;
    managed.sources.add({.ref = old, .version = u"3.0"_s});
    auto github = offer(u"ModernUI"_s, SourceType::GitHub, u"3.1"_s);
    github.sourceRef.owner = u"Hersir612"_s;
    const auto reinstall = buildCatalogRows({github}, {managed}, {u"Hersir612"_s});
    QCOMPARE(reinstall.size(), 1);
    QCOMPARE(reinstall.first().source(), old);
    QCOMPARE(reinstall.first().sources.size(), 2);
}

void TstCatalog::manualUniverseFromDisk()
{
    const QTemporaryDir tmp;
    const auto path = tmp.filePath(u"Universe/"_s);
    QVERIFY(FsUtil::writeFileAtomic(path + test::kManifestFile,
        "<UIAddon><Name>Universe</Name><userAddonInfo><author>OLDodin</author>"
        "<version></version></userAddonInfo></UIAddon>"));
    QVERIFY(FsUtil::writeFileAtomic(path + u"name.txt",
        QByteArray::fromHex("fffe55006e00690076006500720073006500200076002e0033002e0034002e0031003100")));
    const auto installed = buildInstalledRows(InstalledScanner::scan(tmp.path()), {}, {});
    QCOMPARE(installed.size(), 1);
    Fixture f;
    const QStringList authors{u"OLDodin"_s};
    f.registry.github().configure(authors, {});
    const auto rows = buildCatalogRows(f.registry.github().catalog(u"Universe"_s), installed, authors);
    const auto match = std::ranges::find(rows, u"Universe"_s, &AddonRow::name);
    QVERIFY(match != rows.cend());
    QCOMPARE(match->installed.version(), u"3.4.11"_s);
    QCOMPARE(match->operation.phase, RowPhase::UpdateAvailable);
    QVERIFY(!match->installed.managed);
}

void TstCatalog::gitlabWarningKeepsOtherSources()
{
    Fixture f;
    f.serveCatalog(twoAddons());
    f.registry.gitlab().setBrowseSource(u"gitlab.example"_s, u"team"_s);
    f.http.on(u"users/team/projects"_s, 503, "{}");
    const auto catalog = QCoro::waitFor(browse(&f.registry, {}, {}));
    QCOMPARE(catalog.offers.size(), 2U);
    QCOMPARE(catalog.warnings.size(), 1);
    QCOMPARE(catalog.warnings.first().httpStatus, 503);
}

void TstCatalog::queuedRowChecks()
{
    DeferredHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    OperationManager busy;
    AddonTableModel model;
    QList<AddonRow> rows;
    for (const auto &name : {u"First"_s, u"Second"_s}) {
        AddonRow row;
        row.installed.name = name;
        row.installed.managed = true;
        const auto ref = registry.github().parseRef(u"Author/" + name);
        QVERIFY(ref);
        row.installed.sourceRef = *ref;
        row.sources.add({.ref = *ref, .version = {}});
        rows.append(row);
    }
    model.setRows(rows);
    InstallCoordinator installer(http, db, registry, &model, &busy,
                                 [] { return QString(); }, [] { return TextEncoding::Utf8; });
    http.on(u"/releases?"_s, 200,
            R"([{"tag_name":"v2","assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])");
    const auto queue = [&] {
        for (const auto &name : {u"First"_s, u"Second"_s, u"First"_s, u"Second"_s})
            installer.checkForUpdates(busy.token(), InstallCoordinator::Check::Manual, name);
    };
    queue();
    QVERIFY(busy.isBusy());
    busy.cancel();
    QTRY_VERIFY(!busy.isBusy());
    QVERIFY(http.requested.isEmpty());
    std::stop_source other;
    installer.checkForUpdates(busy.token(), InstallCoordinator::Check::Background, u"First"_s);
    installer.checkForUpdates(other.get_token(), InstallCoordinator::Check::Manual, u"Second"_s);
    other.request_stop();
    QTRY_VERIFY(!busy.isBusy());
    QCOMPARE(http.requested.size(), 1);
    QVERIFY(http.requested.first().contains(u"/First/"));
    http.requested.clear();
    queue();
    QTRY_VERIFY(!busy.isBusy());
    QCOMPARE(http.requested.size(), 2);
    for (const auto &row : model.rows()) {
        QCOMPARE(row.update.latestVersion, u"v2"_s);
        QVERIFY(!row.operation.checking);
    }
}

void TstCatalog::manualCheckRefreshesCatalog()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    auto &gh = f.registry.github();
    gh.configure({u"Author"_s}, f.cache.path());
    f.serveCatalog(R"({"id":1,"title":"Meter","version":"v5"})");
    f.http.on(u"/users/"_s, 200, R"([{"name":"Meter","language":"Lua"}])");
    f.http.on(u"/releases?"_s, 200, R"([{"tag_name":"v1","assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])");
    const auto ref = gh.parseRef(u"Author/Meter"_s);
    QVERIFY(ref);
    AddonRow row;
    row.installed.name = u"Meter"_s;
    row.installed.managed = true;
    row.installed.trackedVersion = u"v1"_s;
    row.installed.sourceRef = *ref;
    row.sources.add({.ref = *ref, .version = {}});
    f.installed.setRows({row});
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [] { return QString(); }, [] { return TextEncoding::Cp1251; });
    connect(&installer, &InstallCoordinator::releaseChecked, &f.service, &CatalogService::releaseChecked);
    f.service.loadCatalog({});
    auto *model = f.service.model();
    QCOMPARE(model->rowCount(), 1);
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v1"_s);
    QCOMPARE(model->rowAt(0)->sources.size(), 2);
    f.http.rules.last().response.body = R"([{"tag_name":"v2","assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])";
    installer.checkForUpdates({}, InstallCoordinator::Check::Background);
    QCOMPARE(f.installed.rowAt(0)->update.latestVersion, u"v1"_s);
    QCOMPARE(f.http.requested.filter(u"/releases?"_s).size(), 1);
    installer.checkForUpdates({});
    QCOMPARE(f.http.requested.filter(u"/releases?"_s).size(), 2);
    QCOMPARE(f.installed.rowAt(0)->update.latestVersion, u"v2"_s);
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v2"_s);
    QVERIFY(model->rowAt(0)->update.hasUpdate);
    f.service.syncInstalled();
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v2"_s);

    const auto source = model->index(0, col(TableColumn::Source));
    QVERIFY(model->setData(source, 1, AddonTableModel::ActiveSourceRole));
    QCOMPARE(model->rowAt(0)->source().type, SourceType::Alloder);
    f.http.rules.last().response.body = R"([{"tag_name":"v3","assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])";
    // A repeat uses the previous manual answer. Changing account must
    // force a new check, even if the previous one just finished.
    installer.checkForUpdates({});
    QCOMPARE(f.http.requested.filter(u"/releases?"_s).size(), 2);
    QCOMPARE(model->rowAt(0)->sources.all().first().version, u"v2"_s);
    QVERIFY(f.tokens.setToken(u"github.com"_s, u"other"_s));
    installer.checkForUpdates({});
    QCOMPARE(model->rowAt(0)->source().type, SourceType::Alloder);
    QCOMPARE(model->rowAt(0)->sources.all().first().version, u"v3"_s);
    f.http.failOn(u"/releases?"_s);
    QVERIFY(f.tokens.setToken(u"github.com"_s, {}));
    installer.checkForUpdates({});
    QCOMPARE(f.installed.rowAt(0)->operation.phase, RowPhase::CheckError);
    QCOMPARE(model->rowAt(0)->sources.all().first().version, u"v3"_s);
    const auto cached = gh.catalog();
    QCOMPARE(cached.size(), 1);
    QCOMPARE(cached.front().latestVersion, u"v3"_s);
}

void TstCatalog::lateSearchKeepsCheckedRelease()
{
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    const auto global = u"search/repositories"_s;
    DeferredHttpClient http(global);
    http.on(global, 200, R"({"items":[]})");
    http.on(u"/addons?"_s, 200, R"({"data":[],"pagination":{"page":1,"pageSize":100,"pageCount":1}})");
    http.on(u"/users/"_s, 200, R"([{"name":"Meter","language":"Lua"}])");
    http.on(u"/releases?"_s, 200, R"([{"tag_name":"v1","assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])");
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    auto &gh = registry.github();
    gh.configure({u"Author"_s}, {});
    QVERIFY(QCoro::waitFor(gh.refresh({})).empty());
    const auto ref = gh.parseRef(u"Author/Meter"_s);
    QVERIFY(ref);
    AddonRow row;
    row.installed.name = u"Meter"_s;
    row.installed.managed = true;
    row.installed.trackedVersion = u"v1"_s;
    row.installed.sourceRef = *ref;
    row.sources.add({.ref = *ref, .version = u"v1"_s});
    AddonTableModel installed;
    installed.setRows({row});
    OperationManager busy;
    CatalogService service(registry, http, &installed, &busy, {});
    InstallCoordinator installer(http, db, registry, &installed, &busy,
                                 [] { return QString(); }, [] { return TextEncoding::Cp1251; });
    connect(&installer, &InstallCoordinator::releaseChecked, &service, &CatalogService::releaseChecked);
    // Only the global search is suspended. The snapshot of the author's
    // releases has already been taken when the manual check starts.
    service.loadCatalog(row.installed.name);
    const auto *model = service.model();
    QVERIFY(busy.isBusy());
    QCOMPARE(model->rowCount(), 1);
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v1"_s);
    http.rules.last().response.body = R"([{"tag_name":"v2","published_at":"2026-03-04T12:00:00Z",
        "assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])";
    installer.checkForUpdates({});
    const auto published = QDateTime::fromString(u"2026-03-04T12:00:00Z"_s, Qt::ISODate);
    QVERIFY(!http.finished());
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v2"_s);
    QVERIFY(model->rowAt(0)->catalog);
    QCOMPARE(model->rowAt(0)->catalog->updatedAt, published);
    QTRY_VERIFY(!busy.isBusy());
    QVERIFY(http.finished());
    QCOMPARE(model->rowCount(), 1);
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v2"_s);
    QVERIFY(model->rowAt(0)->catalog);
    QCOMPARE(model->rowAt(0)->catalog->updatedAt, published);
    QVERIFY(model->rowAt(0)->update.hasUpdate);
    service.syncInstalled();
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v2"_s);
}

void TstCatalog::checkedReleaseUpdatesWholeBundle()
{
    Fixture f;
    f.registry.github().configure({}, {});
    const auto ref = f.registry.github().parseRef(u"Author/Bundle"_s);
    QVERIFY(ref);
    AddonRow first;
    first.installed.name = u"Meter"_s;
    first.installed.managed = true;
    first.installed.trackedVersion = u"v1"_s;
    first.installed.sourceRef = *ref;
    first.sources.add({.ref = *ref, .version = u"v1"_s});
    auto second = first;
    second.installed.name = u"Companion"_s;
    f.installed.setRows({first, second});
    f.serveCatalog(R"({"id":1,"title":"Meter","version":"v5","updatedAt":"2026-02-03T00:00:00Z"},
                      {"id":2,"title":"Companion","version":"v6","updatedAt":"2026-02-03T00:00:00Z"})");
    f.service.loadCatalog({});
    const auto *model = f.service.model();
    QCOMPARE(model->rowCount(), 2);
    f.service.releaseChecked({.ref = *ref, .version = u"v2"_s},
                             QDateTime::fromString(u"2026-03-04T12:00:00Z"_s, Qt::ISODate));
    for (const auto &row : model->rows()) {
        QCOMPARE(row.source(), *ref);
        QCOMPARE(row.update.latestVersion, u"v2"_s);
        QCOMPARE(row.operation.phase, RowPhase::UpdateAvailable);
        QVERIFY(row.update.hasUpdate);
        // Alloder supplies the description and date for these two entries.
        QVERIFY(row.catalog);
        QCOMPARE(row.catalog->updatedAt, QDateTime::fromString(u"2026-02-03T00:00:00Z"_s, Qt::ISODate));
    }
}

void TstCatalog::checkedReleaseKeepsCatalogMetadata()
{
    Fixture f;
    auto &gh = f.registry.github();
    gh.configure({u"Author"_s}, f.cache.path());
    f.serveCatalog({});
    f.http.on(u"/users/"_s, 200, R"([{"name":"Meter","language":"Lua"}])");
    f.http.on(u"/releases?"_s, 200, R"([{"tag_name":"v1","published_at":"2026-01-01T00:00:00Z",
        "assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])");
    SourceRef tracked;
    tracked.type = SourceType::Alloder;
    tracked.addonId = u"1"_s;
    AddonRow row;
    row.installed.name = u"Meter"_s;
    row.installed.managed = true;
    row.installed.trackedVersion = u"v1"_s;
    row.installed.sourceRef = tracked;
    row.sources.add({.ref = tracked, .version = u"v1"_s});
    f.installed.setRows({row});
    f.service.loadCatalog({});
    const auto *model = f.service.model();
    QCOMPARE(model->rowCount(), 1);
    QCOMPARE(model->rowAt(0)->source(), tracked);
    // The Alloder entry came from the installation record, not from Browse.
    const auto published = QDateTime::fromString(u"2026-02-01T00:00:00Z"_s, Qt::ISODate);
    f.service.releaseChecked({.ref = tracked, .version = u"v2"_s}, published);
    QVERIFY(model->rowAt(0)->catalog);
    QCOMPARE(model->rowAt(0)->catalog->updatedAt, QDateTime::fromString(u"2026-01-01T00:00:00Z"_s, Qt::ISODate));
    const auto ref = gh.parseRef(u"author/meter"_s);
    QVERIFY(ref);
    f.service.releaseChecked({.ref = *ref, .version = u"v3"_s}, published);
    QVERIFY(model->rowAt(0)->catalog);
    QCOMPARE(model->rowAt(0)->catalog->updatedAt, published);
    QCOMPARE(model->rowAt(0)->source(), tracked);
    QCOMPARE(model->rowAt(0)->update.latestVersion, u"v2"_s);
    QCOMPARE(model->rowAt(0)->sources.size(), 2);
    QCOMPARE(model->rowAt(0)->sources.all().first().version, u"v3"_s);
    f.service.syncInstalled();
    QVERIFY(model->rowAt(0)->catalog);
    QCOMPARE(model->rowAt(0)->catalog->updatedAt, published);
    QCOMPARE(model->rowAt(0)->sources.all().first().version, u"v3"_s);
}

void TstCatalog::cancelledSearchKeepsReplacementNotice()
{
    DeferredHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    registry.github().configure({}, {});
    AddonTableModel installed;
    OperationManager busy;
    CatalogService service(registry, http, &installed, &busy, {});
    const QSignalSpy notices(&service, &CatalogService::catalogNotice);
    service.loadCatalog(u"first"_s);
    QVERIFY(busy.isBusy());
    connect(service.model(), &QAbstractItemModel::modelReset, &service,
            [&service] { service.loadCatalog(u"second"_s); }, Qt::SingleShotConnection);
    service.cancel();
    QVERIFY(notices.size() >= 2);
    QVERIFY(!notices.last().first().toString().isEmpty());
    QTRY_VERIFY(!busy.isBusy());
}

void TstCatalog::versionOriginsFollowSource()
{
    auto builtIn = offer(u"Meter"_s, SourceType::GitHub, u"v1"_s);
    builtIn.versionOrigin = VersionOrigin::BuiltIn;
    builtIn.sourceRef.owner = u"One"_s;
    builtIn.sourceRef.repo = u"Meter"_s;
    auto stale = builtIn;
    stale.sourceRef.owner = u"Two"_s;
    stale.versionOrigin = VersionOrigin::StaleCache;
    stale.prerelease = true;
    AddonTableModel model;
    model.setRows(buildCatalogRows({builtIn, stale}, {}, {u"One"_s, u"Two"_s}));
    QCOMPARE(model.rowCount(), 1);
    const auto index = model.index(0, col(TableColumn::Available));
    QCOMPARE(index.data().toString(), u"v1 (built-in)"_s);
    QVERIFY(index.data(AddonTableModel::SourceNamesRole).toStringList().last().contains(u"stale cache"));
    QVERIFY(model.setData(index, 1, AddonTableModel::ActiveSourceRole));
    QCOMPARE(index.data().toString(), u"v1 (pre-release) (stale cache)"_s);
    QCOMPARE(model.rowAt(0)->update.latestVersion, u"v1"_s);
}

void TstCatalog::seedAndSettingsPersist()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto path = tmp.filePath(u"settings.db"_s);
    {
        Database db;
        QVERIFY(db.open(path));
        auto settings = CatalogSettings::load(db);
        QVERIFY(settings.nameSpace.isEmpty());
        Fixture f;
        auto &gh = f.registry.github();
        gh.configure(settings.authors, {});
        QCOMPARE(gh.catalog().size(), 31);
        for (const auto &info : gh.catalog())
            QCOMPARE(info.versionOrigin, VersionOrigin::BuiltIn);
        QCOMPARE(gh.catalog(u"WidgetTree"_s).size(), 0);
        QCOMPARE(gh.catalog(u"LibAce"_s).size(), 0);
        const auto bestAutoAccept = gh.catalog(u"BestAutoAccept"_s);
        QCOMPARE(bestAutoAccept.size(), 1);
        QCOMPARE(bestAutoAccept.front().fileName, u"BestAutoAccept.pak"_s);
        QVERIFY(bestAutoAccept.front().prerelease);
        const auto console = gh.catalog(u"Console"_s);
        QCOMPARE(console.size(), 1);
        QCOMPARE(console.front().fileName, u"Console.zip"_s);
        QVERIFY(f.http.requested.isEmpty());
        QVERIFY(db.setSetting(u"gitlabBrowseNamespace"_s, u"team"_s));
        QVERIFY(CatalogSettings::load(db).nameSpace.isEmpty());
        settings.authors = {u"Other"_s, u"OLDodin"_s};
        settings.nameSpace = u"team"_s;
        QVERIFY(settings.save(db));
    }
    {
        Database db;
        QVERIFY(db.open(path));
        auto settings = CatalogSettings::load(db);
        QCOMPARE(settings.authors, QStringList({u"Other"_s, u"OLDodin"_s}));
        QCOMPARE(settings.nameSpace, u"team"_s);
        settings.authors.clear();
        QVERIFY(settings.save(db));
    }
    Database db;
    QVERIFY(db.open(path));
    QVERIFY(CatalogSettings::load(db).authors.isEmpty());
    QCOMPARE(CatalogSettings::load(db).nameSpace, u"team"_s);
}

void TstCatalog::githubPriorityAndAlloderDetails()
{
    Fixture f;
    f.serveCatalog(R"({"id":1,"title":"UniverseMeter","body":"Full description","version":"3.1"})");
    f.registry.github().configure({u"OLDodin"_s}, {});
    f.http.on(u"users/OLDodin/repos"_s, 429, "{}");
    const QSignalSpy status(&f.service, &CatalogService::status);
    f.service.loadCatalog({});
    QCOMPARE(f.service.model()->rowCount(), 16);
    QVERIFY(!status.isEmpty());
    QCOMPARE(status.last().size(), 1);
    QVERIFY(status.last().first().toString().contains(u"Retry at"));
    const auto *row = f.service.model()->rowAt(0);
    QVERIFY(row);
    QCOMPARE(row->source().displayId(), u"OLDodin/UniverseMeter"_s);
    QCOMPARE(row->sources.size(), 2);
    QVERIFY(row->catalog);
    QCOMPARE(row->catalog->description, u"Full description"_s);
    const auto src = f.service.model()->index(0, col(TableColumn::Source));
    const auto labels = src.data(AddonTableModel::SourceNamesRole).toStringList();
    QCOMPARE(labels.size(), 2);
    QCOMPARE(labels.first(), u"GitHub · OLDodin/UniverseMeter · 3.1 (built-in)"_s);
    const QSignalSpy ready(&f.service, &CatalogService::catalogDetailsReady);
    f.service.fetchCatalogDetails(0);
    QCOMPARE(ready.size(), 1);
    QCOMPARE(ready.first().size(), 4);
    const auto notice = ready.first().at(3).value<AlloderNotice>();
    QCOMPARE(notice.author, u"Alice"_s);
    QCOMPARE(notice.license, u"MIT"_s);
    QCOMPARE(ready.first().at(1).toStringList().size(), 1);

    auto global = offer(u"UniverseMeter"_s, SourceType::GitHub, u"2.0"_s);
    global.sourceRef.owner = u"Elsewhere"_s;
    auto custom = global;
    custom.sourceRef.owner = u"Custom"_s;
    const auto seed = f.registry.github().catalog(u"UniverseMeter"_s);
    QCOMPARE(seed.size(), 1);
    const auto ordered = buildCatalogRows(
        {global, offer(u"Universe Meter"_s, SourceType::Alloder, {}), custom,
         offer(u"UniverseMeter"_s, SourceType::GitLab, {}), seed.front(),},
        {}, {u"Custom"_s, u"OLDodin"_s});
    QCOMPARE(ordered.size(), 1);
    const auto &sources = ordered.first().sources.all();
    QCOMPARE(sources.size(), 5);
    QCOMPARE(sources.at(0).ref.owner, u"Custom"_s);
    QCOMPARE(sources.at(1).ref.owner, u"OLDodin"_s);
    QCOMPARE(sources.at(2).ref.type, SourceType::GitLab);
    QCOMPARE(sources.at(3).ref.type, SourceType::Alloder);
    QCOMPARE(sources.at(4).ref.owner, u"Elsewhere"_s);
}

void TstCatalog::globalSearchScopedAndFiltered()
{
    Fixture f;
    f.serveCatalog({});
    f.http.on(u"search/repositories"_s, 200, R"({"items":[
        {"name":"MyAddon","owner":{"login":"Other"},"language":"Lua"},
        {"name":"MyLibrary","owner":{"login":"Other"},"language":"Lua"}]})");
    f.http.on(u"MyAddon/releases?"_s, 200, R"([{"tag_name":"v3","assets":[{"name":"a.zip","browser_download_url":"https://x/a.zip"}]}])");
    f.http.on(u"MyLibrary/releases?"_s, 200, "[]");
    f.service.loadCatalog(u"My"_s);
    QCOMPARE(f.service.model()->rowCount(), 1);
    QCOMPARE(f.service.model()->rowAt(0)->source().displayId(), u"Other/MyAddon"_s);
    QVERIFY(f.http.requested.join(u',').contains(u"My allods"));
}

void TstCatalog::selectedDoesNotReinstallAndCheckRetryDoesNotInstall()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    f.serveCatalog({});
    f.registry.github().configure({}, {});
    AddonRow row;
    row.installed.name = u"Sample"_s;
    row.installed.managed = true;
    row.operation.phase = RowPhase::UpToDate;
    row.installed.trackedVersion = u"1"_s;
    SourceRef ref;
    ref.type = SourceType::GitHub;
    ref.owner = u"One"_s;
    ref.repo = row.installed.name;
    ref.host = u"github.com"_s;
    row.installed.sourceRef = ref;
    row.sources.add({.ref = ref, .version = u"1"_s});
    f.installed.setRows({row});
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [&f] { return f.cache.path(); }, [] { return TextEncoding::Utf8; });
    installer.updateSelected({row.installed.name}, {});
    QVERIFY(f.http.requested.isEmpty());
    row.operation.phase = RowPhase::CheckError;
    f.installed.setRows({row});
    f.http.on(u"/releases?"_s, 200, R"([{"tag_name":"v3","assets":[{"name":"Sample.zip","browser_download_url":"https://x/Sample.zip"}]}])");
    installer.installOrUpdateRow(row.installed.name, {});
    QCOMPARE(f.installed.rowAt(0)->operation.phase, RowPhase::UpdateAvailable);
    QVERIFY(!f.http.requested.contains(u"https://x/Sample.zip"_s));
}

namespace {
[[nodiscard]] AddonRow retryRow()
{
    AddonRow row;
    row.installed.name = u"Shared"_s;
    row.installed.managed = true;
    row.operation.phase = RowPhase::CheckError;
    row.operation.message = u"Previous failure"_s;
    row.installed.trackedVersion = u"1"_s;
    row.update.latestVersion = u"2"_s;
    SourceRef ref;
    ref.type = SourceType::GitHub;
    ref.owner = u"One"_s;
    ref.repo = row.installed.name;
    ref.host = u"github.com"_s;
    row.installed.sourceRef = ref;
    row.sources.add({.ref = ref, .version = row.update.latestVersion});
    return row;
}
} // namespace

void TstCatalog::pendingChecksAndUpdatesSurviveCoordinatorDestruction()
{
    DeferredHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    AddonTableModel installed;
    OperationManager busy;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    auto row = retryRow();
    installed.setRows({row});
    auto makeInstaller = [&] {
        return std::make_unique<InstallCoordinator>(
            http, db, registry, &installed, &busy, [] { return QString(); }, [] { return TextEncoding::Utf8; });
    };
    auto installer = makeInstaller();
    installer->installOrUpdateRow(row.installed.name, {});
    QVERIFY(busy.isBusy());
    installer.reset();
    QTRY_VERIFY(!busy.isBusy());
    QVERIFY(http.requested.isEmpty());

    row.operation.phase = RowPhase::UpdateAvailable;
    row.update.hasUpdate = true;
    installed.setRows({row});
    installer = makeInstaller();
    installer->updateSelected({row.installed.name}, {});
    QVERIFY(busy.isBusy());
    installer.reset();
    QTRY_VERIFY(!busy.isBusy());
    QVERIFY(http.requested.isEmpty());
}

void TstCatalog::cancellingCheckRetryPreservesFailure()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    const auto row = retryRow();
    f.installed.setRows({row});
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [] { return QString(); }, [] { return TextEncoding::Utf8; });
    std::stop_source stop;
    f.http.duringGet = [&] {
        QCOMPARE(f.installed.index(0, 0).data(AddonTableModel::PhaseRole).toInt(),
                 std::to_underlying(RowPhase::Checking));
        stop.request_stop();
    };
    installer.installOrUpdateRow(row.installed.name, stop.get_token());
    QVERIFY(stop.stop_requested());
    QTRY_VERIFY(!f.busy.isBusy());
    const auto *after = f.installed.findByName(row.installed.name);
    QVERIFY(after);
    QVERIFY(!after->operation.checking);
    QCOMPARE(after->operation.phase, RowPhase::CheckError);
    QCOMPARE(after->operation.message, row.operation.message);
    QCOMPARE(after->update.latestVersion, row.update.latestVersion);
    QVERIFY(!after->update.hasUpdate);
}

void TstCatalog::batchRescansOnce()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    QList<AddonRow> rows;
    for (const auto &name : {u"First"_s, u"Second"_s}) {
        auto row = retryRow();
        row.installed.name = name;
        row.installed.path = f.cache.filePath(name + u"-main");
        row.update.hasUpdate = true;
        auto ref = row.source();
        ref.repo = name;
        row.installed.sourceRef = ref;
        row.sources = {{.ref = ref, .version = u"v3"_s}};
        rows.append(row);
        QFile zip(f.cache.filePath(name + u".zip"));
        QVERIFY(test::makeZip(zip.fileName(), {{name + u'/' + test::kManifestFile, test::manifest(name)}}));
        QVERIFY(zip.open(QIODevice::ReadOnly));
        const auto releases = uR"([{"tag_name":"v3","assets":[{"name":"%1.zip","browser_download_url":"https://x/%1.zip"}]}])"_s;
        f.http.on(name + u"/releases?", 200, releases.arg(name).toUtf8());
        f.http.on(name + u".zip", 200, zip.readAll());
    }
    f.installed.setRows(rows);
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [&f] { return f.cache.path(); }, [] { return TextEncoding::Utf8; });
    QSignalSpy scans(&installer, &InstallCoordinator::needsRescan);
    installer.updateAll({});
    QTRY_VERIFY(!f.busy.isBusy());
    QCOMPARE(db.all().size(), 2);
    QCOMPARE(scans.size(), 1);
    for (const auto &row : std::as_const(rows)) {
        QVERIFY(!f.installed.findByName(row.installed.name)->update.hasUpdate);
        QCOMPARE(db.get(row.installed.name)->path, row.installed.path);
    }
}

void TstCatalog::duplicateNamesAreNotTargets()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    auto first = retryRow();
    first.installed.path = f.cache.filePath(u"One"_s);
    first.update.hasUpdate = true;
    auto second = first;
    second.installed.path = f.cache.filePath(u"Two"_s);
    QVERIFY(QDir().mkpath(first.installed.path));
    QVERIFY(QDir().mkpath(second.installed.path));
    f.installed.setRows({first, second});
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [&f] { return f.cache.path(); }, [] { return TextEncoding::Utf8; });
    installer.checkForUpdates({});
    installer.installOrUpdateRow(first.installed.name, {});
    installer.updateSelected({first.installed.name}, {});
    installer.updateAll({});
    installer.install(first.source(), {});
    installer.addByUrl(u"One/Shared"_s, {});
    installer.removeAddon(first.installed.name);
    QVERIFY(f.http.requested.isEmpty());
    QVERIFY(QDir(first.installed.path).exists());
    QVERIFY(QDir(second.installed.path).exists());

    BackupCoordinator backup(f.http, f.tokens, db, &f.installed, &f.busy, [&f] { return f.cache.path(); });
    backup.setBackupRoot(f.cache.path());
    const QSignalSpy rejected(&backup, &BackupCoordinator::status);
    backup.backupSelected({first.installed.name}, {});
    QCOMPARE(rejected.size(), 1);
    QVERIFY(!f.busy.isBusy());
    const auto catalog = buildCatalogRows({offer(first.installed.name, SourceType::GitHub, u"2"_s)}, f.installed.rows(), {});
    QCOMPARE(catalog.size(), 1);
    QVERIFY(catalog.first().ambiguous);

    // The repo and both on-disk folders can differ from the manifest name.
    // Block a third copy from another bundle before publishing any of it.
    QFile zip(f.cache.filePath(u"bundle.zip"_s));
    QVERIFY(test::makeZip(zip.fileName(), {{u"Extra/"_s + test::kManifestFile, test::manifest(u"Extra"_s)},
                                           {u"Other/"_s + test::kManifestFile, test::manifest(first.installed.name)}}));
    QVERIFY(zip.open(QIODevice::ReadOnly));
    f.http.on(u"Other/releases?"_s, 200,
              R"([{"tag_name":"v3","assets":[{"name":"Other.zip","browser_download_url":"https://x/Other.zip"}]}])");
    f.http.on(u"/Other.zip"_s, 200, zip.readAll());
    installer.addByUrl(u"One/Other"_s, {});
    QTRY_VERIFY(!f.busy.isBusy());
    QVERIFY(f.http.requested.contains(u"https://x/Other.zip"_s));
    QVERIFY(!QFileInfo::exists(f.cache.filePath(first.installed.name)));
    QVERIFY(!QFileInfo::exists(f.cache.filePath(u"Extra"_s)));
    QVERIFY(db.all().isEmpty());
}

void TstCatalog::manualInstallAmbiguity()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    f.serveCatalog({});
    f.registry.github().configure({u"One"_s, u"Two"_s}, {});
    f.http.on(u"/users/"_s, 200, R"([{"name":"Sample","language":"Lua"}])");
    f.http.on(u"/releases?"_s, 200, R"([{"tag_name":"v3","assets":[{"name":"Sample.pak","browser_download_url":"https://x/Sample.pak"}]}])");
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [] { return QString(); }, [] { return TextEncoding::Utf8; });
    AddonRow row;
    row.installed.name = u"Sample"_s;
    row.installed.trackedVersion = u"v1"_s;
    f.installed.setRows({row});
    installer.checkForUpdates({});
    const auto *ambiguous = f.installed.rowAt(0);
    QVERIFY(ambiguous);
    QVERIFY(!ambiguous->source().isValid());
    QCOMPARE(ambiguous->sources.size(), 2);
    QVERIFY(!ambiguous->sources.active());
    QVERIFY(!ambiguous->update.hasUpdate);
    const auto index = f.installed.index(0, col(TableColumn::Source));
    QVERIFY(!index.data(AddonTableModel::ActiveSourceRole).isValid());
    InstalledAddon scanned;
    scanned.name = row.installed.name;
    const auto rescanned = buildInstalledRows({scanned}, {}, f.installed.rows());
    QCOMPARE(rescanned.size(), 1);
    QVERIFY(!rescanned.first().sources.active());
    QVERIFY(f.installed.setData(index, 1, AddonTableModel::ActiveSourceRole));
    auto tracked = scanned;
    const auto *chosen = f.installed.rowAt(0);
    QVERIFY(chosen);
    tracked.sourceRef = chosen->source();
    QVERIFY(tracked.sourceRef.isValid());
    const auto managed = buildInstalledRows({scanned}, {tracked}, f.installed.rows());
    QCOMPARE(managed.size(), 1);
    QCOMPARE(managed.first().source(), tracked.sourceRef);
    QCOMPARE(managed.first().sources.size(), 2);
    for (const auto &source : managed.first().sources.all())
        QVERIFY(source.ref.isValid());

    row.installed.author = u"Two"_s;
    f.installed.setRows({row});
    installer.checkForUpdates({});
    const auto *matched = f.installed.rowAt(0);
    QVERIFY(matched);
    QCOMPARE(matched->source().displayId(), u"Two/Sample"_s);
    QVERIFY(matched->update.hasUpdate);
    QVERIFY(db.all().isEmpty());
}

void TstCatalog::previewKeepsSourceChoice()
{
    Fixture f;
    f.serveCatalog(R"({"id":1,"title":"UniverseMeter","version":"3.1"})");
    f.registry.github().configure({u"OLDodin"_s}, {});
    f.http.on(u"users/OLDodin/repos"_s, 429, "{}");
    f.service.loadCatalog({});
    auto *model = f.service.model();
    const auto *initial = model->findByName(u"UniverseMeter"_s);
    QVERIFY(initial);
    QCOMPARE(initial->sources.size(), 2);
    const auto index = model->index(0, col(TableColumn::Source));
    QCOMPARE(model->nameAt(0), initial->name());
    QVERIFY(model->setData(index, 1, AddonTableModel::ActiveSourceRole));
    const auto *picked = model->rowAt(0);
    QVERIFY(picked);
    const auto chosen = picked->source();
    QCOMPARE(chosen.type, SourceType::Alloder);

    // Abort a GitHub-only preview before alloder has arrived, then try again.
    bool cancelled = false;
    connect(model, &QAbstractItemModel::modelReset, &f.service, [&] {
        cancelled = true;
        f.service.cancel();
    }, Qt::SingleShotConnection);
    f.service.loadCatalog({});
    QVERIFY(cancelled);
    f.service.loadCatalog({});
    const auto *after = model->findByName(u"UniverseMeter"_s);
    QVERIFY(after);
    QCOMPARE(after->source(), chosen);
    QVERIFY(after->selection.sourceChosen);
}

void TstCatalog::globalSearchReportsPartialFailure()
{
    Fixture f;
    f.serveCatalog({});
    f.registry.github().configure({}, {});
    f.http.on(u"search/repositories"_s, 200, R"({"items":[
        {"name":"SampleOne","owner":{"login":"Other"},"language":"Lua"},
        {"name":"SampleTwo","owner":{"login":"Other"},"language":"Lua"}]})");
    f.http.on(u"SampleOne/releases?"_s, 200,
              R"([{"tag_name":"v3","assets":[{"name":"a.zip","browser_download_url":"https://x/a.zip"}]}])");
    f.http.on(u"SampleTwo/releases?"_s, 429, "{}", {{.name = "Retry-After", .value = "120"}});
    const auto result = QCoro::waitFor(browse(&f.registry, u"Sample"_s, {}));
    QCOMPARE(result.offers.size(), 1);
    QCOMPARE(result.offers.front().name, u"SampleOne"_s);
    QCOMPARE(result.warnings.size(), 1);
    const auto &warning = result.warnings.first();
    QCOMPARE(warning.kind, Error::Kind::RateLimited);
    QCOMPARE(warning.httpStatus, 429);
    QVERIFY(warning.retryAt);
    f.http.rules.clear();
    f.http.on(u"search/repositories"_s, 200,
              R"({"items":[{"name":"SampleTwo","owner":{"login":"Other"},"language":"Lua"}]})");
    const auto failure = QCoro::waitFor(f.registry.github().search(u"SampleTwo"_s));
    QVERIFY(!failure);
    QCOMPARE(failure.error().kind, Error::Kind::RateLimited);
    QCOMPARE(failure.error().retryAt, warning.retryAt);
}

void TstCatalog::changedAuthorsInvalidatePendingCheck()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    f.serveCatalog({});
    auto &gh = f.registry.github();
    gh.configure({u"OLDodin"_s, u"Other"_s}, {});
    const auto seed = gh.catalog(u"UniverseMeter"_s);
    QCOMPARE(seed.size(), 1);
    AddonRow row;
    row.installed.name = seed.front().name;
    row.installed.trackedVersion = u"1.0"_s;
    row.sources.add({.ref = seed.front().sourceRef, .version = u"3.1"_s});
    row.update.latestVersion = u"3.1"_s;
    row.operation.phase = RowPhase::UpdateAvailable;
    row.update.hasUpdate = true;
    row.selection.selected = true;
    row.selection.sourceChosen = true;
    f.installed.setRows({row});
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [] { return QString(); }, [] { return TextEncoding::Utf8; });
    gh.configure({u"Other"_s, u"OLDodin"_s}, {});
    installer.authorsChanged(gh.authors());
    const auto *kept = f.installed.findByName(row.installed.name);
    QVERIFY(kept);
    QVERIFY(kept->selection.selected && kept->update.hasUpdate && kept->selection.sourceChosen);
    QCOMPARE(kept->update.latestVersion, row.update.latestVersion);
    QCOMPARE(kept->source(), row.source());

    f.http.on(u"/users/"_s, 200, "[]");
    f.http.on(u"/releases?"_s, 200,
              R"([{"tag_name":"v4","assets":[{"name":"a.zip","browser_download_url":"https://x/a.zip"}]}])");
    bool changed = false;
    f.http.duringGet = [&] {
        if (f.http.requested.constLast().contains(u"/releases?")) {
            gh.configure({u"Other"_s}, {});
            installer.authorsChanged(gh.authors());
            changed = true;
        }
    };
    installer.checkForUpdates({});
    QVERIFY(changed);
    QVERIFY(!f.busy.isBusy());
    const auto *after = f.installed.findByName(row.installed.name);
    QVERIFY(after);
    QVERIFY(after->sources.isEmpty());
    QVERIFY(!after->update.hasUpdate);
    QVERIFY(after->update.latestVersion.isEmpty());
    QVERIFY(after->selection.selected);
}

void TstCatalog::cancelReplacementCheck()
{
    Fixture f;
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    // Fail discovery so the second check also has to ask alloder over HTTP.
    f.http.failOn(u"/addons?"_s);
    auto &gh = f.registry.github();
    gh.configure({u"OLDodin"_s}, {});
    const auto seed = gh.catalog(u"UniverseMeter"_s);
    QCOMPARE(seed.size(), 1);
    AddonRow row;
    row.installed.name = seed.front().name;
    row.installed.managed = true;
    row.installed.sourceRef = seed.front().sourceRef;
    row.sources.add({.ref = seed.front().sourceRef, .version = {}});
    f.installed.setRows({row});
    InstallCoordinator installer(f.http, db, f.registry, &f.installed, &f.busy,
                                 [] { return QString(); }, [] { return TextEncoding::Utf8; });
    std::stop_source stop;
    bool replaced = false;
    f.http.duringGet = [&] {
        if (replaced) {
            stop.request_stop(); // cancel the second check during discovery
        } else if (f.http.requested.constLast().contains(u"/releases?")) {
            replaced = true;
            installer.checkForUpdates(stop.get_token());
        }
    };
    QEventLoop completion;
    connect(&f.busy, &OperationManager::busyChanged, &completion, [&completion](bool active) {
        if (!active)
            completion.quit();
    });
    installer.checkForUpdates(stop.get_token());
    const bool cancelledDuringDiscovery = replaced && stop.stop_requested();
    if (f.busy.isBusy()) {
        stop.request_stop();
        if (f.busy.isBusy())
            completion.exec();
    }
    QVERIFY(cancelledDuringDiscovery);
    QVERIFY(!f.busy.isBusy());
    const auto *after = f.installed.findByName(row.installed.name);
    QVERIFY(after);
    QCOMPARE(after->operation.phase, RowPhase::Idle);
    QCOMPARE(after->source(), row.source());
}

void TstCatalog::invalidAuthorSettingsRequireConfirmation()
{
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    auto config = CatalogSettings::load(db);
    config.authors.clear();
    for (int i = 0; i < CatalogSettings::kMaxAuthors; ++i)
        config.authors << u"Author%1"_s.arg(i);
    QVERIFY(config.save(db));
    QCOMPARE(CatalogSettings::load(db).authors, config.authors);
    config.authors << u"Extra"_s;
    QVERIFY(!config.save(db));
    QCOMPARE(CatalogSettings::load(db).authors.size(), CatalogSettings::kMaxAuthors);

    const QString malformed = config.authors.join(u',');
    QVERIFY(db.setSetting(u"githubAuthors"_s, malformed));
    const auto invalid = CatalogSettings::loadAuthors(db);
    QVERIFY(!invalid);
    QCOMPARE(invalid.error().kind, Error::Kind::Parse);
    config.authors = {u"Other"_s};
    QVERIFY(!config.save(db));
    QCOMPARE(db.setting(u"githubAuthors"_s), malformed);
    QVERIFY(config.save(db, CatalogSettings::InvalidAuthors::Replace));
    QCOMPARE(CatalogSettings::load(db).authors, config.authors);
    QVERIFY(db.setSetting(u"githubAuthors"_s, QString(4000, u'a')));
    QVERIFY(!CatalogSettings::loadAuthors(db));
}

QTEST_GUILESS_MAIN(TstCatalog)
#include "tst_catalog.moc"

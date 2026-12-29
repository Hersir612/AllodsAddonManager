// SPDX-License-Identifier: GPL-3.0-or-later
#include "FakeHttpClient.h"

#include "core/TokenStore.h"
#include "providers/AlloderProvider.h"
#include "providers/GitHubProvider.h"
#include "providers/GitLabProvider.h"

#include <QCoro/QCoroFuture>
#include <QCoro/QCoroTask>
#include <QCoro/QCoroTimer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPromise>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrlQuery>
#include <QtTest>

#include <algorithm>
#include <chrono>
#include <limits>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>

using namespace aam;
using namespace Qt::StringLiterals;

class TstProviders : public QObject {
    Q_OBJECT
private slots:
    void githubPackages();
    void githubDiscoveryAndDiskCache();
    void githubReserveAndCancel();
    void githubConcurrentChecksShareRequests();
    void githubRepeatedManualChecks();
    void githubSharedCachePreservesManualIdentity();
    void githubManualCheckRetriesErrors();
    void githubInvalidCache_data();
    void githubInvalidCache();
    void githubInvalidRemaining();
    void githubRetryAfterOverflow();
    void githubLateSuccessPreservesRetryAfter();
    void githubRequestLimits_data();
    void githubRequestLimits();
    void githubSearchLimit();
    void githubRefreshKeepsToken();
    void githubCancelWaiting_data();
    void githubCancelWaiting();
    void githubRelease();
    void githubTagsFallback();
    void gitlabReleasePicksUtf8();
    void gitlabAuthError();
    void gitlabBrowseFiltersNonAddons();
    void gitlabBrowsePaginatesAndLimitsConcurrentProbes();
    void gitlabBrowseBoundsListing_data();
    void gitlabBrowseBoundsListing();
    void gitlabProjectListWarnings();
    void gitlabProjectProbeWarnings();
    void gitlabBrowseStopsProbingWhenCancelled();
    void alloderFetchLatest();
    void alloderSearchFiltersClientSide();
    void pickArchivePrefersPlainZip();
    void pickArchiveByEncoding();
    void githubRefusesNamesThatAreNotRepositories_data();
    void githubRefusesNamesThatAreNotRepositories();
    void githubRateLimitIsReported();
    void gitlabBranchNamesAreEncoded();
    void gitlabBranchDiscoveryAndDependencies();
    void gitlabBrowseProbesBranchWithSlash();
    void gitlabBranchTransportFailureIsANetworkError();
    void alloderCatalogPagingIsBounded();
    void gitlabTokenStaysOnItsHost_data();
    void gitlabTokenStaysOnItsHost();
    void gitlabReleaseRejectsInvalid200Body_data();
    void gitlabReleaseRejectsInvalid200Body();
    void gitlabReleaseBoundsResponse();
    void gitlabBrowseRejectsInvalidReleaseBody();
    void gitlabParseRefBranchesAndSubpaths();
    void gitlabParseRefRejectsInvalidRefs();
    void gitlabParseRefDecodesProjectPathOnce();
    void gitlabBrowseSkipsReleaselessProjectWithEmptyDefaultBranch();
    void githubTokenStaysOnGitHub_data();
    void githubTokenStaysOnGitHub();
};

void TstProviders::githubRelease()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/releases?"_s, 200,
            R"([{"tag_name":"3.0.5","published_at":"2025-11-30T13:37:34Z","body":"notes",
                "assets":[{"name":"UniverseMeter.pak",
                           "browser_download_url":"https://x/UniverseMeter.pak","size":507810}]}])");
    GitHubProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("OLDodin/UniverseMeter"));
    QVERIFY(ref.has_value());
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(rel.has_value());
    QCOMPARE(rel->version, QStringLiteral("3.0.5"));
    QCOMPARE(int(rel->assets.size()), 1);
    QCOMPARE(rel->assets.at(0).name, QStringLiteral("UniverseMeter.pak"));
}

void TstProviders::githubTagsFallback()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/releases?"_s, 200, "[]");
    http.on(u"/tags"_s, 200, R"([{"name":"v9.9"}])");
    GitHubProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("o/r"));
    QVERIFY(ref);
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(rel.has_value());
    QCOMPARE(rel->version, QStringLiteral("v9.9"));
    QCOMPARE(rel->assets.size(), 1);
    QVERIFY(rel->assets.at(0).url.toString().contains(QStringLiteral("archive/refs/tags/v9.9.zip")));

    // Installing from a direct link must still resolve the current tag.
    http.rules.clear();
    http.on(u"/tags"_s, 200, R"([{"name":"v10"}])");
    const auto next = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(next);
    QCOMPARE(next->version, u"v10"_s);
    QCOMPARE(http.requested.size(), 3);
}

void TstProviders::gitlabReleasePicksUtf8()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"releases/permalink/latest"_s, 200,
            R"({"tag_name":"v3.2.29","released_at":"2026-06-01T10:37:42+03:00","description":"d",
                "assets":{"links":[
                  {"name":"ModernUI-3.2.29-cp1251.zip","direct_asset_url":"https://x/cp.zip"},
                  {"name":"ModernUI-3.2.29.zip","direct_asset_url":"https://x/utf8.zip"}]}})");
    GitLabProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("gitlab:h/18"));
    QVERIFY(ref);
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(rel.has_value());
    QCOMPARE(rel->version, QStringLiteral("v3.2.29"));
    const auto picked = rel->pickArchive();
    QVERIFY(picked.has_value());
    QCOMPARE(picked->name, QStringLiteral("ModernUI-3.2.29.zip")); // not the cp1251 one
}

void TstProviders::gitlabAuthError()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"releases/permalink/latest"_s, 401, "{}");
    GitLabProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("gitlab:h/18"));
    QVERIFY(ref);
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(!rel.has_value());
    QCOMPARE(rel.error().kind, Error::Kind::Auth);
}

// Browsing a GitLab namespace must list only *addons*. A project qualifies iff its
// repo carries an AddonDesc.(UIAddon).xdb manifest (root/src/probe) OR it wears the
// allods-addon topic — NOT merely because it cut a release. Here all three projects
// have a release; the non-addon without a manifest or topic is dropped.
void TstProviders::gitlabBrowseFiltersNonAddons()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"users/team/projects"_s, 200, R"([
        {"id":101,"name":"ModernUI","path_with_namespace":"team/ModernUI",
         "description":"UI overhaul","default_branch":"main","topics":[]},
        {"id":202,"name":"lyxdiff","path_with_namespace":"team/lyxdiff",
         "description":"LyX diff tool","default_branch":"main","topics":["cpp"]},
        {"id":303,"name":"WeirdLayout","path_with_namespace":"team/WeirdLayout",
         "description":"tagged addon","default_branch":"main","topics":["allods-addon"]}])");
    // Addon repo: manifest lives in a subfolder (as ModernUI's does).
    http.on(u"projects/101/repository/tree"_s, 200,
            R"([{"name":"src","type":"tree","path":"src"},
                {"name":"AddonDesc.(UIAddon).xdb","type":"blob",
                 "path":"src/ModernUI/AddonDesc.(UIAddon).xdb"}])");
    // Non-addon repo: no manifest anywhere, no addon topic.
    http.on(u"projects/202/repository/tree"_s, 200,
            R"([{"name":"README.md","type":"blob","path":"README.md"},
                {"name":"main.cpp","type":"blob","path":"src/main.cpp"}])");
    // Tagged addon with an unrecognised layout: no manifest in the probed spots, but
    // the allods-addon topic pulls it in without any tree probe.
    http.on(u"projects/303/repository/tree"_s, 200, R"([{"name":"weird","type":"tree","path":"weird"}])");
    // Every project cut a release — proving a release alone no longer qualifies one.
    http.on(u"projects/101/releases/permalink/latest"_s, 200, R"({"tag_name":"v3.5.3"})");
    http.on(u"projects/202/releases/permalink/latest"_s, 200, R"({"tag_name":"v1.0.7"})");
    http.on(u"projects/303/releases/permalink/latest"_s, 200, R"({"tag_name":"v2.0"})");

    GitLabProvider p(http, tokens);
    p.setBrowseSource(QStringLiteral("gitlab.example"), QStringLiteral("team"));
    const auto r = QCoro::waitFor(p.search(QString()));
    QVERIFY(r.has_value());
    QCOMPARE(int(r->size()), 2); // ModernUI (manifest) + WeirdLayout (topic); lyxdiff dropped
    QStringList names;
    for (const auto &a : *r)
        names << a.name;
    QVERIFY(names.contains(QStringLiteral("ModernUI")));
    QVERIFY(names.contains(QStringLiteral("WeirdLayout")));
    QVERIFY(!names.contains(QStringLiteral("lyxdiff")));
}

namespace {

using Check = QCoro::Task<Result<ReleaseInfo>>;

// Keep the fixture alive until every request has settled, even on failure.
[[nodiscard]] Result<void> drainChecks(std::vector<Check> &tasks)
{
    Result<void> result;
    for (auto &task : tasks) {
        const auto release = QCoro::waitFor(std::move(task));
        if (!release)
            result = std::unexpected(release.error());
    }
    return result;
}

[[nodiscard]] QByteArray packageRelease()
{
    return R"([{"tag_name":"v1","assets":[{"name":"ok.zip","browser_download_url":"https://x/ok.zip"}]}])";
}

[[nodiscard]] Result<void> rewriteCache(const QTemporaryDir &cache, qint64 time, qsizetype minBytes = 0)
{
    const auto files = QDir(cache.path()).entryList(QDir::Files);
    if (files.isEmpty())
        return std::unexpected(Error::io(u"No cache entries"_s));
    for (const auto &name : files) {
        QFile file(cache.filePath(name));
        if (!file.open(QIODevice::ReadOnly))
            return std::unexpected(Error::io(file.errorString()));
        constexpr qint64 kMaxFixtureBytes = 1024LL * 1024;
        const auto size = file.size();
        if (size <= 0 || size > kMaxFixtureBytes)
            return std::unexpected(Error::io(u"Unexpected cache fixture size"_s));
        const auto bytes = file.read(size);
        if (file.error() != QFileDevice::NoError || bytes.size() != size || !file.atEnd())
            return std::unexpected(Error::io(file.errorString()));
        file.close();
        const auto doc = QJsonDocument::fromJson(bytes);
        if (!doc.isObject() || !doc.object().value(u"items"_s).isArray())
            return std::unexpected(Error::parse(u"Invalid cache fixture"_s));
        auto obj = doc.object();
        obj.insert(u"time"_s, time);
        auto changed = QJsonDocument(obj).toJson();
        if (changed.size() < minBytes)
            changed.resize(minBytes, ' ');
        QSaveFile out(file.fileName());
        if (!out.open(QIODevice::WriteOnly) || out.write(changed) != changed.size() || !out.commit())
            return std::unexpected(Error::io(out.errorString()));
    }
    return {};
}

class HeldRequests : public FakeHttpClient {
public:
    HeldRequests() { m_release.start(); }
    void release() { m_release.finish(); }

    QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token) override
    {
        co_await qCoro(m_release.future()).waitForFinished();
        co_return co_await FakeHttpClient::get(std::move(req), token);
    }

private:
    QPromise<void> m_release;
};

class ConcurrentProbeClient : public FakeHttpClient {
public:
    struct Request {
        QByteArray credential;
        std::optional<qint64> limit;
    };

    QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token) override
    {
        m_requests.append({
            .credential = req.credentials.isEmpty() ? QByteArray{} : req.credentials.constFirst().value,
            .limit = req.maxResponseBytes,
        });
        if (req.url.path().endsWith(u"/releases/permalink/latest"_s) || req.url.path().endsWith(u"/releases"_s)) {
            ++m_activeProbes;
            m_peakProbes = std::max(m_peakProbes, m_activeProbes);
            QTimer timer;
            timer.setSingleShot(true);
            timer.start(0);
            co_await qCoro(timer).waitForTimeout();
            --m_activeProbes;
        }
        co_return co_await FakeHttpClient::get(std::move(req), token);
    }

    [[nodiscard]] int peakProbes() const { return m_peakProbes; }
    [[nodiscard]] const QList<Request> &requests() const { return m_requests; }

private:
    int m_activeProbes = 0;
    int m_peakProbes = 0;
    QList<Request> m_requests;
};

QJsonObject taggedProject(int id)
{
    const QString name = u"Addon%1"_s.arg(id);
    return {{u"id"_s, id}, {u"name"_s, name}, {u"path_with_namespace"_s, u"team/"_s + name},
            {u"topics"_s, QJsonArray{u"allods-addon"_s}},};
}

} // namespace

void TstProviders::githubPackages()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    http.on(u"BestAutoAccept/releases?"_s, 200, R"([
        {"tag_name":"draft","draft":true,"assets":[{"name":"a.zip","browser_download_url":"https://x/a.zip"}]},
        {"tag_name":"source","assets":[{"name":"a.lua","browser_download_url":"https://x/a.lua"}]},
        {"tag_name":"v3","prerelease":true,"assets":[]},
        {"tag_name":"v2","prerelease":true,"assets":[{"name":"BestAutoAccept.pak","browser_download_url":"https://x/a.pak"}]},
        {"tag_name":"v1","prerelease":true,"assets":[{"name":"old.zip","browser_download_url":"https://x/old.zip"}]}])");
    http.on(u"Console/releases?"_s, 200, R"([
        {"tag_name":"v2","prerelease":true,"assets":[{"name":"dev.zip","browser_download_url":"https://x/dev.zip"}]},
        {"tag_name":"v1","assets":[{"name":"Console.zip","browser_download_url":"https://x/Console.zip"}]}])");
    http.on(u"WidgetTree/releases?"_s, 200, R"([{"tag_name":"1","assets":[
        {"name":"WidgetTreeLib.lua","browser_download_url":"https://x/a.lua"}]}])");
    const auto preRef = gh.parseRef(u"sbulatnikov/BestAutoAccept"_s);
    QVERIFY(preRef);
    const auto pre = QCoro::waitFor(gh.fetchLatest(*preRef));
    QVERIFY(pre && pre->prerelease);
    QCOMPARE(pre->version, u"v2"_s);
    const auto preArchive = pre->pickArchive();
    QVERIFY(preArchive);
    QCOMPARE(preArchive->name, u"BestAutoAccept.pak"_s);
    const auto stableRef = gh.parseRef(u"Alfa-ao/Console"_s);
    QVERIFY(stableRef);
    const auto stable = QCoro::waitFor(gh.fetchLatest(*stableRef));
    QVERIFY(stable && !stable->prerelease);
    const auto stableArchive = stable->pickArchive();
    QVERIFY(stableArchive);
    QCOMPARE(stableArchive->name, u"Console.zip"_s);
    const auto looseRef = gh.parseRef(u"Alfa-ao/WidgetTree"_s);
    QVERIFY(looseRef);
    QVERIFY(!QCoro::waitFor(gh.fetchLatest(*looseRef)));
    QCOMPARE(http.requested.size(), 3); // no tag fallback for a non-package release
    ReleaseInfo loose;
    loose.assets.append({.name = u"WidgetTreeLib.lua"_s, .url = QUrl(u"https://x/a.lua"_s)});
    QVERIFY(!loose.pickArchive(u"*"_s));
}

void TstProviders::githubDiscoveryAndDiskCache()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    GitHubProvider gh(http, tokens);
    gh.configure({u"missing"_s, u"Author"_s, u"author"_s, u"../invalid"_s}, tmp.path());
    QCOMPARE(gh.authors().size(), 2);
    http.on(u"users/missing/"_s, 404, "{}");
    QJsonArray page;
    for (int i = 0; i < 100; ++i)
        page.append(QJsonObject{{u"name"_s, u"project%1"_s.arg(i)}, {u"language"_s, i < 5 ? u"Lua"_s : u"C"_s}});
    http.on(u"Author/repos?per_page=100&page=1"_s, 200, QJsonDocument(page).toJson());
    http.on(u"Author/repos?per_page=100&page=2"_s, 200, R"([
        {"name":"Topic","topics":["allods-addon"]},{"name":"Fork","language":"Lua","fork":true},
        {"name":"Old","language":"Lua","archived":true},{"name":"LibAce","language":"Lua"}])");
    http.on(u"LibAce/releases?"_s, 200, "[]");
    http.on(u"/releases?"_s, 200, packageRelease());
    const auto errors = QCoro::waitFor(gh.refresh({}));
    QCOMPARE(errors.size(), 1);
    QCOMPARE(errors.first().kind, Error::Kind::NotFound);
    QCOMPARE(errors.first().httpStatus, 404);
    QVERIFY(errors.first().message.contains(u"missing"));
    QCOMPARE(gh.catalog().size(), 6);
    QCOMPARE(http.peakProbes(), 4);
    QCOMPARE(http.requested.size(), 10);
    GitHubProvider reopened(http, tokens);
    reopened.configure({u"Author"_s}, tmp.path());
    QVERIFY(QCoro::waitFor(reopened.refresh({})).isEmpty());
    QCOMPARE(reopened.catalog(u"topic"_s).size(), 1);
    QCOMPARE(reopened.catalog(u"topic"_s).front().versionOrigin, VersionOrigin::Current);
    const auto topic = reopened.parseRef(u"Author/Topic"_s);
    QVERIFY(topic);
    const auto latest = QCoro::waitFor(reopened.fetchLatest(*topic));
    QVERIFY(latest);
    QCOMPARE(http.requested.size(), 10);

    // Expire the response timestamps and exhaust the API. Stale data remains
    // browsable but never serves as a fresh update check.
    QVERIFY(rewriteCache(tmp, QDateTime::currentSecsSinceEpoch() - 3601));
    http.rules.clear();
    http.on(u"users/Author"_s, 403, "{}", {{.name = "X-RateLimit-Remaining", .value = "0"},
            {.name = "X-RateLimit-Reset", .value = QByteArray::number(QDateTime::currentSecsSinceEpoch() + 300)},});
    const auto limited = QCoro::waitFor(reopened.refresh({}));
    QVERIFY(!limited.isEmpty());
    QCOMPARE(limited.first().kind, Error::Kind::RateLimited);
    QCOMPARE(limited.first().httpStatus, 403);
    QVERIFY(limited.first().retryAt.has_value());
    QCOMPARE(reopened.catalog().size(), 6);
    QCOMPARE(reopened.catalog().front().versionOrigin, VersionOrigin::StaleCache);
    QVERIFY(!QCoro::waitFor(reopened.fetchLatest(*topic)));
    QCOMPARE(http.requested.size(), 11);
}

void TstProviders::githubConcurrentChecksShareRequests()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    http.on(u"/releases?"_s, 200, packageRelease());
    QList<SourceRef> refs;
    for (int i = 0; i < 6; ++i) {
        const auto ref = gh.parseRef(u"Author/Repo%1"_s.arg(i));
        QVERIFY(ref);
        refs.push_back(*ref);
    }
    std::vector<Check> tasks;
    tasks.reserve(12);
    for (int round = 0; round < 2; ++round) {
        for (const auto &ref : std::as_const(refs))
            tasks.push_back(gh.fetchLatest(ref));
    }
    QVERIFY(drainChecks(tasks));
    QCOMPARE(http.peakProbes(), 4);
    QCOMPARE(http.requested.size(), 6);

    // All addons in a bundle share one manual refresh even on a warm cache.
    const auto since = std::chrono::steady_clock::now();
    std::vector<Check> manual;
    manual.push_back(gh.fetchLatestSince(refs.first(), {}, since));
    manual.push_back(gh.fetchLatestSince(refs.first(), {}, since));
    QVERIFY(drainChecks(manual));
    QVERIFY(QCoro::waitFor(gh.fetchLatestSince(refs.first(), {}, since)));
    QCOMPARE(http.requested.size(), 7);
}

void TstProviders::githubRepeatedManualChecks()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    http.on(u"/TagsOnly/releases?"_s, 200, "[]");
    http.on(u"/TagsOnly/tags?"_s, 200, R"([{"name":"v1"}])");
    http.on(u"/releases?"_s, 200, packageRelease());
    QList<SourceRef> refs;
    for (int i = 0; i < 12; ++i) {
        const auto ref = gh.parseRef(u"Author/Repo%1"_s.arg(i));
        QVERIFY(ref);
        refs.push_back(*ref);
    }
    const auto tagRef = gh.parseRef(u"Author/TagsOnly"_s);
    QVERIFY(tagRef);

    // Five separate button clicks, with one shared time point per batch.
    const auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < 5; ++round) {
        const auto since = start + std::chrono::seconds(10 * round);
        for (const auto &ref : std::as_const(refs))
            QVERIFY(QCoro::waitFor(gh.fetchLatestSince(ref, {}, since)));
        QCOMPARE(http.requested.filter(u"/repos/Author/Repo"_s).size(), 12);
        const auto tag = QCoro::waitFor(gh.fetchLatestSince(*tagRef, {}, since));
        QVERIFY(tag);
        QCOMPARE(tag->version, u"v1"_s);
        QCOMPARE(http.requested.size(), 14);
    }
    // Reusing a response must not extend the window.
    http.rules.clear();
    http.on(u"/releases?"_s, 200, R"([{"tag_name":"v2","assets":[{"name":"x.zip","browser_download_url":"https://x/x.zip"}]}])");
    const auto later = start + std::chrono::seconds(61);
    for (const auto &ref : {refs.first(), *tagRef}) {
        const auto release = QCoro::waitFor(gh.fetchLatestSince(ref, {}, later));
        QVERIFY(release);
        QCOMPARE(release->version, u"v2"_s);
    }
    QCOMPARE(http.requested.size(), 16);
}

void TstProviders::githubSharedCachePreservesManualIdentity()
{
    const QTemporaryDir cache;
    QVERIFY(cache.isValid());
    FakeHttpClient httpA;
    FakeHttpClient httpB;
    TokenStore a(TokenStore::Backing::Memory);
    TokenStore b(TokenStore::Backing::Memory);
    QVERIFY(a.setToken(u"github.com"_s, u"account-a"_s));
    QVERIFY(b.setToken(u"github.com"_s, u"account-b"_s));
    GitHubProvider first(httpA, a);
    GitHubProvider second(httpB, b);
    first.configure({}, cache.path());
    second.configure({}, cache.path());
    httpA.on(u"/releases?"_s, 200, packageRelease());
    httpB.on(u"/releases?"_s, 200, packageRelease().replace("v1", "v2"));
    const auto ref = first.parseRef(u"Author/Repo"_s);
    QVERIFY(ref);
    const auto latest = [&ref](GitHubProvider &provider) {
        return QCoro::waitFor(provider.fetchLatestSince(*ref, {}, std::chrono::steady_clock::now()));
    };
    const auto initial = latest(first);
    QVERIFY(initial);
    QCOMPARE(initial->version, u"v1"_s);
    const auto other = latest(second);
    QVERIFY(other);
    QCOMPARE(other->version, u"v2"_s);
    const auto again = latest(first);
    QVERIFY(again);
    QCOMPARE(again->version, u"v1"_s);
    QVERIFY(latest(first));
    QCOMPARE(httpA.requested.size(), 2);
    QCOMPARE(httpB.requested.size(), 1);
}

void TstProviders::githubManualCheckRetriesErrors()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    const auto ref = gh.parseRef(u"Author/Repo"_s);
    QVERIFY(ref);
    http.on(u"/releases?"_s, 500, "{}");
    const auto check = [&] { return QCoro::waitFor(gh.fetchLatestSince(*ref, {}, std::chrono::steady_clock::now())); };
    QVERIFY(!check());
    http.rules.clear();
    http.on(u"/releases?"_s, 200, R"([{"tag_name":"v1","assets":[]}])");
    QVERIFY(!check());
    http.rules.clear();
    http.on(u"/releases?"_s, 200, "[]");
    http.on(u"/tags?"_s, 200, "[]");
    QVERIFY(!check());
    http.rules.clear();
    http.on(u"/releases?"_s, 200, packageRelease());
    QVERIFY(check());
    QVERIFY(check());
    QCOMPARE(http.requested.size(), 5);
}

void TstProviders::githubReserveAndCancel()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    gh.configure({u"Author"_s}, {});
    http.on(u"/users/"_s, 200, R"([{"name":"A","language":"Lua"}])", {{.name = "X-RateLimit-Remaining", .value = "6"}});
    http.on(u"/releases?"_s, 200, R"([{"tag_name":"v1","assets":[{"name":"x.zip","browser_download_url":"https://x/x.zip"}]}])");
    QVERIFY(!QCoro::waitFor(gh.refresh({})).isEmpty());
    QCOMPARE(http.requested.size(), 1);
    const auto ref = gh.parseRef(u"Author/A"_s);
    QVERIFY(ref);
    QVERIFY(QCoro::waitFor(gh.fetchLatest(*ref)));
    QCOMPARE(http.requested.size(), 2);
    std::stop_source stop;
    http.duringGet = [&stop] { stop.request_stop(); };
    GitHubProvider cancelled(http, tokens);
    cancelled.configure({u"Author"_s}, {});
    const auto errors = QCoro::waitFor(cancelled.refresh(stop.get_token()));
    QCOMPARE(errors.size(), 1);
    QCOMPARE(errors.first().kind, Error::Kind::Cancelled);
    QCOMPARE(http.requested.size(), 3);
    QVERIFY(cancelled.catalog().empty());
}

void TstProviders::githubInvalidCache_data()
{
    QTest::addColumn<qint64>("timestamp");
    QTest::addColumn<qsizetype>("minBytes");
    QTest::newRow("date would overflow age") << std::numeric_limits<qint64>::min() << qsizetype{0};
    QTest::newRow("oversized valid JSON") << QDateTime::currentSecsSinceEpoch() << qsizetype{(16 * 1024 * 1024) + 1};
}

void TstProviders::githubInvalidCache()
{
    QFETCH(qint64, timestamp);
    QFETCH(qsizetype, minBytes);
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    http.on(u"/users/"_s, 200, R"([{"name":"Sample","language":"Lua"}])");
    http.on(u"/releases?"_s, 200, packageRelease());
    GitHubProvider gh(http, tokens);
    gh.configure({u"Author"_s}, tmp.path());
    QVERIFY(QCoro::waitFor(gh.refresh({})).isEmpty());
    QCOMPARE(gh.catalog().size(), 1);
    QCOMPARE(http.requested.size(), 2);
    QVERIFY(rewriteCache(tmp, timestamp, minBytes));

    GitHubProvider reopened(http, tokens);
    reopened.configure({u"Author"_s}, tmp.path());
    QVERIFY(reopened.catalog().empty());
    QVERIFY(QCoro::waitFor(reopened.refresh({})).isEmpty());
    QCOMPARE(reopened.catalog().size(), 1);
    QCOMPARE(http.requested.size(), 4);
}

void TstProviders::githubInvalidRemaining()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    http.on(u"/releases?"_s, 200, packageRelease(), {
        {.name = "X-RateLimit-Remaining", .value = QByteArray::number(std::numeric_limits<int>::min())},
    });
    const auto a = gh.parseRef(u"Author/A"_s);
    const auto b = gh.parseRef(u"Author/B"_s);
    const auto c = gh.parseRef(u"Author/C"_s);
    QVERIFY(a && b && c);
    // At least one other request is still charged when the first reply arrives.
    std::vector<Check> tasks;
    tasks.reserve(2);
    tasks.push_back(gh.fetchLatest(*a));
    tasks.push_back(gh.fetchLatest(*b));
    QVERIFY(drainChecks(tasks));
    QCOMPARE(http.peakProbes(), 2);
    QVERIFY(QCoro::waitFor(gh.fetchLatest(*c)));
    QCOMPARE(http.requested.size(), 3);
}

void TstProviders::githubRetryAfterOverflow()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    http.on(u"/releases?"_s, 429, "{}", {
        {.name = "Retry-After", .value = QByteArray::number(std::numeric_limits<qint64>::max())},
    });
    const auto ref = gh.parseRef(u"Author/A"_s);
    QVERIFY(ref);
    constexpr qint64 kDaySeconds = 24LL * 60 * 60;
    const auto before = QDateTime::currentSecsSinceEpoch();
    const auto result = QCoro::waitFor(gh.fetchLatest(*ref));
    const auto after = QDateTime::currentSecsSinceEpoch();
    QVERIFY(!result);
    const auto &error = result.error();
    QCOMPARE(error.kind, Error::Kind::RateLimited);
    QCOMPARE(error.httpStatus, 429);
    QVERIFY(error.retryAt);
    QVERIFY(*error.retryAt >= before + kDaySeconds);
    QVERIFY(*error.retryAt <= after + kDaySeconds);
    QVERIFY(!QCoro::waitFor(gh.fetchLatest(*ref)));
    QCOMPARE(http.requested.size(), 1);
}

void TstProviders::githubLateSuccessPreservesRetryAfter()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    const auto slow = gh.parseRef(u"Author/Slow"_s);
    const auto fast = gh.parseRef(u"Author/Fast"_s);
    QVERIFY(slow && fast);
    const auto now = QDateTime::currentSecsSinceEpoch();
    http.on(u"Slow/releases?"_s, 200, packageRelease(), {
        {.name = "X-RateLimit-Remaining", .value = "10"},
        {.name = "X-RateLimit-Reset", .value = QByteArray::number(now + 20)},
    });
    http.on(u"Fast/releases?"_s, 429, "{}", {{.name = "Retry-After", .value = "600"}});
    std::optional<Result<ReleaseInfo>> limited;
    http.duringGet = [&http, &gh, &fast, &limited] {
        if (http.requested.size() == 1)
            limited.emplace(QCoro::waitFor(gh.fetchLatest(*fast)));
    };
    QVERIFY(QCoro::waitFor(gh.fetchLatest(*slow)));
    QVERIFY(limited && !*limited);
    QCOMPARE(limited->error().kind, Error::Kind::RateLimited);
    const auto retryAt = limited->error().retryAt;
    QVERIFY(retryAt && *retryAt >= now + 600);
    const auto blocked = QCoro::waitFor(gh.fetchLatest(*fast));
    QVERIFY(!blocked);
    QCOMPARE(blocked.error().kind, Error::Kind::RateLimited);
    QCOMPARE(blocked.error().retryAt, retryAt);
    QCOMPARE(http.requested.size(), 2);
}

void TstProviders::githubRequestLimits_data()
{
    QTest::addColumn<QByteArray>("response");
    QTest::addColumn<int>("requests");
    QTest::newRow("oversized valid JSON") << (QByteArray(8LL * 1024 * 1024, ' ') + "[]") << 1;
    QJsonArray page;
    for (int i = 0; i < 100; ++i)
        page.append(QJsonObject{});
    QTest::newRow("endless pagination") << QJsonDocument(page).toJson() << 20;
    page.append(QJsonObject{});
    QTest::newRow("too many entries") << QJsonDocument(page).toJson() << 1;
    QJsonArray assets;
    for (int i = 0; i < 1001; ++i)
        assets.append(QJsonObject{});
    const QJsonArray releases{QJsonObject{{u"assets"_s, assets}}};
    QTest::newRow("too many assets") << QJsonDocument(releases).toJson() << 1;
}

void TstProviders::githubRequestLimits()
{
    QFETCH(QByteArray, response);
    QFETCH(int, requests);
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    const auto ref = gh.parseRef(u"Author/A"_s);
    QVERIFY(ref);
    http.on(u"/releases?"_s, 200, response);
    std::stop_source stop;
    http.duringGet = [&http, &stop, requests] {
        if (http.requested.size() > requests)
            stop.request_stop();
    };
    const auto release = QCoro::waitFor(gh.fetchLatest(*ref, stop.get_token()));
    QVERIFY(!release);
    QCOMPARE(release.error().kind, Error::Kind::Parse);
    QCOMPARE(http.requested.size(), requests);
    QCOMPARE(http.requests().size(), requests);
    for (const auto &request : http.requests())
        QCOMPARE(request.limit, 8 * 1024 * 1024);
}

void TstProviders::githubSearchLimit()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    QJsonArray items;
    for (int i = 0; i < 21; ++i)
        items.append(QJsonObject{});
    http.on(u"/search/repositories?per_page=20"_s, 200, QJsonDocument(QJsonObject{{u"items"_s, items}}).toJson());
    const auto result = QCoro::waitFor(gh.search(u"Sample"_s));
    QVERIFY(!result);
    QCOMPARE(result.error().kind, Error::Kind::Parse);
    QCOMPARE(http.requested.size(), 1);
    QCOMPARE(http.requests().size(), 1);
    QCOMPARE(http.requests().first().limit, 8 * 1024 * 1024);
}

void TstProviders::githubRefreshKeepsToken()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    gh.configure({u"Author"_s}, {});
    QVERIFY(tokens.setToken(u"github.com"_s, u"initial"_s));
    http.duringGet = [&http, &tokens] {
        if (http.requested.size() == 1)
            QVERIFY(tokens.setToken(u"github.com"_s, u"changed"_s));
    };
    QJsonArray first;
    for (int i = 0; i < 100; ++i)
        first.append(QJsonObject{});
    http.on(u"Author/repos?per_page=100&page=1"_s, 200, QJsonDocument(first).toJson());
    http.on(u"Author/repos?per_page=100&page=2"_s, 200, R"([{"name":"Sample","language":"Lua"}])");
    http.on(u"/releases?"_s, 200, packageRelease());
    QVERIFY(QCoro::waitFor(gh.refresh({})).isEmpty());
    QCOMPARE(gh.catalog().size(), 1);
    QCOMPARE(http.requests().size(), 3);
    for (const auto &request : http.requests())
        QCOMPARE(request.credential, QByteArray("Bearer initial"));
    http.on(u"/search/"_s, 200, R"({"items":[]})");
    QVERIFY(QCoro::waitFor(gh.search(u"Sample"_s)));
    QCOMPARE(http.requests().size(), 4);
    QCOMPARE(http.requests().last().credential, QByteArray("Bearer changed"));
}

void TstProviders::githubCancelWaiting_data()
{
    QTest::addColumn<int>("blockers");
    QTest::newRow("same endpoint") << 1;
    QTest::newRow("all slots busy") << 4;
}

void TstProviders::githubCancelWaiting()
{
    QFETCH(int, blockers);
    HeldRequests http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitHubProvider gh(http, tokens);
    http.on(u"/releases?"_s, 200, packageRelease());
    QList<SourceRef> refs;
    for (int i = 0; i < 5; ++i) {
        const auto ref = gh.parseRef(u"Author/Repo%1"_s.arg(i));
        QVERIFY(ref);
        refs.push_back(*ref);
    }
    QVERIFY(blockers > 0 && blockers < refs.size());
    std::vector<Check> tasks;
    tasks.reserve(4);
    for (int i = 0; i < blockers; ++i)
        tasks.push_back(gh.fetchLatest(refs.at(i)));

    std::stop_source stop;
    auto waiting = gh.fetchLatest(blockers == 1 ? refs.first() : refs.last(), stop.get_token());
    const bool queued = !waiting.isReady();
    // No active request can finish until released. The timer only prevents a
    // broken cancellation path from hanging the suite.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    connect(&watchdog, &QTimer::timeout, &watchdog, [&http] { http.release(); });
    watchdog.start(1000);
    stop.request_stop();
    const auto cancelled = QCoro::waitFor(std::move(waiting));
    const bool prompt = watchdog.isActive();
    if (prompt) {
        watchdog.stop();
        http.release();
    }
    const auto completed = drainChecks(tasks);
    QVERIFY(queued);
    QVERIFY(prompt);
    QVERIFY(completed);
    QVERIFY(!cancelled);
    QCOMPARE(cancelled.error().kind, Error::Kind::Cancelled);
    QCOMPARE(http.requested.size(), blockers);
}

void TstProviders::gitlabBrowsePaginatesAndLimitsConcurrentProbes()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    QVERIFY(tokens.setToken(u"gitlab.example"_s, u"initial"_s));
    http.duringGet = [&http, &tokens] {
        if (http.requested.size() == 1)
            QVERIFY(tokens.setToken(u"gitlab.example"_s, u"switched"_s));
    };
    QJsonArray first;
    for (int id = 1; id <= 6; ++id)
        first.append(taggedProject(id));
    http.on(u"groups/team/projects?per_page=100&order_by=name&sort=asc&page=1"_s, 200,
            QJsonDocument(first).toJson(), {{.name = "x-next-page", .value = "2"}});
    http.on(u"groups/team/projects?per_page=100&order_by=name&sort=asc&page=2"_s, 200,
            QJsonDocument(QJsonArray{taggedProject(7)}).toJson());
    http.on(u"/releases/permalink/latest"_s, 200, R"({"tag_name":"v2.0"})");

    GitLabProvider provider(http, tokens);
    provider.setBrowseSource(u"gitlab.example"_s, u"team"_s);
    const auto found = QCoro::waitFor(provider.search(u"Addon"_s));
    QVERIFY(found.has_value());
    QCOMPARE(found->size(), 7);
    QCOMPARE(found->back().name, u"Addon7"_s);
    QCOMPARE(http.peakProbes(), 4);
    for (const auto &request : http.requests())
        QCOMPARE(request.credential, QByteArray("initial"));
}

void TstProviders::gitlabBrowseBoundsListing_data()
{
    QTest::addColumn<int>("projectsPerReply");
    QTest::addColumn<int>("expectedRequests");
    QTest::newRow("server always returns a full page") << 100 << 200;
    QTest::newRow("server exceeds the requested page size") << 101 << 1;
}

void TstProviders::gitlabBrowseBoundsListing()
{
    QFETCH(int, projectsPerReply);
    QFETCH(int, expectedRequests);
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    std::stop_source stop;
    QJsonArray page;
    for (int i = 0; i < projectsPerReply; ++i)
        page.append(QJsonObject()); // no valid project IDs, so only listing requests are sent
    http.on(u"users/team/projects"_s, 200, QJsonDocument(page).toJson());
    http.duringGet = [&] {
        if (http.requested.size() > expectedRequests)
            stop.request_stop(); // fail quickly if the client keeps paging
    };
    GitLabProvider provider(http, tokens);
    provider.setBrowseSource(u"gitlab.example"_s, u"team"_s);
    const auto found = QCoro::waitFor(provider.searchCatalog({}, stop.get_token()));
    QVERIFY(found.offers.empty());
    QCOMPARE(found.warnings.isEmpty(), projectsPerReply == 100);
    QCOMPARE(http.requested.size(), expectedRequests);
}

void TstProviders::gitlabProjectListWarnings()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider provider(http, tokens);
    provider.setBrowseSource(u"gitlab.example"_s, u"team"_s);
    const auto listing = u"users/team/projects"_s;
    for (const auto &[status, kind] : {std::pair{429, Error::Kind::RateLimited},
                                       std::pair{503, Error::Kind::Http}, std::pair{200, Error::Kind::Parse},}) {
        http.rules.clear();
        http.on(listing, status, "{");
        const auto result = QCoro::waitFor(provider.search({}));
        QVERIFY(!result);
        QCOMPARE(result.error().kind, kind);
    }
    http.rules.clear();
    http.on(u"&page=2"_s, 503, "{}");
    http.on(listing, 200, QJsonDocument(QJsonArray{taggedProject(1)}).toJson(),
            {{.name = "X-Next-Page", .value = "2"}});
    http.on(u"/releases/permalink/latest"_s, 200, R"({"tag_name":"v1"})");
    const auto partial = QCoro::waitFor(provider.searchCatalog({}, {}));
    QCOMPARE(partial.offers.size(), 1U);
    QCOMPARE(partial.warnings.size(), 1);
    QCOMPARE(partial.warnings.first().httpStatus, 503);
    http.failOn(listing);
    const auto failed = QCoro::waitFor(provider.search({}));
    QVERIFY(!failed);
    QCOMPARE(failed.error().kind, Error::Kind::Network);
}

void TstProviders::gitlabProjectProbeWarnings()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider provider(http, tokens);
    provider.setBrowseSource(u"gitlab.example"_s, u"team"_s);
    http.on(u"users/team/projects"_s, 200, R"([
        {"id":1,"name":"Tree","path_with_namespace":"team/Tree","default_branch":"main"},
        {"id":2,"name":"Release","path_with_namespace":"team/Release","topics":["allods-addon"]},
        {"id":3,"name":"Good","path_with_namespace":"team/Good","topics":["allods-addon"]},
        {"id":4,"name":"Empty","path_with_namespace":"team/Empty","default_branch":"main"},
        {"id":5,"name":"Bad","path_with_namespace":"team/Bad","default_branch":"main"}])");
    http.on(u"projects/1/repository/tree"_s, 503, "{}");
    http.on(u"projects/2/releases/"_s, 429, "{}");
    http.on(u"projects/3/releases/"_s, 200, R"({"tag_name":"v1"})");
    http.on(u"projects/4/repository/tree"_s, 404, "{}");
    http.on(u"projects/5/repository/tree"_s, 200, "<html>");
    const auto result = QCoro::waitFor(provider.searchCatalog({}, {}));
    QCOMPARE(result.offers.size(), 1U);
    QCOMPARE(result.offers.front().name, u"Good"_s);
    QCOMPARE(result.warnings.size(), 3);
    QCOMPARE(result.warnings.at(0).httpStatus, 503);
    QCOMPARE(result.warnings.at(1).kind, Error::Kind::RateLimited);
    QCOMPARE(result.warnings.at(2).kind, Error::Kind::Parse);
}

void TstProviders::gitlabBrowseStopsProbingWhenCancelled()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    std::stop_source stop;
    http.on(u"users/team/projects"_s, 200,
            QJsonDocument(QJsonArray{taggedProject(1), taggedProject(2)}).toJson(),
            {{.name = "X-Next-Page", .value = "2"}});
    http.duringGet = [&http, &stop] {
        if (http.requested.constLast().endsWith(u"/releases/permalink/latest"_s))
            stop.request_stop();
    };
    GitLabProvider provider(http, tokens);
    provider.setBrowseSource(u"gitlab.example"_s, u"team"_s);
    const auto found = QCoro::waitFor(provider.search({}, stop.get_token()));
    QVERIFY(!found);
    QCOMPARE(found.error().kind, Error::Kind::Cancelled);
    QCOMPARE(http.requested.size(), 2); // first listing and the cancelled probe
}

void TstProviders::alloderFetchLatest()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/addons/1"_s, 200,
            R"({"version":"3.0.5","updatedAt":"2026-06-04T01:01:11.852Z",
                "file":{"name":"Universe_Meter_9_x.pak","revision":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
                "addon_files":{"data":[{"publishedAt":"2025-12-27T15:00:08.322Z","description":"chg"}]}})");
    AlloderProvider p(http);

    const auto ref = p.parseRef(QStringLiteral("alloder:1"));
    QVERIFY(ref);
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(rel.has_value());
    QCOMPARE(rel->version, QStringLiteral("3.0.5"));
    QCOMPARE(int(rel->assets.size()), 1);
    QCOMPARE(rel->assets.at(0).name, QStringLiteral("Universe_Meter_9_x.pak"));
}

void TstProviders::alloderSearchFiltersClientSide()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/addons?"_s, 200,
            R"({"data":[
                  {"id":1,"title":"UniverseMeter","version":"3.0.5","author":{"name":"OLDodin"},
                   "addon_tags":{"data":[{"title":"бой"}]},"downloads":{"total":7770}},
                  {"id":6,"title":"SundukTarget","version":"13.0","author":{"name":"logg"}}],
                "pagination":{"page":1,"pageSize":100,"pageCount":1,"total":2}})");
    AlloderProvider p(http);

    const auto all = QCoro::waitFor(p.search(QString()));
    QVERIFY(all.has_value());
    QCOMPARE(int(all->size()), 2);

    const auto filtered = QCoro::waitFor(p.search(QStringLiteral("target")));
    QVERIFY(filtered.has_value());
    QCOMPARE(int(filtered->size()), 1);
    QCOMPARE(filtered->at(0).name, QStringLiteral("SundukTarget"));
}

void TstProviders::pickArchiveByEncoding()
{
    using namespace Qt::StringLiterals;
    ReleaseInfo r;
    r.assets = {{.name = u"X.zip"_s, .url = QUrl(u"https://host/X.zip"_s)},
                {.name = u"X.pak"_s, .url = QUrl(u"https://host/X.pak"_s)},
                {.name = u"Архив"_s, .url = QUrl(u"https://host/X-UTF8.zip"_s)},};
    QCOMPARE(r.pickArchive().value().url.fileName(), u"X-UTF8.zip"_s);
    QCOMPARE(r.pickArchive({}, TextEncoding::Cp1251).value().name, u"X.zip"_s);
    QCOMPARE(r.pickArchive(u"*.zip"_s).value().url.fileName(), u"X-UTF8.zip"_s);
    QCOMPARE(r.pickArchive(u"*.pak"_s).value().name, u"X.pak"_s);
    r.assets.append({.name = u"X-Windows-1251.zip"_s, .url = QUrl(u"https://host/cp.zip"_s)});
    QCOMPARE(r.pickArchive({}, TextEncoding::Cp1251).value().name, u"X-Windows-1251.zip"_s);
    QCOMPARE(r.pickArchive().value().url.fileName(), u"X-UTF8.zip"_s);
}

void TstProviders::pickArchivePrefersPlainZip()
{
    ReleaseInfo r;
    r.assets = {{.name = QStringLiteral("X-cp1251.zip"), .url = QUrl(QStringLiteral("a")), .size = 0},
                {.name = QStringLiteral("X.zip"), .url = QUrl(QStringLiteral("b")), .size = 0},};
    const auto picked = r.pickArchive();
    QVERIFY(picked.has_value());
    QCOMPARE(picked->name, QStringLiteral("X.zip"));
}

namespace {
bool carries(const HttpRequest &req, QByteArrayView name)
{
    const auto named = [name](const HttpHeader &h) { return h.name.compare(name, Qt::CaseInsensitive) == 0; };
    return std::ranges::any_of(req.headers, named) || std::ranges::any_of(req.credentials, named);
}
} // namespace

void TstProviders::githubRefusesNamesThatAreNotRepositories_data()
{
    QTest::addColumn<QString>("owner");
    QTest::addColumn<QString>("repo");
    QTest::newRow("query") << QStringLiteral("o") << QStringLiteral("r?x=1");
    QTest::newRow("fragment") << QStringLiteral("o#") << QStringLiteral("r");
    QTest::newRow("space") << QStringLiteral("o") << QStringLiteral("a b");
    QTest::newRow("dotdot") << QStringLiteral("..") << QStringLiteral("r");
    QTest::newRow("percent") << QStringLiteral("o") << QStringLiteral("r%2Fx");
    QTest::newRow("empty") << QString() << QStringLiteral("r");
}

void TstProviders::githubRefusesNamesThatAreNotRepositories()
{
    QFETCH(QString, owner);
    QFETCH(QString, repo);

    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"github.com"_s, 200, R"({"tag_name":"1.0","assets":[]})");
    GitHubProvider p(http, tokens);

    SourceRef ref; // as it would come back from the database or a search result
    ref.type = SourceType::GitHub;
    ref.owner = owner;
    ref.repo = repo;
    const auto rel = QCoro::waitFor(p.fetchLatest(ref));
    QVERIFY(!rel.has_value());
    QCOMPARE(rel.error().kind, Error::Kind::Parse);
    QVERIFY(http.requested.isEmpty()); // nothing was sent
}

void TstProviders::githubRateLimitIsReported()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/releases?"_s, 429, "{}");
    GitHubProvider p(http, tokens);
    const auto ref = p.parseRef(QStringLiteral("o/r"));
    QVERIFY(ref);
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(!rel.has_value());
    QCOMPARE(rel.error().kind, Error::Kind::RateLimited);
}

void TstProviders::gitlabBranchDiscoveryAndDependencies()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider gl(http, tokens);
    auto ref = gl.parseRef(u"gitlab:gitlab.test/group/meter@main"_s);
    QVERIFY(ref);
    const QByteArray first = R"({"name":"main","default":true,"commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}})";
    const QByteArray second = R"({"name":"dev","commit":{"id":"dddddddddddddddddddddddddddddddddddddddd"}})";
    http.on(u"&page=1"_s, 200, "[" + first + "]", {{.name = "X-Next-Page", .value = "2"}});
    http.on(u"&page=2"_s, 200, "[" + second + "]");
    const auto branches = QCoro::waitFor(gl.branches(*ref, {}));
    QVERIFY(branches);
    QCOMPARE(branches->size(), 2);
    QVERIFY(branches->first().primary);
    QCOMPARE(branches->last().name, u"dev"_s);
    http.on(u"branches/main"_s, 200, first);
    http.on(u"branches/dev"_s, 200, second);
    http.on(u"files/.aam.json"_s, 200, R"({
        "schemaVersion":1,"name":"Meter","addonDir":"src/Meter",
        "dependencies":[{"project":"group/lib","commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "destination":"Lib","files":["a.lua"]}]})");
    const auto pinned = QCoro::waitFor(gl.fetchLatest(*ref));
    QVERIFY(pinned && pinned->deployment);
    const auto lib = u"group/lib"_s;
    QCOMPARE(pinned->deployment->revision, u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s);
    QVERIFY(!pinned->deployment->dependencies.contains({})); // the main commit is not stored under an empty key
    const auto pinnedLib = pinned->deployment->dependencies.value(lib);
    QCOMPARE(pinnedLib.revision, u"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"_s);
    QCOMPARE(pinnedLib.archive.query(), u"sha="_s + pinnedLib.revision); // archive and revision carry one SHA
    QVERIFY(pinned->assets.first().url.toEncoded().endsWith("&path=src%2FMeter"));
    ref->dependencyBranches.insert(lib, u"dev"_s);
    const auto tracking = QCoro::waitFor(gl.fetchLatest(*ref));
    QVERIFY(tracking && tracking->deployment);
    QCOMPARE(tracking->version, pinned->version);
    QCOMPARE(tracking->deployment->revision, pinned->deployment->revision);
    const auto trackedLib = tracking->deployment->dependencies.value(lib);
    QCOMPARE(trackedLib.revision, u"dddddddddddddddddddddddddddddddddddddddd"_s);
    QCOMPARE(trackedLib.archive.query(), u"sha="_s + trackedLib.revision);
    ref->dependencyBranches.insert(lib, u"deleted"_s);
    QVERIFY(!QCoro::waitFor(gl.fetchLatest(*ref)));
    http.rules.clear();
    http.on(u"branches/"_s, 403, {});
    const auto forbidden = QCoro::waitFor(gl.fetchLatest(*ref));
    QVERIFY(!forbidden);
    QCOMPARE(forbidden.error().kind, Error::Kind::Auth);
    http.rules.clear();
    http.on(u"branches/main"_s, 200, first);
    ref->projectId = u"group/ModernDamageMeter"_s;
    ref->dependencyBranches.clear();
    QVERIFY(!QCoro::waitFor(gl.fetchLatest(*ref)));
}

void TstProviders::gitlabBranchNamesAreEncoded()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"repository/branches/"_s, 200,
            R"({"name":"feature/a&b#c+d","commit":{"id":"0123456789abcdef0123456789abcdef01234567"}})");
    GitLabProvider p(http, tokens);

    SourceRef ref;
    ref.type = SourceType::GitLab;
    ref.host = QStringLiteral("gitlab.example");
    ref.projectId = QStringLiteral("g/p");
    ref.branch = QStringLiteral("feature/a&b#c+d"); // every one of these breaks a raw query
    const auto rel = QCoro::waitFor(p.fetchLatest(ref));
    QVERIFY2(rel.has_value(), rel ? "" : qPrintable(rel.error().message));
    QCOMPARE(http.requestedUrls.size(), 2);
    QVERIFY(http.requestedUrls.first().toEncoded().endsWith("branches/feature%2Fa%26b%23c%2Bd"));
    QVERIFY(http.requestedUrls.last().toString().contains(u".aam.json/raw?ref=0123456789abcdef"));
    QCOMPARE(rel->version, u"dev 01234567"_s);
}

void TstProviders::gitlabBrowseProbesBranchWithSlash()
{
    // The tree URL was built with chained .arg(): the percent-encoded branch
    // ("release%2F1.0") was itself taken for place marker %2 by the next .arg().
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"users/team/projects"_s, 200, R"([
        {"id":101,"name":"Slashy","path_with_namespace":"team/Slashy",
         "description":"d","default_branch":"release/1.0","topics":[]}])");
    http.on(u"projects/101/repository/tree"_s, 200,
            R"([{"name":"AddonDesc.(UIAddon).xdb","type":"blob","path":"AddonDesc.(UIAddon).xdb"}])");
    GitLabProvider p(http, tokens);
    p.setBrowseSource(QStringLiteral("gitlab.example"), QStringLiteral("team"));

    const auto found = QCoro::waitFor(p.search(QString()));
    QVERIFY(found.has_value());
    QCOMPARE(int(found->size()), 1);
    QCOMPARE(found->at(0).sourceRef.branch, QStringLiteral("release/1.0"));

    const auto tree = std::ranges::find_if(http.requestedUrls, [](const QUrl &u) {
        return u.path().endsWith(QStringLiteral("/repository/tree"));
    });
    QVERIFY(tree != http.requestedUrls.end());
    const QUrlQuery q(*tree);
    QCOMPARE(q.queryItemValue(QStringLiteral("ref"), QUrl::FullyDecoded), QStringLiteral("release/1.0"));
    QCOMPARE(q.queryItemValue(QStringLiteral("page")), QStringLiteral("1"));
}

void TstProviders::gitlabBranchTransportFailureIsANetworkError()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.failOn(u"repository/branches/"_s); // no response at all
    GitLabProvider p(http, tokens);

    SourceRef ref;
    ref.type = SourceType::GitLab;
    ref.host = QStringLiteral("gitlab.example");
    ref.projectId = QStringLiteral("g/p");
    ref.branch = QStringLiteral("main");
    const auto rel = QCoro::waitFor(p.fetchLatest(ref));
    QVERIFY(!rel.has_value());
    QCOMPARE(rel.error().kind, Error::Kind::Network);
}

void TstProviders::alloderCatalogPagingIsBounded()
{
    // pageCount is a number from the network; it must not decide how many
    // requests we make.
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/addons"_s, 200, R"({"data":[],"pagination":{"pageCount":2000000000}})");
    AlloderProvider p(http);

    const auto found = QCoro::waitFor(p.search(QString()));
    QVERIFY(found.has_value());
    QVERIFY2(http.requested.size() <= 2, qPrintable(QString::number(http.requested.size())));
}

void TstProviders::gitlabTokenStaysOnItsHost_data()
{
    QTest::addColumn<QString>("assetUrl");
    QTest::addColumn<bool>("authorised");

    // A release link is a URL the maintainer typed; the stored token is for
    // gitlab.example only.
    QTest::newRow("own-host") << QStringLiteral("https://gitlab.example/g/p/-/releases/1/downloads/a.zip") << true;
    QTest::newRow("own-host-case") << QStringLiteral("https://GitLab.Example/a.zip") << true;
    QTest::newRow("foreign-host") << QStringLiteral("https://evil.example/a.zip") << false;
    QTest::newRow("lookalike") << QStringLiteral("https://gitlab.example.evil.test/a.zip") << false;
    QTest::newRow("userinfo-trick") << QStringLiteral("https://gitlab.example@evil.test/a.zip") << false;
    QTest::newRow("plain-http") << QStringLiteral("http://gitlab.example/a.zip") << false;
}

void TstProviders::gitlabTokenStaysOnItsHost()
{
    QFETCH(QString, assetUrl);
    QFETCH(bool, authorised);

    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    QVERIFY(tokens.setToken(QStringLiteral("gitlab.example"), QStringLiteral("glpat-secret")).has_value());
    const GitLabProvider p(http, tokens);

    SourceRef ref;
    ref.type = SourceType::GitLab;
    ref.host = QStringLiteral("gitlab.example");
    const HttpRequest req = p.buildDownload(ref, AssetInfo{.name = QStringLiteral("a.zip"), .url = QUrl(assetUrl), .size = 0});
    QCOMPARE(carries(req, "PRIVATE-TOKEN"), authorised);
    // A token is never an ordinary header: those follow redirects to any host.
    QVERIFY(std::ranges::none_of(req.headers, [](const HttpHeader &h) { return h.value.contains("glpat-secret"); }));
}

void TstProviders::githubTokenStaysOnGitHub_data()
{
    QTest::addColumn<QString>("assetUrl");
    QTest::addColumn<bool>("authorised");

    QTest::newRow("api") << QStringLiteral("https://api.github.com/repos/o/r/zipball/v1") << true;
    QTest::newRow("web") << QStringLiteral("https://github.com/o/r/releases/download/v1/a.zip") << true;
    QTest::newRow("foreign") << QStringLiteral("https://x.example/UniverseMeter.pak") << false;
    QTest::newRow("plain-http") << QStringLiteral("http://github.com/o/r/a.zip") << false;
}

void TstProviders::githubTokenStaysOnGitHub()
{
    QFETCH(QString, assetUrl);
    QFETCH(bool, authorised);

    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    QVERIFY(tokens.setToken(QStringLiteral("github.com"), QStringLiteral("ghp-secret")).has_value());
    const GitHubProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("o/r"));
    QVERIFY(ref);
    const HttpRequest req = p.buildDownload(*ref,
                                            AssetInfo{.name = QStringLiteral("a.zip"), .url = QUrl(assetUrl), .size = 0});
    QCOMPARE(carries(req, "Authorization"), authorised);
    QVERIFY(std::ranges::none_of(req.headers, [](const HttpHeader &h) { return h.value.contains("ghp-secret"); }));
}

void TstProviders::gitlabReleaseRejectsInvalid200Body_data()
{
    QTest::addColumn<QByteArray>("body");
    QTest::newRow("html-sign-in-page") << QByteArray("<html><body>sign in</body></html>");
    QTest::newRow("no-tag_name") << QByteArray("{}");
    QTest::newRow("empty-tag_name") << QByteArray(R"({"tag_name":""})");
    QTest::newRow("numeric-tag_name") << QByteArray(R"({"tag_name":123})");
}

// A 200 whose body is not a release object (HTML page, JSON without a non-empty
// string tag_name) must fail with Kind::Parse, not yield a ReleaseInfo with an
// empty version.
void TstProviders::gitlabReleaseRejectsInvalid200Body()
{
    QFETCH(QByteArray, body);
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"releases/permalink/latest"_s, 200, body);
    GitLabProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("gitlab:h/18"));
    QVERIFY(ref);
    const auto rel = QCoro::waitFor(p.fetchLatest(*ref));
    QVERIFY(!rel);
    QCOMPARE(rel.error().kind, Error::Kind::Parse);
}

void TstProviders::gitlabReleaseBoundsResponse()
{
    ConcurrentProbeClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"releases/permalink/latest"_s, 200, R"({"tag_name":"v1"})");
    GitLabProvider p(http, tokens);

    const auto ref = p.parseRef(QStringLiteral("gitlab:h/18"));
    QVERIFY(ref);
    QVERIFY(QCoro::waitFor(p.fetchLatest(*ref)));
    QCOMPARE(http.requests().size(), 1);
    QVERIFY(http.requests().first().limit.has_value());
    QVERIFY(*http.requests().first().limit > 0);
}

// The release probe inside browse must not turn an HTML 200 (e.g. a sign-in
// page) into a probed addon: the project cannot be classified, so it is dropped.
void TstProviders::gitlabBrowseRejectsInvalidReleaseBody()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"users/team/projects"_s, 200, R"([
        {"id":101,"name":"Broken","path_with_namespace":"team/Broken",
         "description":"d","default_branch":"main","topics":[]}])");
    http.on(u"projects/101/repository/tree"_s, 200,
            R"([{"name":"AddonDesc.(UIAddon).xdb","type":"blob","path":"AddonDesc.(UIAddon).xdb"}])");
    http.on(u"projects/101/releases/permalink/latest"_s, 200, "<html><body>sign in</body></html>");
    GitLabProvider p(http, tokens);
    p.setBrowseSource(QStringLiteral("gitlab.example"), QStringLiteral("team"));

    const auto found = QCoro::waitFor(p.search(QString()));
    QVERIFY(!found);
    QCOMPARE(found.error().kind, Error::Kind::Parse);
    bool probedRelease = false;
    for (const QUrl &url : http.requestedUrls)
        probedRelease = probedRelease || url.path().endsWith(u"/projects/101/releases/permalink/latest"_s);
    QVERIFY(probedRelease);
}

void TstProviders::gitlabParseRefBranchesAndSubpaths()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    const GitLabProvider p(http, tokens);

    const auto slashBranch = p.parseRef(u"gitlab:gitlab.example/group/repo@release/1.0"_s);
    QVERIFY(slashBranch);
    QCOMPARE(slashBranch->projectId, u"group/repo"_s);
    QCOMPARE(slashBranch->branch, u"release/1.0"_s);
    QVERIFY(slashBranch->pathFilter.isEmpty());

    const auto withPath = p.parseRef(u"gitlab:gitlab.example/group/repo@release/1.0:src/Foo"_s);
    QVERIFY(withPath);
    QCOMPARE(withPath->projectId, u"group/repo"_s);
    QCOMPARE(withPath->branch, u"release/1.0"_s);
    QCOMPARE(withPath->pathFilter, u"src/Foo"_s);

    const auto plainPath = p.parseRef(u"gitlab:gitlab.example/18@main:src/Foo"_s);
    QVERIFY(plainPath);
    QCOMPARE(plainPath->projectId, u"18"_s);
    QCOMPARE(plainPath->branch, u"main"_s);
    QCOMPARE(plainPath->pathFilter, u"src/Foo"_s);

    const auto urlRef = p.parseRef(u"https://gitlab.example/group/repo"_s);
    QVERIFY(urlRef);
    QCOMPARE(urlRef->projectId, u"group/repo"_s);
    QVERIFY(urlRef->branch.isEmpty());
}

void TstProviders::gitlabParseRefRejectsInvalidRefs()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    const GitLabProvider p(http, tokens);

    const QList<QString> invalid = {
        u"gitlab:h/repo@"_s,
        u"gitlab:h/repo@:src/Foo"_s,
        u"gitlab:h/repo@main:"_s,
        u"gitlab:h/repo@main:../escape"_s,
        u"gitlab:h/repo@main:../x"_s,
        u"gitlab:h/repo@main:/abs"_s,
        u"gitlab:h/repo@main:src//Foo"_s,
        u"gitlab:h/repo@main:src\\Foo"_s,
        u"https://gitlab.example/group/repo/-/tree/dev"_s,
        u"https://gitlab.example/group/repo/-/tree/release/1.0"_s,
    };
    for (const QString &input : invalid) {
        const auto ref = p.parseRef(input);
        QVERIFY2(!ref.has_value(), qPrintable(input));
        QCOMPARE(ref.error().kind, Error::Kind::Parse);
    }
}

void TstProviders::gitlabParseRefDecodesProjectPathOnce()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"/releases/permalink/latest"_s, 200, R"({"tag_name":"v1"})");
    GitLabProvider p(http, tokens);

    const auto numeric = p.parseRef(u"gitlab:gitlab.example/18"_s);
    QVERIFY(numeric);
    QCOMPARE(numeric->projectId, u"18"_s);

    const auto encoded = p.parseRef(u"gitlab:gitlab.example/sub%2Frepo"_s);
    QVERIFY(encoded);
    QCOMPARE(encoded->projectId, u"sub/repo"_s);
    QVERIFY(encoded->branch.isEmpty());

    const auto withBranch = p.parseRef(u"gitlab:gitlab.example/sub%2Frepo@release/1.0"_s);
    QVERIFY(withBranch);
    QCOMPARE(withBranch->projectId, u"sub/repo"_s);
    QCOMPARE(withBranch->branch, u"release/1.0"_s);

    const auto rel = QCoro::waitFor(p.fetchLatest(*encoded));
    QVERIFY(rel.has_value());
    QCOMPARE(http.requestedUrls.size(), 1);
    const QByteArray url = http.requestedUrls.constFirst().toEncoded();
    QVERIFY(url.contains("projects/sub%2Frepo/releases/permalink/latest"));
    QVERIFY(!url.contains("%252F"));
}

void TstProviders::gitlabBrowseSkipsReleaselessProjectWithEmptyDefaultBranch()
{
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    http.on(u"users/team/projects"_s, 200, R"([
        {"id":101,"name":"NoBranch","path_with_namespace":"team/NoBranch",
         "description":"d","default_branch":"","topics":["allods-addon"]}])");
    http.on(u"projects/101/releases/permalink/latest"_s, 404, "{}");
    GitLabProvider p(http, tokens);
    p.setBrowseSource(u"gitlab.example"_s, u"team"_s);

    const auto found = QCoro::waitFor(p.search(QString()));
    QVERIFY(found.has_value());
    QVERIFY(found->empty());
    QCOMPARE(http.requested.size(), 2); // listing + release probe; no branch or archive probe with an empty ref
}

QTEST_GUILESS_MAIN(TstProviders)
#include "tst_providers.moc"

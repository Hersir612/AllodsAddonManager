// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/GitHubProvider.h"

#include "core/TokenStore.h"
#include "core/AddonMatch.h"
#include "providers/GitHubSeed.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <algorithm>
#include <ranges>

namespace aam {
using namespace Qt::StringLiterals;

namespace {
constexpr QLatin1StringView kHost("github.com");
constexpr QLatin1StringView kApiHost("api.github.com");

// GitHub user, organisation and repository names are ASCII letters, digits,
// '-', '_' and '.'. Owner and repo come from user input, the database and API
// responses and go straight into URL paths, so anything else is refused here
// rather than encoded: no such repository can exist.
[[nodiscard]] bool isGitHubName(QStringView name)
{
    constexpr qsizetype kMaxNameLength = 100; // GitHub's own limit for a repository name
    return !name.isEmpty() && name.size() <= kMaxNameLength && name != u"." && name != u".."
        && std::ranges::all_of(name, [](QChar c) {
               const char16_t u = c.unicode();
               return (u >= u'a' && u <= u'z') || (u >= u'A' && u <= u'Z') || (u >= u'0' && u <= u'9')
                   || u == u'-' || u == u'_' || u == u'.';
           });
}
} // namespace

void GitHubProvider::applyAuth(HttpRequest &req, const QByteArray &credential)
{
    // The GitHub token goes to GitHub's API and web hosts only. An asset URL
    // comes from the API response; anything else gets no credentials.
    if (!isHttpsOn(req.url, QLatin1StringView(kApiHost)) && !isHttpsOn(req.url, QLatin1StringView(kHost)))
        return;
    if (!credential.isEmpty())
        req.setCredential("Authorization", "Bearer " + credential);
}

bool GitHubProvider::canHandle(const QString &input) const
{
    const QString s = input.trimmed();
    if (s.contains(QLatin1String("github.com"), Qt::CaseInsensitive))
        return true;
    // "owner/repo" shorthand (no scheme, exactly one slash).
    const static QRegularExpression rx(QStringLiteral("^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$"));
    return rx.match(s).hasMatch();
}

Result<SourceRef> GitHubProvider::parseRef(const QString &input) const
{
    QString owner;
    QString repo;
    const QString s = input.trimmed();
    if (s.contains(QLatin1String("github.com"), Qt::CaseInsensitive)) {
        const QUrl u = QUrl::fromUserInput(s);
        const auto parts = u.path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (parts.size() < 2)
            return std::unexpected(Error::parse(QStringLiteral("GitHub URL needs owner/repo")));
        owner = parts.at(0);
        repo = parts.at(1);
    } else {
        const auto parts = s.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (parts.size() != 2)
            return std::unexpected(Error::parse(QStringLiteral("expected owner/repo")));
        owner = parts.at(0);
        repo = parts.at(1);
    }
    if (repo.endsWith(QLatin1String(".git"), Qt::CaseInsensitive))
        repo.chop(4);
    if (!isGitHubName(owner) || !isGitHubName(repo))
        return std::unexpected(Error::parse(QStringLiteral("not a GitHub owner/repo: %1").arg(s)));

    SourceRef r;
    r.type = SourceType::GitHub;
    r.host = QString::fromLatin1(kHost);
    r.owner = std::move(owner);
    r.repo = std::move(repo);
    return r;
}

bool GitHubProvider::validAuthor(const QString &name)
{
    static const QRegularExpression login(u"^[A-Za-z0-9]+(?:-[A-Za-z0-9]+)*\\z"_s);
    return name.size() <= CatalogSettings::kMaxLogin && login.match(name).hasMatch();
}

namespace {
[[nodiscard]] QString repositories(const QString &owner) { return u"users/%1/repos"_s.arg(owner); }
[[nodiscard]] QString releases(const SourceRef &ref) { return u"repos/%1/releases"_s.arg(ref.displayId()); }
[[nodiscard]] QString tags(const SourceRef &ref) { return u"repos/%1/tags"_s.arg(ref.displayId()); }

[[nodiscard]] std::optional<ReleaseInfo> selectRelease(const QJsonArray &items)
{
    std::optional<ReleaseInfo> best;
    for (const auto &item : items) {
        const auto o = item.toObject();
        ReleaseInfo rel;
        rel.version = o.value(u"tag_name"_s).toString();
        rel.prerelease = o.value(u"prerelease"_s).toBool();
        rel.publishedAt = QDateTime::fromString(o.value(u"published_at"_s).toString(), Qt::ISODate);
        if (rel.version.isEmpty())
            continue;
        if (best && (rel.prerelease == best->prerelease ? rel.publishedAt <= best->publishedAt : rel.prerelease))
            continue;
        rel.changelog = o.value(u"body"_s).toString();
        for (const auto &asset : o.value(u"assets"_s).toArray()) {
            const auto a = asset.toObject();
            const QUrl url(a.value(u"browser_download_url"_s).toString());
            if (url.isValid() && url.scheme() == u"https" && !url.host().isEmpty())
                rel.assets.append({.name = a.value(u"name"_s).toString(), .url = url,
                                   .size = a.value(u"size"_s).toInteger(),});
        }
        if (rel.pickArchive())
            best = std::move(rel);
    }
    return best;
}

[[nodiscard]] std::vector<AddonInfo> candidates(const QJsonArray &repos, const QString &owner)
{
    std::vector<AddonInfo> out;
    for (const auto &entry : repos) {
        const auto o = entry.toObject();
        if (o.value(u"archived"_s).toBool() || o.value(u"fork"_s).toBool() || o.value(u"private"_s).toBool())
            continue;
        if (o.value(u"language"_s).toString() != u"Lua"
            && !o.value(u"topics"_s).toArray().contains(u"allods-addon"_s))
            continue;
        AddonInfo info;
        info.author = owner.isEmpty() ? o.value(u"owner"_s).toObject().value(u"login"_s).toString() : owner;
        info.name = o.value(u"name"_s).toString();
        if (!isGitHubName(info.name) || !isGitHubName(info.author))
            continue;
        info.description = o.value(u"description"_s).toString();
        info.sourceRef.type = SourceType::GitHub;
        info.sourceRef.host = QString::fromLatin1(kHost);
        info.sourceRef.owner = info.author;
        info.sourceRef.repo = info.name;
        out.push_back(std::move(info));
    }
    return out;
}

[[nodiscard]] QJsonArray seedRepositories(const QString &owner)
{
    QJsonArray repos;
    for (const auto &seed : kGitHubSeed)
        if (seed.owner.compare(owner, Qt::CaseInsensitive) == 0)
            repos.append(QJsonObject{{u"name"_s, seed.repo.toString()}, {u"language"_s, u"Lua"_s}});
    return repos;
}

[[nodiscard]] bool applySeed(AddonInfo &info)
{
    for (const auto &seed : kGitHubSeed) {
        if (seed.owner.compare(info.author, Qt::CaseInsensitive) == 0
            && seed.repo.compare(info.name, Qt::CaseInsensitive) == 0) {
            info.versionOrigin = VersionOrigin::BuiltIn;
            info.latestVersion = seed.version.toString();
            info.prerelease = seed.prerelease;
            info.fileName = seed.file.toString();
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool applyRelease(AddonInfo &info, const QJsonArray &items)
{
    const auto rel = selectRelease(items);
    if (!rel)
        return false;
    info.latestVersion = rel->version;
    info.fileName = rel->pickArchive().value_or(AssetInfo{}).name;
    info.prerelease = rel->prerelease;
    info.updatedAt = rel->publishedAt;
    return true;
}
} // namespace

QCoro::Task<Result<ReleaseInfo>> GitHubProvider::fetchLatest(SourceRef ref, std::stop_token token)
{
    return fetchLatestSince(std::move(ref), std::move(token), std::nullopt);
}

QCoro::Task<Result<ReleaseInfo>> GitHubProvider::fetchLatestSince(SourceRef ref, std::stop_token token, std::optional<CheckStart> since)
{
    if (!isGitHubName(ref.owner) || !isGitHubName(ref.repo))
        co_return std::unexpected(Error::parse(u"Invalid GitHub owner/repo"_s));
    const auto operation = start(std::move(token));
    const auto items = co_await list(releases(ref), Purpose::Direct, operation, since);
    if (!items)
        co_return std::unexpected(items.error());
    // Only successful checks count. A missing archive or failed tag
    // fallback must be retried on the next click. Keep the original time.
    const auto confirm = [this, since, &operation](const QString &path) {
        if (!since)
            return;
        const auto stamp = m_lastSaved.find(path.toLower());
        if (stamp != m_lastSaved.end() && stamp->account == operation.account)
            stamp->manual = true;
    };
    if (items->isEmpty()) {
        auto fallback = co_await fetchLatestFromTags(ref, operation, since);
        if (fallback) {
            confirm(releases(ref));
            confirm(tags(ref));
        }
        co_return fallback;
    }
    if (const auto rel = selectRelease(*items)) {
        confirm(releases(ref));
        co_return *rel;
    }
    co_return std::unexpected(Error::notFound(QCoreApplication::translate("GitHubProvider", "No ZIP or PAK release for %1").arg(ref.displayId())));
}

QCoro::Task<Result<ReleaseInfo>> GitHubProvider::fetchLatestFromTags(SourceRef ref, Operation operation,
                                                                    std::optional<CheckStart> since)
{
    const auto entries = co_await list(tags(ref), Purpose::LatestTag, std::move(operation), since);
    if (!entries)
        co_return std::unexpected(entries.error());
    const auto &arr = *entries;
    if (arr.size() > 1)
        co_return std::unexpected(Error::parse(QCoreApplication::translate("GitHubProvider", "Invalid GitHub response")));
    if (arr.isEmpty())
        co_return std::unexpected(Error::notFound(u"no releases or tags"_s));
    const QString tag = arr.first().toObject().value(u"name"_s).toString();
    if (tag.isEmpty())
        co_return std::unexpected(Error::parse(u"GitHub tag has no name"_s));
    ReleaseInfo rel;
    rel.version = tag;
    AssetInfo as;
    as.name = u"%1-%2.zip"_s.arg(ref.repo, tag);
    as.url = QUrl(u"https://github.com/%1/archive/refs/tags/%2.zip"_s.arg(
        ref.displayId(), QString::fromUtf8(QUrl::toPercentEncoding(tag, "/"))));
    rel.assets.push_back(as);
    co_return rel;
}

std::vector<AddonInfo> GitHubProvider::catalog(const QString &query) const
{
    std::vector<AddonInfo> out;
    for (const QString &owner : m_authors) {
        const auto listing = cached(repositories(owner));
        const auto repos = listing ? listing->items : seedRepositories(owner);
        for (auto &info : candidates(repos, owner)) {
            if (!info.name.contains(query, Qt::CaseInsensitive) && !owner.contains(query, Qt::CaseInsensitive)
                && !info.description.contains(query, Qt::CaseInsensitive))
                continue;
            if (const auto items = cached(releases(info.sourceRef))) {
                info.versionOrigin = items->origin;
                if (applyRelease(info, items->items))
                    out.push_back(std::move(info));
                continue;
            }
            if (applySeed(info))
                out.push_back(std::move(info));
        }
    }
    return out;
}

QCoro::Task<QList<Error>> GitHubProvider::refresh(std::stop_token token, QSet<QString> names)
{
    const auto operation = start(std::move(token));
    const QStringList authors = m_authors;
    QList<Error> warnings;
    Offers projects;
    using Fetch = QCoro::Task<Result<QJsonArray>>;
    for (const auto batch : authors | std::views::chunk(kConcurrency)) {
        if (operation.token.stop_requested())
            co_return warnings;
        std::vector<Fetch> tasks;
        for (const auto &owner : batch)
            tasks.push_back(list(repositories(owner), Purpose::Discovery, operation));
        for (auto &&[owner, task] : std::views::zip(batch, tasks)) {
            const auto repos = co_await task;
            if (!repos) {
                auto error = repos.error();
                if (error.kind != Error::Kind::RateLimited)
                    error.message.prepend(owner + u" — "_s);
                warnings.append(std::move(error));
                continue;
            }
            for (auto &info : candidates(*repos, owner))
                if (names.isEmpty() || names.contains(AddonMatch::normalizeName(info.name)))
                    projects.push_back(std::move(info));
        }
    }
    auto result = co_await probe(std::move(projects), operation);
    warnings.append(std::move(result.warnings));
    co_return warnings;
}

QCoro::Task<CatalogResult> GitHubProvider::probe(Offers projects, Operation operation)
{
    CatalogResult result;
    for (const auto batch : projects | std::views::chunk(kConcurrency)) {
        if (operation.token.stop_requested())
            break;
        std::vector<QCoro::Task<Result<QJsonArray>>> tasks;
        for (const auto &info : batch)
            tasks.push_back(list(releases(info.sourceRef), Purpose::Discovery, operation));
        for (auto &&[info, task] : std::views::zip(batch, tasks)) {
            const auto items = co_await task;
            if (!items)
                result.warnings.append(items.error());
            if (operation.token.stop_requested())
                continue; // drain this batch even when cancelled
            if (items) {
                if (applyRelease(info, *items))
                    result.offers.push_back(std::move(info));
            } else if (const auto saved = cached(releases(info.sourceRef)); saved && applyRelease(info, saved->items)) {
                info.versionOrigin = saved->origin;
                result.offers.push_back(std::move(info));
            }
        }
    }
    co_return result;
}

QCoro::Task<CatalogResult> GitHubProvider::searchCatalog(QString query, std::stop_token token)
{
    const auto operation = start(std::move(token));
    const auto path = u"search/repositories?per_page=%1&q="_s.arg(kSearchCount)
        + QString::fromUtf8(QUrl::toPercentEncoding(query));
    const auto doc = co_await request(path, Purpose::Search, operation);
    if (!doc)
        co_return CatalogResult{.offers = {}, .warnings = {doc.error()}};
    const auto items = doc->object().value(u"items"_s);
    if (!items.isArray() || items.toArray().size() > kSearchCount) {
        const auto error = Error::parse(QCoreApplication::translate("GitHubProvider", "Invalid GitHub response"));
        co_return CatalogResult{.offers = {}, .warnings = {error}};
    }
    co_return co_await probe(candidates(items.toArray(), {}), operation);
}

QCoro::Task<Result<Offers>> GitHubProvider::search(QString query, std::stop_token token)
{
    auto result = co_await searchCatalog(std::move(query), token);
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (result.offers.empty() && !result.warnings.isEmpty())
        co_return std::unexpected(result.warnings.first());
    co_return std::move(result.offers);
}

HttpRequest GitHubProvider::buildDownload(const SourceRef & /*ref*/, const AssetInfo &asset) const
{
    HttpRequest req;
    req.url = asset.url;
    req.setHeader("User-Agent", "allods-addon-manager");
    applyAuth(req, m_tokens.token(QString::fromLatin1(kHost)).toUtf8());
    return req;
}

} // namespace aam

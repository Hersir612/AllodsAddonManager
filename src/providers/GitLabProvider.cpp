// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/GitLabProvider.h"

#include "core/TokenStore.h"
#include "core/Defaults.h"
#include "core/FolderName.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>

#include <array>
#include <ranges>
#include <utility>

namespace aam {

namespace {
// A GitLab project id is either numeric ("18") or a URL-encoded "group/project".
QString encodeProject(const QString &projectId)
{
    const static QRegularExpression digits(QStringLiteral("^[0-9]+$"));
    if (digits.match(projectId).hasMatch())
        return projectId;
    return QString::fromUtf8(QUrl::toPercentEncoding(projectId));
}

// Percent-encode one value for a URL path segment or query item. Everything
// outside the unreserved set is encoded, so '&', '#', '+', '/' and '%' in a
// branch or path cannot change the shape of the URL.
QString enc(const QString &value)
{
    return QString::fromUtf8(QUrl::toPercentEncoding(value));
}

QString apiBase(const QString &host)
{
    return QStringLiteral("https://%1/api/v4").arg(host);
}

// The Error for a response that is not a success; `what` names the request.
Error mapHttpError(const HttpResponse &res, const QString &what, const QString &host)
{
    if (res.status == 401 || res.status == 403)
        return Error::auth(QStringLiteral("GitLab auth failed — check the token for %1").arg(host))
            .withStatus(res.status);
    if (res.status == 404)
        return Error::notFound(QStringLiteral("%1 not found").arg(what)).withStatus(res.status);
    if (res.status == 429)
        return Error::rateLimited(QStringLiteral("GitLab rate limit reached on %1").arg(host))
            .withStatus(res.status);
    return Error::http(res.status, QStringLiteral("%1 failed").arg(what));
}

// Escape hatch for browse: a project tagged with this GitLab topic is treated as
// an addon even if its layout hides the manifest from the shallow probe below.
constexpr QLatin1String kAddonTopic{"allods-addon"};
constexpr int kProjectPageSize = 100;
// Up to 20,000 projects per browse. This covers large namespaces and bounds
// both request count and the number of offers retained when pagination is broken.
constexpr int kMaxProjectPages = 200;
// A GitLab page has at most 100 records. This leaves room for their metadata
// while keeping the buffered JSON to a fixed size even with a nonconforming server.
constexpr qint64 kMaxBrowseResponseBytes = qint64{1024} * 1024;
// A release object is a tag name plus asset-link metadata — kilobytes even with
// many assets — but the response body is buffered in full, so bound it the same
// way; anything larger is not a release object.
constexpr qint64 kMaxReleaseResponseBytes = qint64{1024} * 1024;

bool hasNextProjectPage(const HttpResponse &response, int page, qsizetype projectCount)
{
    if (page >= kMaxProjectPages)
        return false;
    const QByteArray next = response.header("X-Next-Page");
    // On instances that omit the header, only a full page may have a successor.
    return next.isNull() ? projectCount == kProjectPageSize : next.toInt() == page + 1;
}

bool hasAddonTopic(const QJsonObject &project)
{
    return std::ranges::any_of(project.value(QStringLiteral("topics")).toArray(), [](const auto &topic) {
        return topic.toString().compare(kAddonTopic, Qt::CaseInsensitive) == 0;
    });
}
} // namespace

void GitLabProvider::applyAuth(HttpRequest &req, const QString &host) const
{
    // The token is stored for `host`; it goes nowhere else. Callers pass request
    // URLs that may come from the network (a release link), so check the URL
    // actually being requested, not the host the caller believes it is.
    if (!isHttpsOn(req.url, host))
        return;
    const QString t = m_tokens.token(host);
    if (!t.isEmpty())
        req.setCredential("PRIVATE-TOKEN", t.toUtf8());
}

bool GitLabProvider::canHandle(const QString &input) const
{
    const QString s = input.trimmed();
    if (s.startsWith(QLatin1String("gitlab:"), Qt::CaseInsensitive))
        return true;
    return QUrl::fromUserInput(s).host().contains(QLatin1String("gitlab"), Qt::CaseInsensitive);
}

namespace {
Result<SourceRef> parseCompactGitLabRef(const QString &s)
{
    const QString rest = s.mid(7);
    const qsizetype slash = rest.indexOf(QLatin1Char('/'));
    if (slash <= 0)
        return std::unexpected(Error::parse(QStringLiteral("expected gitlab:host/idOrPath")));

    SourceRef r;
    r.type = SourceType::GitLab;
    r.host = rest.left(slash);
    QString idPath = rest.mid(slash + 1);

    const qsizetype at = idPath.indexOf(QLatin1Char('@')); // optional @branch[:pathFilter]
    if (at >= 0) {
        QString br = idPath.mid(at + 1);
        idPath = idPath.left(at);
        const qsizetype colon = br.indexOf(QLatin1Char(':'));
        if (colon >= 0) {
            r.pathFilter = br.mid(colon + 1);
            br = br.left(colon);
        }
        if (br.isEmpty())
            return std::unexpected(Error::parse(QStringLiteral("branch after '@' must not be empty")));
        if (colon >= 0 && r.pathFilter.isEmpty())
            return std::unexpected(Error::parse(QStringLiteral("missing path after ':'")));
        if (!r.pathFilter.isEmpty() && !isSafeRelativePath(r.pathFilter))
            return std::unexpected(Error::parse(QStringLiteral("unsafe path filter after ':'")));
        r.branch = std::move(br);
    }
    idPath = QUrl::fromPercentEncoding(idPath.toUtf8());
    if (idPath.isEmpty())
        return std::unexpected(Error::parse(QStringLiteral("missing project id/path")));
    r.projectId = std::move(idPath);
    return r;
}
} // namespace

Result<SourceRef> GitLabProvider::parseRef(const QString &input) const
{
    const QString s = input.trimmed();
    if (s.startsWith(QLatin1String("gitlab:"), Qt::CaseInsensitive))
        return parseCompactGitLabRef(s);

    SourceRef r;
    r.type = SourceType::GitLab;
    const QUrl u = QUrl::fromUserInput(s);
    if (u.host().isEmpty())
        return std::unexpected(Error::parse(QStringLiteral("not a GitLab URL")));
    r.host = u.host();
    QString path = u.path();
    if (path.contains(QLatin1String("/-/tree/")))
        return std::unexpected(Error::parse(
            QStringLiteral("ambiguous /-/tree/ URL; use gitlab:host/project@branch[:path]")));
    const qsizetype dash = path.indexOf(QLatin1String("/-/")); // strip other /-/... suffixes
    if (dash >= 0)
        path = path.left(dash);
    while (path.startsWith(QLatin1Char('/')))
        path.remove(0, 1);
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    if (path.endsWith(QLatin1String(".git"), Qt::CaseInsensitive))
        path.chop(4);
    if (path.isEmpty())
        return std::unexpected(Error::parse(QStringLiteral("GitLab URL needs a project path")));
    r.projectId = std::move(path);
    return r;
}

QCoro::Task<Result<ReleaseInfo>> GitLabProvider::fetchLatest(SourceRef ref, std::stop_token token)
{
    if (!ref.branch.isEmpty())
        co_return co_await fetchBranch(ref, token);

    const BrowseSource source{.host = ref.host, .nameSpace = {}, .credential = m_tokens.token(ref.host).toUtf8()};
    // browseRequest() binds the credential to the request origin the same way
    // applyAuth() does (both check isHttpsOn first) and already caps the body.
    HttpRequest req = browseRequest(
        QUrl(QStringLiteral("%1/projects/%2/releases/permalink/latest")
                 .arg(apiBase(ref.host), encodeProject(ref.projectId))),
        source);
    req.maxResponseBytes = kMaxReleaseResponseBytes;

    const auto resE = co_await m_http.get(req, token);

    if (!resE)

        co_return std::unexpected(resE.error());

    const HttpResponse &res = *resE;
    if (res.status == 404)
        co_return std::unexpected(Error::notFound(
            QStringLiteral("no releases for project %1").arg(ref.projectId)));
    if (!res.ok())
        co_return std::unexpected(mapHttpError(res, QStringLiteral("GitLab release"), ref.host));

    const QJsonDocument doc = QJsonDocument::fromJson(res.body);
    if (!doc.isObject())
        co_return std::unexpected(Error::parse(
            QStringLiteral("GitLab release for %1 on %2 is not a release object")
                .arg(ref.projectId, ref.host)));
    const QJsonObject o = doc.object();
    const auto tag = o.value(QStringLiteral("tag_name"));
    if (!tag.isString() || tag.toString().isEmpty())
        co_return std::unexpected(Error::parse(
            QStringLiteral("GitLab release for %1 on %2 has no tag_name")
                .arg(ref.projectId, ref.host)));
    ReleaseInfo rel;
    rel.version = tag.toString();
    rel.publishedAt = QDateTime::fromString(
        o.value(QStringLiteral("released_at")).toString(), Qt::ISODate);
    if (!rel.publishedAt.isValid())
        rel.publishedAt = QDateTime::fromString(
            o.value(QStringLiteral("created_at")).toString(), Qt::ISODate);
    rel.changelog = o.value(QStringLiteral("description")).toString();
    const QJsonArray links = o.value(QStringLiteral("assets")).toObject()
                                 .value(QStringLiteral("links")).toArray();
    for (const auto &lv : links) {
        const QJsonObject l = lv.toObject();
        AssetInfo as;
        as.name = l.value(QStringLiteral("name")).toString();
        const QString direct = l.value(QStringLiteral("direct_asset_url")).toString();
        as.url = QUrl(direct.isEmpty() ? l.value(QStringLiteral("url")).toString() : direct);
        rel.assets.push_back(as);
    }
    co_return rel;
}

namespace {
using namespace Qt::StringLiterals;

[[nodiscard]] QString repository(const SourceRef &ref)
{
    return u"%1/projects/%2/repository/"_s.arg(apiBase(ref.host), encodeProject(ref.projectId));
}

[[nodiscard]] bool requiresAssembly(const SourceRef &ref)
{
    return ref.projectId.endsWith(u"/ModernDamageMeter", Qt::CaseInsensitive)
        || (ref.projectId == u"30" && ref.host == Defaults::kGitLabBrowseHost);
}

[[nodiscard]] Result<QJsonArray> treePage(const Result<HttpResponse> &response, qint64 id, const QString &host)
{
    if (!response)
        return std::unexpected(response.error());
    if (response->status == 404)
        return QJsonArray{}; // The project may have no src/ or probe/ directory.
    const auto context = QStringLiteral("GitLab repository tree (%1)").arg(id);
    if (!response->ok())
        return std::unexpected(mapHttpError(*response, context, host));
    const auto doc = QJsonDocument::fromJson(response->body);
    if (!doc.isArray())
        return std::unexpected(Error::parse(QStringLiteral("Invalid %1").arg(context)));
    return doc.array();
}

[[nodiscard]] bool addonMarker(const QJsonObject &item, QLatin1StringView path)
{
    const auto file = item.value(u"name").toString();
    return file == u"AddonDesc.(UIAddon).xdb"
        || (path.isEmpty() && file == u".aam.json" && item.value(u"type").toString() == u"blob");
}

[[nodiscard]] Result<GitLabProvider::Branch> parseBranch(const QJsonObject &object)
{
    const auto commit = object.value(u"commit").toObject();
    GitLabProvider::Branch branch{.name = object.value(u"name").toString(), .commit = commit.value(u"id").toString(),
                                  .title = commit.value(u"title").toString(), .primary = object.value(u"default").toBool(),};
    if (branch.name.isEmpty() || !validCommit(branch.commit))
        return std::unexpected(Error::parse(u"Invalid GitLab branch"_s));
    return branch;
}
} // namespace

QCoro::Task<Result<QList<GitLabProvider::Branch>>> GitLabProvider::branches(SourceRef ref, std::stop_token token)
{
    const BrowseSource source{.host = ref.host, .nameSpace = {}, .credential = m_tokens.token(ref.host).toUtf8()};
    QList<Branch> result;
    for (int page = 1; page <= kMaxProjectPages; ++page) {
        const QUrl url(repository(ref) + u"branches?per_page=100&page="_s + QString::number(page));
        const auto response = co_await m_http.get(browseRequest(url, source), token);
        if (!response)
            co_return std::unexpected(response.error());
        if (!response->ok())
            co_return std::unexpected(mapHttpError(*response, u"GitLab branches"_s, ref.host));
        const auto doc = QJsonDocument::fromJson(response->body);
        if (!doc.isArray() || doc.array().size() > kProjectPageSize)
            co_return std::unexpected(Error::parse(u"Invalid GitLab branch list"_s));
        for (const auto &item : doc.array()) {
            auto branch = parseBranch(item.toObject());
            if (!branch)
                co_return std::unexpected(branch.error());
            result.append(std::move(*branch));
        }
        if (!hasNextProjectPage(*response, page, doc.array().size()))
            break;
    }
    co_return result;
}

QCoro::Task<Result<QJsonObject>> GitLabProvider::branchHead(SourceRef project, BrowseSource source, std::stop_token token)
{
    const QUrl url(repository(project) + u"branches/"_s + enc(project.branch));
    const auto res = co_await m_http.get(browseRequest(url, source), token);
    if (!res)
        co_return std::unexpected(res.error());
    if (!res->ok())
        co_return std::unexpected(mapHttpError(*res, project.projectId + u'@' + project.branch, project.host));
    const auto object = QJsonDocument::fromJson(res->body).object();
    const auto branch = parseBranch(object);
    if (!branch || branch->name != project.branch)
        co_return std::unexpected(Error::parse(u"Unexpected GitLab branch"_s));
    co_return object.value(u"commit").toObject();
}

QCoro::Task<Result<ReleaseInfo>> GitLabProvider::fetchBranch(SourceRef ref, std::stop_token token)
{
    const BrowseSource source{.host = ref.host, .nameSpace = {}, .credential = m_tokens.token(ref.host).toUtf8()};
    const auto commit = co_await branchHead(ref, source, token);
    if (!commit)
        co_return std::unexpected(commit.error());
    const auto id = commit->value(u"id").toString();
    if (!validCommit(id))
        co_return std::unexpected(Error::parse(u"Invalid GitLab commit for %1@%2"_s.arg(ref.projectId, ref.branch)));
    const auto shortId = id.left(8);
    const auto config = co_await fetchBranchConfig(ref, source, id, token);
    if (!config)
        co_return std::unexpected(config.error());
    ReleaseInfo rel;
    rel.version = u"dev "_s + shortId;
    rel.publishedAt = QDateTime::fromString(commit->value(u"created_at").toString(), Qt::ISODate);
    rel.changelog = commit->value(u"title").toString();
    auto &plan = rel.deployment.emplace();
    plan.revision = id;
    plan.manifest = config->manifest;
    plan.dependencies = config->dependencies;
    QString url = repository(ref) + u"archive.zip?sha="_s + id;
    if (!config->path.isEmpty())
        url += u"&path="_s + enc(config->path);
    rel.assets.append({.name = ref.branch + u'-' + shortId + u".zip"_s, .url = QUrl(url)});
    co_return rel;
}

QCoro::Task<Result<GitLabProvider::BranchConfig>> GitLabProvider::fetchBranchConfig(
    SourceRef ref, BrowseSource source, QString commitId, std::stop_token token)
{
    BranchConfig config;
    config.path = ref.pathFilter;
    const QUrl url(repository(ref) + u"files/.aam.json/raw?ref="_s + commitId);
    const auto response = co_await m_http.get(browseRequest(url, source), token);
    if (!response)
        co_return std::unexpected(response.error());
    if (response->ok()) {
        auto parsed = DeploymentManifest::parse(response->body);
        if (!parsed)
            co_return std::unexpected(parsed.error());
        if (!config.path.isEmpty() && config.path != parsed->addonDir)
            co_return std::unexpected(Error::parse(u"Selected path conflicts with .aam.json"_s));
        config.path = parsed->addonDir == u"." ? QString() : parsed->addonDir;
        const auto dependencies = co_await fetchDependencyArchives(ref, source, parsed->dependencies, token);
        if (!dependencies)
            co_return std::unexpected(dependencies.error());
        config.dependencies = *dependencies;
        config.manifest = std::move(*parsed);
    } else if (response->status != 404) {
        co_return std::unexpected(mapHttpError(*response, u".aam.json"_s, ref.host));
    } else if (requiresAssembly(ref)) {
        co_return std::unexpected(Error::parse(u"ModernDamageMeter requires .aam.json in the selected branch"_s));
    }
    for (const auto &project : ref.dependencyBranches.keys())
        if (!config.dependencies.contains(project))
            co_return std::unexpected(Error::parse(u"Dependency changed. Select branch again: "_s + project));
    co_return config;
}

QCoro::Task<Result<QMap<QString, DependencyArchive>>> GitLabProvider::fetchDependencyArchives(
    SourceRef ref, BrowseSource source, QList<Dependency> dependencies, std::stop_token token)
{
    QMap<QString, DependencyArchive> archives;
    for (const auto &dep : std::as_const(dependencies)) {
        auto project = ref;
        project.projectId = dep.project;
        project.branch = ref.dependencyBranches.value(dep.project);
        auto revision = dep.commit;
        if (!project.branch.isEmpty()) {
            const auto resolved = co_await branchHead(project, source, token);
            if (!resolved)
                co_return std::unexpected(resolved.error());
            revision = resolved->value(u"id").toString();
            if (!validCommit(revision))
                co_return std::unexpected(Error::parse(u"Invalid GitLab dependency commit for %1@%2"_s
                                                           .arg(dep.project, project.branch)));
        }
        archives.insert(dep.project,
            DependencyArchive{.revision = revision,
                              .archive = QUrl(repository(project) + u"archive.zip?sha="_s + revision),});
    }
    co_return archives;
}

HttpRequest GitLabProvider::browseRequest(QUrl url, const BrowseSource &source)
{
    HttpRequest req;
    req.url = std::move(url);
    req.maxResponseBytes = kMaxBrowseResponseBytes;
    if (isHttpsOn(req.url, source.host) && !source.credential.isEmpty())
        req.setCredential("PRIVATE-TOKEN", source.credential);
    return req;
}

QCoro::Task<Result<std::vector<AddonInfo>>> GitLabProvider::search(QString query, std::stop_token token)
{
    auto result = co_await searchCatalog(std::move(query), token);
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (result.offers.empty() && !result.warnings.isEmpty())
        co_return std::unexpected(result.warnings.first());
    co_return std::move(result.offers);
}

QCoro::Task<CatalogResult> GitLabProvider::searchCatalog(QString query, std::stop_token token)
{
    CatalogResult result;
    if (m_browseHost.isEmpty() || m_browseNamespace.isEmpty())
        co_return result; // browse not configured
    // Every page and probe belongs to the identity that started this search.
    const BrowseSource source{
        .host = m_browseHost,
        .nameSpace = m_browseNamespace,
        .credential = m_tokens.token(m_browseHost).toUtf8(),
    };

    // List the namespace's projects — a namespace is either a user or a group.
    const auto listProjects = [&source](QLatin1StringView kind, int page) {
        const QUrl url(QStringLiteral("%1/%2/%3/projects?per_page=%4&order_by=name&sort=asc&page=%5")
                           .arg(apiBase(source.host), kind, enc(source.nameSpace),
                                QString::number(kProjectPageSize), QString::number(page)));
        return browseRequest(url, source);
    };
    using namespace Qt::StringLiterals;
    QLatin1StringView kind = "users"_L1;
    int page = 1;
    auto response = co_await m_http.get(listProjects(kind, page), token);
    if (response && response->status == 404) {
        kind = "groups"_L1;
        response = co_await m_http.get(listProjects(kind, page), token);
    }
    const QString needle = query.trimmed();
    while (response && response->ok() && !token.stop_requested()) {
        const auto doc = QJsonDocument::fromJson(response->body);
        if (!doc.isArray() || doc.array().size() > kProjectPageSize) {
            result.warnings.append(Error::parse(QStringLiteral("Invalid GitLab project list")));
            break;
        }
        const auto projects = doc.array();
        auto batch = co_await probeProjects(projectsToProbe(projects, source, needle), token);
        result.offers.append_range(batch.offers | std::views::as_rvalue);
        result.warnings.append(std::move(batch.warnings));

        if (token.stop_requested() || !hasNextProjectPage(*response, page, projects.size()))
            break;
        response = co_await m_http.get(listProjects(kind, ++page), token);
    }
    if (!token.stop_requested()) {
        if (!response)
            result.warnings.append(response.error());
        else if (!response->ok())
            result.warnings.append(mapHttpError(*response, QStringLiteral("GitLab browse"), source.host));
    }
    co_return result;
}

std::vector<GitLabProvider::ProjectProbe> GitLabProvider::projectsToProbe(const QJsonArray &projects,
    const BrowseSource &source, const QString &query)
{
    const QString selfPath = source.nameSpace + QStringLiteral("/allods-addon-manager");
    std::vector<ProjectProbe> candidates;
    for (const auto &pv : projects) {
        const QJsonObject p = pv.toObject();
        ProjectProbe project;
        project.source = source;
        project.id = p.value(QStringLiteral("id")).toInteger();
        project.path = p.value(QStringLiteral("path_with_namespace")).toString();
        project.name = p.value(QStringLiteral("name")).toString();
        if (project.id <= 0 || project.path.isEmpty())
            continue; // not a project record we can address
        if (project.path.compare(selfPath, Qt::CaseInsensitive) == 0)
            continue; // never list the manager itself as an addon
        // Pre-filter by the query BEFORE probing, so a filtered browse only hits
        // the matching projects.
        if (!query.isEmpty() && !project.name.contains(query, Qt::CaseInsensitive))
            continue;
        project.description = p.value(QStringLiteral("description")).toString();
        project.defaultBranch = p.value(QStringLiteral("default_branch")).toString();
        project.evidence = hasAddonTopic(p) ? AddonEvidence::TopicTagged : AddonEvidence::NeedsManifest;
        candidates.push_back(std::move(project));
    }
    return candidates;
}

QCoro::Task<CatalogResult> GitLabProvider::probeProjects(std::vector<ProjectProbe> projects, std::stop_token token)
{
    constexpr int kParallelProbes = 4;
    CatalogResult result;
    for (const auto batch : projects | std::views::chunk(kParallelProbes)) {
        if (token.stop_requested())
            break;
        std::vector<QCoro::Task<ProbeResult>> probes;
        for (auto &project : batch)
            probes.push_back(probeAddon(std::move(project), token));
        for (auto &probe : probes) {
            auto addon = co_await probe;
            if (!addon) {
                if (!token.stop_requested())
                    result.warnings.append(std::move(addon).error());
            } else if (*addon) {
                result.offers.push_back(std::move(**addon));
            }
        }
    }
    co_return result;
}

QCoro::Task<GitLabProvider::ProbeResult> GitLabProvider::probeAddon(ProjectProbe project, std::stop_token token)
{
    // What makes a project an addon is an AddonDesc.(UIAddon).xdb manifest in the
    // repo — NOT merely having a GitLab release (non-addon tools cut releases too).
    // Gate on the manifest (or the explicit topic) first; only then resolve the
    // version + install mode.
    if (project.evidence == AddonEvidence::NeedsManifest) {
        if (project.defaultBranch.isEmpty())
            co_return std::nullopt; // empty repo — nothing to probe/install
        const auto manifest = co_await hasAddonManifest(project.source, project.id, project.defaultBranch, token);
        if (!manifest)
            co_return std::unexpected(manifest.error());
        if (!*manifest)
            co_return std::nullopt;
    }

    SourceRef ref;
    ref.type = SourceType::GitLab;
    ref.host = project.source.host;
    ref.projectId = project.path;

    // A release means a clean asset install; otherwise install the branch archive.
    QString version;
    const QUrl url(QStringLiteral("%1/projects/%2/releases/permalink/latest")
                       .arg(apiBase(project.source.host), QString::number(project.id)));
    const auto relRes = co_await m_http.get(browseRequest(url, project.source), token);
    constexpr int kNoSuchRelease = 404;
    if (!relRes)
        co_return std::unexpected(relRes.error());
    if (relRes->ok()) {
        // A 200 that is not a release object (HTML sign-in page, empty tag_name)
        // tells us nothing about the version — do not guess a mode.
        const QJsonDocument doc = QJsonDocument::fromJson(relRes->body);
        const auto tag = doc.isObject() ? doc.object().value(QStringLiteral("tag_name")) : QJsonValue();
        if (!doc.isObject() || !tag.isString() || tag.toString().isEmpty())
            co_return std::unexpected(Error::parse(QStringLiteral("Invalid GitLab release for %1").arg(project.path)));
        version = tag.toString();
    } else if (relRes->status == kNoSuchRelease) {
        if (project.defaultBranch.isEmpty())
            co_return std::nullopt; // no release and no default branch to fall back to
        ref.branch = project.defaultBranch; // no release → install the default-branch archive
    } else {
        co_return std::unexpected(mapHttpError(*relRes, project.path, project.source.host));
    }

    AddonInfo a;
    a.name = std::move(project.name);
    a.author = std::move(project.source.nameSpace);
    a.description = std::move(project.description);
    a.latestVersion = std::move(version);
    a.sourceRef = std::move(ref);
    co_return a;
}

QCoro::Task<Result<bool>> GitLabProvider::hasAddonManifest(BrowseSource source, qint64 id, QString branch, std::stop_token token)
{
    // Look for an AddonDesc.(UIAddon).xdb manifest at the shallow, high-yield spots
    // addons actually use: the repo root, or under a conventional source directory
    // (src/<AddonName>/…, or probe/<Harness>/… for library test harnesses). We do
    // NOT scan the whole recursive tree — repos with a large docs corpus (e.g.
    // ModernUI's API dump) would make a browse crawl thousands of blobs; the topic
    // escape hatch covers any addon whose layout hides the manifest from this probe.
    enum class TreeDepth { Shallow, Recursive };
    struct Probe {
        QLatin1StringView path; // empty → root
        TreeDepth depth = TreeDepth::Shallow;
    };
    static constexpr std::array kProbes = {
        Probe{.path = QLatin1StringView(""), .depth = TreeDepth::Shallow},        // manifest committed at the top level
        Probe{.path = QLatin1StringView("src"), .depth = TreeDepth::Recursive},   // src/<AddonName>/AddonDesc.(UIAddon).xdb
        Probe{.path = QLatin1StringView("probe"), .depth = TreeDepth::Recursive}, // probe/<Harness>/AddonDesc.(UIAddon).xdb
    };
    constexpr int kMaxPages = 5; // a source subtree is small; this is only a backstop
    constexpr int kPageSize = 100;

    for (const auto &pr : kProbes) {
        for (int page = 1; page <= kMaxPages && !token.stop_requested(); ++page) {
            // One multi-argument arg(): the encoded branch contains '%' followed
            // by digits ("%2F"), which a chained .arg() takes for a place marker.
            QString url = QStringLiteral("%1/projects/%2/repository/tree?ref=%3&per_page=%4&page=%5")
                              .arg(apiBase(source.host), QString::number(id), enc(branch),
                                   QString::number(kPageSize), QString::number(page));
            if (pr.depth == TreeDepth::Recursive)
                url += QStringLiteral("&recursive=true");
            if (!pr.path.isEmpty())
                url += QStringLiteral("&path=") + pr.path;
            const auto res = co_await m_http.get(browseRequest(QUrl(url), source), token);
            const auto arr = treePage(res, id, source.host);
            if (!arr)
                co_return std::unexpected(arr.error());
            for (const auto &ev : *arr | std::views::take(kPageSize)) {
                if (addonMarker(ev.toObject(), pr.path))
                    co_return true;
            }
            if (arr->size() != kPageSize)
                break;
        }
    }
    co_return false;
}

HttpRequest GitLabProvider::buildDownload(const SourceRef &ref, const AssetInfo &asset) const
{
    HttpRequest req;
    req.url = asset.url;
    applyAuth(req, ref.host);
    return req;
}

} // namespace aam

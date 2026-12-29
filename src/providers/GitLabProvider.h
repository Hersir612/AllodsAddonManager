// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ISourceProvider.h"
#include "providers/Catalog.h"

#include <QList>
#include <QMap>

#include <optional>

class QJsonArray;

namespace aam {

class TokenStore;

// Resolves addons from GitLab — works for gitlab.com and self-hosted instances
// (e.g. the private gitlab.timurlyashev.su). Two SourceRef variants:
//   * release mode (default): /releases/permalink/latest + assets.links
//   * branch mode (ref.branch set): latest commit + archive.zip?sha=&path=
//     (mirrors the dev-install.ps1 workflow).
// Accepts gitlab.com / self-hosted URLs and a compact "gitlab:host/idOrPath
// [@branch[:pathFilter]]" form. Auth via per-host PRIVATE-TOKEN.
class GitLabProvider : public ISourceProvider {
public:
    GitLabProvider(IHttpClient &http, TokenStore &tokens)
        : m_http(http), m_tokens(tokens) {}

    [[nodiscard]] SourceType type() const override { return SourceType::GitLab; }

    struct Branch {
        QString name;
        QString commit;
        QString title;
        bool primary = false;
    };
    [[nodiscard]] QCoro::Task<Result<QList<Branch>>> branches(SourceRef ref, std::stop_token token);

    // Configure which host + namespace search() browses (e.g. "gitlab.timurlyashev.su",
    // "ltr"). Empty namespace disables GitLab browse (search returns empty).
    void setBrowseSource(QString host, QString namespacePath)
    {
        m_browseHost = std::move(host);
        m_browseNamespace = std::move(namespacePath);
    }
    [[nodiscard]] const QString &browseHost() const noexcept { return m_browseHost; }
    [[nodiscard]] const QString &browseNamespace() const noexcept { return m_browseNamespace; }

    [[nodiscard]] bool canHandle(const QString &input) const override;
    [[nodiscard]] Result<SourceRef> parseRef(const QString &input) const override;
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchLatest(SourceRef ref, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<std::vector<AddonInfo>>> search(QString query, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<CatalogResult> searchCatalog(QString query, std::stop_token token);
    [[nodiscard]] HttpRequest buildDownload(const SourceRef &ref, const AssetInfo &asset) const override;

private:
    struct BrowseSource {
        QString host;
        QString nameSpace;
        QByteArray credential;
    };

    // How a project was recognised as an addon before it is probed.
    enum class AddonEvidence {
        TopicTagged,  // carries the allods-addon topic: taken as an addon as is
        NeedsManifest, // must show an AddonDesc.(UIAddon).xdb in its default branch
    };

    // One namespace project to probe. A value type: probes run concurrently and
    // each keeps its own copy in its coroutine frame — including the host and
    // namespace, so a setBrowseSource() while a browse is in flight cannot send
    // one host's token to another host's URL.
    struct ProjectProbe {
        BrowseSource source;
        qint64 id = 0;     // numeric project id
        QString path;      // path_with_namespace
        QString name;
        QString description;
        QString defaultBranch;
        AddonEvidence evidence = AddonEvidence::NeedsManifest;
    };

    [[nodiscard]] QCoro::Task<Result<QJsonObject>> branchHead(SourceRef project, BrowseSource source, std::stop_token token);
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchBranch(SourceRef ref, std::stop_token token);
    struct BranchConfig {
        QString path;
        std::optional<DeploymentManifest> manifest;
        QMap<QString, DependencyArchive> dependencies;
    };
    [[nodiscard]] QCoro::Task<Result<BranchConfig>> fetchBranchConfig(SourceRef ref, BrowseSource source,
                                                                     QString commitId, std::stop_token token);
    [[nodiscard]] QCoro::Task<Result<QMap<QString, DependencyArchive>>>
        fetchDependencyArchives(SourceRef ref, BrowseSource source, QList<Dependency> dependencies, std::stop_token token);
    [[nodiscard]] static HttpRequest browseRequest(QUrl url, const BrowseSource &source);
    [[nodiscard]] static std::vector<ProjectProbe> projectsToProbe(const QJsonArray &projects,
        const BrowseSource &source, const QString &query);
    [[nodiscard]] QCoro::Task<CatalogResult> probeProjects(std::vector<ProjectProbe> projects, std::stop_token token);
    // Probe one namespace project: is it an addon, and at what version? Returns an
    // AddonInfo, nullopt for a non-addon, or a diagnostic for a failed probe.
    using ProbeResult = Result<std::optional<AddonInfo>>;
    [[nodiscard]] QCoro::Task<ProbeResult> probeAddon(ProjectProbe project, std::stop_token token);
    // Addon test: does `branch` carry an AddonDesc.(UIAddon).xdb manifest at the
    // root or under a conventional source dir (src/, probe/)? A GitLab release
    // alone doesn't make a project an addon — non-addon repos cut releases too.
    [[nodiscard]] QCoro::Task<Result<bool>> hasAddonManifest(BrowseSource source, qint64 id, QString branch, std::stop_token token);
    void applyAuth(HttpRequest &req, const QString &host) const;

    IHttpClient &m_http;
    TokenStore &m_tokens;
    QString m_browseHost;
    QString m_browseNamespace;
};

} // namespace aam

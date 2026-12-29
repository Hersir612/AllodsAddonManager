// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Deployment.h"

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

namespace aam {

enum class TextEncoding { Utf8, Cp1251 };

enum class SourceType { Unknown, GitHub, GitLab, Alloder };

// Anti-corruption bound on stored branch names (branch and dependencyBranches),
// well above real Git ref names so legitimate long names round-trip unchanged.
inline constexpr qsizetype kMaxBranchNameLength = 4096;

QString sourceTypeName(SourceType t);          // "GitHub" / "GitLab" / "alloder.ru"
SourceType sourceTypeFromString(const QString &s);

// Identifies where an addon comes from. One struct covers all three sources;
// only the fields relevant to `type` are populated. Serialised to JSON for the
// provenance database. The manifest never records this — we do.
struct SourceRef {
    SourceType type = SourceType::Unknown;
    QString host;         // github.com / gitlab.timurlyashev.su / alloder.ru
    QString owner;        // GitHub owner
    QString repo;         // GitHub repo
    QString projectId;    // GitLab numeric id or decoded path ("group/sub/repo")
    QString addonId;      // alloder numeric id
    QString branch;       // GitLab branch-archive mode (empty => release mode)
    QString pathFilter;   // GitLab branch-archive subpath (e.g. src/ModernUI)
    QMap<QString, QString> dependencyBranches;
    QString assetPattern; // optional wildcard to select a release asset

    [[nodiscard]] friend bool operator==(const SourceRef &, const SourceRef &) = default;

    [[nodiscard]] bool isValid() const { return type != SourceType::Unknown; }
    [[nodiscard]] QString displayId() const; // "owner/repo", "host#id[:branch]", "alloder#id"
    [[nodiscard]] QJsonObject toJson() const;
    // The stored JSON is untrusted: a malformed source (bad types, an unsafe
    // dependencyBranches map) means the row cannot be trusted either.
    [[nodiscard]] static Result<SourceRef> fromJson(const QJsonObject &o);
};

// A single downloadable file attached to a release.
struct AssetInfo {
    QString name;
    QUrl url;
    qint64 size = 0;
};

enum class LicenseState { Known, Pending };

struct AlloderNotice {
    QString title;
    QString author;
    QString license;
    QString addonId{};
    QString revision{};
    QString version{};
    LicenseState licenseState = LicenseState::Known;
};

// The latest (or a specific) release of an addon at its source.
struct ReleaseInfo {
    QString version;
    QList<AssetInfo> assets;
    QDateTime publishedAt;
    QString changelog;

    bool prerelease = false;

    std::optional<DeploymentPlan> deployment;
    std::optional<AlloderNotice> alloder = std::nullopt;

    // A user-specified wildcard takes precedence over the encoding preference.
    [[nodiscard]] std::optional<AssetInfo> pickArchive(const QString &pattern = {},
                                                       TextEncoding encoding = TextEncoding::Utf8) const;
};

// A user-confirmed install decision: the source to install and the release
// preview the user saw when confirming it.
struct InstallChoice {
    SourceRef ref;
    ReleaseInfo preview;
};

enum class VersionOrigin { Current, BuiltIn, StaleCache };

// A catalog entry returned by a provider's search()/browse.
struct AddonInfo {
    QString name;
    QString author;
    QString description; // full body (alloder = HTML)
    QString previewBody; // short plain summary (alloder preview_body); falls back to description
    QStringList tags;
    QString latestVersion;
    QString license{};
    QString alloderRevision{};
    LicenseState licenseState = LicenseState::Known;
    QString fileName;       // release file name (e.g. alloder's "Universe_Meter_9_<hash>.pak")
    QString gameVersion;    // Allods patch the addon targets (e.g. "v13.0")
    QDateTime updatedAt;
    QDateTime createdAt;
    int downloads = 0; // all-time
    int downloadsToday = 0;
    int downloadsWeek = 0;
    int downloadsMonth = 0;
    QUrl iconUrl;
    SourceRef sourceRef;
    bool prerelease = false;
    VersionOrigin versionOrigin = VersionOrigin::Current;
};

// Extra, on-demand catalog data fetched when a row is selected (one detail call).
// Empty for providers that don't expose it.
struct CatalogDetails {
    struct Version {
        QString version;
        QString gameVersion;
        QDateTime publishedAt;
        QUrl fileUrl;
    };
    AlloderNotice alloder{};
    QString latestVersion{};
    QList<QUrl> screenshots;  // full-size image URLs
    QList<Version> versions;  // newest first
};

// An addon discovered on disk, reconciled against the provenance DB.
struct InstalledAddon {
    QString name;            // from manifest (fallback: folder name)
    QString folderName;
    QString path;
    QString manifestVersion; // <version> in AddonDesc — author-controlled, weak
    QString author;
    SourceRef sourceRef;     // from DB; Unknown if unmanaged
    QString trackedVersion;  // version we recorded at install time (DB)
    QString revision;        // commit SHA or Alloder file identity
    Revisions revisions;     // dependency project -> commit SHA (branch installs only)
    bool managed = false;    // present in provenance DB

    [[nodiscard]] const QString &version() const noexcept
    {
        return trackedVersion.isEmpty() ? manifestVersion : trackedVersion;
    }
};

} // namespace aam

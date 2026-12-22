// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"

#include <QByteArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>
#include <stop_token>

namespace aam {

// Shared cap for a manifest's dependency list and the dependency maps stored
// per addon (source refs, provenance database): more dependencies than this
// means a broken manifest, not a bigger addon.
inline constexpr qsizetype kMaxDependencies = 8;

// One dependency at an exact revision: the commit SHA and the archive URL of
// exactly that revision (never a floating branch archive).
struct DependencyArchive {
    QString revision; // full commit SHA (40/64 hex)
    QUrl archive;     // https archive URL of exactly that revision
};

// Dependency project -> commit SHA. The empty key is never used; the addon's
// own commit lives in DeploymentPlan::revision / InstalledAddon::revision.
using Revisions = QMap<QString, QString>;

// Serialises a string map for a JSON object field. Keys are validated by the
// reader, not here — this writes what the program holds.
[[nodiscard]] QJsonObject toObject(const QMap<QString, QString> &values);

// Reads a JSON object of non-empty string values with non-empty keys from an
// optional field: undefined -> empty map; anything but an object, more than
// maxEntries entries, an empty key, a non-string value or an empty value ->
// Error::parse (JSON false/0/{} must never silently become an empty string).
[[nodiscard]] Result<QMap<QString, QString>> readStringMap(const QJsonValue &value, qsizetype maxEntries);

[[nodiscard]] bool validCommit(const QString &id);

struct Dependency {
    QString project;
    QString commit;
    QString destination;
    QStringList files;
};

struct DeploymentManifest {
    QString name;
    QString addonDir;
    QStringList include;
    QStringList exclude;
    QList<Dependency> dependencies;
    QMap<QString, QByteArray> generate;
    bool stampManifest = false;
    QMap<QString, QString> assignments;

    [[nodiscard]] static Result<DeploymentManifest> parse(const QByteArray &json);
    [[nodiscard]] bool includes(const QString &path) const;
};

struct DeploymentPlan {
    std::optional<DeploymentManifest> manifest;
    QString revision; // main addon commit SHA
    QMap<QString, DependencyArchive> dependencies; // project -> {revision, archive}

    [[nodiscard]] static const DeploymentManifest *filter(const std::optional<DeploymentPlan> &plan)
    {
        return plan && plan->manifest ? &*plan->manifest : nullptr;
    }
};

struct BranchStage {
    QString directory;
    QString name;
    QString version;
    QMap<QString, QString> downloads;
    std::stop_token token;
};

[[nodiscard]] Result<void> finishBranch(const DeploymentPlan &plan, const BranchStage &stage);

} // namespace aam

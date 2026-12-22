// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/FolderName.h"

#include <QString>

#include <expected>
#include <functional>
#include <vector>

namespace aam {
struct DeploymentManifest;

// One installable addon located inside a download archive.
struct AddonRoot {
    QString archivePrefix;   // path prefix inside the archive (may be empty)
    FolderName name;         // validated manifest <Name> (fallback: last path segment)
    QString manifestVersion; // <version> read from the in-archive manifest
    int entryCount = 0;      // file entries under the prefix (for progress %)
    // False when the manifest has no <Name> and the name was guessed from the
    // archive's wrapper folder: that fallback is not an addon identity, and a
    // branch install must refuse to deploy under it.
    bool hasExplicitName = true;
};

// ZIP/.pak handling via libarchive. The invariant: an addon is wherever an
// AddonDesc.(UIAddon).xdb manifest lives; its parent directory is deployed as
// <Addons>/<Name>. This absorbs the per-source layout differences
// (alloder: Mods/Addons/<N>/…, GitLab: <N>/…, GitHub: <repo>-<sha>/…/<N>/…)
// and supports multi-addon bundles.
namespace ArchiveService {

[[nodiscard]] Result<std::vector<AddonRoot>>
inspect(const QString &archivePath, const DeploymentManifest *filter = nullptr);

// Extract the subtree under root.archivePrefix into destDir (prefix stripped,
// so destDir becomes the addon folder). progress(filesWritten) is called per
// file; returning false aborts extraction (→ Error::cancelled).
[[nodiscard]] Result<void> extractSubtree(
    const QString &archivePath, const AddonRoot &root, const QString &destDir,
    const std::function<bool(qint64)> &progress = {}, const DeploymentManifest *filter = nullptr);

} // namespace ArchiveService

} // namespace aam

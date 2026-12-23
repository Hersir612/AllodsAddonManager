// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/CatalogRows.h"

#include "core/AddonMatch.h"
#include "core/Version.h"
#include "providers/Catalog.h"

#include <QHash>

#include <algorithm>
#include <utility>

namespace aam {

namespace {

[[nodiscard]] AddonRow rowFor(const AddonInfo &info)
{
    AddonRow r;
    r.catalog = true;
    r.name = info.name;
    r.author = info.author;
    r.description = info.description;
    r.previewBody = info.previewBody;
    r.gameVersion = info.gameVersion;
    r.metadataSource = info.sourceRef;
    r.updatedAt = info.updatedAt;
    r.createdAt = info.createdAt;
    r.downloadsMonth = info.downloadsMonth;
    r.tags = info.tags;
    r.downloads = info.downloads;
    r.phase = RowPhase::NotInstalled;
    return r;
}

void bindInstalledSource(AddonRow &row, const AddonRow &installed)
{
    if (!installed.missing) {
        row.installedVersion = installed.installedVersion;
        row.installedRevision = installed.installedRevision;
        row.installedRevisions = installed.installedRevisions;
        row.phase = RowPhase::UpToDate;
    }
    // Reinstall honours the recorded source even if its namespace is
    // no longer browsed. Switching to another offer is an explicit choice.
    if (installed.sources.isEmpty())
        return;
    const auto &tracked = installed.sources.all().constFirst();
    if (!row.sources.contains(tracked.ref))
        row.sources.add(tracked);
    row.sources.activate(tracked.ref);
}

} // namespace

QList<AddonRow> buildCatalogRows(const std::vector<AddonInfo> &offers, const QList<AddonRow> &installed,
                                   const QStringList &authors)
{
    QHash<QString, const AddonRow *> installedByName;
    for (const AddonRow &have : installed)
        if (have.managed || have.ambiguous)
            installedByName.insert(AddonMatch::normalizeName(have.name), &have);

    QList<AddonRow> rows;
    for (const auto &group : groupOffers(offers, authors)) {
        const auto alloder = std::ranges::find_if(group.sources, [](const auto &info) {
            return info.sourceRef.type == SourceType::Alloder;
        });
        AddonRow row = rowFor(alloder == group.sources.end() ? group.sources.front() : *alloder);
        row.name = group.name;
        const AddonRow *installedRow = nullptr;
        for (const auto &info : group.sources) {
            row.sources.add({.ref = info.sourceRef, .version = info.latestVersion, .prerelease = info.prerelease,
                             .versionOrigin = info.versionOrigin,});
            if (row.description.isEmpty())
                row.description = info.description;
            if (!installedRow)
                installedRow = installedByName.value(AddonMatch::normalizeName(info.name));
        }
        if (installedRow && installedRow->ambiguous)
            row.ambiguous = true;
        else if (installedRow)
            bindInstalledSource(row, *installedRow);
        const auto *active = row.sources.active();
        if (!active)
            continue; // a group with no usable source cannot be installed
        row.latestVersion = active->version;
        if (row.phase == RowPhase::UpToDate && row.updateAvailable()) {
            row.hasUpdate = true;
            row.phase = RowPhase::UpdateAvailable;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

} // namespace aam

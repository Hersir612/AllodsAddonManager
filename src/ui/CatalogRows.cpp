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

using InstalledIndex = QHash<QString, const AddonRow *>;

struct InstalledAddons {
    InstalledIndex tracked;
    InstalledIndex manual;
};

[[nodiscard]] InstalledAddons indexInstalled(const QList<AddonRow> &installed)
{
    InstalledAddons index;
    for (const AddonRow &have : installed) {
        if (have.managed || have.ambiguous) {
            index.tracked.insert(AddonMatch::normalizeName(have.name), &have);
            continue;
        }
        // Only unique manual installations with a version and author can
        // identify themselves before the first update check.
        if (have.missing || have.author.isEmpty() || have.installedVersion.isEmpty()
            || (!have.sources.isEmpty() && !have.sources.active()))
            continue;
        const QString key = have.name.toCaseFolded();
        index.manual.insert(key, index.manual.contains(key) ? nullptr : &have);
    }
    return index;
}

[[nodiscard]] const AddonRow *matchManualInstall(const InstalledIndex &manual, const RowSource *source,
                                                 const QStringList &authors)
{
    if (!source || source->ref.type != SourceType::GitHub)
        return nullptr;
    const auto &active = source->ref;
    const auto *candidate = manual.value(active.repo.toCaseFolded());
    if (!candidate || candidate->author.compare(active.owner, Qt::CaseInsensitive) != 0
        || !authors.contains(active.owner, Qt::CaseInsensitive))
        return nullptr;
    if (!candidate->sources.isEmpty() && !sameCatalogSource(candidate->source(), active))
        return nullptr;
    return candidate;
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
    if (!installed.managed || installed.sources.isEmpty())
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
    const auto index = indexInstalled(installed);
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
                installedRow = index.tracked.value(AddonMatch::normalizeName(info.name));
        }
        if (!installedRow)
            installedRow = matchManualInstall(index.manual, row.sources.active(), authors);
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

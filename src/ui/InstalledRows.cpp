// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/InstalledRows.h"

#include "application/InventoryService.h"
#include "core/Defaults.h"

#include <QHash>

#include <algorithm>
#include <utility>

namespace aam {

namespace {

// Bring the remembered sources and check results of `was` into the fresh `row`.
void carryOver(AddonRow &row, const AddonRow &was)
{
    // The database is authoritative for the source an addon was installed from:
    // it is already in the list and stays first. Sources discovered since (an
    // alloder.ru match) follow, and each keeps the version last seen there.
    //
    // The picked source is kept only while the addon is still tracked from the
    // same place. If the database now names another source — the addon was
    // reinstalled from elsewhere — that install is the newer decision, and the
    // tracked source is the one in use.
    const auto &trackedNow = row.installed.sourceRef;
    const auto &trackedBefore = was.installed.sourceRef;
    for (const CatalogOffer &s : was.sources.all()) {
        // The DB-seeded source is the newer decision: a remembered source of
        // the same GitLab project (e.g. the release variant before a branch
        // switch changed the tracked ref) must not overwrite it in place.
        const auto sameProject = [&s](const CatalogOffer &listed) {
            return listed.ref.type == SourceType::GitLab && s.ref.type == SourceType::GitLab
                && listed.ref.projectId == s.ref.projectId
                && listed.ref.host.compare(s.ref.host, Qt::CaseInsensitive) == 0;
        };
        if (s.ref != trackedNow && std::ranges::any_of(row.sources.all(), sameProject))
            continue;
        row.sources.add(s);
    }
    if (!trackedNow.isValid() && !was.sources.active())
        row.sources.clearChoice();
    else if (!trackedNow.isValid() || trackedNow == trackedBefore)
        row.selection.sourceChosen = row.sources.activate(was.source()) && was.selection.sourceChosen;
    const CatalogOffer *active = row.sources.active();
    if (!active)
        return;
    row.update.latestVersion = active->version.isEmpty() && active->ref == was.source()
        ? was.update.latestVersion : active->version;

    if (row.update.latestVersion.isEmpty() || row.missing)
        return; // never checked: stays Idle
    row.update.hasUpdate = row.updateAvailable();
    row.operation.phase = row.update.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
}

} // namespace

QList<InstalledAddon> mirrorCandidates(const QList<InstalledAddon> &tracked)
{
    static const QHash<QString, QString> mirrors{
        {QStringLiteral("18"), QStringLiteral("ModernUI")},
        {QStringLiteral("23"), QStringLiteral("ModernBossMod")},
        {QStringLiteral("28"), QStringLiteral("ModernScrollingBattleText")},
        {QStringLiteral("30"), QStringLiteral("ModernDamageMeter")},
    };
    QList<InstalledAddon> changes;
    for (const auto &addon : tracked) {
        const auto &ref = addon.sourceRef;
        if (ref.type != SourceType::GitLab || ref.host.compare(Defaults::kGitLabBrowseHost, Qt::CaseInsensitive) != 0
            || !ref.branch.isEmpty() || !ref.pathFilter.isEmpty() || !ref.assetPattern.isEmpty()
            || !mirrors.contains(ref.projectId))
            continue;
        auto migrated = addon;
        migrated.sourceRef = {};
        migrated.sourceRef.type = SourceType::GitHub;
        migrated.sourceRef.host = Defaults::kGitHubHost;
        migrated.sourceRef.owner = QStringLiteral("Hersir612");
        migrated.sourceRef.repo = mirrors.value(ref.projectId);
        changes.append(migrated);
    }
    return changes;
}

QList<AddonRow> buildInstalledRows(const QList<InstalledAddon> &scanned,
                                   const QList<InstalledAddon> &tracked,
                                   const QList<AddonRow> &previous)
{
    QHash<QString, const AddonRow *> previousByName;
    previousByName.reserve(previous.size());
    for (const AddonRow &p : previous)
        previousByName.insert(p.installed.name, &p);

    QList<AddonRow> rows;
    rows.reserve(scanned.size() + tracked.size());

    const auto finish = [&](AddonRow row) {
        const auto *was = previousByName.value(row.installed.name);
        if (was && !was->ambiguous && was->installed.path == row.installed.path) {
            carryOver(row, *was);
            row.selection.selected = was->selection.selected && !row.missing;
            if ((was->operation.phase == RowPhase::Error || was->operation.phase == RowPhase::CheckError)
                && !row.missing && row.source() == was->source()
                && row.installed.sourceRef == was->installed.sourceRef
                && row.installed.version() == was->installed.version()
                && row.installed.revision == was->installed.revision
                && row.installed.revisions == was->installed.revisions) {
                row.operation.phase = was->operation.phase;
                row.operation.message = was->operation.message;
                row.update.hasUpdate = was->update.hasUpdate;
            }
        }
        rows.push_back(std::move(row));
    };

    for (const auto &item : InventoryService::merge(scanned, tracked)) {
        AddonRow row;
        row.installed = item;
        row.missing = item.path.isEmpty();
        row.operation.phase = row.missing ? RowPhase::Missing : RowPhase::Idle;
        if (item.sourceRef.isValid())
            row.sources.add({.ref = item.sourceRef, .version = QString(), .revision = item.revision});
        finish(std::move(row));
    }
    return rows;
}

} // namespace aam

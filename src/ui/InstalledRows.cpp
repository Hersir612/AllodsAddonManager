// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/InstalledRows.h"

#include "core/Version.h"
#include "core/Defaults.h"

#include <QHash>
#include <QSet>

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
    const SourceRef trackedNow = row.source();
    const SourceRef trackedBefore = was.sources.isEmpty() ? SourceRef() : was.sources.all().constFirst().ref;
    for (const RowSource &s : was.sources.all()) {
        // The DB-seeded source is the newer decision: a remembered source of
        // the same GitLab project (e.g. the release variant before a branch
        // switch changed the tracked ref) must not overwrite it in place.
        const auto sameProject = [&s](const RowSource &listed) {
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
        row.sourceChosen = row.sources.activate(was.source()) && was.sourceChosen;
    const RowSource *active = row.sources.active();
    if (!active)
        return;
    row.latestVersion = active->version.isEmpty() && active->ref == was.source() ? was.latestVersion
                                                                                : active->version;

    if (row.latestVersion.isEmpty() || row.missing)
        return; // never checked: stays Idle
    row.hasUpdate = row.updateAvailable();
    row.phase = row.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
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
    // One lookup table per input instead of a search per addon.
    QHash<QString, const InstalledAddon *> trackedByName;
    trackedByName.reserve(tracked.size());
    for (const InstalledAddon &t : tracked)
        trackedByName.insert(t.name, &t);
    QHash<QString, const AddonRow *> previousByName;
    previousByName.reserve(previous.size());
    for (const AddonRow &p : previous)
        previousByName.insert(p.name, &p);

    QList<AddonRow> rows;
    rows.reserve(scanned.size() + tracked.size());
    QSet<QString> onDisk;

    const auto finish = [&](AddonRow row) {
        if (const AddonRow *was = previousByName.value(row.name); was && !was->ambiguous && was->path == row.path) {
            carryOver(row, *was);
            row.selected = was->selected && !row.missing;
            if ((was->phase == RowPhase::Error || was->phase == RowPhase::CheckError)
                && row.source() == was->source() && !row.missing && row.installedVersion == was->installedVersion) {
                row.phase = was->phase;
                row.message = was->message;
                row.hasUpdate = was->hasUpdate;
            }
        }
        rows.push_back(std::move(row));
    };

    for (const InstalledAddon &s : scanned) {
        AddonRow r;
        r.name = s.name;
        r.author = s.author;
        r.path = s.path;
        r.installedVersion = s.manifestVersion;
        if (const InstalledAddon *t = trackedByName.value(s.name)) {
            r.managed = true;
            r.installedRevision = t->revision;
            r.installedRevisions = t->revisions;
            if (t->sourceRef.isValid())
                r.sources.add({.ref = t->sourceRef, .version = QString(), .revision = t->revision});
            if (!t->trackedVersion.isEmpty())
                r.installedVersion = t->trackedVersion;
        }
        r.phase = RowPhase::Idle;
        onDisk.insert(s.name);
        finish(std::move(r));
    }
    // Tracked addons whose folder has been deleted on disk → shown as missing.
    for (const InstalledAddon &t : tracked) {
        if (onDisk.contains(t.name))
            continue;
        AddonRow r;
        r.name = t.name;
        if (t.sourceRef.isValid())
            r.sources.add({.ref = t.sourceRef, .version = QString()});
        r.installedVersion = t.trackedVersion;
        r.managed = true;
        r.missing = true;
        r.phase = RowPhase::Missing;
        finish(std::move(r));
    }
    return rows;
}

} // namespace aam

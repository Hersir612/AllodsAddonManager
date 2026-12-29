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

[[nodiscard]] CatalogMetadata metadataFor(const QString &title, const AddonInfo &info)
{
    return CatalogMetadata{
        .name = title,
        .author = info.author,
        .description = info.description,
        .previewBody = info.previewBody,
        .gameVersion = info.gameVersion,
        .metadataSource = info.sourceRef,
        .updatedAt = info.updatedAt,
        .createdAt = info.createdAt,
        .tags = info.tags,
        .downloads = info.downloads,
        .downloadsMonth = info.downloadsMonth,
    };
}

using InstalledIndex = QHash<QString, const AddonRow *>;

struct InstalledAddons {
    InstalledIndex tracked;
    InstalledIndex alloder;
    InstalledIndex manual;
};

[[nodiscard]] InstalledAddons indexInstalled(const QList<AddonRow> &installed)
{
    InstalledAddons index;
    for (const AddonRow &have : installed) {
        if (have.installed.managed || have.ambiguous) {
            const auto key = AddonMatch::normalizeName(have.name());
            index.tracked.insert(key, index.tracked.contains(key) ? nullptr : &have);
            const auto &ref = have.installed.sourceRef;
            if (have.installed.managed && ref.type == SourceType::Alloder && !ref.addonId.isEmpty()) {
                const bool unique = !have.ambiguous && !index.alloder.contains(ref.addonId);
                index.alloder.insert(ref.addonId, unique ? &have : nullptr);
            }
            continue;
        }
        // Only unique manual installations with a version and author can
        // identify themselves before the first update check.
        if (have.missing || have.author().isEmpty() || have.installed.version().isEmpty()
            || (!have.sources.isEmpty() && !have.sources.active()))
            continue;
        const QString key = have.name().toCaseFolded();
        index.manual.insert(key, index.manual.contains(key) ? nullptr : &have);
    }
    return index;
}

[[nodiscard]] const AddonRow *matchManualInstall(const InstalledIndex &manual, const CatalogOffer *source,
                                                 const QStringList &authors)
{
    if (!source || source->ref.type != SourceType::GitHub)
        return nullptr;
    const auto &active = source->ref;
    const auto *candidate = manual.value(active.repo.toCaseFolded());
    if (!candidate || candidate->author().compare(active.owner, Qt::CaseInsensitive) != 0
        || !authors.contains(active.owner, Qt::CaseInsensitive))
        return nullptr;
    if (!candidate->sources.isEmpty() && !sameCatalogSource(candidate->source(), active))
        return nullptr;
    return candidate;
}

void matchTracked(const InstalledIndex &index, const QString &name, const AddonRow *&match, bool &ambiguous)
{
    const auto tracked = index.constFind(AddonMatch::normalizeName(name));
    if (tracked == index.cend())
        return;
    if (!*tracked || (match && match != *tracked))
        ambiguous = true;
    match = *tracked;
}

// A localized title need not resemble the manifest name. Use only a
// unique tracked ID, never pick one component from a multi-folder bundle.
[[nodiscard]] const AddonRow *matchAlloder(const InstalledIndex &index, const Offers &offers)
{
    const AddonRow *match = nullptr;
    for (const auto &info : offers) {
        if (info.sourceRef.type != SourceType::Alloder)
            continue;
        const auto found = index.constFind(info.sourceRef.addonId);
        if (found == index.cend())
            continue;
        if (!*found || match)
            return nullptr;
        match = *found;
    }
    return match;
}

CatalogOffer catalogOffer(const AddonInfo &info)
{
    CatalogOffer offer{
        .ref = info.sourceRef,
        .version = info.latestVersion,
        .prerelease = info.prerelease,
        .versionOrigin = info.versionOrigin,
        .revision = info.alloderRevision,
    };
    if (info.sourceRef.type == SourceType::Alloder) {
        offer.alloder = AlloderNotice{
            .title = info.name,
            .author = info.author,
            .license = info.license,
            .addonId = info.sourceRef.addonId,
            .revision = info.alloderRevision,
            .version = info.latestVersion,
            .licenseState = info.licenseState,
        };
    }
    return offer;
}

void bindInstalledSource(AddonRow &row, const AddonRow &have)
{
    if (!have.missing) {
        row.installed = have.installed;
        row.operation.phase = RowPhase::UpToDate;
    }
    // The chosen offer may differ from the installed source or even replace
    // its GitLab variant. Always recover the binding from the actual install.
    const auto &tracked = have.installed.sourceRef;
    if (!have.installed.managed || !tracked.isValid())
        return;
    if (!row.sources.contains(tracked)) {
        const auto &known = have.sources.all();
        const auto it = std::ranges::find(known, tracked, &CatalogOffer::ref);
        row.sources.add(it == known.end() ? CatalogOffer{.ref = tracked, .version = {}} : *it);
    }
    row.sources.activate(tracked);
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
        AddonRow row;
        const auto &summary = alloder == group.sources.end() ? group.sources.front() : *alloder;
        auto &metadata = row.catalog.emplace(metadataFor(group.name, summary));
        row.operation.phase = RowPhase::NotInstalled;
        const AddonRow *installedRow = nullptr;
        for (const auto &info : group.sources) {
            row.sources.add(catalogOffer(info));
            if (metadata.description.isEmpty())
                metadata.description = info.description;
            matchTracked(index.tracked, info.name, installedRow, row.ambiguous);
        }
        if (!installedRow)
            installedRow = matchManualInstall(index.manual, row.sources.active(), authors);
        if (!installedRow && !row.ambiguous)
            installedRow = matchAlloder(index.alloder, group.sources);
        if (row.ambiguous || (installedRow && installedRow->ambiguous))
            row.ambiguous = true;
        else if (installedRow)
            bindInstalledSource(row, *installedRow);
        const auto *active = row.sources.active();
        if (!active)
            continue; // a group with no usable source cannot be installed
        row.update.latestVersion = active->version;
        if (row.operation.phase == RowPhase::UpToDate && row.updateAvailable()) {
            row.update.hasUpdate = true;
            row.operation.phase = RowPhase::UpdateAvailable;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

} // namespace aam

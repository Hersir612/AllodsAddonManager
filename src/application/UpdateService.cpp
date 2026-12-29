// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/UpdateService.h"
#include "core/AlloderProtocol.h"

#include "core/AddonMatch.h"
#include "core/Version.h"
#include "providers/Catalog.h"
#include "providers/AlloderProvider.h"
#include "providers/ProviderRegistry.h"
#include "providers/GitHubProvider.h"

#include <QFileInfo>
#include <QMap>
#include <QSet>

#include <algorithm>
#include <iterator>
#include <map>
#include <numeric>
#include <ranges>

namespace aam {
bool SourceList::contains(const SourceRef &ref) const
{
    return std::ranges::contains(m_sources, ref, &CatalogOffer::ref);
}

const CatalogOffer *SourceList::active() const noexcept
{
    return m_active && !m_sources.isEmpty() ? &m_sources.at(*m_active) : nullptr;
}

const SourceRef &SourceList::activeRef() const noexcept
{
    static const SourceRef kNone;
    const CatalogOffer *source = active();
    return source ? source->ref : kNone;
}

namespace {
void retainAttribution(CatalogOffer &source, const CatalogOffer &known)
{
    if (source.ref.type == SourceType::Alloder && source.version == known.version && source.revision.isEmpty())
        source.revision = known.revision;
    if (source.ref.type == SourceType::Alloder && !source.alloder && known.alloder) {
        source.alloder = known.alloder;
        if (source.version != known.version || source.revision != known.revision) {
            source.alloder->license.clear();
            source.alloder->licenseState = LicenseState::Pending;
            source.alloder->version = source.version;
            source.alloder->revision = source.revision;
        }
    }
}
} // namespace

void SourceList::add(CatalogOffer source)
{
    if (!source.ref.isValid())
        return;
    const auto known = std::ranges::find(m_sources, source.ref, &CatalogOffer::ref);
    if (known != m_sources.end()) {
        if (!source.version.isEmpty()) {
            retainAttribution(source, *known);
            *known = std::move(source);
        }
        return;
    }
    if (source.ref.type == SourceType::GitLab) {
        // Release and branch variants of one GitLab project (same host and
        // projectId string — "18" and "group/meter" are different projects)
        // are one addon: keep a single entry and let the newest reference
        // replace the old one in place, so the active index stays valid.
        const auto sameProject = [&ref = source.ref](const CatalogOffer &listed) {
            return listed.ref.type == SourceType::GitLab && listed.ref.projectId == ref.projectId
                && listed.ref.host.compare(ref.host, Qt::CaseInsensitive) == 0;
        };
        const auto it = std::ranges::find_if(m_sources, sameProject);
        if (it != m_sources.end()) {
            const bool sameVariant = it->ref.branch == source.ref.branch
                && it->ref.pathFilter == source.ref.pathFilter;
            const QString version = sameVariant ? it->version : QString(); // empty new version = "unknown"
            *it = std::move(source);
            if (it->version.isEmpty())
                it->version = version;
            return;
        }
    }
    m_sources.push_back(std::move(source));
    if (m_sources.size() == 1)
        m_active = 0;
}

bool SourceList::activate(int index)
{
    if (index < 0 || index >= m_sources.size())
        return false;
    m_active = index;
    return true;
}

bool SourceList::activate(const SourceRef &ref)
{
    const auto it = std::ranges::find(m_sources, ref, &CatalogOffer::ref);
    return it != m_sources.end() && activate(std::saturating_cast<int>(it - m_sources.begin()));
}

void SourceList::setActiveVersion(const QString &version)
{
    if (m_active && !m_sources.isEmpty())
        (m_sources.begin() + *m_active)->version = version;
}

void SourceList::orderBy(std::function_ref<int(const CatalogOffer &)> rank)
{
    const SourceRef inUse = activeRef();
    std::ranges::stable_sort(m_sources, {}, rank);
    if (!activate(inUse))
        clearChoice();
}

bool SourceList::retainAuthors(const InstalledAddon &installed, const QStringList &authors)
{
    SourceList retained;
    for (const auto &source : std::as_const(m_sources)) {
        const bool bound = installed.managed
            && (installed.sourceRef.isValid() ? source.ref == installed.sourceRef : retained.isEmpty());
        if (bound || source.ref.type != SourceType::GitHub || authors.contains(source.ref.owner, Qt::CaseInsensitive))
            retained.add(source);
    }

    const bool same = retained.activate(activeRef());
    if (!same && !installed.managed && retained.size() > 1)
        retained.clearChoice();
    *this = std::move(retained);
    return same;
}

void SourceList::addMatches(const std::vector<AddonInfo> &matches, const std::vector<AddonInfo> &alternatives)
{
    // Do not turn the first of several equally likely repositories into an update target.
    const bool ambiguous = isEmpty() && (matches.size() > 1 || (matches.empty() && alternatives.size() > 1));
    for (const auto *offers : {&matches, &alternatives})
        for (const auto &offer : *offers)
            add({.ref = offer.sourceRef, .version = offer.latestVersion,
                 .prerelease = offer.prerelease, .versionOrigin = offer.versionOrigin,
                 .revision = offer.alloderRevision,});
    if (ambiguous)
        clearChoice();
}

bool UpdateStatus::available(const InstalledAddon &installed, const CatalogOffer *entry) const
{
    if (!entry)
        return isNewerVersion(installed.version(), latestVersion);
    // A resolved deployment has an authoritative dependency set, even when
    // empty. Offers without a plan carry no dependency information.
    if (entry->revisions && *entry->revisions != installed.revisions)
        return true;
    if (!entry->revision.isEmpty() && entry->revision != installed.revision) {
        if (entry->ref.type != SourceType::Alloder)
            return true;
        // A legacy installation has no known file identity. Never infer a
        // replacement by comparing unrelated providers or older versions.
        if (!installed.revision.isEmpty() && installed.sourceRef.type == SourceType::Alloder
            && entry->ref.addonId == installed.sourceRef.addonId && entry->version == installed.version())
            return true;
    }
    return isNewerVersion(installed.version(), latestVersion);
}

CatalogOffer UpdateService::checkedOffer(const SourceRef &source, const ReleaseInfo &release)
{
    CatalogOffer offer{.ref = source, .version = release.version, .prerelease = release.prerelease};
    if (release.alloder) {
        offer.revision = release.alloder->revision;
        if (!release.alloder->title.isEmpty())
            offer.alloder = release.alloder;
    }
    if (release.deployment) {
        offer.revision = release.deployment->revision;
        auto &revisions = offer.revisions.emplace();
        for (const auto &[project, dep] : release.deployment->dependencies.asKeyValueRange())
            revisions.insert(project, dep.revision);
    }
    return offer;
}

QCoro::Task<QStringList> UpdateService::discover(ProviderRegistry *registry, QList<InstalledAddon> pending,
                                                 std::stop_token token, OnMatches matches)
{
    QStringList warnings;
    if (pending.isEmpty() || token.stop_requested())
        co_return warnings;
    QSet<QString> names;
    for (const auto &row : std::as_const(pending)) {
        if (!row.managed) {
            names.insert(AddonMatch::normalizeName(row.name));
            names.insert(AddonMatch::normalizeName(QFileInfo(row.path).fileName()));
        }
    }
    auto alloder = registry->forType(SourceType::Alloder)->search({}, token);
    auto &github = registry->github();
    if (!names.isEmpty())
        warnings = warningMessages(co_await github.refresh(token, names));
    auto catalog = co_await alloder;
    if (token.stop_requested())
        co_return warnings;
    const AddonMatch::Index selected(github.catalog());
    const AddonMatch::Index other(catalog ? std::move(*catalog) : Offers{});
    for (const auto &row : std::as_const(pending)) {
        if (token.stop_requested())
            break;
        const auto folder = QFileInfo(row.path).fileName();
        matches(row, selected.candidates(row.name, folder, row.author), other.candidates(row.name, folder, row.author));
    }
    co_return warnings;
}

namespace {
using UpdateService::Target;

Result<ReleaseInfo> alloderRelease(const Result<AlloderVersions> &versions, const QString &id)
{
    if (!versions)
        return std::unexpected(versions.error());
    const auto found = versions->constFind(id);
    if (found == versions->constEnd())
        return std::unexpected(Error::notFound(QStringLiteral("Alloder addon not found")));
    ReleaseInfo latest;
    latest.version = found->version;
    auto &notice = latest.alloder.emplace();
    notice.addonId = id;
    notice.revision = found->revision;
    return latest;
}

QCoro::Task<void> checkAlloder(AlloderProvider *provider, std::vector<Target> items, std::stop_token token,
                               UpdateService::OnChecked *checked)
{
    // Check each Alloder ID once, including multiple installed folders from one package.
    std::map<QString, std::vector<Target>> groups;
    QStringList ids;
    for (const auto &item : items) {
        if (token.stop_requested())
            co_return;
        if (!AlloderProvider::validId(item.ref.addonId)) {
            (*checked)(item, std::unexpected(Error::parse(QStringLiteral("Invalid Alloder ID"))));
            continue;
        }
        auto &rows = groups.try_emplace(item.ref.addonId).first->second;
        if (rows.empty())
            ids.append(item.ref.addonId);
        rows.push_back(item);
    }
    constexpr qsizetype kIdsPerCheck = alloder::kIdsPerCheck;
    for (qsizetype offset = 0; offset < ids.size() && !token.stop_requested(); offset += kIdsPerCheck) {
        const auto batch = ids.mid(offset, kIdsPerCheck);
        const auto replies = co_await provider->versions(batch, token);
        // A 429 applies to the whole client. Report it for the remaining IDs
        // without issuing another request while the server is throttling us.
        const bool throttled = !replies && replies.error().kind == Error::Kind::RateLimited;
        const auto affected = throttled ? ids.mid(offset) : batch;
        for (const auto &id : affected) {
            const auto latest = alloderRelease(replies, id);
            for (const auto &row : groups.at(id)) {
                if (token.stop_requested())
                    co_return;
                (*checked)(row, latest);
            }
        }
        if (throttled)
            co_return;
    }
}
} // namespace

QCoro::Task<void> UpdateService::check(ProviderRegistry *registry, std::vector<Target> items,
                                      std::stop_token token, std::optional<std::chrono::steady_clock::time_point> since,
                                      OnChecked checked)
{
    const auto isAlloder = [](const auto &item) { return item.ref.type == SourceType::Alloder; };
    std::vector<Target> alloder;
    std::ranges::copy_if(items, std::back_inserter(alloder), isAlloder);
    if (!alloder.empty()) {
        std::erase_if(items, isAlloder);
        co_await checkAlloder(&registry->alloder(), std::move(alloder), token, &checked);
    }
    // Bounded concurrency: a batch of requests is started together and awaited
    // in order before the next batch begins.
    constexpr int kBatchSize = 4;
    using Fetch = QCoro::Task<Result<ReleaseInfo>>;
    for (const auto batch : items | std::views::chunk(kBatchSize)) {
        if (token.stop_requested())
            break;
        // One slot per item of the batch; empty where the source has no provider
        // (a row restored from a database written by a build that knew more).
        std::vector<std::optional<Fetch>> fetches;
        for (const Target &item : batch) {
            if (item.ref.type == SourceType::GitHub) {
                fetches.emplace_back(registry->github().fetchLatestSince(item.ref, token, since));
                continue;
            }
            ISourceProvider *provider = registry->forType(item.ref.type);
            fetches.emplace_back(provider ? std::optional(provider->fetchLatest(item.ref, token)) : std::nullopt);
        }
        for (auto &&[item, fetch] : std::views::zip(batch, fetches)) {
            Result<ReleaseInfo> latest = std::unexpected(Error::notFound(QStringLiteral("No provider for this source")));
            if (fetch)
                latest = co_await *fetch;
            if (!token.stop_requested())
                checked(item, latest);
        }
    }
}
} // namespace aam

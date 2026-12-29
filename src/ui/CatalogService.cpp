// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/CatalogService.h"

#include "core/AddonMatch.h"
#include "core/FsUtil.h"
#include "core/Http.h"
#include "core/Version.h"
#include "core/ISourceProvider.h"
#include "providers/Catalog.h"
#include "providers/GitHubProvider.h"
#include "providers/ProviderRegistry.h"
#include "application/OperationManager.h"
#include "ui/CatalogRows.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QUrl>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

namespace aam {

CatalogService::CatalogService(ProviderRegistry &registry, IHttpClient &http,
                               AddonTableModel *installed, OperationManager *busy,
                               QString screenshotCacheDir, QObject *parent)
    : QObject(parent)
    , m_registry(registry)
    , m_http(http)
    , m_installed(installed)
    , m_busy(busy)
    , m_screenshotCacheDir(std::move(screenshotCacheDir))
{
}

CatalogService::~CatalogService()
{
    m_catalogStop.request_stop();
    m_detailStop.request_stop();
}

void CatalogService::resetProfile()
{
    cancel();
    m_choices.clear();
    m_browse.setRows({});
    if (hasOffers())
        syncInstalled();
}

void CatalogService::syncInstalled()
{
    auto rows = buildCatalogRows(m_offers, m_installed->rows(), m_registry.github().authors());
    // The cached preview can omit a chosen source (e.g. alloder.ru).
    // Keep that choice until the full result, accepting newer user picks.
    for (const auto &old : m_browse.rows())
        if (old.selection.sourceChosen)
            m_choices.insert(AddonMatch::normalizeName(old.name()), old.source());
    for (auto &row : rows) {
        if (row.sources.activate(m_choices.value(AddonMatch::normalizeName(row.name())))) {
            row.selection.sourceChosen = true;
            row.update.latestVersion = row.sources.active()->version;
            if (row.operation.phase != RowPhase::NotInstalled) {
                row.update.hasUpdate = row.updateAvailable();
                row.operation.phase = row.update.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
            }
        }
        // Tracked sources can be absent from the offers (e.g. a bundle).
        if (m_searchChecks)
            for (const auto &checked : std::as_const(*m_searchChecks))
                checked.applyTo(row);
    }
    m_browse.setRows(std::move(rows));
}

void CatalogService::CheckedRelease::applyTo(Offers &offers) const
{
    for (auto &offer : offers) {
        if (!sameCatalogSource(offer.sourceRef, source.ref))
            continue;
        if (source.ref.type == SourceType::Alloder) {
            if (offer.latestVersion != source.version
                || (!source.revision.isEmpty() && offer.alloderRevision != source.revision)) {
                offer.license.clear();
                offer.licenseState = LicenseState::Pending;
                offer.alloderRevision = source.revision;
            }
            if (source.alloder) {
                offer.author = source.alloder->author;
                offer.license = source.alloder->license;
                offer.licenseState = source.alloder->licenseState;
            }
        }
        offer.latestVersion = source.version;
        offer.prerelease = source.prerelease;
        offer.versionOrigin = source.versionOrigin;
        if (publishedAt.isValid())
            offer.updatedAt = publishedAt;
    }
}

void CatalogService::CheckedRelease::applyTo(AddonRow &row) const
{
    // Preserve each listed spelling and archive preference, including the
    // installed reference when the catalog spells its GitHub name differently.
    const auto listed = row.sources.all();
    for (const auto &entry : listed) {
        if (!sameCatalogSource(entry.ref, source.ref))
            continue;
        auto updated = source;
        updated.ref = entry.ref;
        row.sources.add(std::move(updated));
    }
    if (row.catalog && publishedAt.isValid() && sameCatalogSource(source.ref, row.catalog->metadataSource))
        row.catalog->updatedAt = publishedAt;
    if (!sameCatalogSource(row.source(), source.ref))
        return;
    row.update.latestVersion = source.version;
    if (row.operation.phase != RowPhase::NotInstalled) {
        row.update.hasUpdate = row.updateAvailable();
        row.operation.phase = row.update.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
    }
}

void CatalogService::releaseChecked(const CatalogOffer &source, const QDateTime &publishedAt)
{
    if (source.ref.type == SourceType::Alloder && source.alloder) {
        // A new card can correct attribution without replacing the archive.
        const auto &id = source.ref.addonId;
        if (m_detailId == id)
            m_detailStop.request_stop();
        const auto cached = m_detailCache.find(id);
        if (cached != m_detailCache.end() && cached->version == source.version && cached->revision == source.revision)
            cached->notice = *source.alloder;
    }
    const CheckedRelease checked{.source = source, .publishedAt = publishedAt};
    if (m_searchChecks) {
        // A preview or the final result may already have copied the old release.
        m_searchChecks->removeIf([&source](const CheckedRelease &old) {
            return sameCatalogSource(old.source.ref, source.ref);
        });
        m_searchChecks->append(checked);
    }
    checked.applyTo(m_offers);
    // Several addons can track one repository. Don't retain model iterators
    // across dataChanged, which may re-enter the service.
    QStringList names;
    for (const auto &row : m_browse.rows()) {
        if (std::ranges::any_of(row.sources.all(), [&source](const CatalogOffer &entry) {
                return sameCatalogSource(entry.ref, source.ref);
            }))
            names.append(row.name());
    }
    const QPointer<CatalogService> self(this);
    for (const auto &name : names) {
        m_browse.updateRow(name, [&checked](AddonRow &row) { checked.applyTo(row); });
        if (!self)
            return;
    }
}

void CatalogService::loadCatalog(const QString &query)
{
    m_detailStop.request_stop();
    m_detailCache.clear();
    m_catalogStop.request_stop(); // the previous search, if any, no longer matters
    m_catalogStop = std::stop_source();
    m_searchChecks.emplace();
    QCoro::connect(doLoadCatalog(query, m_catalogStop.get_token()), this, [] {});
}

void CatalogService::rebind(const QList<InstalledAddon> &changes)
{
    auto rows = m_browse.rows();
    for (const auto &addon : changes) {
        const auto key = AddonMatch::normalizeName(addon.name);
        const auto repo = AddonMatch::normalizeName(addon.sourceRef.repo);
        m_choices.remove(key);
        m_choices.remove(repo);
        for (auto &row : rows) {
            const auto name = AddonMatch::normalizeName(row.name());
            if (name != key && name != repo && !row.sources.contains(addon.sourceRef))
                continue;
            m_choices.remove(name);
            row.sources.add({.ref = addon.sourceRef, .version = {}});
            if (row.sources.activate(addon.sourceRef)) {
                row.selection.sourceChosen = false;
                row.update.latestVersion = row.sources.active()->version;
            }
        }
    }
    if (!rows.isEmpty())
        m_browse.setRows(std::move(rows));
}

void CatalogService::cancel()
{
    m_catalogStop.request_stop();
    m_detailStop.request_stop();
    const auto abandoned = std::exchange(m_searchChecks, std::nullopt);
    const auto token = m_catalogStop.get_token();
    const QPointer<CatalogService> self(this);
    // A preview may omit a chosen source. Keep that choice until the next
    // completed search can restore it.
    // The abandoned search will not deliver rows. Announce the list as it stands,
    // so a view showing "loading…" for that search goes back to showing it.
    if (abandoned)
        m_browse.setRows(QList<AddonRow>(m_browse.rows()));
    if (self && token == m_catalogStop.get_token())
        emit catalogNotice({});
}

QString CatalogService::screenshotCachePath(const QString &cacheDir, const QUrl &url)
{
    static constexpr std::array<QLatin1StringView, 6> kImageExtensions = {
        QLatin1StringView("png"), QLatin1StringView("jpg"),  QLatin1StringView("jpeg"),
        QLatin1StringView("gif"), QLatin1StringView("webp"), QLatin1StringView("bmp"),
    };
    const QString suffix = QFileInfo(url.path()).suffix().toLower();
    const auto *const known = std::ranges::find(kImageExtensions, suffix);
    const QString hash = QString::fromLatin1(
        QCryptographicHash::hash(url.toString().toUtf8(), QCryptographicHash::Sha1).toHex());
    return cacheDir + QLatin1Char('/') + hash + QLatin1Char('.')
        + (known == kImageExtensions.end() ? QLatin1StringView("img") : *known);
}

void CatalogService::fetchCatalogDetails(int browseRow)
{
    const AddonRow *r = m_browse.rowAt(browseRow);
    if (!r || !r->source().isValid())
        return;
    // Cancel any in-flight detail fetch for a previously-selected row.
    m_detailStop.request_stop();
    m_detailStop = std::stop_source();
    const auto *alloder = r->alloderOffer();
    if (!alloder)
        return;
    if (const auto it = m_detailCache.constFind(alloder->ref.addonId);
        it != m_detailCache.constEnd() && it->version == alloder->version && it->revision == alloder->revision) {
        emit catalogDetailsReady(r->name(), it->screenshotPaths, it->versionsHtml, it->notice);
        return;
    }
    // Start this one on the fresh token (independent of the main operation's stop source).
    m_detailId = alloder->ref.addonId;
    QCoro::connect(doFetchCatalogDetails(*alloder, r->name(), m_detailStop.get_token()), this, [] {});
}

QCoro::Task<void> CatalogService::doLoadCatalog(QString query, std::stop_token token)
{
    const QPointer<CatalogService> self(this);
    const BusyScope guard(m_busy);
    if (!self || token.stop_requested())
        co_return;

    const auto show = [self, token](const Offers &offers) {
        if (!self || token.stop_requested() || !self->m_searchChecks)
            return;
        self->m_offers = offers;
        for (const auto &checked : std::as_const(*self->m_searchChecks))
            checked.applyTo(self->m_offers);
        self->syncInstalled();
    };
    const auto cached = m_registry.github().catalog(query.trimmed());
    emit catalogNotice(cached.empty() ? tr("Loading catalog…") : tr("Saved results · refreshing sources…"));
    if (!cached.empty())
        show(cached);
    if (!self || token.stop_requested())
        co_return;
    const auto result = co_await browse(&m_registry, query, token, show);
    if (!self || token.stop_requested())
        co_return;
    show(result.offers);
    if (!self || token.stop_requested())
        co_return;
    m_searchChecks.reset();
    m_choices.clear();
    emit catalogNotice(result.warnings.isEmpty() ? QString() :
        tr("Some sources are unavailable. See Activity for details."));
    if (!self || token.stop_requested())
        co_return;
    QStringList messages{tr("%n result(s)", nullptr, m_browse.rowCount())};
    messages.append(warningMessages(result.warnings));
    emit status(messages.join(QStringLiteral(" · ")));
}

QString CatalogService::versionHistoryHtml(const CatalogDetails &details)
{
    if (details.versions.isEmpty())
        return {};
    // Newest first, as the source lists them.
    QString html = QStringLiteral("<h4>%1</h4><ul>").arg(tr("Version history").toHtmlEscaped());
    for (const auto &v : details.versions) {
        QString line = v.version.isEmpty() ? tr("(unknown)") : v.version;
        QStringList parts;
        if (!v.gameVersion.isEmpty())
            parts << v.gameVersion;
        if (v.publishedAt.isValid())
            parts << v.publishedAt.date().toString(Qt::ISODate);
        if (!parts.isEmpty())
            line += QStringLiteral(" — ") + parts.join(QStringLiteral(", "));
        html += QStringLiteral("<li>%1</li>").arg(line.toHtmlEscaped());
    }
    return html + QStringLiteral("</ul>");
}

QCoro::Task<QStringList> CatalogService::fetchScreenshots(QList<QUrl> urls, std::stop_token token)
{
    // The downloads run CONCURRENTLY: the tasks start when created, then they are
    // awaited in order.
    //
    // Each goes to a temporary file of its own and is renamed into the cache only
    // when complete. A cancelled or failed transfer therefore never leaves a file
    // under the cached name — it would be served as the screenshot ever after.
    QDir().mkpath(m_screenshotCacheDir);

    struct Shot {
        QString cached;
        std::unique_ptr<FsUtil::ScratchFile> part;           // null when already cached
        std::optional<QCoro::Task<Result<HttpResponse>>> dl; // empty when already cached
    };
    std::vector<Shot> shots;
    for (const QUrl &url : urls | std::views::take(kMaxScreenshots)) {
        Shot s;
        s.cached = screenshotCachePath(m_screenshotCacheDir, url);
        if (!QFileInfo::exists(s.cached)) {
            s.part = std::make_unique<FsUtil::ScratchFile>(m_screenshotCacheDir + QStringLiteral("/dl-XXXXXX.part"));
            if (!s.part->isValid())
                continue; // cache not writable: this screenshot is simply not shown
            HttpRequest req;
            req.url = url;
            s.dl.emplace(m_http.download(req, s.part->path(), {}, token)); // launched now
        }
        shots.push_back(std::move(s));
    }

    QStringList paths;
    for (Shot &s : shots) {
        // Await every download, also after a cancel: each task is writing a file
        // that must be closed before its temporary is removed.
        const bool fetched = !s.dl || co_await downloadedInto(std::move(*s.dl), s.part.get(), s.cached, token);
        if (fetched && QFileInfo::exists(s.cached))
            paths << s.cached;
    }
    co_return paths;
}

QCoro::Task<bool> CatalogService::downloadedInto(QCoro::Task<Result<HttpResponse>> download,
                                                 FsUtil::ScratchFile *part, QString cachedPath,
                                                 std::stop_token token)
{
    // `part` belongs to the awaiting coroutine's frame, which outlives this one.
    const auto response = co_await download;
    if (token.stop_requested() || !response || !response->ok())
        co_return false; // the scratch file is removed with its owner
    // Another fetch may have cached the same picture meanwhile; theirs stays.
    co_return QFileInfo::exists(cachedPath) || part->commitAs(cachedPath);
}

QCoro::Task<void> CatalogService::doFetchCatalogDetails(CatalogOffer offer, QString name,
                                                        std::stop_token token)
{
    const QPointer<CatalogService> self(this);
    const BusyScope guard(m_busy);
    const auto &ref = offer.ref;
    ISourceProvider *p = m_registry.forType(ref.type);
    if (!p)
        co_return;
    const auto details = co_await p->fetchDetails(ref, token);
    if (!self || token.stop_requested() || !details)
        co_return;
    if (!details->latestVersion.isEmpty() && !offer.version.isEmpty() && details->latestVersion != offer.version)
        co_return;

    if (!offer.revision.isEmpty() && details->alloder.revision != offer.revision)
        co_return;

    // The first few screenshots, from the cache where already there (reused on
    // re-selection — no re-download).
    const QStringList paths = co_await fetchScreenshots(details->screenshots, token);
    if (!self || token.stop_requested())
        co_return;

    // Ambiguous rows are read-only but their attribution must remain visible.
    const auto &rows = m_browse.rows();
    const auto row = std::ranges::find(rows, name, &AddonRow::name);
    const auto *current = row != rows.end() ? row->alloderOffer() : nullptr;
    if (!current || current->ref.addonId != ref.addonId || current->version != offer.version
        || current->revision != offer.revision)
        co_return;
    m_detailId.clear();
    const auto &notice = details->alloder;
    const bool corrected = !notice.title.isEmpty() && !offer.version.isEmpty()
        && (!current->alloder || current->alloder->author != notice.author || current->alloder->license != notice.license
            || current->alloder->licenseState != notice.licenseState
            || offer.revision != notice.revision);
    if (corrected) {
        offer.alloder = notice;
        offer.revision = notice.revision;
    }
    const QString versionsHtml = versionHistoryHtml(*details);
    m_detailCache.insert(ref.addonId,
                         Details{
                             .version = offer.version,
                             .revision = offer.revision,
                             .screenshotPaths = paths,
                             .versionsHtml = versionsHtml,
                             .notice = details->alloder,
                         });
    if (corrected) {
        releaseChecked(offer, {});
        if (!self || token.stop_requested())
            co_return;
    }
    emit catalogDetailsReady(name, paths, versionsHtml, notice);
}

} // namespace aam

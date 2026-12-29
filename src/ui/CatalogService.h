// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/OperationManager.h"

#include "providers/Catalog.h"
#include "core/FsUtil.h"
#include "core/Http.h"
#include "ui/AddonTableModel.h"

#include <QCoro/QCoroTask>
#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>
#include <stop_token>

namespace aam {

class ProviderRegistry;
class IHttpClient;


// Owns the Browse catalog concern, extracted from AddonController: the catalog
// model, the merged multi-source search, and the on-demand detail fetch
// (screenshots + version history) with its session cache. Reads the installed
// model only to mark catalog rows the user already has.
class CatalogService : public QObject {
    Q_OBJECT
public:
    // `screenshotCacheDir` is where downloaded screenshots are kept between
    // sessions (the app passes its cache location; tests a scratch directory).
    CatalogService(ProviderRegistry &registry, IHttpClient &http, AddonTableModel *installed,
                   OperationManager *busy, QString screenshotCacheDir, QObject *parent = nullptr);
    ~CatalogService() override;
    CatalogService(const CatalogService &) = delete("owns running catalog operations");
    CatalogService &operator=(const CatalogService &) = delete("owns running catalog operations");
    CatalogService(CatalogService &&) = delete("owns running catalog operations");
    CatalogService &operator=(CatalogService &&) = delete("owns running catalog operations");

    [[nodiscard]] AddonTableModel *model() noexcept { return &m_browse; }

    // Start a catalog search. A search still running is superseded: its result
    // is dropped when it arrives, so the list always shows the latest query.
    void loadCatalog(const QString &query);
    // Apply confirmed migrations immediately, including to a visible preview.
    void syncInstalled();
    void resetProfile();
    void releaseChecked(const CatalogOffer &source, const QDateTime &publishedAt);
    [[nodiscard]] bool hasOffers() const { return !m_offers.empty(); }
    void rebind(const QList<InstalledAddon> &changes);
    void fetchCatalogDetails(int browseRow); // async screenshots + version history
    void cancel();                           // stop search and detail requests

    // Where the screenshot at `url` is cached. The name is a hash of the URL plus
    // an extension taken from a fixed list — never text from the URL itself, which
    // is chosen by whoever published the addon.
    [[nodiscard]] static QString screenshotCachePath(const QString &cacheDir, const QUrl &url);

    // No more screenshots than this are fetched for one addon.
    static constexpr int kMaxScreenshots = 6;

signals:
    void status(const QString &msg);
    void catalogNotice(const QString &message);
    // Local thumbnail file paths + a pre-rendered version-history HTML fragment,
    // tagged with the addon name so the UI can drop stale results.
    void catalogDetailsReady(const QString &name, const QStringList &screenshotPaths, const QString &versionsHtml,
                             const AlloderNotice &notice);

private:
    struct CheckedRelease {
        CatalogOffer source;
        QDateTime publishedAt;

        void applyTo(Offers &offers) const;
        void applyTo(AddonRow &row) const;
    };

    // What the detail pane shows for one addon beyond its catalog row.
    struct Details {
        QString version;
        QString revision;
        QStringList screenshotPaths;
        QString versionsHtml;
        AlloderNotice notice;
    };

    QCoro::Task<void> doLoadCatalog(QString query, std::stop_token token);
    QCoro::Task<void> doFetchCatalogDetails(CatalogOffer offer, QString name, std::stop_token token);
    // Local paths of the screenshots at `urls` (at most kMaxScreenshots),
    // downloading into the cache those that are not there yet.
    QCoro::Task<QStringList> fetchScreenshots(QList<QUrl> urls, std::stop_token token);
    // Await one screenshot download and move it into the cache if it is complete.
    static QCoro::Task<bool> downloadedInto(QCoro::Task<Result<HttpResponse>> download,
                                            FsUtil::ScratchFile *part, QString cachedPath,
                                            std::stop_token token);
    // The "Version history" fragment of the detail pane; empty when there is none.
    [[nodiscard]] static QString versionHistoryHtml(const CatalogDetails &details);

    ProviderRegistry &m_registry;
    IHttpClient &m_http;
    AddonTableModel *m_installed;
    OperationManager *m_busy;
    QString m_screenshotCacheDir;
    AddonTableModel m_browse;
    Offers m_offers;
    QHash<QString, SourceRef> m_choices; // explicit picks across partial results of a search
    std::stop_source m_catalogStop; // supersedes / cancels a catalog search
    // Engaged only while the current search may still deliver older snapshots.
    std::optional<QList<CheckedRelease>> m_searchChecks;
    std::stop_source m_detailStop;  // cancels a superseded catalog-detail fetch
    QString m_detailId;
    QHash<QString, Details> m_detailCache; // by Alloder ID and release, until the next search
};

} // namespace aam

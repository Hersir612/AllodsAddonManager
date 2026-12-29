// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ISourceProvider.h"
#include "providers/Catalog.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QObject>
#include <QSet>

#include <chrono>
#include <optional>

namespace aam {

class TokenStore;

class GitHubRequests : public QObject {
    Q_OBJECT
signals:
    void finished();
};

class GitHubProvider : public ISourceProvider {
public:
    GitHubProvider(IHttpClient &http, TokenStore &tokens)
        : m_http(http), m_tokens(tokens) {}

    [[nodiscard]] SourceType type() const override { return SourceType::GitHub; }
    [[nodiscard]] bool canHandle(const QString &input) const override;
    [[nodiscard]] Result<SourceRef> parseRef(const QString &input) const override;
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchLatest(SourceRef ref, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<Offers>> search(QString query, std::stop_token token = {}) override;
    [[nodiscard]] HttpRequest buildDownload(const SourceRef &ref, const AssetInfo &asset) const override;

    // The first manual check bypasses discovery's hour-long cache. Rapid
    // repeats can reuse a successful manual result for the same account.
    using CheckStart = std::chrono::steady_clock::time_point;
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchLatestSince(SourceRef ref, std::stop_token token,
                                                                    std::optional<CheckStart> since);

    void configure(QStringList authors, QString cacheDir);
    [[nodiscard]] const QStringList &authors() const { return m_authors; }
    [[nodiscard]] static bool validAuthor(const QString &name);
    // Read the last successful listings and releases (including stale entries)
    // immediately. Missing data for the four default authors comes from the seed.
    [[nodiscard]] Offers catalog(const QString &query = {}) const;
    // For reconciliation, limit release requests to installed technical names.
    [[nodiscard]] QCoro::Task<QList<Error>> refresh(std::stop_token token, QSet<QString> names = {});
    // Unlike the common search interface this also carries partial failures.
    [[nodiscard]] QCoro::Task<CatalogResult> searchCatalog(QString query, std::stop_token token);

private:
    // The global gate also covers checks and searches that overlap a probe batch.
    static constexpr int kConcurrency = 4;
    static constexpr int kSearchCount = 20; // one small page per interactive query
    enum class Purpose { Discovery, Direct, LatestTag, Search };
    struct CachedList {
        QJsonArray items;
        VersionOrigin origin = VersionOrigin::Current;
    };
    struct Budget {
        std::optional<int> remaining;
        qint64 reset = 0;
        int outstanding = 0;
    };
    // Snapshot the account once for the whole operation, including queued
    // requests, subsequent pages, release probes and tag fallback.
    struct Operation {
        QByteArray credential;
        QByteArray account;
        std::stop_token token;
    };
    struct ListingStamp {
        CheckStart savedAt;
        QByteArray account;
        QString recordId;
        bool manual = false;
    };
    [[nodiscard]] Operation start(std::stop_token token) const;
    [[nodiscard]] QCoro::Task<CatalogResult> probe(Offers projects, Operation operation);
    [[nodiscard]] static Result<QJsonDocument> parseResponse(const HttpResponse &res, Budget &budget);
    [[nodiscard]] QCoro::Task<Result<QJsonArray>> list(QString path, Purpose purpose, Operation operation,
                                                        std::optional<CheckStart> since = std::nullopt);
    [[nodiscard]] QCoro::Task<Result<QJsonArray>> fetchPages(QString path, Purpose purpose, Operation operation);
    [[nodiscard]] QCoro::Task<Result<QJsonDocument>> request(QString path, Purpose purpose, Operation operation);
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchLatestFromTags(SourceRef ref, Operation operation,
                                                                       std::optional<CheckStart> since);
    [[nodiscard]] QCoro::Task<void> waitForChange(std::stop_token token);
    static void applyAuth(HttpRequest &req, const QByteArray &credential);
    [[nodiscard]] QString cacheFile(const QString &path) const;
    [[nodiscard]] std::optional<CachedList> cached(const QString &path, const ListingStamp *expected = nullptr) const;
    [[nodiscard]] Result<void> save(const QString &path, const QJsonArray &data, ListingStamp stamp);

    IHttpClient &m_http;
    TokenStore &m_tokens;
    QStringList m_authors;
    QString m_cacheDir;
    QHash<QString, QJsonDocument> m_memory;
    QSet<QString> m_pending;
    QHash<QString, ListingStamp> m_lastSaved;
    GitHubRequests m_requests;
    int m_active = 0;
    QHash<QByteArray, Budget> m_budgets;
};

} // namespace aam

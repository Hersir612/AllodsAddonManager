// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/GitHubProvider.h"

#include "core/Defaults.h"
#include "core/TokenStore.h"

#include <QCoro/QCoroSignal>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QScopeGuard>
#include <QUuid>

#include <algorithm>
#include <numeric>

namespace aam {
using namespace Qt::StringLiterals;

namespace {
constexpr qint64 kLifetime = 3600; // one hour of cached discovery and update results
constexpr auto kManualReuse = std::chrono::minutes(1); // coalesce bursts of clicks on the same repository
constexpr qint64 kMaxRetry = 24 * kLifetime; // a bad header must not lock out future sessions
constexpr int kReserve = 6; // leave a few queries for manual installs and update checks
constexpr int kPageSize = 100;
constexpr int kMaxPages = 20; // at most 2,000 entries per author or release history
constexpr int kMaxAssets = 1000; // per release; reject oversized lists before walking them
constexpr qint64 kResponseBytes = 8LL * 1024 * 1024; // at most 32 MiB of HTTP bodies in flight
constexpr qint64 kCacheBytes = 2 * kResponseBytes; // also bounds the accumulated compact listing

[[nodiscard]] Error invalidResponse()
{
    return Error::parse(QCoreApplication::translate("GitHubProvider", "Invalid GitHub response"));
}

[[nodiscard]] Error limited(qint64 reset)
{
    auto error = Error::rateLimited(QCoreApplication::translate(
        "GitHubProvider", "GitHub API limit. Retry at %1 or add a token in Settings.")
        .arg(QDateTime::fromSecsSinceEpoch(reset).toString(u"yyyy-MM-dd HH:mm:ss"_s)));
    error.retryAt = reset;
    return error;
}

[[nodiscard]] QJsonDocument readCache(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const auto size = file.size();
    if (size <= 0 || size > kCacheBytes)
        return {};
    const auto bytes = file.read(size);
    if (file.error() != QFileDevice::NoError || bytes.size() != size || !file.atEnd())
        return {};
    return QJsonDocument::fromJson(bytes);
}

[[nodiscard]] bool validEntries(const QJsonArray &entries, int maxEntries)
{
    if (entries.size() > maxEntries)
        return false;
    return std::ranges::all_of(entries, [](const QJsonValue &entry) {
        return entry.isObject() && entry.toObject().value(u"assets"_s).toArray().size() <= kMaxAssets;
    });
}

[[nodiscard]] QJsonObject compactEntry(const QJsonObject &o)
{
    QJsonObject compact;
    for (const auto *const field : {u"name", u"description", u"fork", u"archived", u"language", u"topics",
                                    u"tag_name", u"published_at", u"body", u"prerelease", u"assets",})
        compact.insert(QString::fromUtf16(field), o.value(QStringView(field)));
    return compact;
}

[[nodiscard]] qint64 resetTime(const HttpResponse &res, qint64 now)
{
    bool ok = false;
    const auto reset = res.header("X-RateLimit-Reset").toLongLong(&ok);
    if (!ok || reset <= now)
        return std::saturating_add(now, kLifetime);
    return std::min(reset, std::saturating_add(now, kMaxRetry));
}

[[nodiscard]] std::optional<int> remaining(const HttpResponse &res)
{
    bool ok = false;
    const int left = res.header("X-RateLimit-Remaining").toInt(&ok);
    if (!ok || left < 0)
        return {};
    return left;
}
} // namespace

void GitHubProvider::configure(QStringList authors, QString cacheDir)
{
    m_authors.clear();
    if (authors.size() > CatalogSettings::kMaxAuthors)
        authors.clear();
    QSet<QString> seen;
    for (const QString &author : std::as_const(authors)) {
        if (author.size() > CatalogSettings::kMaxLogin)
            continue;
        const QString name = author.trimmed();
        if (!validAuthor(name))
            continue;
        const auto key = name.toLower();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        m_authors << name;
    }
    if (m_cacheDir != cacheDir) {
        m_memory.clear();
        m_lastSaved.clear();
    }
    m_cacheDir = std::move(cacheDir);
    if (!m_cacheDir.isEmpty() && !QDir().mkpath(m_cacheDir))
        m_cacheDir.clear(); // read-only location: retain this session's cache in memory
}

QString GitHubProvider::cacheFile(const QString &path) const
{
    const auto key = QCryptographicHash::hash(path.toLower().toUtf8(), QCryptographicHash::Sha256);
    return QDir(m_cacheDir).filePath(QString::fromLatin1(key.toHex()) + u".json"_s);
}

std::optional<GitHubProvider::CachedList> GitHubProvider::cached(const QString &path, const ListingStamp *expected) const
{
    QJsonDocument doc = m_memory.value(path.toLower());
    if (doc.isNull() && !m_cacheDir.isEmpty())
        doc = readCache(cacheFile(path));
    const auto data = doc.object();
    // Another process may have replaced this endpoint's disk cache. A manual
    // timestamp applies only to the exact listing this provider saved.
    if (expected && data.value(u"record"_s).toString() != expected->recordId)
        return {};
    const auto now = QDateTime::currentSecsSinceEpoch();
    const auto saved = data.value(u"time"_s).toInteger();
    if (saved <= 0 || saved > now)
        return {};
    const auto items = data.value(u"items"_s);
    if (!items.isArray() || !validEntries(items.toArray(), kPageSize * kMaxPages))
        return {};
    const bool stale = std::saturating_sub(now, saved) >= kLifetime;
    return CachedList{.items = items.toArray(), .origin = stale ? VersionOrigin::StaleCache : VersionOrigin::Current};
}

Result<void> GitHubProvider::save(const QString &path, const QJsonArray &data, ListingStamp stamp)
{
    const QJsonDocument doc(QJsonObject{{u"time"_s, QDateTime::currentSecsSinceEpoch()},
                                        {u"record"_s, stamp.recordId}, {u"items"_s, data},});
    const auto bytes = doc.toJson(QJsonDocument::Compact);
    if (bytes.size() > kCacheBytes)
        return std::unexpected(invalidResponse());
    // Bound session bookkeeping to one full listing. Eviction only
    // costs an extra request if a very large check revisits a repo.
    if (m_lastSaved.size() >= qsizetype{kPageSize} * kMaxPages)
        m_lastSaved.clear();
    m_lastSaved.insert(path.toLower(), std::move(stamp));
    if (!m_cacheDir.isEmpty()) {
        QSaveFile file(cacheFile(path));
        if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit()) {
            m_memory.remove(path.toLower());
            return {};
        }
    }
    m_memory.insert(path.toLower(), doc);
    return {};
}

GitHubProvider::Operation GitHubProvider::start(std::stop_token token) const
{
    const auto credential = m_tokens.token(Defaults::kGitHubHost).toUtf8();
    return {
        .credential = credential,
        .account = QCryptographicHash::hash(credential, QCryptographicHash::Sha256),
        .token = std::move(token),
    };
}

QCoro::Task<void> GitHubProvider::waitForChange(std::stop_token token)
{
    // Do not wait for somebody else's transfer to finish on cancellation. The
    // queued signal also handles cancellation just before we connect to it.
    const std::stop_callback wake(token, [this] {
        QMetaObject::invokeMethod(&m_requests, &GitHubRequests::finished, Qt::QueuedConnection);
    });
    co_await qCoro(&m_requests, &GitHubRequests::finished);
    co_return;
}

QCoro::Task<Result<QJsonDocument>> GitHubProvider::request(QString path, Purpose purpose, Operation operation)
{
    while (m_active >= kConcurrency && !operation.token.stop_requested())
        co_await waitForChange(operation.token);
    if (operation.token.stop_requested())
        co_return std::unexpected(Error::cancelled());

    // A settings change may overlap the last requests for the old account.
    // Keep distinct budgets without retaining tokens after the operation.
    auto key = operation.account;
    key.append(purpose == Purpose::Search ? 'S' : 'C');
    const auto now = QDateTime::currentSecsSinceEpoch();
    m_budgets.removeIf([now](const QHash<QByteArray, Budget>::iterator &entry) {
        return entry->outstanding == 0 && entry->reset <= now;
    });
    // QHash references are invalidated by insertion, so reacquire by key
    // after each suspension.
    {
        Budget &budget = *m_budgets.tryEmplace(key).iterator;
        if (now >= budget.reset)
            budget.remaining.reset();
        if (budget.remaining) {
            if (*budget.remaining <= (purpose == Purpose::Discovery ? kReserve : 0))
                co_return std::unexpected(limited(budget.reset));
            --*budget.remaining;
        }
        ++budget.outstanding;
    }
    ++m_active;
    const auto done = qScopeGuard([this, key] {
        --m_budgets.find(key)->outstanding;
        --m_active;
        emit m_requests.finished();
    });
    HttpRequest req;
    req.url = QUrl(u"https://api.github.com/"_s + path);
    req.maxResponseBytes = kResponseBytes;
    req.setHeader("Accept", "application/vnd.github+json");
    req.setHeader("X-GitHub-Api-Version", "2022-11-28");
    req.setHeader("User-Agent", "allods-addon-manager");
    applyAuth(req, operation.credential);
    const auto res = co_await m_http.get(req, operation.token);
    if (operation.token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!res)
        co_return std::unexpected(res.error());
    co_return parseResponse(*res, *m_budgets.find(key));
}

Result<QJsonDocument> GitHubProvider::parseResponse(const HttpResponse &res, Budget &budget)
{
    const auto now = QDateTime::currentSecsSinceEpoch();
    bool retryOk = false;
    const auto retry = res.header("Retry-After").toLongLong(&retryOk);
    auto reset = resetTime(res, now);
    const auto left = remaining(res);
    // A success arriving after a parallel 429 must not shorten its Retry-After.
    const bool exhausted = budget.remaining == 0 && budget.reset > now;
    if (left && !exhausted) {
        // Responses in the same window can finish out of order.
        const int available = std::max(0, std::saturating_sub(*left, budget.outstanding - 1));
        budget.remaining = std::min(*left, budget.remaining.value_or(available));
        budget.reset = reset;
    }
    const bool retryAfter = retryOk && retry > 0;
    if (res.status == 429 || (res.status == 403 && (left == 0 || retryAfter))) {
        if (retryAfter)
            reset = std::saturating_add(now, std::min(retry, kMaxRetry));
        if (exhausted)
            reset = std::max(reset, budget.reset);
        budget.remaining = 0;
        budget.reset = reset;
        return std::unexpected(limited(reset).withStatus(res.status));
    }
    if (res.status == 401 || res.status == 403)
        return std::unexpected(Error::auth(QCoreApplication::translate(
            "GitHubProvider", "GitHub authentication failed")).withStatus(res.status));
    if (res.status == 404)
        return std::unexpected(Error::notFound(QCoreApplication::translate(
            "GitHubProvider", "GitHub repository or author not found")).withStatus(404));
    if (!res.ok())
        return std::unexpected(Error::http(res.status, QCoreApplication::translate(
            "GitHubProvider", "GitHub request failed")));
    if (res.body.size() > kResponseBytes)
        return std::unexpected(invalidResponse());
    auto doc = QJsonDocument::fromJson(res.body);
    if (doc.isNull())
        return std::unexpected(invalidResponse());
    return doc;
}

QCoro::Task<Result<QJsonArray>> GitHubProvider::list(QString path, Purpose purpose, Operation operation,
                                                     std::optional<CheckStart> since)
{
    // One writer per endpoint even when startup checks overlap a catalog refresh.
    const QString key = path.toLower();
    while (m_pending.contains(key) && !operation.token.stop_requested())
        co_await waitForChange(operation.token);
    if (operation.token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    const auto previous = m_lastSaved.constFind(key);
    const bool share = since && previous != m_lastSaved.cend() && previous->account == operation.account
        && (previous->savedAt >= *since || (previous->manual && previous->savedAt + kManualReuse > *since));
    // Direct installs still resolve the current tag even when releases are cached.
    const bool reuse = !since ? purpose != Purpose::LatestTag : share;
    if (reuse) {
        const auto hit = cached(path, share ? &previous.value() : nullptr);
        if (hit && hit->origin == VersionOrigin::Current)
            co_return hit->items;
    }
    m_pending.insert(key);
    const auto done = qScopeGuard([this, key] {
        m_pending.remove(key);
        emit m_requests.finished();
    });

    auto items = co_await fetchPages(path, purpose, operation);
    if (!items)
        co_return std::unexpected(items.error());
    if (purpose == Purpose::LatestTag
        && (items->isEmpty() || items->first().toObject().value(u"name"_s).toString().isEmpty()))
        co_return items;
    const ListingStamp stamp{.savedAt = std::chrono::steady_clock::now(), .account = operation.account,
                             .recordId = QUuid::createUuid().toString(QUuid::Id128),};
    if (const auto saved = save(path, *items, stamp); !saved)
        co_return std::unexpected(saved.error());
    co_return items;
}

QCoro::Task<Result<QJsonArray>> GitHubProvider::fetchPages(QString path, Purpose purpose, Operation operation)
{
    QJsonArray items;
    qint64 bytesLeft = kCacheBytes;
    const bool latestTag = purpose == Purpose::LatestTag;
    for (int page = 1; page <= kMaxPages; ++page) {
        const auto url = latestTag ? path + u"?per_page=1" : path + u"?per_page=%1&page=%2"_s.arg(kPageSize).arg(page);
        const auto doc = co_await request(url, purpose, operation);
        if (!doc)
            co_return std::unexpected(doc.error());
        if (!doc->isArray() || !validEntries(doc->array(), latestTag ? 1 : kPageSize))
            co_return std::unexpected(invalidResponse());
        bytesLeft = std::saturating_sub(bytesLeft, qint64{doc->toJson(QJsonDocument::Compact).size()});
        if (bytesLeft < 0)
            co_return std::unexpected(invalidResponse());
        const auto entries = doc->array();
        for (const auto &entry : entries) {
            const auto o = entry.toObject();
            if (!o.value(u"draft"_s).toBool() && !o.value(u"private"_s).toBool())
                items.append(compactEntry(o));
        }
        if (latestTag || entries.size() < kPageSize)
            co_return items;
    }
    co_return std::unexpected(Error::parse(QCoreApplication::translate(
        "GitHubProvider", "GitHub pagination limit exceeded")));
}

} // namespace aam

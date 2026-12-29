// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/AlloderProvider.h"
#include "core/AlloderProtocol.h"
#include "core/HttpStatus.h"

#include <algorithm>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

namespace aam {

namespace {
using namespace Qt::StringLiterals;
// Allow time for the service to fetch and verify a cold archive before replying.
constexpr auto kDownloadTimeout = std::chrono::seconds(120);
constexpr QLatin1StringView kGateway("https://aam.timurlyashev.su/v1/alloder");

HttpRequest metadata(QUrl url)
{
    HttpRequest req;
    req.url = std::move(url);
    req.rejectRedirects = true;
    req.maxResponseBytes = alloder::kMetadataBytes;
    req.setHeader("User-Agent", "allods-addon-manager");
    return req;
}

AlloderNotice notice(const QJsonObject &o)
{
    const auto license = o.value(u"license"_s);
    QStringList fields;
    if (license.isString())
        fields << license.toString().trimmed();
    for (const auto &key : {u"name"_s, u"title"_s, u"text"_s, u"description"_s, u"url"_s}) {
        const auto text = license.toObject().value(key).toString().trimmed();
        if (!text.isEmpty() && !fields.contains(text))
            fields << text;
    }
    return {
        .title = o.value(u"title"_s).toString().trimmed(),
        .author = o.value(u"author"_s).toObject().value(u"name"_s).toString().trimmed(),
        .license = fields.join(u'\n'),
        .version = o.value(u"version"_s).toString(),
    };
}

QString fileName(const QJsonObject &file)
{
    auto name = QUrl::fromPercentEncoding(file.value(u"name"_s).toString().toUtf8());
    if (name.contains(u'/') || name.contains(u'\\') || name.contains(QChar::Null))
        return {};
    return name;
}

bool validRevision(const QString &value)
{
    return value.size() == alloder::kDigestHexLength && validCommit(value);
}

QUrl downloadUrl(const QString &id, const QString &revision)
{
    if (!AlloderProvider::validId(id) || !validRevision(revision))
        return {};
    return QUrl(u"%1/addons/%2/download?revision=%3"_s.arg(kGateway, id, revision));
}

Error metadataError(int status)
{
    if (status == httpStatus::kTooManyRequests)
        return Error::rateLimited(u"Alloder request limit reached. Try again later."_s).withStatus(status);
    return Error::http(status, u"Alloder service unavailable (HTTP %1)"_s.arg(status));
}

AddonInfo parseCatalogItem(const QJsonObject &o)
{
    AddonInfo a;
    a.license = notice(o).license;
    a.name = o.value(QStringLiteral("title")).toString();
    a.author = o.value(QStringLiteral("author")).toObject().value(QStringLiteral("name")).toString();
    a.description = o.value(QStringLiteral("body")).toString();        // full body (HTML)
    a.previewBody = o.value(QStringLiteral("preview_body")).toString(); // short plain summary
    a.latestVersion = o.value(QStringLiteral("version")).toString();
    a.gameVersion = o.value(QStringLiteral("game_version")).toString();

    // The .pak file name (e.g. "Universe_Meter_9_<hash>.pak") — its stem is a far
    // stronger key for matching an installed folder than the (often localized) title.
    const auto file = o.value(u"file"_s).toObject();
    a.fileName = fileName(file);
    const auto revision = file.value(u"revision"_s).toString();
    if (validRevision(revision))
        a.alloderRevision = revision;
    a.updatedAt = QDateTime::fromString(o.value(QStringLiteral("updatedAt")).toString(), Qt::ISODate);
    a.createdAt = QDateTime::fromString(o.value(QStringLiteral("createdAt")).toString(), Qt::ISODate);

    const QJsonValue dl = o.value(QStringLiteral("downloads"));
    if (dl.isObject()) {
        const QJsonObject d = dl.toObject();
        a.downloads = d.value(QStringLiteral("total")).toInt();
        a.downloadsToday = d.value(QStringLiteral("today")).toInt();
        a.downloadsWeek = d.value(QStringLiteral("week")).toInt();
        a.downloadsMonth = d.value(QStringLiteral("month")).toInt();
    } else {
        a.downloads = o.value(QStringLiteral("all_time_downloads")).toInt();
    }

    for (const auto &tv : o.value(QStringLiteral("addon_tags")).toObject()
                              .value(QStringLiteral("data")).toArray())
        a.tags << tv.toObject().value(QStringLiteral("title")).toString();

    const QJsonValue pic = o.value(QStringLiteral("picture"));
    if (pic.isObject())
        a.iconUrl = QUrl(pic.toObject().value(QStringLiteral("url")).toString());
    else if (pic.isString())
        a.iconUrl = QUrl(pic.toString());

    a.sourceRef.type = SourceType::Alloder;
    a.sourceRef.host = QStringLiteral("alloder.ru");
    a.sourceRef.addonId = QString::number(o.value(QStringLiteral("id")).toInt());
    return a;
}
} // namespace

bool AlloderProvider::validId(const QString &id)
{
    const int value = id.toInt();
    return value > 0 && QString::number(value) == id;
}

bool AlloderProvider::canHandle(const QString &input) const
{
    const QString s = input.trimmed();
    return s.contains(QLatin1String("alloder"), Qt::CaseInsensitive)
        || s.startsWith(QLatin1String("alloder:"), Qt::CaseInsensitive);
}

Result<SourceRef> AlloderProvider::parseRef(const QString &input) const
{
    const QString s = input.trimmed();
    QString id;

    const static QRegularExpression urlRx(QStringLiteral("addons/(\\d+)"));
    const auto m = urlRx.match(s);
    if (m.hasMatch()) {
        id = m.captured(1);
    } else if (s.startsWith(QLatin1String("alloder:"), Qt::CaseInsensitive)) {
        id = s.mid(8).trimmed();
    }

    if (!validId(id))
        return std::unexpected(Error::parse(QStringLiteral("expected alloder:<id> or an alloder.ru/addons/<id> URL")));

    SourceRef r;
    r.type = SourceType::Alloder;
    r.host = QStringLiteral("alloder.ru");
    r.addonId = std::move(id);
    return r;
}

QCoro::Task<Result<void>> AlloderProvider::ensureCatalog(std::stop_token token)
{
    if (m_loaded && std::chrono::steady_clock::now() - *m_loaded < alloder::kCatalogLifetime)
        co_return {};

    // The service accepts flat page and pageSize parameters in either order.
    // Bound the walk even if the upstream page count changes during the scan.
    const auto generation = m_catalogGeneration;
    std::vector<AddonInfo> all;
    int page = 1;
    int pageCount = 1;
    while (page <= pageCount && page <= alloder::kMaxPages) {
        QUrl url(QStringLiteral("%1/addons").arg(QLatin1String(kGateway)));
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("pageSize"), QString::number(alloder::kPageSize));
        query.addQueryItem(QStringLiteral("page"), QString::number(page));
        url.setQuery(query);

        const auto req = metadata(url);

        const auto resE = co_await m_http.get(req, token);

        if (!resE)
            co_return std::unexpected(resE.error());

        const HttpResponse &res = *resE;
        if (!res.ok())
            co_return std::unexpected(metadataError(res.status));

        const QJsonObject root = QJsonDocument::fromJson(res.body).object();
        if (!root.value(u"data"_s).isArray())
            co_return std::unexpected(Error::parse(u"Invalid Alloder catalog"_s));
        pageCount = root.value(QStringLiteral("pagination")).toObject()
                        .value(QStringLiteral("pageCount")).toInt(1);
        const QJsonArray items = root.value(QStringLiteral("data")).toArray();
        if (items.isEmpty())
            break;
        for (const auto &iv : items)
            all.push_back(parseCatalogItem(iv.toObject()));
        ++page;
    }

    m_catalog = std::move(all);
    if (generation == m_catalogGeneration)
        m_loaded = std::chrono::steady_clock::now();
    else
        m_loaded.reset();
    co_return {};
}

QCoro::Task<Result<std::vector<AddonInfo>>> AlloderProvider::search(QString query, std::stop_token token)
{
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    const auto ok = co_await ensureCatalog(token);
    if (!ok)
        co_return std::unexpected(ok.error());

    const QString q = query.trimmed();
    std::vector<AddonInfo> out;
    for (const auto &a : m_catalog) {
        if (q.isEmpty() || a.name.contains(q, Qt::CaseInsensitive)
            || a.author.contains(q, Qt::CaseInsensitive))
            out.push_back(a);
    }
    co_return out;
}

QCoro::Task<Result<ReleaseInfo>> AlloderProvider::fetchLatest(SourceRef ref, std::stop_token token)
{
    if (!validId(ref.addonId))
        co_return std::unexpected(Error::parse(u"Invalid Alloder ID"_s));
    const auto req = metadata(QUrl(u"%1/addons/%2"_s.arg(QLatin1String(kGateway), ref.addonId)));

    const auto resE = co_await m_http.get(req, token);

    if (!resE)
        co_return std::unexpected(resE.error());

    const HttpResponse &res = *resE;
    if (res.status == httpStatus::kNotFound) {
        reconcileCatalog({ref.addonId}, {});
        co_return std::unexpected(Error::notFound(QStringLiteral("alloder addon %1 not found").arg(ref.addonId)));
    }
    if (!res.ok())
        co_return std::unexpected(metadataError(res.status));

    const QJsonObject o = QJsonDocument::fromJson(res.body).object();
    ReleaseInfo rel;
    rel.alloder = notice(o);
    rel.version = o.value(QStringLiteral("version")).toString();

    if (rel.version.isEmpty())
        co_return std::unexpected(Error::parse(u"Missing Alloder version"_s));
    const QJsonArray files = o.value(QStringLiteral("addon_files")).toObject()
                                 .value(QStringLiteral("data")).toArray();
    if (!files.isEmpty()) {
        const QJsonObject f0 = files.first().toObject();
        rel.publishedAt = QDateTime::fromString(
            f0.value(QStringLiteral("publishedAt")).toString(), Qt::ISODate);
        rel.changelog = f0.value(QStringLiteral("description")).toString();
    }
    if (!rel.publishedAt.isValid())
        rel.publishedAt = QDateTime::fromString(
            o.value(QStringLiteral("updatedAt")).toString(), Qt::ISODate);

    const auto file = o.value(u"file"_s).toObject();
    rel.alloder->addonId = ref.addonId;
    rel.alloder->revision = file.value(u"revision"_s).toString();
    if (!file.isEmpty()) {
        const auto url = downloadUrl(ref.addonId, rel.alloder->revision);
        const auto name = fileName(file);
        if (url.isEmpty() || name.isEmpty())
            co_return std::unexpected(Error::parse(u"Invalid Alloder file identity"_s));
        rel.assets.push_back({.name = name, .url = url});
    }
    reconcileCatalog({ref.addonId}, {{ref.addonId, {.version = rel.version, .revision = rel.alloder->revision}}});
    co_return rel;
}

QCoro::Task<Result<CatalogDetails>> AlloderProvider::fetchDetails(SourceRef ref, std::stop_token token)
{
    if (!validId(ref.addonId))
        co_return std::unexpected(Error::parse(u"Invalid Alloder ID"_s));
    const auto req = metadata(QUrl(u"%1/addons/%2"_s.arg(QLatin1String(kGateway), ref.addonId)));

    const auto resE = co_await m_http.get(req, token);

    if (!resE)
        co_return std::unexpected(resE.error());

    const HttpResponse &res = *resE;
    if (res.status == httpStatus::kNotFound)
        reconcileCatalog({ref.addonId}, {});
    if (!res.ok())
        co_return std::unexpected(metadataError(res.status));

    const QJsonObject o = QJsonDocument::fromJson(res.body).object();
    CatalogDetails d;
    d.alloder = notice(o);
    d.alloder.addonId = ref.addonId;
    d.alloder.revision = o.value(u"file"_s).toObject().value(u"revision"_s).toString();
    d.latestVersion = o.value(u"version"_s).toString();
    if (!d.latestVersion.isEmpty())
        reconcileCatalog({ref.addonId}, {{ref.addonId, {.version = d.latestVersion, .revision = d.alloder.revision}}});

    // Screenshots: the detail endpoint returns picture as { data: [ {url}, … ] }.
    for (const auto &pv : o.value(QStringLiteral("picture")).toObject()
                              .value(QStringLiteral("data")).toArray()) {
        const QString url = pv.toObject().value(QStringLiteral("url")).toString();
        if (isHttpsOn(QUrl(url), u"content.alloder.ru"))
            d.screenshots << QUrl(url);
    }

    // Version history: addon_files.data[] — each its own version/game_version/date/file.
    for (const auto &fv : o.value(QStringLiteral("addon_files")).toObject()
                              .value(QStringLiteral("data")).toArray()) {
        const QJsonObject f = fv.toObject();
        CatalogDetails::Version v;
        v.version = f.value(QStringLiteral("version")).toString();
        v.gameVersion = f.value(QStringLiteral("game_version")).toString();
        v.publishedAt = QDateTime::fromString(
            f.value(QStringLiteral("publishedAt")).toString(), Qt::ISODate);
        // Historical releases are display-only. Downloads require the current card.
        d.versions << v;
    }
    co_return d;
}

QCoro::Task<Result<AlloderVersions>> AlloderProvider::versions(QStringList ids, std::stop_token token)
{
    ids.removeDuplicates();
    if (ids.empty() || ids.size() > alloder::kIdsPerCheck || !std::ranges::all_of(ids, validId))
        co_return std::unexpected(Error::parse(u"Invalid Alloder IDs"_s));
    const auto res = co_await m_http.get(metadata(QUrl(u"%1/addons/info/%2"_s.arg(kGateway, ids.join(u',')))), token);
    if (!res)
        co_return std::unexpected(res.error());
    if (!res->ok())
        co_return std::unexpected(metadataError(res->status));
    const auto doc = QJsonDocument::fromJson(res->body);
    if (!doc.isArray())
        co_return std::unexpected(Error::parse(u"Invalid Alloder version list"_s));
    AlloderVersions result;
    for (const auto &item : doc.array()) {
        const auto row = item.toObject();
        const auto id = QString::number(row.value(u"id"_s).toInt());
        const auto version = row.value(u"lastVersion"_s).toString();
        if (!ids.contains(id) || version.isEmpty() || result.contains(id))
            co_return std::unexpected(Error::parse(u"Invalid Alloder version"_s));
        const auto revision = row.value(u"revision"_s).toString();
        if (!revision.isEmpty() && !validRevision(revision))
            co_return std::unexpected(Error::parse(u"Invalid Alloder file identity"_s));
        result.insert(id, {.version = version, .revision = revision});
    }
    reconcileCatalog(ids, result);
    co_return result;
}

void AlloderProvider::reconcileCatalog(const QStringList &ids, const AlloderVersions &observed)
{
    // Do not renew a page that began loading before this version check.
    ++m_catalogGeneration;
    if (!m_loaded)
        return;
    qsizetype matched = 0;
    for (const auto &item : m_catalog) {
        const auto &id = item.sourceRef.addonId;
        if (!ids.contains(id))
            continue;
        const auto value = observed.constFind(id);
        if (value == observed.cend() || value->version != item.latestVersion
            || (!value->revision.isEmpty() && value->revision != item.alloderRevision)) {
            m_loaded.reset();
            return;
        }
        ++matched;
    }
    if (matched != observed.size())
        m_loaded.reset();
}

HttpRequest AlloderProvider::buildDownload(const SourceRef &ref, const AssetInfo &asset) const
{
    HttpRequest req;
    const auto revision = QUrlQuery(asset.url).queryItemValue(u"revision"_s);
    if (asset.url.isEmpty() || asset.url != downloadUrl(ref.addonId, revision))
        return req;
    req.url = asset.url;
    req.rejectRedirects = true;
    req.timeout = kDownloadTimeout;
    QUrlQuery query(req.url);
    query.addQueryItem(u"tnc_read"_s, u"true"_s);
    req.url.setQuery(query);
    req.setHeader("User-Agent", "allods-addon-manager");
    return req;
}

} // namespace aam

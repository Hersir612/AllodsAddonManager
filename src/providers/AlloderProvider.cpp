// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/AlloderProvider.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

namespace aam {

namespace {
constexpr QLatin1StringView kGateway("https://gateway.alloder.ru");

AddonInfo parseCatalogItem(const QJsonObject &o)
{
    AddonInfo a;
    a.name = o.value(QStringLiteral("title")).toString();
    a.author = o.value(QStringLiteral("author")).toObject().value(QStringLiteral("name")).toString();
    a.description = o.value(QStringLiteral("body")).toString();        // full body (HTML)
    a.previewBody = o.value(QStringLiteral("preview_body")).toString(); // short plain summary
    a.latestVersion = o.value(QStringLiteral("version")).toString();
    a.gameVersion = o.value(QStringLiteral("game_version")).toString();

    // The .pak file name (e.g. "Universe_Meter_9_<hash>.pak") — its stem is a far
    // stronger key for matching an installed folder than the (often localized) title.
    const QJsonValue file = o.value(QStringLiteral("file"));
    const QString fileUrl = file.isObject() ? file.toObject().value(QStringLiteral("url")).toString()
                                            : file.toString();
    if (!fileUrl.isEmpty())
        a.fileName = QUrl(fileUrl).fileName();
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

    const static QRegularExpression digits(QStringLiteral("^\\d+$"));
    if (id.isEmpty() || !digits.match(id).hasMatch())
        return std::unexpected(Error::parse(QStringLiteral("expected alloder:<id> or an alloder.ru/addons/<id> URL")));

    SourceRef r;
    r.type = SourceType::Alloder;
    r.host = QStringLiteral("alloder.ru");
    r.addonId = std::move(id);
    return r;
}

QCoro::Task<Result<void>> AlloderProvider::ensureCatalog(std::stop_token token)
{
    if (m_loaded)
        co_return {};

    // NB: this server honours FLAT `page`/`pageSize` params, NOT Strapi's
    // `pagination[page]` bracket form (which it silently ignores — always
    // returning page 1). pageSize=100 returns the whole catalog in one page.
    // pageCount comes from the response and only ever shortens the loop: the
    // number of requests is bounded here (kMaxPages × 100 entries is two orders
    // of magnitude above the real catalog) and an empty page ends it early.
    constexpr int kMaxPages = 200;
    std::vector<AddonInfo> all;
    int page = 1;
    int pageCount = 1;
    while (page <= pageCount && page <= kMaxPages) {
        QUrl url(QStringLiteral("%1/addons").arg(QLatin1String(kGateway)));
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("pageSize"), QStringLiteral("100"));
        query.addQueryItem(QStringLiteral("page"), QString::number(page));
        url.setQuery(query);

        HttpRequest req;
        req.url = url;
        req.setHeader("User-Agent", "allods-addon-manager");

        const auto resE = co_await m_http.get(req, token);

        if (!resE)

            co_return std::unexpected(resE.error());

        const HttpResponse &res = *resE;
        if (!res.ok())
            co_return std::unexpected(Error::http(res.status, QStringLiteral("alloder catalog failed")));

        const QJsonObject root = QJsonDocument::fromJson(res.body).object();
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
    m_loaded = true;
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
    HttpRequest req;
    req.url = QUrl(QStringLiteral("%1/addons/%2").arg(QLatin1String(kGateway), ref.addonId));
    req.setHeader("User-Agent", "allods-addon-manager");

    const auto resE = co_await m_http.get(req, token);

    if (!resE)

        co_return std::unexpected(resE.error());

    const HttpResponse &res = *resE;
    if (res.status == 404)
        co_return std::unexpected(Error::notFound(QStringLiteral("alloder addon %1 not found").arg(ref.addonId)));
    if (!res.ok())
        co_return std::unexpected(Error::http(res.status, QStringLiteral("alloder addon fetch failed")));

    const QJsonObject o = QJsonDocument::fromJson(res.body).object();
    ReleaseInfo rel;
    rel.version = o.value(QStringLiteral("version")).toString();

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

    const QString fileUrl = o.value(QStringLiteral("file")).toObject()
                                .value(QStringLiteral("url")).toString();
    if (!fileUrl.isEmpty()) {
        const QUrl u(fileUrl);
        AssetInfo as;
        as.url = u;
        as.name = u.fileName(); // e.g. Universe_Meter_9_<hash>.pak
        rel.assets.push_back(as);
    }
    co_return rel;
}

QCoro::Task<Result<CatalogDetails>> AlloderProvider::fetchDetails(SourceRef ref, std::stop_token token)
{
    HttpRequest req;
    req.url = QUrl(QStringLiteral("%1/addons/%2").arg(QLatin1String(kGateway), ref.addonId));
    req.setHeader("User-Agent", "allods-addon-manager");

    const auto resE = co_await m_http.get(req, token);

    if (!resE)

        co_return std::unexpected(resE.error());

    const HttpResponse &res = *resE;
    if (!res.ok())
        co_return std::unexpected(Error::http(res.status, QStringLiteral("alloder detail fetch failed")));

    const QJsonObject o = QJsonDocument::fromJson(res.body).object();
    CatalogDetails d;

    // Screenshots: the detail endpoint returns picture as { data: [ {url}, … ] }.
    for (const auto &pv : o.value(QStringLiteral("picture")).toObject()
                              .value(QStringLiteral("data")).toArray()) {
        const QString url = pv.toObject().value(QStringLiteral("url")).toString();
        if (!url.isEmpty())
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
        v.fileUrl = QUrl(f.value(QStringLiteral("file")).toObject()
                             .value(QStringLiteral("url")).toString());
        d.versions << v;
    }
    co_return d;
}

HttpRequest AlloderProvider::buildDownload(const SourceRef & /*ref*/, const AssetInfo &asset) const
{
    HttpRequest req;
    req.url = asset.url;
    req.setHeader("User-Agent", "allods-addon-manager");
    return req;
}

} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/RemoteStorage.h"

#include "core/FolderName.h"

#include <QUrl>
#include <QXmlStreamReader>

#include <optional>

namespace aam {

QString remoteKindName(RemoteKind k)
{
    switch (k) {
    case RemoteKind::YandexDisk: return QStringLiteral("Yandex.Disk");
    case RemoteKind::Nextcloud: return QStringLiteral("Nextcloud");
    case RemoteKind::None: break;
    }
    return QStringLiteral("Local only");
}

QString remoteKindKey(RemoteKind k)
{
    switch (k) {
    case RemoteKind::YandexDisk: return QStringLiteral("yandex");
    case RemoteKind::Nextcloud: return QStringLiteral("nextcloud");
    case RemoteKind::None: break;
    }
    return QStringLiteral("none");
}

RemoteKind remoteKindFromKey(const QString &s)
{
    if (s == QLatin1String("yandex"))
        return RemoteKind::YandexDisk;
    if (s == QLatin1String("nextcloud"))
        return RemoteKind::Nextcloud;
    return RemoteKind::None;
}

QString WebDavStorage::defaultBaseUrl(RemoteKind kind)
{
    if (kind == RemoteKind::YandexDisk)
        return QStringLiteral("https://webdav.yandex.ru");
    return {};
}

QString WebDavStorage::legacyTokenKey(const RemoteConfig &cfg)
{
    if (cfg.kind == RemoteKind::YandexDisk)
        return QStringLiteral("webdav.yandex.ru");
    const QString host = QUrl(cfg.baseUrl).host();
    return host.isEmpty() ? cfg.baseUrl : host;
}

QString WebDavStorage::tokenKey(const RemoteConfig &cfg)
{
    // Namespaced + (kind, host, user) so two accounts on one host are distinct and
    // a WebDAV password can never collide with a bare-host Git token.
    return QStringLiteral("webdav:") + remoteKindKey(cfg.kind) + QLatin1Char(':')
        + legacyTokenKey(cfg) + QLatin1Char(':') + cfg.username;
}

namespace {
QString enc(const QString &s) { return QString::fromUtf8(QUrl::toPercentEncoding(s)); }

QStringList dirSegments(const QString &remoteDir)
{
    return remoteDir.trimmed().split(QLatin1Char('/'), Qt::SkipEmptyParts);
}

// The Error for a WebDAV exchange that did not get a usable answer — no
// response at all, or a rejected login — or nullopt when the caller should go
// on to look at the status itself.
std::optional<Error> transportFailure(const Result<HttpResponse> &res)
{
    if (!res)
        return res.error();
    if (res->status == 401 || res->status == 403)
        return Error::auth(QStringLiteral("WebDAV authentication failed (check the app password)"))
            .withStatus(res->status);
    return std::nullopt;
}

// Map a non-2xx WebDAV status to an actionable Error for operation `op`.
Error httpFailure(int status, const QString &op)
{
    if (status == 423)
        return Error::io(QStringLiteral("%1 failed: the remote file is locked (HTTP 423)").arg(op));
    if (status == 507)
        return Error::io(QStringLiteral("%1 failed: the cloud is out of space (HTTP 507)").arg(op));
    if (status == 409)
        return Error::io(QStringLiteral("%1 failed: the target folder is missing (HTTP 409)").arg(op));
    return Error::http(status, QStringLiteral("%1 failed (HTTP %2)").arg(op).arg(status));
}
} // namespace

QString WebDavStorage::davRootUrl() const
{
    if (m_cfg.kind == RemoteKind::YandexDisk)
        return QStringLiteral("https://webdav.yandex.ru/");
    QString b = m_cfg.baseUrl.trimmed();
    while (b.endsWith(QLatin1Char('/')))
        b.chop(1);
    // Nextcloud's per-user WebDAV endpoint.
    return b + QStringLiteral("/remote.php/dav/files/") + enc(m_cfg.username) + QLatin1Char('/');
}

QString WebDavStorage::baseCollectionUrl() const
{
    QString url = davRootUrl();
    for (const QString &seg : dirSegments(m_cfg.remoteDir))
        url += enc(seg) + QLatin1Char('/');
    return url;
}

QString WebDavStorage::fileUrl(const QString &name) const
{
    return baseCollectionUrl() + enc(name);
}

QString WebDavStorage::sanitizedFileName(const QString &name)
{
    QString n = name;
    n.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const qsizetype slash = n.lastIndexOf(QLatin1Char('/'));
    if (slash >= 0)
        n = n.mid(slash + 1); // drop any directory part (both separators)
    if (n.isEmpty() || n == QLatin1String(".") || n == QLatin1String(".."))
        return {};
    return n;
}

HttpRequest WebDavStorage::authed(const QString &url) const
{
    HttpRequest req;
    req.url = QUrl(url);
    req.timeout = std::chrono::minutes(2); // uploads can be large
    const QByteArray cred =
        (m_cfg.username + QLatin1Char(':') + m_cfg.password).toUtf8().toBase64();
    req.setCredential(QByteArrayLiteral("Authorization"), QByteArrayLiteral("Basic ") + cred);
    return req;
}

namespace {

// Collects the backups listed in a PROPFIND multistatus body: one
// <response> per resource, with its <href> and optional <getcontentlength>.
// Elements are matched by local name; servers differ in the prefix they use.
class PropfindReader {
public:
    void startElement(QStringView name)
    {
        if (name == u"response") {
            m_href.clear();
            m_size.reset();
            m_modified.reset();
        } else if (name == u"href" || name == u"getlastmodified" || name == u"getcontentlength") {
            m_text.clear();
        }
    }

    void characters(QStringView text) { m_text += text; }

    void endElement(QStringView name)
    {
        if (name == u"href") {
            m_href = m_text.trimmed();
        } else if (name == u"getlastmodified") {
            QString date = m_text.trimmed();
            if (date.endsWith(QLatin1String(" GMT")))
                date.replace(date.size() - 3, 3, QStringLiteral("+0000"));
            const auto time = QDateTime::fromString(date, Qt::RFC2822Date);
            if (time.isValid())
                m_modified = time;
        } else if (name == u"getcontentlength") {
            readSize();
        } else if (name == u"response") {
            finishResponse();
        }
    }

    [[nodiscard]] QList<WebDavStorage::RemoteFile> take() { return std::move(m_files); }

private:
    void readSize()
    {
        bool ok = false;
        const qint64 v = m_text.trimmed().toLongLong(&ok);
        if (ok && v >= 0) // a size from the server; a negative one is no size
            m_size = v;
    }

    void finishResponse()
    {
        QString path = QUrl(m_href, QUrl::TolerantMode).path(QUrl::FullyDecoded);
        while (path.endsWith(QLatin1Char('/')))
            path.chop(1); // a collection entry → empty name → skipped
        const QString name = path.sliced(path.lastIndexOf(QLatin1Char('/')) + 1);
        // The name is the server's word for a file that will be created locally:
        // only a plain file name that is a backup archive is listed.
        if (name.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive) && FolderName::parse(name))
            m_files.push_back({.name = name, .modified = m_modified, .size = m_size});
    }

    QList<WebDavStorage::RemoteFile> m_files;
    std::optional<QDateTime> m_modified;
    QString m_href;
    QString m_text;
    std::optional<qint64> m_size;
};

} // namespace

Result<QList<WebDavStorage::RemoteFile>> WebDavStorage::parsePropfind(const QByteArray &xml)
{
    PropfindReader reader;
    QXmlStreamReader r(xml);
    if (!r.readNextStartElement() || r.name() != u"multistatus")
        return std::unexpected(Error::parse(QStringLiteral("expected a WebDAV multistatus response")));
    while (!r.atEnd()) {
        switch (r.readNext()) {
        case QXmlStreamReader::StartElement:
            reader.startElement(r.name());
            break;
        case QXmlStreamReader::Characters:
            reader.characters(r.text());
            break;
        case QXmlStreamReader::EndElement:
            reader.endElement(r.name());
            break;
        default:
            break;
        }
    }
    if (r.hasError())
        return std::unexpected(Error::parse(r.errorString()));
    return reader.take();
}

QCoro::Task<Result<void>> WebDavStorage::ensureDir(std::stop_token token)
{
    // Create each collection level top-down — a single MKCOL on a nested path
    // fails with 409 when an intermediate parent doesn't exist yet.
    QString url = davRootUrl();
    for (const QString &seg : dirSegments(m_cfg.remoteDir)) {
        url += enc(seg) + QLatin1Char('/');
        const auto res = co_await m_http.send(
            {.verb = QByteArrayLiteral("MKCOL"), .request = authed(url), .body = QByteArray()}, {}, token);
        if (auto e = transportFailure(res))
            co_return std::unexpected(*e);
        // 201 created; 405 = already exists; 301 = exists with a trailing slash.
        if (res->ok() || res->status == 405 || res->status == 301)
            continue;
        co_return std::unexpected(httpFailure(res->status, QStringLiteral("create folder")));
    }
    co_return {};
}

QCoro::Task<Result<void>> WebDavStorage::upload(QString localFile, QString name,
                                                              Progress onProgress,
                                                              std::stop_token token)
{
    if (auto e = co_await ensureDir(token); !e)
        co_return std::unexpected(e.error());
    const auto res = co_await m_http.send({.verb = QByteArrayLiteral("PUT"),
                                           .request = authed(fileUrl(name)),
                                           .body = UploadFile{localFile},},
                                          onProgress, token);
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (auto e = transportFailure(res))
        co_return std::unexpected(*e);
    if (!res->ok())
        co_return std::unexpected(httpFailure(res->status, QStringLiteral("upload")));
    co_return {};
}

QCoro::Task<Result<QList<WebDavStorage::RemoteFile>>>
WebDavStorage::list(std::stop_token token)
{
    HttpRequest req = authed(baseCollectionUrl());
    req.setHeader(QByteArrayLiteral("Depth"), QByteArrayLiteral("1"));
    req.setHeader(QByteArrayLiteral("Content-Type"), QByteArrayLiteral("application/xml; charset=utf-8"));
    const static QByteArray kBody = QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<d:propfind xmlns:d=\"DAV:\"><d:prop><d:displayname/><d:getcontentlength/><d:getlastmodified/></d:prop></d:propfind>");

    const auto res = co_await m_http.send(
        {.verb = QByteArrayLiteral("PROPFIND"), .request = req, .body = kBody}, {}, token);
    if (res && res->status == 404)
        co_return QList<RemoteFile>{}; // folder not created yet → no backups
    if (auto e = transportFailure(res))
        co_return std::unexpected(*e);
    if (res->status != 207 && !res->ok())
        co_return std::unexpected(httpFailure(res->status, QStringLiteral("listing")));
    co_return parsePropfind(res->body);
}

QCoro::Task<Result<void>> WebDavStorage::download(QString name, QString localFile,
                                                                Progress onProgress,
                                                                std::stop_token token)
{
    const auto res = co_await m_http.download(authed(fileUrl(name)), localFile, onProgress, token);
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (auto e = transportFailure(res))
        co_return std::unexpected(*e);
    if (!res->ok())
        co_return std::unexpected(httpFailure(res->status, QStringLiteral("download")));
    co_return {};
}

} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/Http.h"

#include <QDateTime>
#include <QList>
#include <QString>

#include <QCoro/QCoroTask>

#include <expected>
#include <functional>
#include <optional>
#include <utility>

namespace aam {

// Cloud backup destinations. Both speak WebDAV, so one client covers both — only
// the base URL and a couple of quirks differ.
enum class RemoteKind { None, YandexDisk, Nextcloud };

QString remoteKindName(RemoteKind k);     // human label ("Yandex.Disk")
QString remoteKindKey(RemoteKind k);      // stable settings key ("yandex")
RemoteKind remoteKindFromKey(const QString &s);

// Where backups are uploaded to / restored from.
struct RemoteConfig {
    RemoteKind kind = RemoteKind::None;
    QString baseUrl;   // Nextcloud server root (https://cloud.example.com); ignored for Yandex
    QString username;  // account login
    QString password;  // WebDAV app password (NOT the account password)
    QString remoteDir; // sub-collection backups live in (default "AllodsAddonBackups")

    [[nodiscard]] bool isCloud() const { return kind != RemoteKind::None; }
};

// Backup storage on a WebDAV server. All operations are QCoro tasks over an
// injected IHttpClient, so they are unit-testable with FakeHttpClient.
class WebDavStorage {
public:
    struct RemoteFile {
        QString name;
        std::optional<QDateTime> modified;
        std::optional<qint64> size; // absent when the server did not report one
    };

    WebDavStorage(IHttpClient &http, RemoteConfig cfg) : m_http(http), m_cfg(std::move(cfg)) {}

    // The collection (ends with '/') and a file within it. URL-encoded.
    [[nodiscard]] QString baseCollectionUrl() const;
    [[nodiscard]] QString fileUrl(const QString &name) const;

    using Progress = std::function<void(qint64, qint64)>;

    QCoro::Task<Result<void>> ensureDir(std::stop_token token = {});
    QCoro::Task<Result<void>> upload(QString localFile, QString name,
                                                   Progress onProgress = {},
                                                   std::stop_token token = {});
    QCoro::Task<Result<QList<RemoteFile>>> list(std::stop_token token = {});
    QCoro::Task<Result<void>> download(QString name, QString localFile,
                                                     Progress onProgress = {},
                                                     std::stop_token token = {});

    // --- pure helpers (unit-tested) -----------------------------------------
    static QString defaultBaseUrl(RemoteKind kind);
    // TokenStore key for the app password. Composite (kind+host+user) so two
    // accounts on one host don't collide and a WebDAV password never clobbers a
    // bare-host Git token. Namespaced with a "webdav:" prefix.
    static QString tokenKey(const RemoteConfig &cfg);
    // The pre-2026-06 host-only key, kept so an existing password can be migrated
    // to tokenKey() on first run.
    static QString legacyTokenKey(const RemoteConfig &cfg);
    // Parse a WebDAV PROPFIND (207 Multi-Status) body into the .zip files it lists.
    [[nodiscard]] static Result<QList<RemoteFile>> parsePropfind(const QByteArray &xml);
    // A server-supplied name reduced to a safe local basename (no path separators,
    // no "."/".."). Empty if the name can't be made safe. Use before writing a
    // downloaded backup to a local path.
    static QString sanitizedFileName(const QString &name);

private:
    [[nodiscard]] QString davRootUrl() const;                    // collection root above remoteDir (ends with '/')
    [[nodiscard]] HttpRequest authed(const QString &url) const;  // adds Basic-auth header

    IHttpClient &m_http;
    const RemoteConfig m_cfg; // fixed for the object's life: requests after a co_await use the same account
};

} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/RemoteSettings.h"

#include "core/Database.h"
#include "core/TokenStore.h"

#include <tuple>

namespace aam::RemoteSettings {

namespace {
constexpr QLatin1StringView kKind("remoteKind");
constexpr QLatin1StringView kBaseUrl("remoteBaseUrl");
constexpr QLatin1StringView kUser("remoteUser");
constexpr QLatin1StringView kDir("remoteDir");
} // namespace

RemoteConfig load(const Database &db, TokenStore &tokens)
{
    RemoteConfig c;
    c.kind = remoteKindFromKey(db.setting(kKind));
    c.baseUrl = db.setting(kBaseUrl);
    if (c.baseUrl.isEmpty())
        c.baseUrl = WebDavStorage::defaultBaseUrl(c.kind);
    c.username = db.setting(kUser);
    c.remoteDir = db.setting(kDir);
    if (c.remoteDir.isEmpty())
        c.remoteDir = kDefaultRemoteDir;
    if (!c.isCloud())
        return c;

    const QString key = WebDavStorage::tokenKey(c);
    c.password = tokens.token(key);
    const QString legacyKey = WebDavStorage::legacyTokenKey(c);
    if (c.password.isEmpty() && key != legacyKey) {
        c.password = tokens.token(legacyKey);
        // If the new key cannot be written the legacy one is still there, and
        // the move is tried again next time.
        if (!c.password.isEmpty())
            std::ignore = tokens.setToken(key, c.password);
    }
    return c;
}

Result<void> saveWithoutPassword(Database &db, const RemoteConfig &config)
{
    return db.setSettings({{kKind, remoteKindKey(config.kind)},
                           {kBaseUrl, config.baseUrl.trimmed()},
                           {kUser, config.username.trimmed()},
                           {kDir, config.remoteDir.trimmed()},});
}

Result<void> save(Database &db, TokenStore &tokens, const RemoteConfig &config)
{
    if (auto e = saveWithoutPassword(db, config); !e)
        return e;
    if (!config.isCloud())
        return {};
    // The key is derived from what was just saved (trimmed kind/host/user).
    RemoteConfig saved = config;
    saved.baseUrl = config.baseUrl.trimmed();
    saved.username = config.username.trimmed();
    return tokens.setToken(WebDavStorage::tokenKey(saved), config.password);
}

} // namespace aam::RemoteSettings

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"

#include <QHash>
#include <QString>

#include <expected>

namespace aam {

// Per-host credential store (GitHub Bearer / GitLab PRIVATE-TOKEN). When
// QtKeychain is available tokens go to the OS secret store and the config file
// holds only host markers; otherwise tokens fall back to the 0600 JSON file.
// Loaded into memory at construction; token() is synchronous.
class TokenStore {
public:
    // Where tokens live between runs. Memory keeps them for this object only —
    // nothing is read from or written to the keychain or the config file.
    enum class Backing { OsStore, Memory };

    explicit TokenStore(Backing backing = Backing::OsStore);

    [[nodiscard]] QString token(const QString &host) const;
    [[nodiscard]] bool hasToken(const QString &host) const;
    // Store `token` for `host` (an empty token forgets it). Persists unless the
    // backing is Memory; on failure the previous token stays in effect.
    [[nodiscard]] Result<void> setToken(const QString &host, const QString &token);

    [[nodiscard]] static QString filePath();

private:
    void load();

    QHash<QString, QString> m_tokens;
    Backing m_backing;
};

} // namespace aam

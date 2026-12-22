// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/RemoteStorage.h"

namespace aam {

class Database;
class TokenStore;

// Where the cloud-backup configuration lives between runs: kind, URL, user and
// folder in the settings table, the app password in the token store. One reader
// and one writer for the GUI and the command line, so the two cannot disagree
// about keys or defaults.
namespace RemoteSettings {

// The folder backups go to when the user has not chosen one.
inline constexpr QLatin1StringView kDefaultRemoteDir("AllodsAddonBackups");

// The saved configuration, with defaults filled in and the password looked up.
// A password stored by a version that keyed it by host alone is moved to the
// per-account key on the way (best effort; retried on the next call).
[[nodiscard]] RemoteConfig load(const Database &db, TokenStore &tokens);

// Store everything but the password (the four settings go in one transaction).
[[nodiscard]] Result<void> saveWithoutPassword(Database &db, const RemoteConfig &config);

// Store the configuration and, for a cloud kind, its password.
[[nodiscard]] Result<void> save(Database &db, TokenStore &tokens, const RemoteConfig &config);

} // namespace RemoteSettings
} // namespace aam

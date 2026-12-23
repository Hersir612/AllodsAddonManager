// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/Types.h"

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <optional>
#include <span>
#include <utility>

namespace aam {

using SettingsBatch = QList<std::pair<QString, QString>>;

// Persistent provenance store (SQLite). The DB — not the manifest — is the
// source of truth for "what we installed and from where". One connection, used
// from the UI thread only (QSqlDatabase connections are not thread-shareable).
class Database {
public:
    Database();
    ~Database();
    Database(const Database &) = delete("owns a database connection");
    Database &operator=(const Database &) = delete("owns a database connection");
    Database(Database &&) = delete("owns a database connection");
    Database &operator=(Database &&) = delete("owns a database connection");

    // Open (creating the file and schema if absent). Until this succeeds reads
    // return nothing and writes return an error; they never crash.
    [[nodiscard]] Result<void> open(const QString &dbPath);
    [[nodiscard]] bool isOpen() const noexcept { return m_open; }

    [[nodiscard]] Result<void> upsert(const InstalledAddon &a);
    [[nodiscard]] Result<void> upsertMany(std::span<const InstalledAddon> addons);
    [[nodiscard]] std::optional<InstalledAddon> get(const QString &name) const;
    [[nodiscard]] QList<InstalledAddon> all() const;
    // (name, install_path) of every row, including rows whose provenance JSON
    // cannot be parsed as a managed addon.
    [[nodiscard]] Result<QList<std::pair<QString, QString>>> installPathOwners() const;
    [[nodiscard]] Result<void> remove(const QString &name);

    [[nodiscard]] Result<bool> hasProfileData() const;
    // One snapshot. Absent keys are omitted and failed reads return an error.
    [[nodiscard]] Result<QMap<QString, QString>> readSettings(const QStringList &keys) const;
    [[nodiscard]] QString setting(const QString &key, const QString &def = {}) const;
    [[nodiscard]] Result<void> setSetting(const QString &key, const QString &value);
    // Several settings in one transaction: all of them are stored, or none.
    [[nodiscard]] Result<void> setSettings(const SettingsBatch &values);

private:
    QString m_connName;
    bool m_open = false;
};

} // namespace aam

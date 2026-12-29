// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/FsUtil.h"
#include "core/Types.h"

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>
#include <vector>
#include <span>
#include <utility>

class QLockFile;

namespace aam {

struct Profile {
    qint64 id = 0;
    QString name;
    QString root;
};

enum class ProfileSelection { Session, Remember };
enum class ConfirmRecovery { No, Yes };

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

    [[nodiscard]] QList<Profile> profiles() const;
    [[nodiscard]] qint64 profileId() const noexcept { return m_profile; }
    [[nodiscard]] Result<void> selectProfile(const QString &root, ProfileSelection selection = ProfileSelection::Session);
    [[nodiscard]] Result<QMap<QString, QString>> selectProfileWithSettings(
        const QString &root, ProfileSelection selection, const QStringList &snapshotKeys);
    [[nodiscard]] Result<void> renameProfile(qint64 id, const QString &name);
    [[nodiscard]] Result<void> deleteProfile(qint64 id);
    [[nodiscard]] QStringList unassigned() const;
    [[nodiscard]] Result<void> assign(const QString &name, const QString &folder);

    // Holds the cross-process file-operation lock until unlockFiles() (idempotent).
    [[nodiscard]] Result<void> lockFiles();
    void unlockFiles();

    using Swaps = std::vector<FsUtil::FileSwap>;
    [[nodiscard]] Result<void> applyFiles(const Swaps &pairs, std::span<const InstalledAddon> addons,
                                          std::optional<QString> removeName = std::nullopt);
    [[nodiscard]] Result<void> recoverFiles(ConfirmRecovery confirm = ConfirmRecovery::No);

    [[nodiscard]] Result<void> upsert(const InstalledAddon &a);
    [[nodiscard]] Result<void> upsertMany(std::span<const InstalledAddon> addons);
    [[nodiscard]] std::optional<InstalledAddon> get(const QString &name) const;
    [[nodiscard]] QList<InstalledAddon> all() const;
    [[nodiscard]] Result<QList<InstalledAddon>> readAll() const;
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

    struct ProfileEdit {
        QString root;
        std::optional<QString> name;
        SettingsBatch values;
    };
    // Persist the selected client and its edits together with shared preferences.
    // Read the new client's settings before committing, so a failed read also rolls back the switch.
    [[nodiscard]] Result<QMap<QString, QString>> savePreferences(SettingsBatch shared, const ProfileEdit &edit,
                                                               const QStringList &snapshotKeys);

private:
    [[nodiscard]] Result<QMap<QString, QString>> readSettingsFor(qint64 profile, const QStringList &keys) const;
    [[nodiscard]] Result<qint64> resolveProfile(const QString &path, ProfileSelection selection) const;
    [[nodiscard]] Result<qint64> preparePreferences(SettingsBatch &shared, const ProfileEdit &edit);
    [[nodiscard]] Result<void> writeSettings(const SettingsBatch &values, qint64 profile) const;
    enum class JournalMode { No, Yes };
    [[nodiscard]] Result<void> initializeSchema();
    [[nodiscard]] Result<void> writeAddons(std::span<const InstalledAddon> addons, std::optional<QString> removeName,
                                          JournalMode journaled);
    qint64 m_profile = 1;
    QString m_connName;
    std::unique_ptr<QLockFile> m_fileLock;
    bool m_open = false;
};

} // namespace aam

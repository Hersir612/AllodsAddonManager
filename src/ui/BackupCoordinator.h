// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/OperationManager.h"

#include "application/BackupService.h"

#include <QCoro/QCoroTask>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <stop_token>

namespace aam {

class IHttpClient;
class TokenStore;
class Database;
class AddonTableModel;


// Owns the backup / restore / cloud-storage concern, extracted from
// AddonController. Holds references to the shared services (the controller is the
// composition root); reports progress via status(), cloud listings via
// remoteBackupsListed(), and asks the controller to refresh the installed list
// via needsRescan() after a restore. Cancellation flows through the stop_token
// the controller passes in, so the global Cancel still aborts backup work.
class BackupCoordinator : public QObject {
    Q_OBJECT
public:
    BackupCoordinator(IHttpClient &http, TokenStore &tokens, Database &db,
                      AddonTableModel *installed, OperationManager *busy,
                      std::move_only_function<QString()> addonsRoot, QObject *parent = nullptr);

    // Folder backups are written into (default: <Documents>/AllodsAddonBackups).
    [[nodiscard]] QString backupRoot() const;
    void setBackupRoot(const QString &path);

    // Cloud backup storage (Yandex.Disk / Nextcloud over WebDAV).
    [[nodiscard]] RemoteConfig remoteConfig() const;           // password pulled from TokenStore
    void setRemoteConfig(const RemoteConfig &c);  // persists settings + password
    [[nodiscard]] bool hasRemote() const { return remoteConfig().isCloud(); }

    void backupAll(std::stop_token token);
    void backupSelected(const QStringList &names, std::stop_token token); // checkbox-selected addons only
    void restore(const QString &zip, std::optional<BackupService::Selection> selection, std::stop_token token);
    void fetchRemoteBackups(std::stop_token token);
    void previewRemote(const QString &name, std::stop_token token);
    void clearPreview() { ++m_previewGeneration; m_preview = {}; }

signals:
    void status(const QString &msg);
    void progressStatus(const QString &msg);
    void recoveryRequired(const aam::Error &error);
    void remoteBackupsListed(const QList<WebDavStorage::RemoteFile> &files, const QString &error);
    void previewReady(const QString &path);
    void backupCreated();
    void needsRescan(); // a restore changed the on-disk addon set

private:
    QCoro::Task<void> doBackup(QStringList names, std::stop_token token);
    QCoro::Task<void> uploadBackup(RemoteConfig remote, QString path, int addonCount, std::stop_token token);
    QCoro::Task<void> doRestore(BackupService::Archive archive, std::optional<BackupService::Selection> selection,
                                 std::stop_token token);
    QCoro::Task<void> doFetchRemoteBackups(std::stop_token token);
    QCoro::Task<void> doPreviewRemote(QString name, std::stop_token token);

    BackupService::Archive m_preview;
    quint64 m_previewGeneration = 0;
    IHttpClient &m_http;
    TokenStore &m_tokens;
    Database &m_db;
    AddonTableModel *m_installed;
    OperationManager *m_busy;
    std::move_only_function<QString()> m_addonsRoot;
};

} // namespace aam

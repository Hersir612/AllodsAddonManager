// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/BackupCoordinator.h"
#include "ui/SettingsKeys.h"

#include "core/RemoteSettings.h"

#include "application/BackupService.h"
#include "core/Database.h"
#include "core/Http.h"
#include "core/Progress.h"
#include "core/TokenStore.h"
#include "ui/AddonTableModel.h"
#include "application/OperationManager.h"

#include <QFileInfo>
#include <QPointer>
#include <QScopeGuard>

#include <optional>
#include <utility>

namespace aam {

namespace {
[[nodiscard]] QString backupProblem(const Error &error)
{
    if (error.kind == Error::Kind::BackupLocation)
        return BackupCoordinator::tr("Choose a ZIP location outside the selected Addons and Configs folders.");
    return error.message;
}
} // namespace

BackupCoordinator::BackupCoordinator(IHttpClient &http, TokenStore &tokens, Database &db,
                                     AddonTableModel *installed, OperationManager *busy,
                                     std::move_only_function<QString()> addonsRoot, QObject *parent)
    : QObject(parent)
    , m_http(http)
    , m_tokens(tokens)
    , m_db(db)
    , m_installed(installed)
    , m_busy(busy)
    , m_addonsRoot(std::move(addonsRoot))
{
}

QString BackupCoordinator::backupRoot() const
{
    const auto path = m_db.setting(SettingsKeys::kBackupRoot);
    return path.isEmpty() ? BackupService::defaultDirectory(m_db.profileId()) : path;
}

void BackupCoordinator::setBackupRoot(const QString &path)
{
    if (const auto e = m_db.setSetting(SettingsKeys::kBackupRoot, path.trimmed()); !e)
        emit status(e.error().message);
}

RemoteConfig BackupCoordinator::remoteConfig() const
{
    return RemoteSettings::load(m_db, m_tokens);
}

void BackupCoordinator::setRemoteConfig(const RemoteConfig &c)
{
    if (const auto e = RemoteSettings::save(m_db, m_tokens, c); !e)
        emit status(tr("Could not save the cloud settings: %1").arg(e.error().message));
}

void BackupCoordinator::backupAll(std::stop_token token)
{
    QCoro::connect(doBackup({}, std::move(token)), this, [] {});
}

void BackupCoordinator::backupSelected(const QStringList &names, std::stop_token token)
{
    if (names.isEmpty()) {
        emit status(tr("No addons selected"));
        return;
    }
    QCoro::connect(doBackup(names, std::move(token)), this, [] {});
}

void BackupCoordinator::restore(const QString &zip, std::optional<BackupService::Selection> selection,
                                        std::stop_token token)
{
    if (zip.isEmpty())
        return;
    auto archive = zip == m_preview.path ? m_preview : BackupService::Archive{.path = zip, .scratch = {}};
    QCoro::connect(doRestore(std::move(archive), std::move(selection), std::move(token)), this, [] {});
}

void BackupCoordinator::fetchRemoteBackups(std::stop_token token)
{
    QCoro::connect(doFetchRemoteBackups(std::move(token)), this, [] {});
}

void BackupCoordinator::previewRemote(const QString &name, std::stop_token token)
{
    if (name.isEmpty())
        return;
    QCoro::connect(doPreviewRemote(name, std::move(token)), this, [] {});
}

QCoro::Task<void> BackupCoordinator::doBackup(QStringList names, std::stop_token token)
{
    QList<InstalledAddon> inventory;
    for (int i = 0; i < m_installed->rowCount(); ++i) {
        if (const auto *row = m_installed->rowAt(i); row && !row->missing)
            inventory.append(row->installed);
    }
    auto items = BackupService::itemsFor(m_db, inventory, names);
    if (!items) {
        emit status(tr("Backup failed: %1").arg(items.error().message));
        co_return;
    }
    if (items->empty()) {
        emit status(tr("Nothing to back up"));
        co_return;
    }

    const QStringList keys{QStringLiteral("backup")};
    if (!m_busy->acquire(keys)) {
        emit status(tr("Another file operation is running"));
        co_return;
    }
    const QString addonsRoot = m_addonsRoot();
    const BusyScope guard(m_busy);
    const auto unlock = qScopeGuard([manager = QPointer(m_busy), keys] {
        if (manager)
            manager->release(keys);
    });
    const auto directory = backupRoot();
    RemoteConfig remote = remoteConfig();
    const QPointer<BackupCoordinator> self(this);
    emit status(tr("Backing up %n addon(s)…", nullptr, static_cast<int>(items->size())));
    const auto res = co_await BackupService::createAsync(addonsRoot, std::move(*items), directory, token);
    if (!self)
        co_return;
    if (!res) {
        emit status(res.error().kind == Error::Kind::Cancelled
                        ? tr("Cancelled")
                        : tr("Backup failed: %1").arg(backupProblem(res.error())));
        co_return;
    }

    emit backupCreated();
    if (!self)
        co_return;
    // Local backup is done; if a cloud is configured, upload a copy there too.
    if (remote.isCloud()) {
        co_await uploadBackup(std::move(remote), res->path, res->addonCount, token);
        co_return;
    }

    emit status(tr("Backed up %n addon(s) → %1", nullptr, res->addonCount).arg(res->path));
}

QCoro::Task<void> BackupCoordinator::uploadBackup(RemoteConfig remote, QString path, int addonCount,
                                                 std::stop_token token)
{
    const QPointer<BackupCoordinator> self(this);
    const QString provider = remoteKindName(remote.kind);
    if (remote.password.isEmpty()) {
        emit status(tr("Backed up locally → %1 (set the %2 app password in Settings to upload)")
                        .arg(path, provider));
        co_return;
    }
    emit status(tr("Uploading backup to %1…").arg(provider));
    if (!self)
        co_return;
    WebDavStorage store(m_http, std::move(remote));
    const QString fileName = QFileInfo(path).fileName();
    const auto up = co_await store.upload(
        path, fileName,
        [self, fileName](qint64 sent, qint64 total) {
            if (const auto percent = percentOf(sent, total); self && percent)
                emit self->progressStatus(tr("Uploading %1… %2%").arg(fileName).arg(*percent));
        },
        token);
    if (!self)
        co_return;
    if (token.stop_requested()) {
        emit status(tr("Cancelled (local backup kept: %1)").arg(path));
    } else if (!up) {
        emit status(tr("Backed up locally → %1; cloud upload failed: %2").arg(path, up.error().message));
    } else {
        emit status(tr("Backed up %n addon(s) → %1 + uploaded to %2", nullptr, addonCount).arg(path, provider));
    }
}

QCoro::Task<void> BackupCoordinator::doRestore(BackupService::Archive archive,
                                                std::optional<BackupService::Selection> selection,
                                                std::stop_token token)
{
    const auto root = m_addonsRoot();
    if (root.isEmpty()) {
        emit status(tr("Set the Addons folder first (Settings)"));
        co_return;
    }
    const QPointer<BackupCoordinator> self(this);
    const QStringList keys{QStringLiteral("restore")};
    if (!m_busy->acquire(keys)) {
        emit status(tr("Another file operation is running"));
        co_return;
    }
    const BusyScope guard(m_busy);
    const auto unlock = qScopeGuard([manager = QPointer(m_busy), keys] {
        if (manager)
            manager->release(keys);
    });
    emit status(tr("Restoring from %1…").arg(QFileInfo(archive.path).fileName()));
    if (!self)
        co_return;
    const auto res = co_await BackupService::restoreAsync(this, &m_db, std::move(archive), root,
                                                         std::move(selection), token);
    if (!self)
        co_return;
    if (!res) {
        emit status(res.error().kind == Error::Kind::Cancelled
                        ? tr("Cancelled")
                        : tr("Restore failed: %1").arg(backupProblem(res.error())));
        if (self && res.error().kind == Error::Kind::RecoveryRequired)
            emit recoveryRequired(res.error());
    } else {
        emit status(tr("Restored %n addon(s) from backup", nullptr, static_cast<int>(res->size())));
    }
    if (self)
        emit needsRescan();
}

QCoro::Task<void> BackupCoordinator::doFetchRemoteBackups(std::stop_token token)
{
    const RemoteConfig rc = remoteConfig();
    if (!rc.isCloud()) {
        emit remoteBackupsListed({}, tr("No cloud storage configured (see Settings)"));
        co_return;
    }
    if (rc.password.isEmpty()) {
        emit remoteBackupsListed({}, tr("No %1 app password set (see Settings)")
                                         .arg(remoteKindName(rc.kind)));
        co_return;
    }
    const QPointer<BackupCoordinator> self(this);
    const BusyScope guard(m_busy);
    emit status(tr("Listing backups on %1…").arg(remoteKindName(rc.kind)));
    if (!self)
        co_return;
    WebDavStorage store(m_http, rc);
    const auto res = co_await store.list(token);
    if (!self || token.stop_requested())
        co_return;
    if (!res) {
        emit remoteBackupsListed({}, res.error().message);
        co_return;
    }
    emit remoteBackupsListed(*res, QString());
}

QCoro::Task<void> BackupCoordinator::doPreviewRemote(QString name, std::stop_token token)
{
    const RemoteConfig rc = remoteConfig();
    if (!rc.isCloud()) {
        emit status(tr("No cloud storage configured"));
        co_return;
    }
    // Check the destination before spending a download.
    if (m_addonsRoot().trimmed().isEmpty()) {
        emit status(tr("Set the Addons folder first (Settings)"));
        co_return;
    }
    const auto generation = ++m_previewGeneration;
    const QPointer<BackupCoordinator> self(this);
    const BusyScope guard(m_busy);
    emit status(tr("Downloading %1 from %2…").arg(name, remoteKindName(rc.kind)));
    if (!self)
        co_return;
    auto dl = co_await BackupService::downloadPreview(
        {m_http, rc}, name,
        [self, name](qint64 rec, qint64 total) {
            if (const auto percent = percentOf(rec, total); self && percent)
                emit self->progressStatus(tr("Downloading %1… %2%").arg(name).arg(*percent));
        },
        token);
    if (!self || generation != m_previewGeneration)
        co_return;
    if (!dl) {
        emit status(dl.error().kind == Error::Kind::Cancelled
                        ? tr("Cancelled")
                        : tr("Download failed: %1").arg(dl.error().message));
        co_return;
    }
    if (!token.stop_requested()) {
        m_preview = std::move(*dl);
        const auto path = m_preview.path;
        emit previewReady(path);
    }
}

} // namespace aam

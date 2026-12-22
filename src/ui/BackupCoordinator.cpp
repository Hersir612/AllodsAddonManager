// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/BackupCoordinator.h"
#include "ui/SettingsKeys.h"

#include "core/RemoteSettings.h"

#include "core/BackupService.h"
#include "core/Database.h"
#include "core/Http.h"
#include "core/Progress.h"
#include "core/TokenStore.h"
#include "ui/AddonTableModel.h"
#include "ui/BusyTracker.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QFuture>
#include <QPromise>

#include <QtConcurrent/QtConcurrentRun>

#include <QCoro/QCoroFuture>

#include <algorithm>
#include <optional>
#include <vector>
#include <tuple>

namespace aam {

BackupCoordinator::BackupCoordinator(IHttpClient &http, TokenStore &tokens, Database &db,
                                     AddonTableModel *installed, BusyTracker *busy,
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
    QString v = m_db.setting(SettingsKeys::kBackupRoot);
    if (!v.isEmpty())
        return v;
    return QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
        .filePath(RemoteSettings::kDefaultRemoteDir);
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
    QCoro::connect(doRestore(zip, std::move(selection), std::move(token), m_preview), this, [] {});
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
    // Resolve the rows to back up (skip missing-on-disk ones). The item name is
    // the on-disk folder name, which is also the Configs/<name> directory name.
    std::vector<BackupService::Item> items;
    for (int i = 0; i < m_installed->rowCount(); ++i) {
        const AddonRow *r = m_installed->rowAt(i);
        if (!r || r->missing)
            continue;
        if (!names.isEmpty() && !names.contains(r->name))
            continue;
        if (!names.isEmpty() && r->ambiguous) {
            emit status(tr("Cannot identify %1 uniquely. Refresh the addon list.").arg(r->name));
            co_return;
        }
        BackupService::Item it;
        it.name = r->path.isEmpty() ? r->name : QFileInfo(r->path).fileName();
        it.version = r->installedVersion;
        it.source = r->source();
        items.push_back(std::move(it));
    }
    if (items.empty()) {
        emit status(tr("Nothing to back up"));
        co_return;
    }

    const QString dir = backupRoot();
    QDir().mkpath(dir);
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    const QString base = (items.size() == 1) ? items.front().name : QStringLiteral("AllodsAddons");
    const QString dest =
        QDir(dir).filePath(base + QStringLiteral("-backup-") + stamp + QStringLiteral(".zip"));

    RemoteConfig remote = remoteConfig(); // bind this operation to the settings at launch
    const QPointer<BackupCoordinator> self(this);
    const BusyScope guard(m_busy);
    emit status(tr("Backing up %n addon(s)…", nullptr, static_cast<int>(items.size())));

    const QString addonsRoot = m_addonsRoot();
    const QString toolVersion = QApplication::applicationVersion();
    using BkResult = Result<BackupService::Summary>;
    // The worker is cancelled through the stop token, never through the future:
    // a cancelled QFuture drops the result its promise is given, and awaiting it
    // then reads a result that is not there.
    const QFuture<BkResult> future = QtConcurrent::run(
        [addonsRoot, items, dest, toolVersion, token](QPromise<BkResult> &promise) {
            promise.addResult(BackupService::backup(
                addonsRoot, items, dest, toolVersion,
                [&token](qint64, qint64) { return !token.stop_requested(); }));
        });

    const BkResult res = co_await qCoro(future).takeResult();
    if (!self)
        co_return;
    if (!res) {
        emit status(res.error().kind == Error::Kind::Cancelled
                        ? tr("Cancelled")
                        : tr("Backup failed: %1").arg(res.error().message));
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

namespace {
// Match a backup entry (which names a folder) to one DB row by exact folder
// first, then case-insensitively; never guess when more than one matches.
[[nodiscard]] std::optional<InstalledAddon> uniqueFolderRow(const QList<InstalledAddon> &tracked,
                                                           const QString &entryName)
{
    QList<InstalledAddon> exact;
    QList<InstalledAddon> folded;
    for (const auto &row : tracked) {
        const QString folder = row.folderName.isEmpty() ? QFileInfo(row.path).fileName() : row.folderName;
        if (folder == entryName)
            exact.append(row);
        else if (folder.compare(entryName, Qt::CaseInsensitive) == 0)
            folded.append(row);
    }
    const QList<InstalledAddon> &matches = exact.isEmpty() ? folded : exact;
    if (matches.size() != 1)
        return std::nullopt;
    return matches.first();
}

[[nodiscard]] QStringList reconcileRestoredProvenance(Database &db,
                                                     const QList<BackupService::Entry> &entries)
{
    const QList<InstalledAddon> tracked = db.all();
    QStringList failedNames;
    for (const BackupService::Entry &entry : entries) {
        const auto match = uniqueFolderRow(tracked, entry.name);
        if (!match)
            continue;
        auto row = *match;
        row.trackedVersion = entry.version; // even empty: a stale higher version must not survive
        row.revision.clear();
        row.revisions.clear();
        if (entry.source.isValid())
            row.sourceRef = entry.source;
        if (const auto saved = db.upsert(row); !saved)
            failedNames << entry.name;
    }
    return failedNames;
}
} // namespace

QCoro::Task<void> BackupCoordinator::doRestore(QString zip, std::optional<BackupService::Selection> selection,
                                                std::stop_token token, std::shared_ptr<QTemporaryDir> lifetime)
{
    if (m_addonsRoot().isEmpty()) {
        emit status(tr("Set the Addons folder first (Settings)"));
        co_return;
    }
    const QPointer<BackupCoordinator> self(this);
    const BusyScope guard(m_busy);
    emit status(tr("Restoring from %1…").arg(QFileInfo(zip).fileName()));

    const QString addonsRoot = m_addonsRoot();
    using RsResult = Result<QList<BackupService::Entry>>;
    // Cancelled through the stop token, never through the future (see doBackup).
    const QFuture<RsResult> future = QtConcurrent::run(
        [zip, addonsRoot, selection, token, lifetime](QPromise<RsResult> &promise) {
            Q_UNUSED(lifetime)
            const auto progress = [&token](qint64, qint64) { return !token.stop_requested(); };
            promise.addResult(selection ? BackupService::restoreSelected(zip, addonsRoot, *selection, progress)
                                        : BackupService::restore(zip, addonsRoot, {}, progress));
        });

    const RsResult res = co_await qCoro(future).takeResult();
    if (!self)
        co_return;
    if (!res) {
        emit status(res.error().kind == Error::Kind::Cancelled
                        ? tr("Cancelled")
                        : tr("Restore failed: %1").arg(res.error().message));
        if (res.error().kind == Error::Kind::RecoveryRequired)
            emit recoveryRequired(res.error());
        emit needsRescan();
        co_return;
    }
    // The backup manifest does not record commit SHAs, and its version is what
    // is on disk now: drop any stale tracked SHAs (the restored files cannot
    // claim to match them) and re-track the backed-up version. An Entry names
    // a FOLDER, not a manifest name, and the DB row for a folder is not always
    // the row of the same name ("Meter" in folder "Meter-main"); match by
    // folder and touch the row only when exactly one matches — with several,
    // guessing would overwrite another addon's provenance. New rows are not
    // invented either: provenance is only reconciled for tracked addons.
    const QStringList failedNames = reconcileRestoredProvenance(m_db, *res);
    if (failedNames.isEmpty()) {
        emit status(tr("Restored %n addon(s) from backup", nullptr, static_cast<int>(res->size())));
    } else {
        emit status(tr("Restored %n addon(s) from backup; provenance was not saved for: %1",
                       nullptr, static_cast<int>(res->size()))
                        .arg(failedNames.join(QStringLiteral(", "))));
    }
    emit needsRescan(); // pick up restored files + provenance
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
    // The remote name is server-supplied — reduce it to a safe local basename
    // before using it as a file path (guards against path traversal).
    const QString safe = WebDavStorage::sanitizedFileName(name);
    if (safe.isEmpty()) {
        emit status(tr("Invalid backup name"));
        co_return;
    }
    const QPointer<BackupCoordinator> self(this);
    const BusyScope guard(m_busy);
    emit status(tr("Downloading %1 from %2…").arg(name, remoteKindName(rc.kind)));
    WebDavStorage store(m_http, rc);
    // A private scratch directory with a generated name, not a predictable file
    // in the shared temp dir that another local user could plant or swap. It is
    // retained until the preview closes and any active restore finishes.
    auto scratch = std::make_shared<QTemporaryDir>();
    if (!scratch->isValid()) {
        emit status(tr("Download failed: %1").arg(scratch->errorString()));
        co_return;
    }
    const QString tmp = scratch->filePath(safe);
    const auto dl = co_await store.download(
        name, tmp,
        [self, name](qint64 rec, qint64 total) {
            if (const auto percent = percentOf(rec, total); self && percent)
                emit self->progressStatus(tr("Downloading %1… %2%").arg(name).arg(*percent));
        },
        token);
    if (!self)
        co_return;
    if (!dl) {
        emit status(dl.error().kind == Error::Kind::Cancelled
                        ? tr("Cancelled")
                        : tr("Download failed: %1").arg(dl.error().message));
        co_return;
    }
    if (!token.stop_requested()) {
        m_preview = std::move(scratch);
        emit previewReady(tmp);
    }
}

} // namespace aam

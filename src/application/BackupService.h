// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/BackupService.h"
#include "core/RemoteStorage.h"

#include <QObject>
#include <QPointer>
#include <memory>

namespace aam {
class Database;

namespace BackupService {

// Match a UI selection or CLI arguments against the on-disk inventory. Look up
// provenance once on the thread that owns the database, before dispatching work.
[[nodiscard]] Result<std::vector<Item>> itemsFor(const Database &db, const QList<InstalledAddon> &inventory,
                                                  const QStringList &names = {});
[[nodiscard]] QString defaultDirectory(qint64 profile);
[[nodiscard]] QCoro::Task<Result<Summary>> createAsync(QString root, std::vector<Item> items,
                                                        QString directory, std::stop_token token);

// A downloaded ZIP stays available while a preview or a restore still uses it.
// For a local archive only the path is set.
struct Archive {
    QString path;
    std::shared_ptr<QTemporaryDir> scratch;
};
[[nodiscard]] QCoro::Task<Result<Archive>> downloadPreview(WebDavStorage store, QString name,
                                                            WebDavStorage::Progress progress, std::stop_token token);

// Only the caller's thread may commit. The owner guards the lifetime of the
// borrowed database while a worker extracts and validates the archive.
[[nodiscard]] QCoro::Task<Result<QList<Entry>>> restoreAsync(QPointer<QObject> owner, Database *db, Archive archive,
                                                             QString root, std::optional<Selection> selection,
                                                             std::stop_token token);
[[nodiscard]] Result<QList<Entry>> commit(Database &db, PreparedRestore staging);
[[nodiscard]] Result<QList<Entry>> restoreTracked(Database &db, const QString &zip, const QString &root,
                                                  const QStringList &names = {});
} // namespace BackupService
} // namespace aam

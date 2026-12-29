// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/BackupService.h"

#include "core/Database.h"
#include "core/FolderName.h"
#include "core/FsUtil.h"
#include "core/RemoteSettings.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QPointer>
#include <QStandardPaths>
#include <QUuid>
#include <QCoro/QCoroFuture>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>

namespace aam::BackupService {
using namespace Qt::StringLiterals;
namespace {
QString recordedFolder(const InstalledAddon &row)
{
    return row.folderName.isEmpty() ? QFileInfo(row.path).fileName() : row.folderName;
}

// A null value means more than one record claims this key.
using FolderIndex = QHash<QString, const InstalledAddon *>;
void indexFolder(FolderIndex &index, const QString &key, const InstalledAddon &row)
{
    const auto entry = index.tryEmplace(key, &row);
    if (!entry.inserted)
        entry.iterator.value() = nullptr;
}

Result<bool> matchRequested(QHash<QString, QString> &requested, const QString &name, const QString &folder)
{
    if (requested.isEmpty())
        return true;
    bool selected = false;
    for (const auto &alias : {name, folder}) {
        const auto match = requested.find(alias.toCaseFolded());
        if (match == requested.end())
            continue;
        if (!match->isEmpty() && *match != folder)
            return std::unexpected(Error::parse(u"Ambiguous addon: %1"_s.arg(alias)));
        *match = folder;
        selected = true;
    }
    return selected;
}

} // namespace

Result<std::vector<Item>> itemsFor(const Database &db, const QList<InstalledAddon> &inventory, const QStringList &names)
{
    const auto tracked = db.readAll();
    if (!tracked)
        return std::unexpected(tracked.error());
    QHash<QString, const InstalledAddon *> records;
    for (const auto &row : *tracked)
        records.insert(row.name, &row);

    // A name can be both a manifest name and a directory name. A selection
    // must resolve to one folder. A full backup keeps all physical folders.
    QHash<QString, QString> requested;
    for (const auto &name : names)
        requested.insert(name.toCaseFolded(), QString());
    std::vector<Item> items;
    for (const auto &addon : inventory) {
        const auto folder = addon.path.isEmpty() ? addon.folderName : QFileInfo(addon.path).fileName();
        if (folder.isEmpty())
            continue;
        const auto selected = matchRequested(requested, addon.name, folder);
        if (!selected)
            return std::unexpected(selected.error());
        if (!*selected)
            continue;
        Item item{.name = folder, .version = addon.manifestVersion, .source = {}};
        if (const auto *row = records.value(addon.name);
            row && FsUtil::pathKey(recordedFolder(*row)) == FsUtil::pathKey(folder)) {
            if (!row->trackedVersion.isEmpty())
                item.version = row->trackedVersion;
            item.source = row->sourceRef;
        }
        items.push_back(std::move(item));
    }
    for (const auto &name : names)
        if (requested.value(name.toCaseFolded()).isEmpty())
            return std::unexpected(Error::notFound(u"Addon not found: %1"_s.arg(name)));
    return items;
}

QString defaultDirectory(qint64 profile)
{
    const auto base = QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
                          .filePath(RemoteSettings::kDefaultRemoteDir);
    // Keep pre-profile backups visible for the original client.
    return profile == 1 ? base : QDir(base).filePath(QString::number(profile));
}

QCoro::Task<Result<Summary>> createAsync(QString root, std::vector<Item> items, QString directory,
                                         std::stop_token token)
{
    const auto version = QCoreApplication::applicationVersion();
    const auto future = QtConcurrent::run([root, snapshot = std::move(items), directory, version, token] -> Result<Summary> {
        if (token.stop_requested())
            return std::unexpected(Error::cancelled());
        const auto stamp = QDateTime::currentDateTime().toString(u"yyyyMMdd-HHmmss"_s);
        // Keep the final 15 characters of the stem readable by older cloud listings.
        const auto id = QUuid::createUuid().toString(QUuid::Id128).first(12);
        const auto suffix = u"-backup-" + id + u'-' + stamp + u".zip";
        const auto base = snapshot.size() == 1 && snapshot.front().name.size() + suffix.size() <= FolderName::kMaxLength
            ? snapshot.front().name : u"AllodsAddons"_s;
        const auto name = FolderName::parse(base + suffix);
        if (!name || root.trimmed().isEmpty() || directory.trimmed().isEmpty())
            return std::unexpected(Error::io(u"Invalid backup path"_s));
        return backup(root, snapshot, QDir(directory).filePath(name->toString()), version,
                      [&token](qint64, qint64) { return !token.stop_requested(); }, Publish::CreateNew);
    });
    co_return co_await qCoro(future).takeResult();
}

QCoro::Task<Result<Archive>> downloadPreview(WebDavStorage store, QString name,
                                             WebDavStorage::Progress progress, std::stop_token token)
{
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    const auto safe = FolderName::parse(WebDavStorage::sanitizedFileName(name));
    if (!safe)
        co_return std::unexpected(Error::parse(u"Invalid backup name"_s));
    auto scratch = std::make_shared<QTemporaryDir>();
    if (!scratch->isValid())
        co_return std::unexpected(Error::io(scratch->errorString()));
    const auto path = scratch->filePath(safe->toString());
    const auto result = co_await store.download(std::move(name), path, std::move(progress), token);
    if (!result)
        co_return std::unexpected(result.error());
    co_return Archive{.path = path, .scratch = std::move(scratch)};
}

QCoro::Task<Result<QList<Entry>>> restoreAsync(QPointer<QObject> owner, Database *db, Archive archive, QString root,
                                               std::optional<Selection> selection, std::stop_token token)
{
    if (!owner || !db || token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    const auto profile = db->profileId();
    // Keep the private download directory on the worker, even if the preview
    // closes or its owner is destroyed while extraction is queued.
    const auto future = QtConcurrent::run([zip = std::move(archive), root, parts = std::move(selection), token] {
        const auto progress = [&token](qint64, qint64) { return !token.stop_requested(); };
        return prepareRestore(zip.path, root, {}, parts, progress, token);
    });
    auto prepared = co_await qCoro(future).takeResult();
    if (!owner || token.stop_requested() || db->profileId() != profile)
        co_return std::unexpected(Error::cancelled());
    if (!prepared)
        co_return std::unexpected(prepared.error());
    co_return commit(*db, std::move(*prepared));
}

Result<QList<Entry>> commit(Database &db, PreparedRestore staging)
{
    const auto &entries = staging.entries();
    const auto files = std::ranges::any_of(entries, &Entry::hasFiles);
    const auto tracked = files ? db.readAll() : Result<QList<InstalledAddon>>{};
    if (!tracked)
        return std::unexpected(tracked.error());
    // Exact spelling always wins. A case-folded fallback is only valid on a
    // case-insensitive filesystem; on Linux a new "meter" folder never touches
    // an untouched "Meter" row's provenance.
    FolderIndex exact;
    FolderIndex folded;
    for (const auto &row : *tracked) {
        const auto folder = recordedFolder(row);
        indexFolder(exact, folder, row);
        indexFolder(folded, folder.toCaseFolded(), row);
    }
    std::vector<InstalledAddon> changes;
    for (const auto &entry : entries) {
        if (!entry.hasFiles)
            continue;
        const auto *match = exact.value(entry.name, nullptr);
        if (!match && FsUtil::kPathCaseSensitivity == Qt::CaseInsensitive)
            match = folded.value(entry.name.toCaseFolded(), nullptr);
        if (!match)
            continue;
        auto &row = changes.emplace_back(*match);
        row.trackedVersion = entry.version;
        row.revision.clear();
        row.revisions.clear();
        if (entry.source.isValid())
            row.sourceRef = entry.source;
    }
    if (auto saved = db.applyFiles(staging.swaps(), changes); !saved)
        return std::unexpected(saved.error());
    return entries;
}

Result<QList<Entry>> restoreTracked(Database &db, const QString &zip, const QString &root, const QStringList &names)
{
    return prepareRestore(zip, root, names).and_then([&db](PreparedRestore staging) {
        return commit(db, std::move(staging));
    });
}
} // namespace aam::BackupService

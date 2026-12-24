// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/InventoryService.h"

#include "core/FsUtil.h"

#include <QFileInfo>
#include <QHash>
#include <QSet>

namespace aam::InventoryService {
namespace {
QString itemFolder(const InstalledAddon &item)
{
    return item.folderName.isEmpty() ? QFileInfo(item.path).fileName() : item.folderName;
}
} // namespace

QList<InstalledAddon> merge(QList<InstalledAddon> scanned, const QList<InstalledAddon> &tracked)
{
    QHash<QString, const InstalledAddon *> byFolder;
    QHash<QString, const InstalledAddon *> byName;
    for (const auto &record : tracked) {
        byName.insert(record.name, &record);
        const auto folder = itemFolder(record);
        if (!folder.isEmpty()) {
            const auto entry = byFolder.tryEmplace(FsUtil::pathKey(folder), &record);
            if (!entry.inserted)
                entry.iterator.value() = nullptr;
        }
    }
    QSet<QString> matched;
    for (auto &item : scanned) {
        const auto folder = itemFolder(item);
        const auto *record = folder.isEmpty() ? nullptr : byFolder.value(FsUtil::pathKey(folder), nullptr);
        if (record && record->name.compare(item.name, Qt::CaseInsensitive) != 0)
            record = nullptr;
        if (!record && folder.isEmpty())
            record = byName.value(item.name, nullptr);
        if (!record)
            continue;
        item.managed = true;
        item.sourceRef = record->sourceRef;
        item.trackedVersion = record->trackedVersion;
        item.revision = record->revision;
        item.revisions = record->revisions;
        matched.insert(record->name);
    }
    for (auto record : tracked) {
        if (!matched.contains(record.name)) {
            record.path.clear();
            record.managed = true;
            scanned.append(std::move(record));
        }
    }
    return scanned;
}
} // namespace aam::InventoryService

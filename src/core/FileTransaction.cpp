// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Database.h"

#include "core/BackupService.h"
#include "core/FolderName.h"
#include "core/FsUtil.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QLockFile>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

#include <utility>

namespace aam {
using namespace Qt::StringLiterals;
namespace {
QString lockPath(const QSqlDatabase &db)
{
    return db.databaseName() == u":memory:" ? QDir::temp().filePath(db.connectionName() + u".lock")
                                           : db.databaseName() + u".files.lock";
}

Result<void> clearJournal(const QSqlDatabase &db, qint64 profile)
{
    QSqlQuery q(db);
    q.prepare(u"DELETE FROM file_operations WHERE profile_id=?"_s);
    q.addBindValue(profile);
    if (!q.exec())
        return std::unexpected(Error::io(q.lastError().text()));
    return {};
}

bool validOriginal(const QFileInfo &original, const QFileInfo &dest, qsizetype index)
{
    const auto parent = original.dir();
    return parent.dirName().startsWith(u".aam-swap-")
        && QFileInfo(parent.path()).absolutePath() == dest.absolutePath()
        && !QFileInfo(parent.path()).isSymLink()
        && original.fileName() == QString::number(index);
}

Result<void> rollBackFolders(const QList<Error::SavedOriginal> &work, const QStringList &conflicts)
{
    for (const auto &[target, saved] : work) {
        if (conflicts.contains(target)) {
            const auto aside = QFileInfo(target).dir().filePath(u".aam-recovered-"_s + QUuid::createUuid().toString(QUuid::Id128));
            if (!QDir().rename(target, aside))
                return std::unexpected(Error::io(u"Cannot set aside %1"_s.arg(target)));
        }
        if (!saved.isEmpty() && QFileInfo::exists(saved) && !QDir().rename(saved, target))
            return std::unexpected(Error::io(u"Restore %1 from %2"_s.arg(target, saved)));
    }
    return {};
}

Result<void> restoreOriginals(const QJsonArray &plan, const QString &root, ConfirmRecovery confirm)
{
    const auto configs = BackupService::configsRootFor(root);
    QList<Error::SavedOriginal> work;
    QStringList conflicts;
    for (const auto &value : plan) {
        const auto pair = value.toArray();
        if (pair.size() != 2 || !pair.at(0).isString() || !pair.at(1).isString())
            return std::unexpected(Error::parse(u"Invalid file journal"_s));
        const auto target = pair.at(0).toString();
        const auto saved = pair.at(1).toString();
        const QFileInfo dest(target);
        const QFileInfo original(saved);
        if (root.isEmpty() || (dest.absolutePath() != root && dest.absolutePath() != configs)
            || !FolderName::parse(dest.fileName()) || dest.isSymLink()
            || (!saved.isEmpty() && !validOriginal(original, dest, work.size())))
            return std::unexpected(Error::io(u"Check the interrupted operation manually: %1 %2"_s.arg(target, saved)));
        if (dest.exists() && (saved.isEmpty() || original.exists()))
            conflicts << target;
        if (!saved.isEmpty() && !original.exists() && !dest.exists())
            return std::unexpected(Error::io(u"Original missing: %1"_s.arg(saved)));
        work.append({.target = target, .savedAt = saved});
    }
    if (confirm == ConfirmRecovery::No && !conflicts.isEmpty()) {
        auto error = Error::io(u"Interrupted file operation. Roll back these changes? Current copies will be kept "
                               "beside the targets in hidden .aam-recovered-* folders.\n%1"_s.arg(conflicts.join(u'\n')));
        error.kind = Error::Kind::RecoveryRequired;
        return std::unexpected(error);
    }
    if (auto result = rollBackFolders(work, conflicts); !result)
        return result;
    // The original QTemporaryDir owner died with the previous process.
    // Only remove empty swap directories. Never recursively delete leftovers.
    for (const auto &entry : std::as_const(work)) {
        if (!entry.savedAt.isEmpty())
            QDir().rmdir(QFileInfo(entry.savedAt).absolutePath());
    }
    return {};
}
} // namespace

Result<void> Database::lockFiles()
{
    if (m_fileLock)
        return {};
    if (!m_open)
        return std::unexpected(Error::io(u"Database is closed"_s));
    auto lock = std::make_unique<QLockFile>(lockPath(QSqlDatabase::database(m_connName)));
    if (!lock->tryLock())
        return std::unexpected(Error::io(u"Another file operation is running"_s));
    m_fileLock = std::move(lock);
    return {};
}

void Database::unlockFiles()
{
    m_fileLock.reset();
}

Result<void> Database::recoverFiles(ConfirmRecovery confirm)
{
    if (!m_open)
        return std::unexpected(Error::io(u"Database is closed"_s));
    const bool ownLock = !m_fileLock;
    if (auto locked = lockFiles(); !locked)
        return locked;
    const auto unlock = qScopeGuard([this, ownLock] { if (ownLock) unlockFiles(); });
    const auto db = QSqlDatabase::database(m_connName);
    QSqlQuery query(db);
    query.prepare(u"SELECT plan FROM file_operations WHERE profile_id=?"_s);
    query.addBindValue(m_profile);
    if (!query.exec())
        return std::unexpected(Error::io(query.lastError().text()));
    if (!query.next())
        return {};
    const auto plan = QJsonDocument::fromJson(query.value(0).toByteArray()).array();
    query.finish();
    if (plan.isEmpty())
        return std::unexpected(Error::parse(u"Empty file journal"_s));
    if (auto restored = restoreOriginals(plan, setting(u"addonsRoot"_s), confirm); !restored)
        return restored;
    return clearJournal(db, m_profile);
}

Result<void> Database::applyFiles(const Swaps &pairs, std::span<const InstalledAddon> addons, std::optional<QString> removeName)
{
    if (!m_open)
        return std::unexpected(Error::io(u"Database is closed"_s));
    const bool ownLock = !m_fileLock;
    if (auto locked = lockFiles(); !locked)
        return locked;
    const auto unlock = qScopeGuard([this, ownLock] { if (ownLock) unlockFiles(); });
    const auto db = QSqlDatabase::database(m_connName);

    const auto selected = readSettings({u"addonsRoot"_s});
    if (!selected)
        return std::unexpected(selected.error());
    const auto root = selected->value(u"addonsRoot"_s);
    const auto configs = BackupService::configsRootFor(root);
    for (const auto &pair : pairs) {
        const QFileInfo target(pair.target);
        if (target.isSymLink())
            return std::unexpected(Error::io(u"Refusing to replace symlink: %1"_s.arg(pair.target)));
        if (!root.isEmpty() && target.absolutePath() != root && target.absolutePath() != configs)
            return std::unexpected(Error::io(u"Destination outside the selected profile: %1"_s.arg(pair.target)));
    }

    // The intent is durable before the first rename. Removing it in the SAME
    // transaction as provenance makes the commit boundary unambiguous on restart.
    bool recorded = false;
    const auto journal = [&](const QList<Error::SavedOriginal> &plan) -> Result<void> {
        QJsonArray paths;
        for (const auto &[target, saved] : plan)
            paths.append(QJsonArray{target, saved});
        QSqlQuery q(db);
        q.prepare(u"INSERT INTO file_operations VALUES(?,?)"_s);
        q.addBindValue(m_profile);
        q.addBindValue(QJsonDocument(paths).toJson(QJsonDocument::Compact));
        if (!q.exec())
            return std::unexpected(Error::io(u"Cannot journal changes. Check for an interrupted operation: %1"_s.arg(q.lastError().text())));
        recorded = true;
        return {};
    };
    const auto finalize = [&] { return writeAddons(addons, removeName, JournalMode::Yes); };
    auto result = FsUtil::swapManyAtomic(pairs, finalize, journal);
    if (!result && recorded && result.error().kind != Error::Kind::RecoveryRequired) {
        if (auto cleared = clearJournal(db, m_profile); !cleared)
            result.error().message += u'\n' + cleared.error().message;
    }
    return result;
}
} // namespace aam

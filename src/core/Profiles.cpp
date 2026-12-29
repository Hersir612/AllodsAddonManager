// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Database.h"

#include "core/FolderName.h"
#include "core/InstalledScanner.h"

#include <QDir>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

#include <algorithm>

namespace aam {
using namespace Qt::StringLiterals;
namespace {

Error failure(const QSqlQuery &query)
{
    return Error::io(u"Profile database: %1"_s.arg(query.lastError().text()));
}

bool drivePath(const QString &path)
{
    return path.size() >= 3 && path.front().isLetter() && path.sliced(1, 2) == u":/";
}

QString normalized(QString path)
{
    if (path.trimmed().isEmpty())
        return {};
    path = QDir::cleanPath(path.replace(u'\\', u'/'));
    if (!drivePath(path) && !QDir::isAbsolutePath(path))
        return {};
    const auto canonical = QFileInfo(path).canonicalFilePath();
    if (!canonical.isEmpty())
        path = canonical;
    return path;
}

QString pathKey(const QString &path)
{
#ifdef Q_OS_WIN
    return path.toCaseFolded();
#else
    return drivePath(path) ? path.toCaseFolded() : path;
#endif
}

QString profileName(const QString &root)
{
    auto base = root;
    if (base.endsWith(u"/data/Mods/Addons", Qt::CaseInsensitive))
        base.chop(QStringView(u"/data/Mods/Addons").size());
    else if (base.endsWith(u"/Addons", Qt::CaseInsensitive))
        base.chop(QStringView(u"/Addons").size());
    const auto name = base.section(u'/', -1);
    return name.isEmpty() ? u"Default"_s : name;
}

Result<qint64> ensureProfile(const QSqlDatabase &db, const QString &path)
{
    QSqlQuery q(db);
    q.prepare(u"INSERT INTO profiles(name,root,path_key) VALUES(?,?,?) ON CONFLICT(path_key) DO NOTHING"_s);
    q.addBindValue(profileName(path));
    q.addBindValue(path);
    q.addBindValue(pathKey(path));
    if (!q.exec())
        return std::unexpected(failure(q));
    q.prepare(u"SELECT id FROM profiles WHERE path_key=?"_s);
    q.addBindValue(pathKey(path));
    if (!q.exec() || !q.next())
        return std::unexpected(failure(q));
    return q.value(0).toLongLong();
}

Result<void> importLegacy(const QSqlDatabase &db, const QString &saved)
{
    QSqlQuery rows(db);
    if (!rows.exec(u"SELECT name,folder_name,install_path FROM unassigned_addons"_s))
        return std::unexpected(failure(rows));
    QSqlQuery copy(db);
    copy.prepare(u"INSERT INTO addons SELECT ?, * FROM unassigned_addons WHERE name=?"_s);
    while (rows.next()) {
        const auto path = rows.value(2).toString().replace(u'\\', u'/');
        const auto folder = path.section(u'/', -1);
        const auto recorded = rows.value(1).toString();
        if (!path.contains(u'/') || !FolderName::parse(folder) || (!recorded.isEmpty() && recorded != folder))
            continue;
        const auto root = normalized(path.section(u'/', 0, -2));
        if (root.isEmpty() || (pathKey(root) != pathKey(saved) && !root.endsWith(u"/Addons", Qt::CaseInsensitive)))
            continue;
        const auto id = ensureProfile(db, root);
        if (!id)
            return std::unexpected(id.error());
        copy.bindValue(0, *id);
        copy.bindValue(1, rows.value(0));
        if (!copy.exec())
            return std::unexpected(failure(copy));
    }
    if (rows.lastError().isValid())
        return std::unexpected(failure(rows));
    if (!copy.exec(u"DELETE FROM unassigned_addons WHERE name IN (SELECT name FROM addons)"_s))
        return std::unexpected(failure(copy));
    return {};
}

Result<void> migrate(QSqlDatabase &db, bool legacy)
{
    QSqlQuery q(db);
    // VACUUM INTO includes committed WAL pages. Never overwrite an earlier snapshot.
    if (legacy && db.databaseName() != u":memory:") {
        auto backup = db.databaseName() + u".pre-profiles.bak"_s;
        if (QFileInfo::exists(backup))
            backup += QUuid::createUuid().toString(QUuid::Id128);
        q.prepare(u"VACUUM INTO ?"_s);
        q.addBindValue(backup);
        if (!q.exec())
            return std::unexpected(failure(q));
    }
    if (!q.exec(u"BEGIN IMMEDIATE"_s))
        return std::unexpected(failure(q));
    auto rollback = qScopeGuard([&db] { db.rollback(); });
    const auto columns = u"name TEXT, folder_name TEXT, source_type TEXT, source_ref TEXT, tracked_version TEXT,"
                         "install_path TEXT, pinned INTEGER DEFAULT 0, installed_at TEXT, updated_at TEXT"_s;
    if (!q.exec(u"CREATE TABLE IF NOT EXISTS settings(key TEXT PRIMARY KEY,value TEXT)"_s)
        || !q.exec(u"CREATE TABLE profiles(id INTEGER PRIMARY KEY AUTOINCREMENT,name TEXT NOT NULL,"
                   "root TEXT,path_key TEXT UNIQUE,autoAddonEncoding TEXT,cp1251 TEXT,backupRoot TEXT)"_s)
        || !q.exec(legacy ? u"ALTER TABLE addons RENAME TO unassigned_addons"_s
                          : u"CREATE TABLE unassigned_addons("_s + columns + u",PRIMARY KEY(name))")
        || !q.exec(u"CREATE TABLE addons(profile_id INTEGER NOT NULL DEFAULT 1 REFERENCES profiles(id) ON DELETE CASCADE,"_s
                   + columns + u",PRIMARY KEY(profile_id,name))")
        || !q.exec(u"CREATE TABLE file_operations(profile_id INTEGER PRIMARY KEY REFERENCES profiles(id),plan TEXT NOT NULL)"_s)
        || !q.exec(u"SELECT value FROM settings WHERE key='addonsRoot'"_s))
        return std::unexpected(failure(q));
    const auto saved = q.next() ? normalized(q.value(0).toString()) : QString();
    q.finish();
    q.prepare(u"INSERT INTO profiles(name,root,path_key,autoAddonEncoding,cp1251,backupRoot) VALUES(?,?,?,"
              "(SELECT value FROM settings WHERE key='autoAddonEncoding'),"
              "(SELECT value FROM settings WHERE key='cp1251'),(SELECT value FROM settings WHERE key='backupRoot'))"_s);
    q.addBindValue(profileName(saved));
    q.addBindValue(saved);
    q.addBindValue(pathKey(saved));
    if (!q.exec())
        return std::unexpected(failure(q));
    if (legacy) {
        if (auto result = importLegacy(db, saved); !result)
            return result;
    }
    if (!q.exec(u"PRAGMA user_version=1"_s) || !q.exec(u"COMMIT"_s))
        return std::unexpected(failure(q));
    rollback.dismiss();
    return {};
}
} // namespace

Result<void> Database::initializeSchema()
{
    auto db = QSqlDatabase::database(m_connName);
    QSqlQuery q(db);
    if (!q.exec(u"PRAGMA foreign_keys=ON"_s) || !q.exec(u"PRAGMA journal_mode=WAL"_s)
        || !q.exec(u"PRAGMA user_version"_s) || !q.next())
        return std::unexpected(failure(q));
    const int schema = q.value(0).toInt();
    q.finish();
    if (schema > 1)
        return std::unexpected(Error::io(u"Unsupported database version %1"_s.arg(schema)));
    if (schema == 0) {
        if (auto result = migrate(db, db.tables().contains(u"addons"_s)); !result)
            return result;
    }
    if (!q.exec(u"SELECT id FROM profiles ORDER BY id IS (SELECT value FROM settings WHERE key='activeProfile') DESC,id LIMIT 1"_s)
        || !q.next())
        return std::unexpected(failure(q));
    m_profile = q.value(0).toLongLong();
    return {};
}

QList<Profile> Database::profiles() const
{
    QList<Profile> out;
    if (!m_open)
        return out;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (q.exec(u"SELECT id,name,root FROM profiles ORDER BY id"_s))
        while (q.next())
            out.append({.id = q.value(0).toLongLong(), .name = q.value(1).toString(), .root = q.value(2).toString()});
    return out;
}

Result<void> Database::selectProfile(const QString &root, ProfileSelection selection)
{
    return selectProfileWithSettings(root, selection, {}).transform([](auto &&) {});
}

Result<QMap<QString, QString>> Database::selectProfileWithSettings(
    const QString &root, ProfileSelection selection, const QStringList &snapshotKeys)
{
    const auto path = normalized(root);
    if (!m_open || path.isEmpty())
        return std::unexpected(Error::io(u"Invalid Addons path: %1"_s.arg(root)));
    auto db = QSqlDatabase::database(m_connName);
    QSqlQuery q(db);
    if (!q.exec(u"BEGIN IMMEDIATE"_s))
        return std::unexpected(failure(q));
    auto rollback = qScopeGuard([&db] { db.rollback(); });
    const auto id = resolveProfile(path, selection);
    if (!id)
        return std::unexpected(id.error());
    auto snapshot = readSettingsFor(*id, snapshotKeys);
    if (!snapshot)
        return std::unexpected(std::move(snapshot).error());
    if (!q.exec(u"COMMIT"_s))
        return std::unexpected(failure(q));
    rollback.dismiss();
    m_profile = *id;
    return snapshot;
}

Result<qint64> Database::resolveProfile(const QString &path, ProfileSelection selection) const
{
    const bool remember = selection == ProfileSelection::Remember;
    const auto db = QSqlDatabase::database(m_connName);
    QSqlQuery q(db);
    if (remember) {
        // If an earlier session-only profile already owns `path`, carry over any
        // encoding chosen on our still-unconfigured profile so it is not lost.
        q.prepare(u"UPDATE profiles SET "
                  "autoAddonEncoding=COALESCE(autoAddonEncoding,(SELECT autoAddonEncoding FROM profiles WHERE id=?)),"
                  "cp1251=COALESCE(cp1251,(SELECT cp1251 FROM profiles WHERE id=?)),"
                  "backupRoot=COALESCE(backupRoot,(SELECT backupRoot FROM profiles WHERE id=?)) "
                  "WHERE path_key=? AND (SELECT root FROM profiles WHERE id=?) IS NULL"_s);
        q.addBindValue(m_profile);
        q.addBindValue(m_profile);
        q.addBindValue(m_profile);
        q.addBindValue(pathKey(path));
        q.addBindValue(m_profile);
        if (!q.exec())
            return std::unexpected(failure(q));
        // First setup keeps the encoding chosen before a folder was picked.
        q.prepare(u"UPDATE profiles SET root=?,path_key=?,name=? WHERE id=? AND root IS NULL "
                  "AND NOT EXISTS(SELECT 1 FROM profiles WHERE path_key=?)"_s);
        q.addBindValue(path);
        q.addBindValue(pathKey(path));
        q.addBindValue(profileName(path));
        q.addBindValue(m_profile);
        q.addBindValue(pathKey(path));
        if (!q.exec())
            return std::unexpected(failure(q));
    }
    const auto id = ensureProfile(db, path);
    if (!id)
        return std::unexpected(id.error());
    if (remember) {
        q.prepare(u"INSERT OR REPLACE INTO settings VALUES('activeProfile',?)"_s);
        q.addBindValue(*id);
        if (!q.exec())
            return std::unexpected(failure(q));
    }
    return id;
}

Result<qint64> Database::preparePreferences(SettingsBatch &shared, const ProfileEdit &edit)
{
    enum class Client { Current, New, Switch };
    auto target = m_profile;
    auto action = Client::Current;
    if (!edit.root.isEmpty()) {
        const auto path = normalized(edit.root);
        if (path.isEmpty())
            return std::unexpected(Error::io(u"Invalid Addons path: %1"_s.arg(edit.root)));
        QSqlQuery existing(QSqlDatabase::database(m_connName));
        existing.prepare(u"SELECT id FROM profiles WHERE path_key=?"_s);
        existing.addBindValue(pathKey(path));
        if (!existing.exec())
            return std::unexpected(failure(existing));
        if (!existing.next()) {
            if (existing.lastError().isValid())
                return std::unexpected(failure(existing));
            action = Client::New;
        } else if (existing.value(0).toLongLong() != m_profile) {
            action = Client::Switch;
        }
        existing.finish();
        if (action != Client::Current) {
            const auto selected = resolveProfile(path, ProfileSelection::Remember);
            if (!selected)
                return std::unexpected(selected.error());
            target = *selected;
        }
    }
    // A switch keeps the destination's preferences even if the form still
    // displays the previous client's name, backup location and encoding.
    if (action != Client::Switch) {
        shared.append(edit.values);
        if (edit.name) {
            if (auto result = renameProfile(target, *edit.name); !result)
                return std::unexpected(result.error());
        }
    }
    return target;
}

Result<void> Database::renameProfile(qint64 id, const QString &name)
{
    if (!m_open || name.trimmed().isEmpty())
        return std::unexpected(Error::io(u"Enter a profile name"_s));
    QSqlQuery q(QSqlDatabase::database(m_connName));
    q.prepare(u"UPDATE profiles SET name=? WHERE id=?"_s);
    q.addBindValue(name.trimmed());
    q.addBindValue(id);
    if (!q.exec() || q.numRowsAffected() != 1)
        return std::unexpected(failure(q));
    return {};
}

Result<void> Database::deleteProfile(qint64 id)
{
    if (!m_open || id == m_profile)
        return std::unexpected(Error::io(u"Switch to another profile before removing this one"_s));
    QSqlQuery q(QSqlDatabase::database(m_connName));
    q.prepare(u"DELETE FROM profiles WHERE id=?"_s);
    q.addBindValue(id);
    if (!q.exec() || q.numRowsAffected() != 1)
        return std::unexpected(failure(q));
    return {};
}

QStringList Database::unassigned() const
{
    QStringList names;
    if (!m_open)
        return names;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (q.exec(u"SELECT name FROM unassigned_addons ORDER BY name"_s))
        while (q.next())
            names << q.value(0).toString();
    return names;
}

Result<void> Database::assign(const QString &name, const QString &folder)
{
    const auto root = setting(u"addonsRoot"_s);
    if (root.isEmpty() || !FolderName::parse(folder))
        return std::unexpected(Error::io(u"Invalid addon folder"_s));
    const auto scanned = InstalledScanner::scan(root);
    const auto present = std::ranges::find_if(scanned, [&folder](const InstalledAddon &item) {
        const auto actual = item.folderName.isEmpty() ? QFileInfo(item.path).fileName() : item.folderName;
        return FsUtil::pathKey(actual) == FsUtil::pathKey(folder);
    });
    if (present != scanned.end() && present->name != name)
        return std::unexpected(Error::io(u"Folder %1 contains %2, not %3"_s.arg(folder, present->name, name)));
    auto db = QSqlDatabase::database(m_connName);
    QSqlQuery q(db);
    if (!q.exec(u"BEGIN IMMEDIATE"_s))
        return std::unexpected(failure(q));
    auto rollback = qScopeGuard([&db] { db.rollback(); });
    const QString folderMatch = FsUtil::kPathCaseSensitivity == Qt::CaseInsensitive ? u"lower(folder_name)=lower(?)"_s
                                                                                    : u"folder_name=?"_s;
    q.prepare(u"INSERT INTO addons SELECT ?,name,?,source_type,source_ref,tracked_version,?,pinned,installed_at,updated_at "
              "FROM unassigned_addons WHERE name=? AND NOT EXISTS(SELECT 1 FROM addons WHERE profile_id=? AND "_s
              + folderMatch + u")"_s);
    q.addBindValue(m_profile);
    q.addBindValue(folder);
    q.addBindValue(QDir(root).filePath(folder));
    q.addBindValue(name);
    q.addBindValue(m_profile);
    q.addBindValue(folder);
    if (!q.exec())
        return std::unexpected(failure(q));
    if (q.numRowsAffected() != 1)
        return std::unexpected(Error::io(u"Folder is already linked in this profile: %1"_s.arg(folder)));
    q.prepare(u"DELETE FROM unassigned_addons WHERE name=?"_s);
    q.addBindValue(name);
    if (!q.exec() || !q.exec(u"COMMIT"_s))
        return std::unexpected(failure(q));
    rollback.dismiss();
    return {};
}
} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Database.h"

#include "core/FolderName.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLockFile>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>

#include <atomic>
#include <utility>

namespace aam {
using namespace Qt::StringLiterals;

namespace {
// Each Database gets a QSqlDatabase connection name of its own.
QString nextConnectionName()
{
    static std::atomic_int counter{0};
    return QStringLiteral("aam_db_%1").arg(counter.fetch_add(1));
}

// The columns every SELECT of an addon reads, in this order — the enum and the
// list are one definition, kept side by side.
enum class SelectColumn : int { Name, FolderName, SourceRef, TrackedVersion, InstallPath };
constexpr int at(SelectColumn c) noexcept { return std::to_underlying(c); }
constexpr QLatin1StringView kSelectCols("name, folder_name, source_ref, tracked_version, install_path");

// Legacy dev rows recorded the addon's own commit under the empty key in
// installedRevisions. readStringMap rejects empty keys, so lift that key
// out of the raw object first and move a valid SHA into `revision`.
[[nodiscard]] bool readStoredRevisions(const QJsonObject &obj, InstalledAddon &a)
{
    QJsonValue revisionsValue = obj.value(QStringLiteral("installedRevisions"));
    bool legacyMainLifted = false;
    if (revisionsValue.isObject()) {
        QJsonObject raw = revisionsValue.toObject();
        if (raw.contains(QString())) {
            const QJsonValue own = raw.value(QString());
            raw.remove(QString());
            revisionsValue = raw;
            if (!own.isString() || !validCommit(own.toString()))
                return false;
            a.revision = own.toString();
            legacyMainLifted = true;
        }
    }
    const auto revisions = readStringMap(revisionsValue, kMaxDependencies);
    if (!revisions)
        return false;
    for (const auto &[project, sha] : revisions->asKeyValueRange()) {
        if (!validCommit(sha))
            return false;
        a.revisions.insert(project, sha);
    }
    const QJsonValue revision = obj.value(QStringLiteral("revision"));
    if (revision.isUndefined())
        return true;
    if (!revision.isString())
        return false;
    const QString sha = revision.toString();
    if (!sha.isEmpty() && !validCommit(sha))
        return false;
    if (legacyMainLifted && !sha.isEmpty() && sha != a.revision)
        return false;
    if (!sha.isEmpty())
        a.revision = sha;
    return true;
}

// A row whose stored source JSON does not parse cleanly cannot be trusted:
// report it as absent rather than install over it on a half-read provenance.
std::optional<InstalledAddon> mapRow(const QSqlQuery &q)
{
    InstalledAddon a;
    a.name = q.value(at(SelectColumn::Name)).toString();
    a.folderName = q.value(at(SelectColumn::FolderName)).toString();
    QJsonParseError parseError{};
    const QJsonDocument doc =
        QJsonDocument::fromJson(q.value(at(SelectColumn::SourceRef)).toString().toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return std::nullopt;
    const QJsonObject obj = doc.object();
    const QJsonValue type = obj.value(QStringLiteral("type"));
    if (obj.isEmpty() || !type.isString() || sourceTypeFromString(type.toString()) == SourceType::Unknown)
        return std::nullopt;
    const auto ref = SourceRef::fromJson(obj);
    if (!ref || !readStoredRevisions(obj, a))
        return std::nullopt;
    a.sourceRef = *ref;

    a.trackedVersion = q.value(at(SelectColumn::TrackedVersion)).toString();
    a.path = q.value(at(SelectColumn::InstallPath)).toString();
    a.managed = true;
    return a;
}

Error sqlError(QLatin1StringView what, const QSqlQuery &q)
{
    return Error::io(QStringLiteral("database: %1 failed: %2").arg(what, q.lastError().text()));
}

// Only these keys are scoped to a client. Column names never come from user input.
QString profileColumn(const QString &key)
{
    if (key == u"addonsRoot")
        return u"root"_s;
    if (key == u"autoAddonEncoding" || key == u"cp1251" || key == u"backupRoot")
        return key;
    return {};
}

Error notOpen()
{
    return Error::io(QStringLiteral("the addon database is not open"));
}

// Keeps upsert in lockstep with mapRow and SourceRef::fromJson: nothing may be
// written that the readers would drop or change. An empty InstalledAddon::revision
// means a release install and is stored by omitting the field.
[[nodiscard]] Result<void> validateForUpsert(const InstalledAddon &a)
{
    const SourceRef &src = a.sourceRef;
    if (!src.isValid() || src.branch.size() > kMaxBranchNameLength
        || src.dependencyBranches.size() > kMaxDependencies)
        return std::unexpected(Error::parse(QStringLiteral("invalid source reference")));
    for (const auto &[project, branch] : src.dependencyBranches.asKeyValueRange()) {
        if (!isSafeRelativePath(project) || branch.isEmpty() || branch.size() > kMaxBranchNameLength)
            return std::unexpected(Error::parse(QStringLiteral("invalid dependencyBranches entry")));
    }
    if (!a.revision.isEmpty() && !validCommit(a.revision))
        return std::unexpected(Error::parse(QStringLiteral("invalid revision")));
    if (a.revisions.size() > kMaxDependencies)
        return std::unexpected(Error::parse(QStringLiteral("too many dependency revisions")));
    for (const auto &[project, sha] : a.revisions.asKeyValueRange()) {
        if (project.isEmpty() || !validCommit(sha))
            return std::unexpected(Error::parse(QStringLiteral("invalid dependency revision")));
    }
    return {};
}

// Rollback for a failed transaction, shared by the multi-row writes. If the
// rollback itself cannot be confirmed, close and reopen the connection so a
// half-rolled-back transaction cannot poison the next operation; if reopening
// fails, drop the connection entirely. `query` must be reset first: closing or
// removing a QSqlDatabase while one of its queries is alive is a use-after-close.
[[nodiscard]] std::unexpected<Error> rollbackChecked(
    QSqlDatabase &db, QSqlQuery &query, const QString &connName, bool &open, Error error)
{
    query = QSqlQuery();
    if (!db.rollback()) {
        error.message += QStringLiteral("\nDatabase rollback could not be confirmed: %1")
                             .arg(db.lastError().text());
        // SQLite may have rolled back automatically. Reopen so a failed
        // explicit rollback cannot leave a transaction open for the next operation.
        db.close();
        if (!db.open() || !QSqlQuery(db).exec(QStringLiteral("PRAGMA foreign_keys=ON"))) {
            error.message += QStringLiteral("\nCannot reopen the addon database: %1").arg(db.lastError().text());
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(connName);
            open = false;
        }
    }
    return std::unexpected(std::move(error));
}
} // namespace

Database::Database()
    : m_connName(nextConnectionName())
{
}

Database::~Database()
{
    m_fileLock.reset();
    if (m_open) {
        QSqlDatabase::database(m_connName).close();
        QSqlDatabase::removeDatabase(m_connName);
    }
}

Result<void> Database::open(const QString &dbPath)
{
    QSqlDatabase d = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connName);
    d.setDatabaseName(dbPath);
    Result<void> result;
    if (!d.open()) {
        result = std::unexpected(
            Error::io(QStringLiteral("cannot open the addon database %1: %2").arg(dbPath, d.lastError().text())));
    } else {
        result = initializeSchema();
    }
    m_open = result.has_value();
    if (!m_open) {
        // Drop the half-made connection; `d` must be gone before it can be removed.
        d = QSqlDatabase();
        QSqlDatabase::removeDatabase(m_connName);
    }
    return result;
}

Result<void> Database::upsert(const InstalledAddon &a)
{
    if (!m_open)
        return std::unexpected(notOpen());
    if (const auto valid = validateForUpsert(a); !valid)
        return valid;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    q.prepare(QStringLiteral(
        "INSERT INTO addons"
        " (profile_id, name, folder_name, source_type, source_ref, tracked_version,"
        "  install_path, installed_at, updated_at)"
        " VALUES (?,?,?,?,?,?,?,?,?)"
        " ON CONFLICT(profile_id, name) DO UPDATE SET"
        "  folder_name=excluded.folder_name, source_type=excluded.source_type,"
        "  source_ref=excluded.source_ref, tracked_version=excluded.tracked_version,"
        "  install_path=excluded.install_path, updated_at=excluded.updated_at"));
    const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    q.addBindValue(m_profile);
    q.addBindValue(a.name);
    q.addBindValue(a.folderName);
    q.addBindValue(sourceTypeName(a.sourceRef.type));
    auto source = a.sourceRef.toJson();
    if (!a.revision.isEmpty())
        source.insert(QStringLiteral("revision"), a.revision);
    if (!a.revisions.isEmpty())
        source.insert(QStringLiteral("installedRevisions"), toObject(a.revisions));
    q.addBindValue(QString::fromUtf8(QJsonDocument(source).toJson(QJsonDocument::Compact)));
    q.addBindValue(a.trackedVersion);
    q.addBindValue(a.path);
    q.addBindValue(now); // installed_at (only used on insert)
    q.addBindValue(now); // updated_at
    if (!q.exec())
        return std::unexpected(sqlError(QLatin1StringView("storing an addon"), q));
    return {};
}

Result<void> Database::upsertMany(std::span<const InstalledAddon> addons)
{
    return writeAddons(addons, std::nullopt, JournalMode::No);
}

Result<void> Database::writeAddons(std::span<const InstalledAddon> addons, std::optional<QString> removeName,
                                  JournalMode journaled)
{
    if (!m_open)
        return std::unexpected(notOpen());
    QSqlDatabase db = QSqlDatabase::database(m_connName);
    if (!db.transaction())
        return std::unexpected(Error::io(QStringLiteral("database: cannot start a transaction: %1")
                                             .arg(db.lastError().text())));
    // The queries of upsert() are gone by the time a rollback can run; this one
    // exists only so rollbackChecked never closes the connection under a live query.
    QSqlQuery q;
    for (const auto &addon : addons) {
        if (auto stored = upsert(addon); !stored)
            return rollbackChecked(db, q, m_connName, m_open, std::move(stored).error());
    }
    if (removeName) {
        if (auto removed = remove(*removeName); !removed)
            return rollbackChecked(db, q, m_connName, m_open, std::move(removed).error());
    }
    if (journaled == JournalMode::Yes) {
        q = QSqlQuery(db);
        q.prepare(u"DELETE FROM file_operations WHERE profile_id=?"_s);
        q.addBindValue(m_profile);
        if (!q.exec() || q.numRowsAffected() != 1)
            return rollbackChecked(db, q, m_connName, m_open, sqlError("committing file journal"_L1, q));
    }
    if (!db.commit()) {
        return rollbackChecked(db, q, m_connName, m_open,
                               Error::io(QStringLiteral("database: cannot commit addons: %1")
                                             .arg(db.lastError().text())));
    }
    return {};
}

std::optional<InstalledAddon> Database::get(const QString &name) const
{
    if (!m_open)
        return std::nullopt;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    q.prepare(QStringLiteral("SELECT %1 FROM addons WHERE profile_id=? AND name=?").arg(QLatin1String(kSelectCols)));
    q.addBindValue(m_profile);
    q.addBindValue(name);
    if (q.exec() && q.next())
        return mapRow(q);
    return std::nullopt;
}

QList<InstalledAddon> Database::all() const
{
    return readAll().value_or(QList<InstalledAddon>());
}

Result<QList<InstalledAddon>> Database::readAll() const
{
    if (!m_open)
        return std::unexpected(notOpen());
    QList<InstalledAddon> out;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    q.prepare(u"SELECT %1 FROM addons WHERE profile_id=? ORDER BY name"_s.arg(kSelectCols));
    q.addBindValue(m_profile);
    if (!q.exec())
        return std::unexpected(sqlError("reading addons"_L1, q));
    while (q.next()) {
        if (auto a = mapRow(q))
            out.append(std::move(*a));
    }
    if (q.lastError().isValid())
        return std::unexpected(sqlError("reading addons"_L1, q));
    return out;
}

Result<QList<std::pair<QString, QString>>> Database::installPathOwners() const
{
    if (!m_open)
        return std::unexpected(notOpen());
    QList<std::pair<QString, QString>> out;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (!q.exec(QStringLiteral("SELECT name, install_path FROM addons WHERE profile_id=%1").arg(m_profile)))
        return std::unexpected(sqlError(QLatin1StringView("reading install path owners"), q));
    while (q.next())
        out.append({q.value(0).toString(), q.value(1).toString()});
    return out;
}

Result<void> Database::remove(const QString &name)
{
    if (!m_open)
        return std::unexpected(notOpen());
    QSqlQuery q(QSqlDatabase::database(m_connName));
    q.prepare(QStringLiteral("DELETE FROM addons WHERE profile_id=? AND name=?"));
    q.addBindValue(m_profile);
    q.addBindValue(name);
    if (!q.exec())
        return std::unexpected(sqlError(QLatin1StringView("removing an addon"), q));
    return {};
}

Result<bool> Database::hasProfileData() const
{
    if (!m_open)
        return std::unexpected(notOpen());
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (!q.exec(QStringLiteral("SELECT EXISTS(SELECT 1 FROM settings) OR EXISTS(SELECT 1 FROM addons)")) || !q.next())
        return std::unexpected(sqlError(QLatin1StringView("checking the addon profile"), q));
    return q.value(0).toBool();
}

Result<QMap<QString, QString>> Database::readSettings(const QStringList &keys) const
{
    return readSettingsFor(m_profile, keys);
}

Result<QMap<QString, QString>> Database::readSettingsFor(qint64 profile, const QStringList &keys) const
{
    if (!m_open)
        return std::unexpected(notOpen());
    QMap<QString, QString> values;
    if (keys.isEmpty())
        return values;
    // Keep global and per-client values in the same SQLite snapshot.
    QStringList selects;
    QStringList global;
    for (const auto &key : keys) {
        const auto column = profileColumn(key);
        if (column.isEmpty() || (profile == 1 && column != u"root")) {
            global << key;
        } else {
            selects << u"SELECT '%1',%2 FROM profiles WHERE id=%3 AND %2 IS NOT NULL"_s.arg(key, column).arg(profile);
        }
    }
    if (!global.isEmpty()) {
        const auto placeholders = QStringList(global.size(), u"?"_s).join(u',');
        selects << u"SELECT key,value FROM settings WHERE key IN (%1)"_s.arg(placeholders);
    }
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (!q.prepare(selects.join(u" UNION ALL "_s)))
        return std::unexpected(sqlError("preparing a settings read"_L1, q));
    for (const auto &key : std::as_const(global))
        q.addBindValue(key);
    if (!q.exec())
        return std::unexpected(sqlError("reading settings"_L1, q));
    while (q.next())
        values.insert(q.value(0).toString(), q.value(1).toString());
    if (q.lastError().isValid())
        return std::unexpected(sqlError("reading settings"_L1, q));
    return values;
}

QString Database::setting(const QString &key, const QString &def) const
{
    const auto values = readSettings({key});
    return values ? values->value(key, def) : def;
}

Result<void> Database::setSetting(const QString &key, const QString &value)
{
    if (key == u"addonsRoot")
        return selectProfile(value, ProfileSelection::Remember);
    return setSettings({{key, value}});
}

Result<void> Database::setSettings(const SettingsBatch &values)
{
    return savePreferences(values, {}, {}).transform([](auto &&) {});
}

Result<QMap<QString, QString>> Database::savePreferences(SettingsBatch shared, const ProfileEdit &edit,
                                                       const QStringList &snapshotKeys)
{
    if (!m_open)
        return std::unexpected(notOpen());
    QSqlDatabase d = QSqlDatabase::database(m_connName);
    if (!d.transaction())
        return std::unexpected(Error::io(QStringLiteral("database: cannot start a transaction")));
    QSqlQuery q(d);
    const auto target = preparePreferences(shared, edit);
    if (!target)
        return rollbackChecked(d, q, m_connName, m_open, target.error());
    if (auto saved = writeSettings(shared, *target); !saved)
        return rollbackChecked(d, q, m_connName, m_open, std::move(saved).error());
    auto snapshot = readSettingsFor(*target, snapshotKeys);
    if (!snapshot)
        return rollbackChecked(d, q, m_connName, m_open, std::move(snapshot).error());
    if (!d.commit()) {
        return rollbackChecked(d, q, m_connName, m_open,
                               Error::io(QStringLiteral("database: cannot commit settings: %1")
                                             .arg(d.lastError().text())));
    }
    m_profile = *target;
    return snapshot;
}

Result<void> Database::writeSettings(const SettingsBatch &values, qint64 profile) const
{
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (!q.prepare(QStringLiteral(
            "INSERT INTO settings (key, value) VALUES (?,?)"
            " ON CONFLICT(key) DO UPDATE SET value=excluded.value"))) {
        return std::unexpected(sqlError(QLatin1StringView("preparing a setting write"), q));
    }
    for (const auto &[key, value] : values) {
        const auto column = profileColumn(key);
        if (column == u"root")
            return std::unexpected(Error::io(u"Select a profile first"_s));
        if (!column.isEmpty()) {
            QSqlQuery update(QSqlDatabase::database(m_connName));
            update.prepare(u"UPDATE profiles SET %1=? WHERE id=?"_s.arg(column));
            update.addBindValue(value);
            update.addBindValue(profile);
            if (!update.exec() || update.numRowsAffected() != 1) {
                const auto error = sqlError("writing profile"_L1, update);
                return std::unexpected(error);
            }
            // Maintain the original settings keys for the first profile.
            if (profile != 1)
                continue;
        }
        q.addBindValue(key);
        q.addBindValue(value);
        if (!q.exec()) {
            const Error e = sqlError(QLatin1StringView("storing a setting"), q);
            return std::unexpected(e);
        }
    }
    return {};
}

} // namespace aam

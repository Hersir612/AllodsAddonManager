// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Database.h"

#include "core/FolderName.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>

#include <atomic>
#include <utility>

namespace aam {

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
        if (!db.open()) {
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
        QSqlQuery q(d);
        q.exec(QStringLiteral("PRAGMA journal_mode=WAL"));
        // `pinned` and `source_type` are columns of earlier versions; they are
        // kept so an older build can still read a database this one has written.
        const bool ok = q.exec(QStringLiteral(
                            "CREATE TABLE IF NOT EXISTS addons ("
                            " name TEXT PRIMARY KEY,"
                            " folder_name TEXT,"
                            " source_type TEXT,"
                            " source_ref TEXT,"
                            " tracked_version TEXT,"
                            " install_path TEXT,"
                            " pinned INTEGER DEFAULT 0,"
                            " installed_at TEXT,"
                            " updated_at TEXT)"))
            && q.exec(QStringLiteral(
                   "CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT)"));
        if (!ok)
            result = std::unexpected(sqlError(QLatin1StringView("schema creation"), q));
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
        " (name, folder_name, source_type, source_ref, tracked_version,"
        "  install_path, installed_at, updated_at)"
        " VALUES (?,?,?,?,?,?,?,?)"
        " ON CONFLICT(name) DO UPDATE SET"
        "  folder_name=excluded.folder_name, source_type=excluded.source_type,"
        "  source_ref=excluded.source_ref, tracked_version=excluded.tracked_version,"
        "  install_path=excluded.install_path, updated_at=excluded.updated_at"));
    const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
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
    q.prepare(QStringLiteral("SELECT %1 FROM addons WHERE name=?").arg(QLatin1String(kSelectCols)));
    q.addBindValue(name);
    if (q.exec() && q.next())
        return mapRow(q);
    return std::nullopt;
}

QList<InstalledAddon> Database::all() const
{
    QList<InstalledAddon> out;
    if (!m_open)
        return out;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (q.exec(QStringLiteral("SELECT %1 FROM addons ORDER BY name").arg(QLatin1String(kSelectCols)))) {
        while (q.next()) {
            if (auto a = mapRow(q))
                out.append(std::move(*a));
        }
    }
    return out;
}

Result<QList<std::pair<QString, QString>>> Database::installPathOwners() const
{
    if (!m_open)
        return std::unexpected(notOpen());
    QList<std::pair<QString, QString>> out;
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (!q.exec(QStringLiteral("SELECT name, install_path FROM addons")))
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
    q.prepare(QStringLiteral("DELETE FROM addons WHERE name=?"));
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
    if (!m_open)
        return std::unexpected(notOpen());
    QMap<QString, QString> values;
    if (keys.isEmpty())
        return values;
    const auto placeholders = QStringList(keys.size(), QStringLiteral("?")).join(u',');
    QSqlQuery q(QSqlDatabase::database(m_connName));
    if (!q.prepare(QStringLiteral("SELECT key, value FROM settings WHERE key IN (%1)").arg(placeholders)))
        return std::unexpected(sqlError(QLatin1StringView("preparing a settings read"), q));
    for (const auto &key : keys)
        q.addBindValue(key);
    if (!q.exec())
        return std::unexpected(sqlError(QLatin1StringView("reading settings"), q));
    while (q.next())
        values.insert(q.value(0).toString(), q.value(1).toString());
    if (q.lastError().isValid())
        return std::unexpected(sqlError(QLatin1StringView("reading settings"), q));
    return values;
}

QString Database::setting(const QString &key, const QString &def) const
{
    const auto values = readSettings({key});
    return values ? values->value(key, def) : def;
}

Result<void> Database::setSetting(const QString &key, const QString &value)
{
    return setSettings({{key, value}});
}

Result<void> Database::setSettings(const SettingsBatch &values)
{
    if (!m_open)
        return std::unexpected(notOpen());
    QSqlDatabase d = QSqlDatabase::database(m_connName);
    if (!d.transaction())
        return std::unexpected(Error::io(QStringLiteral("database: cannot start a transaction")));
    QSqlQuery q(d);
    if (!q.prepare(QStringLiteral(
            "INSERT INTO settings (key, value) VALUES (?,?)"
            " ON CONFLICT(key) DO UPDATE SET value=excluded.value"))) {
        return rollbackChecked(d, q, m_connName, m_open,
                               sqlError(QLatin1StringView("preparing a setting write"), q));
    }
    for (const auto &[key, value] : values) {
        q.addBindValue(key);
        q.addBindValue(value);
        if (!q.exec()) {
            const Error e = sqlError(QLatin1StringView("storing a setting"), q);
            return rollbackChecked(d, q, m_connName, m_open, e);
        }
    }
    if (!d.commit()) {
        return rollbackChecked(d, q, m_connName, m_open,
                               Error::io(QStringLiteral("database: cannot commit settings: %1")
                                             .arg(d.lastError().text())));
    }
    return {};
}

} // namespace aam

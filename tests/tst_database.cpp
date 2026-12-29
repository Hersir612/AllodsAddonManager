// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Database.h"

#include <QList>
#include <QMap>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QtTest>

#include <array>
#include <utility>

using namespace aam;

namespace {

InstalledAddon tracked(const QString &name, const QString &version)
{
    InstalledAddon a;
    a.name = name;
    a.folderName = name + QStringLiteral("-folder");
    a.path = QStringLiteral("Addons/") + name;
    a.trackedVersion = version;
    a.sourceRef.type = SourceType::GitLab;
    a.sourceRef.host = QStringLiteral("gitlab.example");
    a.sourceRef.projectId = QStringLiteral("group/") + name;
    a.sourceRef.branch = QStringLiteral("release/1.0");
    return a;
}

struct RawAddonRow {
    QString name;
    QString installPath;
    QString sourceRef;
};

void insertRawAddon(const QString &dbPath, const QString &connName, const RawAddonRow &row)
{
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
        raw.setDatabaseName(dbPath);
        QVERIFY2(raw.open(), qPrintable(raw.lastError().text()));
        {
            QSqlQuery q(raw);
            q.prepare(QStringLiteral(
                "INSERT INTO addons (name, folder_name, source_ref, install_path) VALUES (?, ?, ?, ?)"));
            q.addBindValue(row.name);
            q.addBindValue(row.name);
            q.addBindValue(row.sourceRef);
            q.addBindValue(row.installPath);
            QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
        }
        raw.close();
    }
    QSqlDatabase::removeDatabase(connName);
}

} // namespace

class TstDatabase : public QObject {
    Q_OBJECT
private slots:
    void roundTripsAddons();
    void upsertReplacesByName();
    void settingsAreStoredTogetherOrNotAtAll();
    void profileReadFailureRollsBackPreferences();
    void commitFailureRollsBackAndConnectionSurvives();
    void revisionsRoundTripThroughTheDatabase();
    void legacyEmptyKeyRevisionMigratesIntoRevision();
    void branchNamesRoundTripWithinGenerousLimit();
    void upsertRejectsUnreadableRowsWithoutOverwriting();
    void legacyEmptyKeySurvivesExplicitEmptyRevision();
    void malformedStoredSourceRejectsTheRow();
    void brokenSourceRowsAreNotManagedButKeepFolderOwnership();
    void unopenedDatabaseReportsInsteadOfCrashing();
    void openFailureIsAnErrorWithTheReason();
    void readsADatabaseWrittenByV043();
};

void TstDatabase::profileReadFailureRollsBackPreferences()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    const auto file = tmp.filePath(u"profiles.db"_s);
    Database db;
    QVERIFY(db.open(file));
    const auto first = tmp.filePath(u"First/Addons"_s);
    const auto second = tmp.filePath(u"Second/Addons"_s);
    QVERIFY(db.selectProfile(first, ProfileSelection::Remember));
    const auto id = db.profileId();
    QVERIFY(db.selectProfile(second, ProfileSelection::Session));
    QVERIFY(db.selectProfile(first, ProfileSelection::Remember));
    QVERIFY(db.setSetting(u"shared"_s, u"old"_s));
    // SQLite rejects a compound SELECT with more than 500 terms.
    const QStringList excessive(1000, u"addonsRoot"_s);
    QVERIFY(!db.selectProfileWithSettings(second, ProfileSelection::Remember, excessive));
    QCOMPARE(db.profileId(), id);
    Database afterSwitch;
    QVERIFY(afterSwitch.open(file));
    QCOMPARE(afterSwitch.profileId(), id);
    for (const auto &path : {second, tmp.filePath(u"Third/Addons"_s), first}) {
        Database::ProfileEdit edit{.root = path, .name = u"Renamed"_s, .values = {{u"backupRoot"_s, u"copies"_s}}};
        const auto saved = db.savePreferences({{u"shared"_s, u"new"_s}}, edit, excessive);
        QVERIFY(!saved);
        QCOMPARE(db.profileId(), id);
        QCOMPARE(db.setting(u"shared"_s), u"old"_s);
        Database reopened;
        QVERIFY(reopened.open(file));
        QCOMPARE(reopened.profileId(), id);
        QCOMPARE(reopened.profiles().size(), 2);
        QCOMPARE(reopened.profiles().first().name, u"First"_s);
        QVERIFY(reopened.setting(u"backupRoot"_s).isEmpty());
    }
}

void TstDatabase::roundTripsAddons()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());
    QVERIFY(db.isOpen());
    QVERIFY(db.all().isEmpty());
    QVERIFY(!db.get(QStringLiteral("Foo")).has_value());

    const InstalledAddon foo = tracked(QStringLiteral("Foo"), QStringLiteral("1.2"));
    QVERIFY(db.upsert(foo).has_value());
    QVERIFY(db.upsert(tracked(QStringLiteral("Bar"), QStringLiteral("0.1"))).has_value());

    const auto got = db.get(QStringLiteral("Foo"));
    QVERIFY(got.has_value());
    QCOMPARE(got->name, foo.name);
    QCOMPARE(got->folderName, foo.folderName);
    QCOMPARE(got->path, foo.path);
    QCOMPARE(got->trackedVersion, foo.trackedVersion);
    QCOMPARE(got->sourceRef, foo.sourceRef); // every field of the source survives
    QVERIFY(got->managed);

    QCOMPARE(db.all().size(), 2);
    QCOMPARE(db.all().constFirst().name, QStringLiteral("Bar")); // ordered by name

    QVERIFY(db.remove(QStringLiteral("Foo")).has_value());
    QVERIFY(!db.get(QStringLiteral("Foo")).has_value());
    QVERIFY(db.remove(QStringLiteral("NeverThere")).has_value()); // removing nothing is not an error
    QCOMPARE(db.all().size(), 1);
}

void TstDatabase::commitFailureRollsBackAndConnectionSurvives()
{
    QTemporaryDir tmp;
    const QString dbPath = tmp.filePath(QStringLiteral("a.db"));
    QSet<QString> before;
    for (const QString &name : QSqlDatabase::connectionNames())
        before.insert(name);
    Database db;
    QVERIFY(db.open(dbPath).has_value());
    QString connName;
    for (const QString &name : QSqlDatabase::connectionNames()) {
        if (!before.contains(name) && QSqlDatabase::database(name).databaseName() == dbPath)
            connName = name;
    }
    QVERIFY(!connName.isEmpty());
    QVERIFY(db.setSetting(QStringLiteral("a"), QStringLiteral("1")));

    const auto runSql = [&connName](const QString &sql) -> bool {
        QSqlDatabase conn = QSqlDatabase::database(connName);
        if (!conn.isOpen() && !conn.open())
            return false;
        QSqlQuery q(conn);
        return q.exec(sql);
    };
    int fkWas = 0;
    {
        QSqlDatabase conn = QSqlDatabase::database(connName);
        QVERIFY(conn.isOpen());
        QSqlQuery q(conn);
        QVERIFY(q.exec(QStringLiteral("PRAGMA foreign_keys")));
        QVERIFY(q.next());
        fkWas = q.value(0).toInt();
    }

    // Force the batch's COMMIT (not its statements) to fail. A trigger on
    // settings inserts a row into fk_child referencing a missing fk_parent;
    // the foreign key is DEFERRABLE INITIALLY DEFERRED, so SQLite checks it
    // only at COMMIT — every statement of setSettings succeeds, COMMIT returns
    // SQLITE_CONSTRAINT_FOREIGNKEY, and the checked rollback undoes the batch.
    // WAL keeps its lock until commit, so a lock-conflict approach cannot
    // separate statement success from commit failure; a deferred FK can.
    auto cleanup = qScopeGuard([&runSql, fkWas] {
        const std::initializer_list<QString> statements{
            QStringLiteral("DROP TRIGGER IF EXISTS settings_fk_bomb"),
            QStringLiteral("DROP TABLE IF EXISTS fk_child"),
            QStringLiteral("DROP TABLE IF EXISTS fk_parent"),
            QStringLiteral("PRAGMA foreign_keys = %1").arg(fkWas),
        };
        for (const QString &sql : statements)
            Q_UNUSED(runSql(sql));
    });
    QVERIFY(runSql(QStringLiteral("PRAGMA foreign_keys = ON")));
    QVERIFY(runSql(QStringLiteral("CREATE TABLE fk_parent (id INTEGER PRIMARY KEY)")));
    QVERIFY(runSql(
        QStringLiteral("CREATE TABLE fk_child (x INTEGER REFERENCES fk_parent(id) DEFERRABLE INITIALLY DEFERRED)")));
    QVERIFY(runSql(QStringLiteral(
        "CREATE TRIGGER settings_fk_bomb AFTER INSERT ON settings "
        "BEGIN INSERT INTO fk_child (x) VALUES (999999); END")));

    const auto stored =
        db.setSettings({{QStringLiteral("a"), QStringLiteral("2")}, {QStringLiteral("b"), QStringLiteral("3")}});
    QVERIFY(!stored.has_value());
    QCOMPARE(stored.error().kind, Error::Kind::Io);
    QVERIFY2(stored.error().message.contains(QStringLiteral("commit")), qPrintable(stored.error().message));
    QCOMPARE(db.setting(QStringLiteral("a")), QStringLiteral("1")); // the batch was rolled back
    QCOMPARE(db.setting(QStringLiteral("b"), QStringLiteral("fallback")), QStringLiteral("fallback"));

    cleanup.dismiss(); // explicit cleanup below so failures report the culprit statement
    QVERIFY(runSql(QStringLiteral("DROP TRIGGER settings_fk_bomb")));
    QVERIFY(runSql(QStringLiteral("DROP TABLE fk_child")));
    QVERIFY(runSql(QStringLiteral("DROP TABLE fk_parent")));
    QVERIFY(runSql(QStringLiteral("PRAGMA foreign_keys = %1").arg(fkWas)));

    // The failed commit left the connection usable for every kind of operation.
    QVERIFY(db.setSetting(QStringLiteral("a"), QStringLiteral("2")));
    QCOMPARE(db.setting(QStringLiteral("a")), QStringLiteral("2"));
    QVERIFY(db.upsert(tracked(QStringLiteral("Foo"), QStringLiteral("1"))).has_value());
    QVERIFY(db.get(QStringLiteral("Foo")).has_value());
}

void TstDatabase::revisionsRoundTripThroughTheDatabase()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());

    InstalledAddon foo = tracked(QStringLiteral("Foo"), QStringLiteral("1.2"));
    foo.revision = QString(40, u'a');
    foo.revisions.insert(QStringLiteral("group/lib"), QString(40, u'c'));
    QVERIFY(db.upsert(foo).has_value());

    const auto got = db.get(QStringLiteral("Foo"));
    QVERIFY(got.has_value());
    QCOMPARE(got->revision, foo.revision);
    QCOMPARE(got->revisions, foo.revisions);

    // Switching back to a release clears the branch SHAs.
    foo.revision.clear();
    foo.revisions.clear();
    QVERIFY(db.upsert(foo).has_value());
    const auto released = db.get(QStringLiteral("Foo"));
    QVERIFY(released.has_value());
    QVERIFY(released->revision.isEmpty());
    QVERIFY(released->revisions.isEmpty());
}

void TstDatabase::legacyEmptyKeyRevisionMigratesIntoRevision()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());

    // v0.4.x dev rows recorded the addon's own commit under the empty key of
    // installedRevisions; reading lifts it into `revision`.
    const QString sha = QString(40, u'a');
    const QString dep = QString(40, u'c');
    const QString legacy =
        QStringLiteral(R"({"type":"GitHub","installedRevisions":{"":"%1","group/lib":"%2"}})").arg(sha, dep);
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("tst_legacy"));
        raw.setDatabaseName(tmp.filePath(QStringLiteral("a.db")));
        QVERIFY(raw.open());
        {
            QSqlQuery q(raw);
            q.prepare(QStringLiteral("INSERT INTO addons (name, source_ref) VALUES ('Legacy', ?)"));
            q.addBindValue(legacy);
            QVERIFY(q.exec());
        }
        raw.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("tst_legacy"));

    const auto got = db.get(QStringLiteral("Legacy"));
    QVERIFY(got.has_value());
    QCOMPARE(got->revision, sha);
    QCOMPARE(got->revisions, (Revisions{{QStringLiteral("group/lib"), dep}}));
    // Writing the row back stores the current schema.
    QVERIFY(db.upsert(*got));
    const auto rewritten = db.get(QStringLiteral("Legacy"));
    QVERIFY(rewritten.has_value());
    QCOMPARE(rewritten->revision, sha);
    QVERIFY(!rewritten->revisions.contains(QString()));
}

void TstDatabase::branchNamesRoundTripWithinGenerousLimit()
{
    QTemporaryDir tmp;
    Database db;
    const QString dbPath = tmp.filePath(QStringLiteral("a.db"));
    QVERIFY(db.open(dbPath).has_value());

    InstalledAddon foo = tracked(QStringLiteral("Foo"), QStringLiteral("1.2"));
    foo.sourceRef.branch = QString(300, QLatin1Char('b'));
    foo.sourceRef.dependencyBranches.insert(QStringLiteral("group/lib"), QString(300, QLatin1Char('d')));
    const auto parsed = SourceRef::fromJson(foo.sourceRef.toJson());
    QVERIFY(parsed.has_value());
    QCOMPARE(*parsed, foo.sourceRef);
    QVERIFY(db.upsert(foo).has_value());

    const auto got = db.get(foo.name);
    QVERIFY(got.has_value());
    QCOMPARE(got->sourceRef, foo.sourceRef);
    QCOMPARE(db.all().size(), 1);
    QCOMPARE(db.all().constFirst().sourceRef, foo.sourceRef);

    foo.sourceRef.branch = QString(kMaxBranchNameLength, QLatin1Char('c'));
    QVERIFY(db.upsert(foo).has_value());
    const auto atLimit = db.get(foo.name);
    QVERIFY(atLimit.has_value());
    QCOMPARE(atLimit->sourceRef.branch, foo.sourceRef.branch);

    InstalledAddon tooLong = foo;
    tooLong.sourceRef.branch = QString(kMaxBranchNameLength + 1, QLatin1Char('c'));
    QVERIFY(!SourceRef::fromJson(tooLong.sourceRef.toJson()).has_value());
    QVERIFY(!db.upsert(tooLong).has_value());
    tooLong.sourceRef.branch.clear();
    tooLong.sourceRef.dependencyBranches.insert(QStringLiteral("group/lib2"),
                                                QString(kMaxBranchNameLength + 1, QLatin1Char('d')));
    QVERIFY(!SourceRef::fromJson(tooLong.sourceRef.toJson()).has_value());
    QVERIFY(!db.upsert(tooLong).has_value());
    const auto unchanged = db.get(foo.name);
    QVERIFY(unchanged.has_value());
    QCOMPARE(unchanged->sourceRef.branch, foo.sourceRef.branch);
}

void TstDatabase::upsertRejectsUnreadableRowsWithoutOverwriting()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());

    const InstalledAddon base = tracked(QStringLiteral("Foo"), QStringLiteral("1.0"));
    QVERIFY(db.upsert(base).has_value());

    QList<InstalledAddon> badRows;
    InstalledAddon badRevision = base;
    badRevision.revision = QStringLiteral("not-a-commit");
    badRows.append(badRevision);

    InstalledAddon badDepRevision = base;
    badDepRevision.revisions.insert(QStringLiteral("group/lib"), QStringLiteral("xyz"));
    badRows.append(badDepRevision);

    InstalledAddon emptyDepKey = base;
    emptyDepKey.revisions.insert(QString(), QString(40, QLatin1Char('a')));
    badRows.append(emptyDepKey);

    InstalledAddon emptyDepRevision = base;
    emptyDepRevision.revisions.insert(QStringLiteral("group/lib"), QString());
    badRows.append(emptyDepRevision);

    InstalledAddon tooManyRevisions = base;
    for (qsizetype i = 0; i <= kMaxDependencies; ++i) {
        tooManyRevisions.revisions.insert(QStringLiteral("group/lib%1").arg(i),
                                          QString(40, QLatin1Char('a')));
    }
    badRows.append(tooManyRevisions);

    InstalledAddon unknownSource = base;
    unknownSource.sourceRef.type = SourceType::Unknown;
    badRows.append(unknownSource);

    InstalledAddon longBranch = base;
    longBranch.sourceRef.branch = QString(kMaxBranchNameLength + 1, QLatin1Char('b'));
    badRows.append(longBranch);

    InstalledAddon longDepBranch = base;
    longDepBranch.sourceRef.dependencyBranches.insert(QStringLiteral("group/lib"),
                                                      QString(kMaxBranchNameLength + 1, QLatin1Char('b')));
    badRows.append(longDepBranch);

    InstalledAddon emptyDepBranch = base;
    emptyDepBranch.sourceRef.dependencyBranches.insert(QStringLiteral("group/lib"), QString());
    badRows.append(emptyDepBranch);

    InstalledAddon unsafeDepProject = base;
    unsafeDepProject.sourceRef.dependencyBranches.insert(QStringLiteral("../lib"), QStringLiteral("main"));
    badRows.append(unsafeDepProject);

    for (const InstalledAddon &bad : std::as_const(badRows)) {
        const auto result = db.upsert(bad);
        QVERIFY2(!result.has_value(), qPrintable(bad.name));
        QCOMPARE(result.error().kind, Error::Kind::Parse);
        const auto stored = db.get(base.name);
        QVERIFY(stored.has_value());
        QCOMPARE(stored->trackedVersion, base.trackedVersion);
        QCOMPARE(db.all().size(), 1);
    }

    const std::array<InstalledAddon, 2> batch{
        tracked(QStringLiteral("Other"), QStringLiteral("1.0")), badRows.constFirst(),};
    QVERIFY(!db.upsertMany(batch).has_value());
    QVERIFY(!db.get(QStringLiteral("Other")).has_value());
    QCOMPARE(db.all().size(), 1);
}

void TstDatabase::legacyEmptyKeySurvivesExplicitEmptyRevision()
{
    QTemporaryDir tmp;
    const QString dbPath = tmp.filePath(QStringLiteral("a.db"));
    Database db;
    QVERIFY(db.open(dbPath).has_value());

    const QString sha = QString(40, QLatin1Char('a'));
    const QString dep = QString(40, QLatin1Char('c'));
    const QString otherSha = QString(40, QLatin1Char('b'));
    insertRawAddon(dbPath, QStringLiteral("tst_legacy_kept"),
                   {.name = QStringLiteral("Kept"),
                    .installPath = QStringLiteral("Addons/Kept"),
                    .sourceRef = QStringLiteral(R"({"type":"GitHub","revision":"","installedRevisions":{"":"%1","group/lib":"%2"}})")
                                     .arg(sha, dep),});
    insertRawAddon(dbPath, QStringLiteral("tst_legacy_conflict"),
                   {.name = QStringLiteral("Conflict"),
                    .installPath = QString(),
                    .sourceRef = QStringLiteral(R"({"type":"GitHub","revision":"%1","installedRevisions":{"":"%2"}})")
                                     .arg(otherSha, sha),});

    const auto kept = db.get(QStringLiteral("Kept"));
    QVERIFY(kept.has_value());
    QCOMPARE(kept->revision, sha);
    QCOMPARE(kept->revisions, (Revisions{{QStringLiteral("group/lib"), dep}}));
    QVERIFY(!db.get(QStringLiteral("Conflict")).has_value());
}

void TstDatabase::malformedStoredSourceRejectsTheRow()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());
    QVERIFY(db.upsert(tracked(QStringLiteral("Good"), QStringLiteral("1"))).has_value());

    const QList<std::pair<QString, QString>> badRows{
        {QStringLiteral("BranchesNotString"),
         QStringLiteral(R"({"type":"GitHub","dependencyBranches":{"group/lib":123}})"),},
        {QStringLiteral("BranchesUnsafeKey"),
         QStringLiteral(R"({"type":"GitHub","dependencyBranches":{"../escape":"dev"}})"),},
        {QStringLiteral("DependenciesNotCommit"),
         QStringLiteral(R"({"type":"GitHub","installedRevisions":{"group/lib":"oops"}})"),},
        {QStringLiteral("RevisionWrongType"),
         QStringLiteral(R"({"type":"GitHub","revision":123})"),},
        {QStringLiteral("RevisionNotCommit"),
         QStringLiteral(R"({"type":"GitHub","revision":"xyz"})"),},
        {QStringLiteral("EmptyKeyNotCommit"),
         QStringLiteral(R"({"type":"GitHub","installedRevisions":{"":"oops"}})"),},
        {QStringLiteral("NotJson"), QStringLiteral("not json")},
        {QStringLiteral("JsonArray"), QStringLiteral("[1]")},
        {QStringLiteral("EmptyObject"), QStringLiteral("{}")},
        {QStringLiteral("MissingType"), QStringLiteral(R"({"host":"gitlab.example"})")},
        {QStringLiteral("UnknownType"), QStringLiteral(R"({"type":"Unknown"})")},
        {QStringLiteral("BogusType"), QStringLiteral(R"({"type":"Bogus"})")},
        {QStringLiteral("NumericType"), QStringLiteral(R"({"type":7})")},
    };
    for (const auto &[name, sourceRef] : badRows) {
        {
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            raw.setDatabaseName(tmp.filePath(QStringLiteral("a.db")));
            QVERIFY(raw.open());
            {
                QSqlQuery q(raw);
                q.prepare(QStringLiteral("INSERT INTO addons (name, source_ref) VALUES (?, ?)"));
                q.addBindValue(name);
                q.addBindValue(sourceRef);
                QVERIFY(q.exec());
            }
            raw.close();
        } // `raw` must be gone before its connection can be removed
        QSqlDatabase::removeDatabase(name);

        QVERIFY2(!db.get(name).has_value(), qPrintable(name));
    }
    // get rejects them and all() skips them; the well-formed row still loads.
    QCOMPARE(db.all().size(), 1);
    QCOMPARE(db.all().constFirst().name, QStringLiteral("Good"));
}

void TstDatabase::brokenSourceRowsAreNotManagedButKeepFolderOwnership()
{
    QTemporaryDir tmp;
    const QString dbPath = tmp.filePath(QStringLiteral("a.db"));
    Database db;
    QVERIFY(db.open(dbPath).has_value());
    QVERIFY(db.upsert(tracked(QStringLiteral("Good"), QStringLiteral("1"))).has_value());

    const QString brokenPath = QStringLiteral("/games/Addons/Foo");
    insertRawAddon(dbPath, QStringLiteral("tst_owner_broken"),
                   {.name = QStringLiteral("BrokenJson"),
                    .installPath = brokenPath,
                    .sourceRef = QStringLiteral("not json"),});
    insertRawAddon(dbPath, QStringLiteral("tst_owner_deps"),
                   {.name = QStringLiteral("BrokenDeps"),
                    .installPath = QStringLiteral("/games/Addons/Bar"),
                    .sourceRef = QStringLiteral(R"({"type":"GitHub","installedRevisions":{"group/lib":"bad"}})"),});

    QCOMPARE(db.all().size(), 1);
    QCOMPARE(db.all().constFirst().name, QStringLiteral("Good"));
    QVERIFY(!db.get(QStringLiteral("BrokenJson")).has_value());
    QVERIFY(!db.get(QStringLiteral("BrokenDeps")).has_value());

    const auto owners = db.installPathOwners();
    QVERIFY(owners.has_value());
    QMap<QString, QString> byName;
    for (const auto &[name, path] : *owners)
        byName.insert(name, path);
    QCOMPARE(byName.size(), 3);
    QCOMPARE(byName.value(QStringLiteral("BrokenJson")), brokenPath);
    QCOMPARE(byName.value(QStringLiteral("Good")), QStringLiteral("Addons/Good"));
}

void TstDatabase::upsertReplacesByName()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());
    QVERIFY(db.upsert(tracked(QStringLiteral("Foo"), QStringLiteral("1.0"))).has_value());
    QVERIFY(db.upsert(tracked(QStringLiteral("Foo"), QStringLiteral("2.0"))).has_value());
    QCOMPARE(db.all().size(), 1);
    QCOMPARE(db.get(QStringLiteral("Foo")).value_or(InstalledAddon()).trackedVersion, QStringLiteral("2.0"));
}

void TstDatabase::settingsAreStoredTogetherOrNotAtAll()
{
    QTemporaryDir tmp;
    Database db;
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());
    QCOMPARE(db.setting(QStringLiteral("missing"), QStringLiteral("fallback")), QStringLiteral("fallback"));

    QVERIFY(db.setSetting(QStringLiteral("a"), QStringLiteral("1")).has_value());
    QVERIFY(db.setSettings({{QStringLiteral("a"), QStringLiteral("2")}, {QStringLiteral("b"), QStringLiteral("3")}})
                .has_value());
    QCOMPARE(db.setting(QStringLiteral("a")), QStringLiteral("2"));
    QCOMPARE(db.setting(QStringLiteral("b")), QStringLiteral("3"));

    // Break the second write of a batch: the settings table is gone half way
    // through as far as the batch can tell, because a trigger rejects key "bad".
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("tst_raw"));
        raw.setDatabaseName(tmp.filePath(QStringLiteral("a.db")));
        QVERIFY(raw.open());
        QSqlQuery q(raw);
        QVERIFY(q.exec(QStringLiteral(
            "CREATE TRIGGER reject_bad BEFORE INSERT ON settings WHEN NEW.key = 'bad' "
            "BEGIN SELECT RAISE(ABORT, 'rejected'); END")));
        raw.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("tst_raw"));

    const auto stored =
        db.setSettings({{QStringLiteral("a"), QStringLiteral("9")}, {QStringLiteral("bad"), QStringLiteral("x")}});
    QVERIFY(!stored.has_value());
    QCOMPARE(stored.error().kind, Error::Kind::Io);
    QCOMPARE(db.setting(QStringLiteral("a")), QStringLiteral("2")); // the first write was rolled back
}

void TstDatabase::unopenedDatabaseReportsInsteadOfCrashing()
{
    Database db;
    QVERIFY(!db.isOpen());
    QVERIFY(db.all().isEmpty());
    QVERIFY(!db.get(QStringLiteral("Foo")).has_value());
    QVERIFY(!db.installPathOwners().has_value());
    QCOMPARE(db.setting(QStringLiteral("k"), QStringLiteral("d")), QStringLiteral("d"));
    QVERIFY(!db.upsert(tracked(QStringLiteral("Foo"), QStringLiteral("1"))).has_value());
    QVERIFY(!db.remove(QStringLiteral("Foo")).has_value());
    QVERIFY(!db.setSetting(QStringLiteral("k"), QStringLiteral("v")).has_value());
}

void TstDatabase::openFailureIsAnErrorWithTheReason()
{
    QTemporaryDir tmp;
    Database db;
    // The directory does not exist and the database layer does not create it.
    const auto opened = db.open(tmp.filePath(QStringLiteral("no/such/dir/a.db")));
    QVERIFY(!opened.has_value());
    QCOMPARE(opened.error().kind, Error::Kind::Io);
    QVERIFY(!opened.error().message.isEmpty());
    QVERIFY(!db.isOpen());
    // …and the object can still be opened properly afterwards.
    QVERIFY(db.open(tmp.filePath(QStringLiteral("a.db"))).has_value());
    QVERIFY(db.upsert(tracked(QStringLiteral("Foo"), QStringLiteral("1"))).has_value());
}

void TstDatabase::readsADatabaseWrittenByV043()
{
    // The schema and a row exactly as v0.4.3 wrote them, including the `pinned`
    // and `source_type` columns this version no longer reads.
    QTemporaryDir tmp;
    const QString path = tmp.filePath(QStringLiteral("old.db"));
    {
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("tst_old"));
        raw.setDatabaseName(path);
        QVERIFY(raw.open());
        QSqlQuery q(raw);
        QVERIFY(q.exec(QStringLiteral(
            "CREATE TABLE addons (name TEXT PRIMARY KEY, folder_name TEXT, source_type TEXT, source_ref TEXT,"
            " tracked_version TEXT, install_path TEXT, pinned INTEGER DEFAULT 0, installed_at TEXT, updated_at TEXT)")));
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE settings (key TEXT PRIMARY KEY, value TEXT)")));
        QVERIFY(q.exec(QStringLiteral(
            "INSERT INTO addons VALUES ('ModernUI', 'ModernUI', 'GitLab',"
            " '{\"type\":\"GitLab\",\"host\":\"gitlab.timurlyashev.su\",\"projectId\":\"ltr/ModernUI\"}',"
            " 'v3.12.1', 'C:/Games/Addons/ModernUI', 1, '2026-08-01T00:00:00Z', '2026-08-02T00:00:00Z')")));
        QVERIFY(q.exec(QStringLiteral("INSERT INTO settings VALUES ('addonsRoot', 'C:/Games/Addons')")));
        raw.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("tst_old"));

    Database db;
    QVERIFY(db.open(path).has_value());
    const auto got = db.get(QStringLiteral("ModernUI"));
    QVERIFY(got.has_value());
    QCOMPARE(got->trackedVersion, QStringLiteral("v3.12.1"));
    QCOMPARE(got->path, QStringLiteral("C:/Games/Addons/ModernUI"));
    QCOMPARE(got->sourceRef.type, SourceType::GitLab);
    QCOMPARE(got->sourceRef.host, QStringLiteral("gitlab.timurlyashev.su"));
    QCOMPARE(got->sourceRef.projectId, QStringLiteral("ltr/ModernUI"));
    QVERIFY(got->revision.isEmpty()); // fields of later schemas stay absent
    QVERIFY(got->revisions.isEmpty());
    QCOMPARE(db.setting(QStringLiteral("addonsRoot")), QStringLiteral("C:/Games/Addons"));
    // Updating the row keeps it readable by the old schema's NOT-NULL-free columns.
    InstalledAddon updated = *got;
    updated.trackedVersion = QStringLiteral("v3.13.0");
    QVERIFY(db.upsert(updated).has_value());
    QCOMPARE(db.all().size(), 1);
}

QTEST_GUILESS_MAIN(TstDatabase)
#include "tst_database.moc"

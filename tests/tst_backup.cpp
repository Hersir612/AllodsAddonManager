// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/BackupService.h"
#include "core/Database.h"
#include "core/FsUtil.h"

#include "TestZip.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <utility>

using namespace aam;
using namespace Qt::StringLiterals;

namespace {

void writeFile(const QString &path, const QByteArray &content)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY2(f.open(QIODevice::WriteOnly), qPrintable(path));
    f.write(content);
}

QByteArray readFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

constexpr QLatin1StringView kManifest("AddonDesc.(UIAddon).xdb");

// The names of the restored entries, for comparing against a name list.
QStringList entryNames(const QList<BackupService::Entry> &entries)
{
    QStringList names;
    names.reserve(entries.size());
    for (const auto &entry : entries)
        names << entry.name;
    return names;
}

// Build a <base>/Mods/Addons + <base>/Mods/Configs game tree; return addonsRoot.
QString makeTree(const QString &base)
{
    return QDir(base).filePath(QStringLiteral("Mods/Addons"));
}

} // namespace

class TstBackup : public QObject {
    Q_OBJECT
private slots:
    void pathHelpers();
    void roundTrip();
    void brokenEntrySourceDoesNotBlockRestore();
    void selectiveRestore();
    void nestedArchive_data()
    {
        QTest::addColumn<QString>("section");
        QTest::newRow("files") << u"Addons"_s;
        QTest::newRow("settings") << u"Configs"_s;
    }

    void nestedArchive()
    {
        QFETCH(QString, section);
        const QTemporaryDir tmp;
        const auto root = makeTree(tmp.path());
        const auto configs = BackupService::configsRootFor(root);
        const auto parent = section == u"Addons" ? root : configs;
        const auto zip = parent + u"/Alpha/backups/my.zip";
        const std::vector<BackupService::Item> items{{.name = u"Alpha"_s, .version = {}, .source = {}}};
        writeFile(root + u"/Alpha/file", "old");
        writeFile(configs + u"/Alpha/user.cfg", "old");
        const auto create = BackupService::backup(root, items, zip, u"1"_s);
        QVERIFY(!create);
        QCOMPARE(create.error().kind, Error::Kind::BackupLocation);
        QVERIFY(!QFileInfo::exists(QFileInfo(zip).absolutePath()));
        QVERIFY(BackupService::backup(root, items, parent + u"/Alpha2/my.zip", u"1"_s));
        QVERIFY(QDir().mkpath(QFileInfo(zip).absolutePath()));
        QVERIFY(test::makeZip(zip, {{u"Addons/Alpha/file"_s, "new"}, {u"Configs/Alpha/user.cfg"_s, "new"}}));
        const auto original = readFile(zip);
        const auto restore = BackupService::restore(zip, root, {u"Alpha"_s});
        QVERIFY(!restore);
        QCOMPARE(restore.error().kind, Error::Kind::BackupLocation);
        QCOMPARE(readFile(root + u"/Alpha/file"), "old");
        QCOMPARE(readFile(configs + u"/Alpha/user.cfg"), "old");
        using enum BackupService::Parts;
        const auto other = section == u"Addons" ? Settings : Files;
        QVERIFY(BackupService::restoreSelected(zip, root, {{u"Alpha"_s, other}}));
        QCOMPARE(readFile(zip), original);
    }

    void archiveUnderAlias()
    {
#ifndef Q_OS_WIN
        const QTemporaryDir tmp;
        const auto root = makeTree(tmp.path());
        const auto alias = tmp.filePath(u"alias"_s);
        writeFile(root + u"/A/file", "old");
        QVERIFY(QFile::link(root + u"/A", alias));
        const auto zip = alias + u"/absent/my.zip";
        const std::vector<BackupService::Item> items{{.name = u"A"_s, .version = {}, .source = {}}};
        QVERIFY(!BackupService::backup(root, items, zip, u"1"_s));
        QVERIFY(!QFileInfo::exists(alias + u"/absent"));

        const auto link = tmp.filePath(u"link"_s);
        QVERIFY(QFile::link(root, link));
        const auto real = BackupService::configsRootFor(root) + u"/A/my.zip";
        const auto viaParent = link + u"/../Configs/A/my.zip";
        QVERIFY(!BackupService::backup(root, items, viaParent, u"1"_s));
        QVERIFY(QDir().mkpath(QFileInfo(real).path()));
        QVERIFY(test::makeZip(real, {{u"Configs/A/user.cfg"_s, "new"}}));
        const auto restored = BackupService::restore(viaParent, root);
        QVERIFY(!restored);
        QCOMPARE(restored.error().kind, Error::Kind::BackupLocation);
        QVERIFY(QFileInfo::exists(real));
#endif
    }

    void unicodeZipNames()
    {
        const QTemporaryDir tmp;
        const auto root = makeTree(tmp.path());
        const auto copy = makeTree(tmp.filePath(u"copy"_s));
        const auto file = u"/Alpha/тест.lua"_s;
        const auto lua = u"-- Привет"_s.toUtf8();
        const auto cfg = QByteArray::fromHex("cff0e8e2e5f2");
        const auto zip = tmp.filePath(u"copy.zip"_s);
        writeFile(root + file, lua);
        writeFile(BackupService::configsRootFor(root) + u"/Alpha/user.cfg", cfg);
        const std::vector<BackupService::Item> items{{.name = u"Alpha"_s, .version = {}, .source = {}}};
        QVERIFY(BackupService::backup(root, items, zip, u"1"_s));
        const auto bytes = readFile(zip);
        const auto index = bytes.lastIndexOf((u"Addons" + file).toUtf8());
        // The central directory name follows the 46-byte header. Bit 11 is UTF-8.
        QVERIFY(index >= 46);
        QCOMPARE(bytes.mid(index - 46, 4), QByteArray::fromHex("504b0102"));
        QVERIFY((static_cast<unsigned char>(bytes.at(index - 46 + 9)) & 8U) != 0U);
        QVERIFY(BackupService::restore(zip, copy));
        QCOMPARE(readFile(copy + file), lua);
        QCOMPARE(readFile(BackupService::configsRootFor(copy) + u"/Alpha/user.cfg"), cfg);
    }

    void invalidManifest_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::newRow("empty") << QByteArray();
        QTest::newRow("truncated") << QByteArray("{");
        QTest::newRow("array") << QByteArray("[]");
        QTest::newRow("no layout") << QByteArray("{}");
    }

    void invalidManifest()
    {
        QFETCH(QByteArray, bytes);
        const QTemporaryDir tmp;
        const auto root = makeTree(tmp.path());
        const auto zip = tmp.filePath(u"copy.zip"_s);
        writeFile(root + u"/A/file", "old");
        QVERIFY(test::makeZip(zip, {{u"Addons/A/file"_s, "new"}, {u"aam-backup.json"_s, bytes}}));
        const auto inspected = BackupService::inspect(zip);
        QVERIFY(!inspected);
        QCOMPARE(inspected.error().kind, Error::Kind::Parse);
        QVERIFY(!BackupService::restore(zip, root));
        QCOMPARE(readFile(root + u"/A/file"), "old");
    }
    void mixedComponents()
    {
        const QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto root = makeTree(tmp.path());
        const auto configs = BackupService::configsRootFor(root);
        const auto zip = tmp.filePath(u"copy.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Addons/A/file"_s, "new"}, {u"Configs/A/cfg"_s, "new"},
                                   {u"Addons/B/file"_s, "new"}, {u"Configs/B/cfg"_s, "new"}}));
        using enum BackupService::Parts;
        QVERIFY(!BackupService::restoreSelected(zip, root, {}));
        QVERIFY(BackupService::restoreSelected(zip, root, {{u"A"_s, Settings}}));
        QVERIFY(!QFileInfo::exists(root));
        writeFile(root + u"/A/file"_s, "old");
        writeFile(configs + u"/B/cfg"_s, "old");
        const auto mixed = BackupService::restoreSelected(zip, root, {{u"A"_s, Settings}, {u"B"_s, Files}});
        QVERIFY(mixed);
        QCOMPARE(mixed->size(), 2);
        QVERIFY(!mixed->first().hasFiles && mixed->first().hasConfig);
        QVERIFY(mixed->last().hasFiles && !mixed->last().hasConfig);
        QCOMPARE(readFile(root + u"/A/file"_s), "old");
        QCOMPARE(readFile(root + u"/B/file"_s), "new");
        QCOMPARE(readFile(configs + u"/A/cfg"_s), "new");
        QCOMPARE(readFile(configs + u"/B/cfg"_s), "old");
    }
    void missingComponentsRejectWholeRestore()
    {
        const QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto root = makeTree(tmp.path());
        const auto configs = BackupService::configsRootFor(root);
        const auto zip = tmp.filePath(u"copy.zip"_s);
        QVERIFY(test::makeZip(zip, {{u"Addons/A/file"_s, "new"}, {u"Configs/B/cfg"_s, "new"}}));
        writeFile(root + u"/A/file"_s, "old");
        writeFile(configs + u"/B/cfg"_s, "old");

        using enum BackupService::Parts;
        const auto missingSettings = BackupService::restoreSelected(zip, root, {{u"A"_s, Both}, {u"B"_s, Settings}});
        QVERIFY(!missingSettings);
        QCOMPARE(missingSettings.error().kind, Error::Kind::NotFound);
        QVERIFY(!BackupService::restoreSelected(zip, root, {{u"A"_s, Files}, {u"B"_s, Both}}));
        QVERIFY(!BackupService::restoreSelected(zip, root, {{u"X"_s, Files}, {u"B"_s, Settings}}));
        QCOMPARE(readFile(root + u"/A/file"_s), "old");
        QCOMPARE(readFile(configs + u"/B/cfg"_s), "old");

        // The CLI's name-only selection still asks for all available parts.
        const auto missing = BackupService::restore(zip, root, {u"A"_s, u"Unknown"_s});
        QVERIFY(!missing);
        QCOMPARE(missing.error().kind, Error::Kind::NotFound);
        QCOMPARE(readFile(root + u"/A/file"), "old");
        const auto restored = BackupService::restore(zip, root, {u"A"_s, u"B"_s});
        QVERIFY(restored);
        QCOMPARE(entryNames(*restored), QStringList({u"A"_s, u"B"_s}));
        QCOMPARE(readFile(root + u"/A/file"_s), "new");
        QCOMPARE(readFile(configs + u"/B/cfg"_s), "new");
    }

    void cancellationPreservesPreviousBackup()
    {
        const QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const auto root = makeTree(tmp.path());
        const auto zip = tmp.filePath(u"copy.zip"_s);
        const std::vector<BackupService::Item> items{{.name = u"A"_s, .version = {}, .source = {}}};
        writeFile(root + u"/A/file"_s, "old");
        QVERIFY(BackupService::backup(root, items, zip, u"1"_s));
        const auto original = readFile(zip);
        QVERIFY(!original.isEmpty());

        writeFile(root + u"/A/file"_s, "new");
        QVERIFY(!BackupService::backup(root, items, zip, u"2"_s, {}, BackupService::Publish::CreateNew));
        QCOMPARE(readFile(zip), original);
        const auto cancelled = BackupService::backup(root, items, zip, u"2"_s,
                                                     [](qint64, qint64) { return false; });
        QVERIFY(!cancelled);
        QCOMPARE(cancelled.error().kind, Error::Kind::Cancelled);
        QCOMPARE(readFile(zip), original);

        // Files are sorted in the backup plan. Make the second one disappear
        // after the writer has already consumed and closed the first file.
        const auto second = root + u"/A/second"_s;
        writeFile(second, "second");
        const auto failed = BackupService::backup(root, items, zip, u"2"_s,
            [&second](qint64 done, qint64) { return done != 1 || QFile::remove(second); });
        QVERIFY(!failed);
        QCOMPARE(failed.error().kind, Error::Kind::Io);
        QCOMPARE(readFile(zip), original);

        std::stop_source stop;
        stop.request_stop();
        const auto inspected = BackupService::inspect(zip, stop.get_token());
        QVERIFY(!inspected);
        QCOMPARE(inspected.error().kind, Error::Kind::Cancelled);

        QVERIFY(BackupService::backup(root, items, zip, u"2"_s));
        const auto replacement = BackupService::inspect(zip);
        QVERIFY(replacement);
        QCOMPARE(replacement->toolVersion, u"2"_s);
    }

    void addonWithoutConfig();
    void restoreOverwrites();
    void notABackup();
    void unrelatedZipIsNotABackup();
    void foreignZipWithDirectoryEntriesRestores();
    void unsafeEntriesAreRefused_data();
    void unsafeEntriesAreRefused();
    void newerSchemaIsRefused();
    void oversizedManifestIsRefused();
    void swapManyAtomicRollsBackOnFailure();
    void swapKeepsOriginalWhenRollbackFails();
    void swapLeavesAFolderNamedBakAlone();
    void namesDifferingOnlyByCaseAreRefused();
    void unportableFileNameFailsTheBackupNotTheRestore();
    void secretFileIsOwnerOnlyAndAtomic();
    void backupTakesHiddenFilesAndNoLinks();
    void scratchFileIsRemovedUnlessCommitted();
};

void TstBackup::pathHelpers()
{
    const QString addons = QStringLiteral("/games/AO/data/Mods/Addons");
    QCOMPARE(BackupService::configsRootFor(addons),
             QStringLiteral("/games/AO/data/Mods/Configs"));
    QCOMPARE(BackupService::modsRootFor(addons), QStringLiteral("/games/AO/data/Mods"));
    // Trailing slash / odd input tolerated.
    QCOMPARE(BackupService::configsRootFor(addons + QLatin1Char('/')),
             QStringLiteral("/games/AO/data/Mods/Configs"));
    QVERIFY(BackupService::configsRootFor(QString()).isEmpty());
}

void TstBackup::roundTrip()
{
    const QTemporaryDir src;
    const QString addonsRoot = makeTree(src.path());
    const QString configsRoot = BackupService::configsRootFor(addonsRoot);

    writeFile(addonsRoot + u"/Foo/"_s + kManifest, "<UIAddon><Name>Foo</Name></UIAddon>");
    writeFile(addonsRoot + u"/Foo/Scripts/a.lua"_s, "-- foo code");
    writeFile(configsRoot + u"/Foo/user.cfg"_s, "foo settings");

    SourceRef source;
    source.type = SourceType::GitHub;
    source.owner = QStringLiteral("someone");
    source.repo = QStringLiteral("foo");

    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("backup.zip"));

    const auto r = BackupService::backup(
        addonsRoot, {{.name = QStringLiteral("Foo"), .version = QStringLiteral("1.2.3"), .source = source}}, zip,
        QStringLiteral("9.9.9"));
    QVERIFY2(r.has_value(), r ? "" : qPrintable(r.error().message));
    QCOMPARE(r->addonCount, 1);
    QCOMPARE(r->fileCount, 3); // manifest + a.lua + user.cfg

    // Inspect.
    const auto c = BackupService::inspect(zip);
    QVERIFY(c.has_value());
    QCOMPARE(c->toolVersion, QStringLiteral("9.9.9"));
    QCOMPARE(int(c->entries.size()), 1);
    QCOMPARE(c->entries[0].name, QStringLiteral("Foo"));
    QCOMPARE(c->entries[0].version, QStringLiteral("1.2.3"));
    QCOMPARE(c->entries[0].source, source);
    QVERIFY(c->entries[0].hasFiles);
    QVERIFY(c->entries[0].hasConfig);

    // Restore into a fresh, empty game tree.
    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    const QString outConfigs = BackupService::configsRootFor(outAddons);

    const auto rr = BackupService::restore(zip, outAddons);
    QVERIFY2(rr.has_value(), rr ? "" : qPrintable(rr.error().message));
    QCOMPARE(entryNames(*rr), QStringList{QStringLiteral("Foo")});
    // The restored entries carry the manifest's provenance data.
    QCOMPARE(rr->constFirst().version, QStringLiteral("1.2.3"));
    QCOMPARE(rr->constFirst().source, source);

    QVERIFY(QFileInfo::exists(outAddons + u"/Foo/"_s + kManifest));
    QCOMPARE(readFile(outAddons + u"/Foo/Scripts/a.lua"_s), QByteArray("-- foo code"));
    QCOMPARE(readFile(outConfigs + u"/Foo/user.cfg"_s), QByteArray("foo settings"));
    // Staging dir is cleaned up.
    QVERIFY(!QFileInfo::exists(outAddons + u"/.aam-restore"_s));
}

void TstBackup::brokenEntrySourceDoesNotBlockRestore()
{
    const QTemporaryDir tmp;
    const QString outAddons = makeTree(tmp.path());
    const QString zip = tmp.filePath(u"broken-source.zip"_s);

    SourceRef barSource;
    barSource.type = SourceType::GitLab;
    barSource.host = u"gitlab.example"_s;
    barSource.projectId = u"group/bar"_s;

    SourceRef fooDbSource;
    fooDbSource.type = SourceType::GitHub;
    fooDbSource.owner = u"existing"_s;
    fooDbSource.repo = u"foo"_s;

    SourceRef barDbSource;
    barDbSource.type = SourceType::GitHub;
    barDbSource.owner = u"old"_s;
    barDbSource.repo = u"bar"_s;

    QJsonObject fooEntry;
    fooEntry.insert(u"name"_s, u"Foo"_s);
    fooEntry.insert(u"version"_s, u"1.5"_s);
    fooEntry.insert(u"source"_s, 123);
    QJsonObject barEntry;
    barEntry.insert(u"name"_s, u"Bar"_s);
    barEntry.insert(u"version"_s, u"2.0"_s);
    barEntry.insert(u"source"_s, barSource.toJson());
    QJsonObject manifest;
    manifest.insert(u"schema"_s, BackupService::kSchema);
    manifest.insert(u"toolVersion"_s, u"test"_s);
    manifest.insert(u"createdAt"_s, u"2026-01-01T00:00:00Z"_s);
    manifest.insert(u"addons"_s, QJsonArray{fooEntry, barEntry});

    QVERIFY(test::makeZip(zip, {{QString::fromLatin1(BackupService::kManifestName),
                                 QJsonDocument(manifest).toJson(QJsonDocument::Compact)},
                                {u"Addons/Foo/a.lua"_s, "foo code"}, {u"Addons/Bar/a.lua"_s, "bar code"},
                                {u"Configs/Bar/user.cfg"_s, "bar cfg"}}));

    Database db;
    QVERIFY(db.open(tmp.filePath(u"prov.db"_s)).has_value());
    for (const auto &[name, source] : {std::pair{u"Foo"_s, fooDbSource}, std::pair{u"Bar"_s, barDbSource}}) {
        InstalledAddon row;
        row.name = name;
        row.folderName = name;
        row.path = outAddons + u"/"_s + name;
        row.trackedVersion = u"0.1"_s;
        row.sourceRef = source;
        QVERIFY(db.upsert(row).has_value());
    }

    const auto restored = BackupService::restore(zip, outAddons);
    QVERIFY2(restored.has_value(), restored ? "" : qPrintable(restored.error().message));
    QCOMPARE(entryNames(*restored), QStringList({u"Bar"_s, u"Foo"_s}));
    QCOMPARE(readFile(outAddons + u"/Foo/a.lua"_s), QByteArray("foo code"));
    QCOMPARE(readFile(outAddons + u"/Bar/a.lua"_s), QByteArray("bar code"));
    QCOMPARE(readFile(BackupService::configsRootFor(outAddons) + u"/Bar/user.cfg"_s), QByteArray("bar cfg"));

    // Same provenance rule as the restore coordinator: an invalid source keeps
    // the row's current sourceRef instead of writing Unknown over it.
    for (const auto &entry : *restored) {
        auto row = db.get(entry.name);
        QVERIFY(row.has_value());
        row->trackedVersion = entry.version;
        if (entry.source.isValid())
            row->sourceRef = entry.source;
        QVERIFY(db.upsert(*row).has_value());
    }
    const auto fooAfter = db.get(u"Foo"_s);
    const auto barAfter = db.get(u"Bar"_s);
    QVERIFY(fooAfter.has_value() && barAfter.has_value());
    QCOMPARE(fooAfter->sourceRef, fooDbSource);
    QCOMPARE(barAfter->sourceRef, barSource);
    QCOMPARE(fooAfter->trackedVersion, u"1.5"_s);
    QCOMPARE(barAfter->trackedVersion, u"2.0"_s);

    const auto inspected = BackupService::inspect(zip);
    QVERIFY(inspected.has_value());
    const auto it = std::ranges::find_if(inspected->entries, [](const BackupService::Entry &e) {
        return e.name == u"Foo"_s;
    });
    QVERIFY(it != inspected->entries.end());
    QVERIFY(!it->source.isValid());
}

void TstBackup::selectiveRestore()
{
    const QTemporaryDir src;
    const QString addonsRoot = makeTree(src.path());
    const QString configsRoot = BackupService::configsRootFor(addonsRoot);
    for (const QString &n : {u"Foo"_s, u"Bar"_s}) {
        writeFile(addonsRoot + u"/"_s + n + u"/"_s + kManifest, "<UIAddon/>");
        writeFile(configsRoot + u"/"_s + n + u"/user.cfg"_s, n.toUtf8() + " cfg");
    }

    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("b.zip"));
    const auto r = BackupService::backup(
        addonsRoot, {{.name = QStringLiteral("Foo"), .version = {}, .source = {}}, {.name = QStringLiteral("Bar"), .version = {}, .source = {}}}, zip,
        QStringLiteral("1"));
    QVERIFY(r.has_value());

    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    const auto rr = BackupService::restore(zip, outAddons, {QStringLiteral("Bar")});
    QVERIFY(rr.has_value());
    QCOMPARE(entryNames(*rr), QStringList{QStringLiteral("Bar")});
    QVERIFY(QFileInfo::exists(outAddons + u"/Bar/"_s + kManifest));
    QVERIFY(!QFileInfo::exists(outAddons + u"/Foo"_s)); // not selected
}

void TstBackup::addonWithoutConfig()
{
    const QTemporaryDir src;
    const QString addonsRoot = makeTree(src.path());
    writeFile(addonsRoot + u"/Baz/"_s + kManifest, "<UIAddon/>");
    writeFile(addonsRoot + u"/Baz/x.lua"_s, "x");
    // No Configs/Baz on disk.

    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("c.zip"));
    QVERIFY(BackupService::backup(addonsRoot, {{QStringLiteral("Baz"), {}, {}}}, zip,
                                  QStringLiteral("1"))
                .has_value());

    const auto c = BackupService::inspect(zip);
    QVERIFY(c.has_value());
    QCOMPARE(int(c->entries.size()), 1);
    QVERIFY(c->entries[0].hasFiles);
    QVERIFY(!c->entries[0].hasConfig);

    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    QVERIFY(BackupService::restore(zip, outAddons).has_value());
    QVERIFY(QFileInfo::exists(outAddons + u"/Baz/x.lua"_s));
    // No Configs tree should have been created for a config-less addon.
    QVERIFY(!QFileInfo::exists(BackupService::configsRootFor(outAddons) + u"/Baz"_s));
}

void TstBackup::restoreOverwrites()
{
    const QTemporaryDir src;
    const QString addonsRoot = makeTree(src.path());
    writeFile(addonsRoot + u"/Foo/"_s + kManifest, "<UIAddon/>");
    writeFile(addonsRoot + u"/Foo/v.lua"_s, "version-A");

    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("d.zip"));
    QVERIFY(BackupService::backup(addonsRoot, {{QStringLiteral("Foo"), {}, {}}}, zip,
                                  QStringLiteral("1"))
                .has_value());

    // Pre-existing, divergent copy at the restore target.
    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    writeFile(outAddons + u"/Foo/v.lua"_s, "version-B-local");
    writeFile(outAddons + u"/Foo/stale.lua"_s, "leftover");

    QVERIFY(BackupService::restore(zip, outAddons).has_value());
    // Swap replaced the whole folder: backup content wins, stale file gone.
    QCOMPARE(readFile(outAddons + u"/Foo/v.lua"_s), QByteArray("version-A"));
    QVERIFY(!QFileInfo::exists(outAddons + u"/Foo/stale.lua"_s));
    QVERIFY(!QFileInfo::exists(outAddons + u"/Foo.bak"_s)); // .bak cleaned on success
}

void TstBackup::notABackup()
{
    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("plain.zip"));
    // A zip with no Addons/ or Configs/ entries is not a backup.
    writeFile(dst.filePath(QStringLiteral("note.txt")), "hi");
    // Reuse backup() indirectly is awkward; build a trivial tree with nothing
    // matching the layout, then assert inspect rejects an unrelated zip path.
    QVERIFY(!BackupService::inspect(zip).has_value()); // missing file → io error
}

void TstBackup::unrelatedZipIsNotABackup()
{
    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("plain.zip"));
    QVERIFY(test::makeZip(zip, {{QStringLiteral("note.txt"), "hi"}}));
    const auto c = BackupService::inspect(zip);
    QVERIFY(!c.has_value());
    QCOMPARE(c.error().kind, Error::Kind::Parse);
}

void TstBackup::foreignZipWithDirectoryEntriesRestores()
{
    // A backup re-packed with an ordinary zip tool carries explicit directory
    // entries ("Addons/Foo/", "Addons/Foo/Scripts/"); they are not files to write.
    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("repacked.zip"));
    QVERIFY(test::makeZip(zip, {{QStringLiteral("Addons/"), {}},
                                {QStringLiteral("Addons/Foo/"), {}},
                                {QStringLiteral("Addons/Foo/Scripts/"), {}},
                                {QStringLiteral("Addons/Foo/Scripts/a.lua"), "code"},
                                {QStringLiteral("Configs/Foo/"), {}},
                                {QStringLiteral("Configs/Foo/user.cfg"), "cfg"}}));

    const auto c = BackupService::inspect(zip);
    QVERIFY2(c.has_value(), c ? "" : qPrintable(c.error().message));
    QCOMPARE(c->fileCount, 2);

    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    const auto rr = BackupService::restore(zip, outAddons);
    QVERIFY2(rr.has_value(), rr ? "" : qPrintable(rr.error().message));
    QCOMPARE(readFile(outAddons + QStringLiteral("/Foo/Scripts/a.lua")), QByteArray("code"));
    QCOMPARE(readFile(BackupService::configsRootFor(outAddons) + QStringLiteral("/Foo/user.cfg")),
             QByteArray("cfg"));
}

void TstBackup::unsafeEntriesAreRefused_data()
{
    QTest::addColumn<QString>("entry");
    // Backups also arrive from cloud storage; entry names are untrusted.
    QTest::newRow("addon-is-dot") << QStringLiteral("Addons/./x.lua");
    QTest::newRow("addon-is-parent") << QStringLiteral("Addons/../x.lua");
    QTest::newRow("addon-hidden") << QStringLiteral("Addons/.staging/x.lua");
    QTest::newRow("addon-stream") << QStringLiteral("Addons/Foo:s/x.lua");
    QTest::newRow("rel-parent") << QStringLiteral("Addons/Foo/../../x.lua");
    QTest::newRow("rel-trailing-parent") << QStringLiteral("Configs/Foo/..");
    QTest::newRow("rel-device") << QStringLiteral("Configs/Foo/NUL");
}

void TstBackup::unsafeEntriesAreRefused()
{
    QFETCH(QString, entry);

    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("hostile.zip"));
    QVERIFY(test::makeZip(zip, {{QStringLiteral("Addons/Good/a.lua"), "ok"}, {entry, "x"}}));

    const auto c = BackupService::inspect(zip);
    QVERIFY(!c.has_value());
    QCOMPARE(c.error().kind, Error::Kind::Parse);

    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    QVERIFY(!BackupService::restore(zip, outAddons).has_value());
    QVERIFY(!QFileInfo::exists(outAddons + QStringLiteral("/Good"))); // nothing was moved into place
    QVERIFY(!QFileInfo::exists(out.filePath(QStringLiteral("Mods/x.lua"))));
}

void TstBackup::newerSchemaIsRefused()
{
    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("future.zip"));
    QVERIFY(test::makeZip(zip, {{QStringLiteral("aam-backup.json"), R"({"schema":99,"addons":[]})"},
                                {QStringLiteral("Addons/Foo/a.lua"), "x"}}));
    const auto c = BackupService::inspect(zip);
    QVERIFY(!c.has_value());
    QCOMPARE(c.error().kind, Error::Kind::Parse);
}

void TstBackup::oversizedManifestIsRefused()
{
    const QTemporaryDir dst;
    const QString zip = dst.filePath(QStringLiteral("bomb.zip"));
    QVERIFY(test::makeZip(zip, {{QStringLiteral("aam-backup.json"), QByteArray(qsizetype{2} * 1024 * 1024, ' ')},
                                {QStringLiteral("Addons/Foo/a.lua"), "x"}}));
    QVERIFY(!BackupService::inspect(zip).has_value());
}

void TstBackup::swapManyAtomicRollsBackOnFailure()
{
    const QTemporaryDir d;
    // Pair 1 is valid (existing target gets replaced); pair 2 targets a path whose
    // parent doesn't exist, so its rename fails → the whole batch must roll back.
    writeFile(d.filePath(u"t1/f"_s), "OLD1");
    writeFile(d.filePath(u"s1/f"_s), "NEW1");
    writeFile(d.filePath(u"s2/f"_s), "NEW2");

    const std::vector<FsUtil::FileSwap> pairs = {
        {.staging = d.filePath(u"s1"_s), .target = d.filePath(u"t1"_s)},
        {.staging = d.filePath(u"s2"_s), .target = d.filePath(u"missing/t2"_s)}, // parent 'missing' doesn't exist
    };
    const auto r = FsUtil::swapManyAtomic(pairs);
    QVERIFY(!r.has_value()); // batch failed

    // t1 must be back to its original content — NOT left holding NEW1.
    QCOMPARE(readFile(d.filePath(u"t1/f"_s)), QByteArray("OLD1"));
    // The untouched staging dirs aside, nothing is left behind — no scratch
    // directory, visible or hidden.
    QCOMPARE(QDir(d.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
             QStringList({u"s2"_s, u"t1"_s}));
}

void TstBackup::swapKeepsOriginalWhenRollbackFails()
{
    const QTemporaryDir d;
    const QString target = d.filePath(u"target"_s);
    const QString staging = d.filePath(u"staging"_s);
    writeFile(target + u"/f"_s, "original");
    writeFile(staging + u"/f"_s, "replacement");

    const auto result = FsUtil::swapManyAtomic({FsUtil::FileSwap{.staging = staging, .target = target}}, [&target] -> Result<void> {
        if (!QDir(target).removeRecursively())
            return std::unexpected(Error::io(u"Could not arrange the test conflict"_s));
        writeFile(target, "conflict");
        return std::unexpected(Error::io(u"Finalize failed"_s));
    });
    QVERIFY(!result);
    QCOMPARE(result.error().kind, Error::Kind::RecoveryRequired);
    QCOMPARE(readFile(target), QByteArray("conflict"));
    const auto backups = QDir(d.path()).entryList({u".aam-swap-*"_s}, QDir::Dirs | QDir::Hidden);
    QCOMPARE(backups.size(), 1);
    const QString original = d.filePath(backups.first() + u"/0"_s);
    QCOMPARE(readFile(original + u"/f"_s), QByteArray("original"));
    QVERIFY(result.error().fileRecovery.has_value());
    QCOMPARE(result.error().fileRecovery->originals.size(), 1);
    QCOMPARE(result.error().fileRecovery->originals.constFirst().savedAt, original);
    QCOMPARE(result.error().fileRecovery->originals.constFirst().target, target);
    QVERIFY(result.error().message.contains(u"Finalize failed"_s));
}

void TstBackup::swapLeavesAFolderNamedBakAlone()
{
    // The original used to wait in "<target>.bak", after whatever was there had
    // been deleted. That name can be a folder of the user's own.
    QTemporaryDir d;
    writeFile(d.filePath(u"Foo/f"_s), "OLD");
    writeFile(d.filePath(u"Foo.bak/f"_s), "MINE");
    writeFile(d.filePath(u"stage/f"_s), "NEW");
    QVERIFY(FsUtil::swapInPlace(d.filePath(u"stage"_s), d.filePath(u"Foo"_s)).has_value());
    QCOMPARE(readFile(d.filePath(u"Foo/f"_s)), QByteArray("NEW"));
    QCOMPARE(readFile(d.filePath(u"Foo.bak/f"_s)), QByteArray("MINE"));
    QCOMPARE(QDir(d.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden),
             QStringList({u"Foo"_s, u"Foo.bak"_s}));
}

void TstBackup::namesDifferingOnlyByCaseAreRefused()
{
    // On Windows "Foo" and "foo" are one folder: restoring both would swap one
    // staging directory in twice, and the second swap destroys the first.
    QTemporaryDir dst;
    const QString zip = dst.filePath(u"case.zip"_s);
    QVERIFY(test::makeZip(zip, {{u"Addons/Foo/a.lua"_s, "1"}, {u"Addons/foo/b.lua"_s, "2"}}));
    const auto c = BackupService::inspect(zip);
    QVERIFY(!c.has_value());
    QCOMPARE(c.error().kind, Error::Kind::Parse);

    QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    writeFile(outAddons + u"/Foo/keep.lua"_s, "installed");
    QVERIFY(!BackupService::restore(zip, outAddons).has_value());
    QCOMPARE(readFile(outAddons + u"/Foo/keep.lua"_s), QByteArray("installed"));

    // The same addon in both trees is one name, not two.
    const QString ok = dst.filePath(u"ok.zip"_s);
    QVERIFY(test::makeZip(ok, {{u"Addons/Foo/a.lua"_s, "1"}, {u"Configs/Foo/user.cfg"_s, "2"}}));
    QVERIFY(BackupService::inspect(ok).has_value());
}

void TstBackup::unportableFileNameFailsTheBackupNotTheRestore()
{
#ifndef Q_OS_UNIX
    QSKIP("such a file cannot exist on this platform");
#else
    QTemporaryDir src;
    const QString addonsRoot = makeTree(src.path());
    writeFile(addonsRoot + u"/Foo/"_s + kManifest, "<UIAddon/>");
    writeFile(addonsRoot + u"/Foo/notes:old.txt"_s, "x"); // fine on Linux, a stream on Windows
    QTemporaryDir dst;
    const QString zip = dst.filePath(u"b.zip"_s);
    const auto r = BackupService::backup(addonsRoot, {{.name = u"Foo"_s, .version = {}, .source = {}}}, zip, u"1"_s);
    QVERIFY(!r.has_value());
    QVERIFY2(r.error().message.contains(u"notes:old.txt"_s), qPrintable(r.error().message));
    QVERIFY(!QFileInfo::exists(zip)); // no backup that could never be restored
#endif
}

void TstBackup::secretFileIsOwnerOnlyAndAtomic()
{
    const QTemporaryDir d;
    const QString path = d.filePath(QStringLiteral("sub/tokens.json"));

    QVERIFY(FsUtil::writeSecretFile(path, "first").has_value()); // creates the directory
    QCOMPARE(readFile(path), QByteArray("first"));
#ifdef Q_OS_UNIX
    // Nobody but the owner, on the final file.
    QCOMPARE(QFile::permissions(path) & (QFileDevice::ReadGroup | QFileDevice::WriteGroup
                                         | QFileDevice::ReadOther | QFileDevice::WriteOther),
             QFileDevice::Permissions());
#endif
    QVERIFY(FsUtil::writeSecretFile(path, "second").has_value());
    QCOMPARE(readFile(path), QByteArray("second"));
    // No temporary file is left next to it.
    QCOMPARE(QDir(d.filePath(QStringLiteral("sub"))).entryList(QDir::Files | QDir::Hidden),
             QStringList{QStringLiteral("tokens.json")});

    // A target that cannot be replaced reports an error and is left as it was.
    QVERIFY(QDir().mkpath(d.filePath(QStringLiteral("dir-in-the-way"))));
    QVERIFY(!FsUtil::writeFileAtomic(d.filePath(QStringLiteral("dir-in-the-way")), "x").has_value());
    QVERIFY(QFileInfo(d.filePath(QStringLiteral("dir-in-the-way"))).isDir());
}

void TstBackup::backupTakesHiddenFilesAndNoLinks()
{
#ifndef Q_OS_UNIX
    QSKIP("needs symbolic links");
#else
    // What a backup walks: every regular file including hidden ones, in nested
    // and hidden directories too — and nothing reached through a symbolic link,
    // which could point anywhere on the disk.
    const QTemporaryDir src;
    const QString addonsRoot = makeTree(src.path());
    const QString foo = addonsRoot + u"/Foo"_s;
    writeFile(foo + u"/"_s + kManifest, "<UIAddon/>");
    writeFile(foo + u"/.hidden"_s, "h");
    writeFile(foo + u"/.git/config"_s, "g");
    writeFile(foo + u"/deep/er/x.lua"_s, "x");
    writeFile(src.filePath(u"outside/secret.txt"_s), "secret");
    QVERIFY(QFile::link(src.filePath(u"outside/secret.txt"_s), foo + u"/link-to-file"_s));
    QVERIFY(QFile::link(src.filePath(u"outside"_s), foo + u"/link-to-dir"_s));
    QVERIFY(QFile::link(u"/nonexistent/target"_s, foo + u"/broken-link"_s));

    const QTemporaryDir dst;
    const QString zip = dst.filePath(u"links.zip"_s);
    const auto r = BackupService::backup(addonsRoot, {{.name = u"Foo"_s, .version = {}, .source = {}}}, zip, u"1"_s);
    QVERIFY2(r.has_value(), r ? "" : qPrintable(r.error().message));
    QCOMPARE(r->fileCount, 4);

    const QTemporaryDir out;
    const QString outAddons = makeTree(out.path());
    QVERIFY(BackupService::restore(zip, outAddons).has_value());
    QCOMPARE(readFile(outAddons + u"/Foo/.hidden"_s), QByteArray("h"));
    QCOMPARE(readFile(outAddons + u"/Foo/.git/config"_s), QByteArray("g"));
    QCOMPARE(readFile(outAddons + u"/Foo/deep/er/x.lua"_s), QByteArray("x"));
    QVERIFY(!QFileInfo::exists(outAddons + u"/Foo/link-to-file"_s));
    QVERIFY(!QFileInfo::exists(outAddons + u"/Foo/link-to-dir"_s));
    QVERIFY(!QFileInfo::exists(outAddons + u"/Foo/broken-link"_s));
#endif
}

void TstBackup::scratchFileIsRemovedUnlessCommitted()
{
    QTemporaryDir d;
    QString first;
    {
        const FsUtil::ScratchFile a(d.filePath(QStringLiteral("dl-XXXXXX.part")));
        const FsUtil::ScratchFile b(d.filePath(QStringLiteral("dl-XXXXXX.part")));
        QVERIFY(a.isValid());
        QVERIFY(b.isValid());
        QVERIFY(a.path() != b.path()); // unique names from one template
        QVERIFY(QFileInfo::exists(a.path()));
        first = a.path();
        writeFile(first, "bytes"); // openable by name by someone else
    }
    QVERIFY(!QFileInfo::exists(first)); // gone with its owner

    const QString finalPath = d.filePath(QStringLiteral("final.bin"));
    {
        FsUtil::ScratchFile c(d.filePath(QStringLiteral("dl-XXXXXX.part")));
        writeFile(c.path(), "kept");
        // The rename must work while the object is alive — on Windows that is
        // exactly what a QTemporaryFile, which keeps its file open, cannot do.
        QVERIFY(c.commitAs(finalPath));
        QVERIFY(!c.isValid());
        FsUtil::ScratchFile e(d.filePath(QStringLiteral("dl-XXXXXX.part")));
        QVERIFY(!e.commitAs(finalPath)); // the name is taken: refused, still owned
        QVERIFY(e.isValid());
    }
    QCOMPARE(readFile(finalPath), QByteArray("kept"));
    QCOMPARE(QDir(d.path()).entryList(QDir::Files | QDir::Hidden), QStringList{QStringLiteral("final.bin")});

    QVERIFY(!FsUtil::ScratchFile(d.filePath(QStringLiteral("no/such/dir/dl-XXXXXX.part"))).isValid());
}

QTEST_GUILESS_MAIN(TstBackup)
#include "tst_backup.moc"

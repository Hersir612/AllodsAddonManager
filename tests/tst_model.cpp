// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonTableModel.h"

#include "core/Version.h"
#include "ui/CatalogRows.h"
#include "ui/InstalledRows.h"

#include <QAbstractItemModelTester>
#include <QtTest>

#include <algorithm>

using namespace aam;
using namespace Qt::StringLiterals;

// Checkbox selection on the table model: installed rows are user-checkable,
// catalog rows are not, and selectedNames()/clearSelection() track the ticks.
class TstModel : public QObject {
    Q_OBJECT
private:
    static AddonRow installed(const QString &name)
    {
        AddonRow r;
        r.installed.name = name;
        r.operation.phase = RowPhase::Idle; // an installed row
        return r;
    }
    static AddonRow catalog(const QString &name)
    {
        AddonRow r;
        r.catalog.emplace().name = name;
        r.operation.phase = RowPhase::NotInstalled; // a Browse row
        return r;
    }

private slots:
    void installedRowsAreCheckable()
    {
        AddonTableModel m;
        m.setRows({installed(u"A"_s), catalog(u"B"_s)});

        const QModelIndex a = m.index(0, col(TableColumn::Name));
        const QModelIndex b = m.index(1, col(TableColumn::Name));
        QVERIFY(m.flags(a) & Qt::ItemIsUserCheckable);
        QVERIFY(!(m.flags(b) & Qt::ItemIsUserCheckable)); // catalog row not checkable
    }

    void tickingSelects()
    {
        AddonTableModel m;
        m.setRows({installed(u"A"_s), installed(u"B"_s), installed(u"C"_s)});

        QVERIFY(m.setData(m.index(0, col(TableColumn::Name)), Qt::Checked, Qt::CheckStateRole));
        QVERIFY(m.setData(m.index(2, col(TableColumn::Name)), Qt::Checked, Qt::CheckStateRole));
        QCOMPARE(m.selectedNames(), QStringList({u"A"_s, u"C"_s}));

        QCOMPARE(m.data(m.index(0, col(TableColumn::Name)), Qt::CheckStateRole).toInt(),
                 int(Qt::Checked));
        QCOMPARE(m.data(m.index(1, col(TableColumn::Name)), Qt::CheckStateRole).toInt(),
                 int(Qt::Unchecked));
    }

    void cannotSelectCatalogRow()
    {
        AddonTableModel m;
        m.setRows({catalog(u"X"_s)});
        QVERIFY(!m.setData(m.index(0, col(TableColumn::Name)), Qt::Checked, Qt::CheckStateRole));
        QVERIFY(m.selectedNames().isEmpty());
    }

    void clearSelectionResets()
    {
        AddonTableModel m;
        m.setRows({installed(u"A"_s), installed(u"B"_s)});
        m.setData(m.index(0, col(TableColumn::Name)), Qt::Checked, Qt::CheckStateRole);
        m.setData(m.index(1, col(TableColumn::Name)), Qt::Checked, Qt::CheckStateRole);
        QCOMPARE(m.selectedNames().size(), 2);
        m.clearSelection();
        QVERIFY(m.selectedNames().isEmpty());
    }

    void multiSourceDropdownAndSwitch()
    {
        AddonRow r = installed(u"Multi"_s);
        SourceRef gl;
        gl.type = SourceType::GitLab;
        gl.host = u"gitlab.timurlyashev.su"_s;
        gl.projectId = u"ltr/Multi"_s;
        SourceRef al;
        al.type = SourceType::Alloder;
        al.addonId = u"42"_s;
        r.sources = {{.ref = gl, .version = u"1.2.0"_s}, {.ref = al, .version = u"1.1.0"_s}};
        r.update.latestVersion = u"1.2.0"_s;

        AddonTableModel m;
        m.setRows({r});
        const QModelIndex src = m.index(0, col(TableColumn::Source));
        QCOMPARE(m.data(src, AddonTableModel::SourceCountRole).toInt(), 2);
        QCOMPARE(m.data(src, AddonTableModel::SourceNamesRole).toStringList().size(), 2);
        QCOMPARE(m.data(src, AddonTableModel::SourceTypeRole).toInt(), int(SourceType::GitLab));

        // Switch the active source via the dropdown role.
        QVERIFY(m.setData(src, 1, AddonTableModel::ActiveSourceRole));
        QCOMPARE(m.data(src, AddonTableModel::SourceTypeRole).toInt(), int(SourceType::Alloder));
        QCOMPARE(m.data(m.index(0, col(TableColumn::Available)), Qt::DisplayRole).toString(),
                 QStringLiteral("1.1.0"));
        QCOMPARE(m.rowAt(0)->source().type, SourceType::Alloder);

        QVERIFY(!m.setData(src, 5, AddonTableModel::ActiveSourceRole)); // out of range
    }

    void switchClearsStaleUpdate()
    {
        AddonRow row = installed(u"Example"_s);
        row.installed.trackedVersion = u"1.0"_s;
        row.operation.phase = RowPhase::UpdateAvailable;
        row.update.hasUpdate = true;
        SourceRef ref;
        ref.type = SourceType::GitHub;
        ref.owner = u"Author"_s;
        ref.repo = row.installed.name;
        row.sources.add({.ref = ref, .version = u"2"_s, .prerelease = true});
        ref.owner = u"Other"_s;
        row.sources.add({.ref = ref, .version = {}});
        AddonTableModel model;
        model.setRows({row});
        QVERIFY(model.index(0, col(TableColumn::Available)).data().toString().contains(u"pre-release"));
        QVERIFY(model.setData(model.index(0, col(TableColumn::Source)), 1, AddonTableModel::ActiveSourceRole));
        const auto *changed = model.rowAt(0);
        QVERIFY(changed);
        QVERIFY(!changed->update.hasUpdate);
        QCOMPARE(changed->operation.phase, RowPhase::Idle);
    }

    void ambiguousInstalledRowsAreNotActionable()
    {
        AddonRow first = installed(u"Shared"_s);
        first.installed.path = u"Addons/A"_s;
        first.selection.selected = true;
        first.update.hasUpdate = true;
        first.sources.add({.ref = alloder(u"17"_s), .version = u"2"_s});
        auto second = first;
        second.installed.path = u"Addons/B"_s;
        AddonTableModel model;
        model.setRows({first, second});
        QVERIFY(!model.findByName(first.installed.name));
        QVERIFY(!model.updateRow(first.installed.name, [](AddonRow &) { QFAIL("Ambiguous mutation"); }));
        QVERIFY(model.selectedNames().isEmpty());
        for (int i = 0; i < model.rowCount(); ++i) {
            const auto idx = model.index(i, col(TableColumn::Name));
            QVERIFY(idx.data(AddonTableModel::AmbiguousRole).toBool());
            QVERIFY(!idx.data(AddonTableModel::HasUpdateRole).toBool());
            QVERIFY(!model.flags(idx).testFlag(Qt::ItemIsUserCheckable));
            QVERIFY(!model.setData(idx, Qt::Checked, Qt::CheckStateRole));
            QVERIFY(!model.setData(idx, 0, AddonTableModel::ActiveSourceRole));
        }
        model.setRows({model.rows().first()});
        QVERIFY(model.findByName(first.installed.name));
        QVERIFY(model.selectedNames().isEmpty());
    }

    void mirrorOptIn()
    {
        QList<InstalledAddon> tracked;
        for (const auto &id : {u"18"_s, u"23"_s, u"28"_s, u"30"_s, u"31"_s}) {
            InstalledAddon addon;
            addon.name = id;
            addon.trackedVersion = u"v1"_s;
            addon.sourceRef.type = SourceType::GitLab;
            addon.sourceRef.host = u"gitlab.timurlyashev.su"_s;
            addon.sourceRef.projectId = id;
            tracked.append(addon);
        }
        QCOMPARE(tracked.size(), 5);
        const auto proposed = mirrorCandidates(tracked);
        QCOMPARE(proposed.size(), 4);
        QCOMPARE(proposed.first().sourceRef.displayId(), u"Hersir612/ModernUI"_s);
        QCOMPARE(proposed.last().sourceRef.displayId(), u"Hersir612/ModernDamageMeter"_s);
        QCOMPARE(proposed.last().trackedVersion, u"v1"_s);
        QCOMPARE(tracked.at(0).sourceRef.type, SourceType::GitLab);
        tracked[0].sourceRef.host = u"example.com"_s;
        tracked[1].sourceRef.branch = u"main"_s;
        tracked[2].sourceRef.assetPattern = u"*.zip"_s;
        tracked[3].sourceRef.pathFilter = u"src"_s;
        QVERIFY(mirrorCandidates(tracked).isEmpty());
    }

    void singleSourceHasNoDropdown()
    {
        AddonRow r = installed(u"Solo"_s);
        SourceRef gl;
        gl.type = SourceType::GitLab;
        r.sources = {{.ref = gl, .version = u"1.0"_s}};
        AddonTableModel m;
        m.setRows({r});
        QCOMPARE(m.data(m.index(0, col(TableColumn::Source)), AddonTableModel::SourceCountRole).toInt(),
                 1);
    }

    // --- buildInstalledRows: what a rescan keeps --------------------------------

    static InstalledAddon onDisk(const QString &name, const QString &version)
    {
        InstalledAddon a;
        a.name = name;
        a.folderName = name;
        a.path = QStringLiteral("Addons/") + name;
        a.manifestVersion = version;
        return a;
    }
    static SourceRef gitlab(const QString &project)
    {
        SourceRef r;
        r.type = SourceType::GitLab;
        r.host = QStringLiteral("gitlab.example");
        r.projectId = project;
        return r;
    }
    static SourceRef alloder(const QString &id)
    {
        SourceRef r;
        r.type = SourceType::Alloder;
        r.addonId = id;
        return r;
    }
    const static AddonRow &named(const QList<AddonRow> &rows, const QString &name)
    {
        const static AddonRow none;
        const auto it = std::ranges::find(rows, name, &AddonRow::name);
        return it == rows.end() ? none : *it;
    }

    void pickerAndCatalogKeepInstalledIdentity()
    {
        auto disk = onDisk(u"ModernUI"_s, u"1"_s);
        disk.folderName = u"ModernUI-main"_s;
        disk.path = u"Addons/ModernUI-main"_s;
        disk.author = u"Manifest Author"_s;
        auto tracked = disk;
        tracked.sourceRef = gitlab(u"18"_s);
        tracked.trackedVersion = u"2"_s;
        tracked.revision = QString(40, u'a');
        tracked.revisions.insert(u"lib"_s, QString(40, u'b'));

        auto rows = buildInstalledRows({disk}, {tracked}, {});
        QCOMPARE(rows.size(), 1);
        // A branch offer replaces the release variant in the same picker slot.
        auto branch = tracked.sourceRef;
        branch.branch = u"dev"_s;
        rows[0].sources.add({.ref = branch, .version = u"3"_s});
        AddonTableModel model;
        model.setRows(rows);
        QVERIFY(model.setData(model.index(0, col(TableColumn::Source)), 0, AddonTableModel::ActiveSourceRole));
        QCOMPARE(model.rowAt(0)->source(), branch);
        const auto inventory = model.inventory();
        QCOMPARE(inventory.size(), 1);
        const auto &actual = inventory.first();
        QVERIFY(actual.managed);
        QCOMPARE(actual.sourceRef, tracked.sourceRef);
        QCOMPARE(actual.folderName, disk.folderName);
        QCOMPARE(actual.path, disk.path);
        QCOMPARE(actual.manifestVersion, disk.manifestVersion);
        QCOMPARE(actual.version(), tracked.trackedVersion);
        QCOMPARE(actual.revision, tracked.revision);
        QCOMPARE(actual.revisions, tracked.revisions);

        AddonInfo offer;
        offer.name = u"Modern UI"_s;
        offer.author = u"Catalog Author"_s;
        offer.sourceRef = alloder(u"17"_s);
        const auto browse = buildCatalogRows({offer}, model.rows(), {});
        QCOMPARE(browse.size(), 1);
        const auto &match = browse.first();
        QCOMPARE(match.source(), tracked.sourceRef);
        QCOMPARE(match.name(), offer.name);
        QCOMPARE(match.author(), offer.author);
        QCOMPARE(match.installed.name, disk.name);
        QCOMPARE(match.installed.author, disk.author);
        QCOMPARE(match.installed.version(), tracked.trackedVersion);
    }

    void rescanDropsErrorAfterRevisionChange()
    {
        auto disk = onDisk(u"Shared"_s, u"1"_s);
        auto tracked = disk;
        tracked.sourceRef = gitlab(u"18"_s);
        tracked.revision = QString(40, u'a');
        auto previous = buildInstalledRows({disk}, {tracked}, {});
        previous[0].operation.phase = RowPhase::CheckError;
        previous[0].operation.message = u"Stale error"_s;
        previous[0].selection.selected = true;
        tracked.revision = QString(40, u'b');
        const auto refreshed = buildInstalledRows({disk}, {tracked}, previous);
        QCOMPARE(refreshed.first().operation.phase, RowPhase::Idle);
        QVERIFY(refreshed.first().operation.message.isEmpty());
        QVERIFY(refreshed.first().selection.selected);
    }

    void rescanKeepsCheckResultsOfOtherAddons()
    {
        // Two addons had updates; A was just updated to 2.0. Rebuilding the table
        // after that install must not forget that B still has one.
        InstalledAddon ta = onDisk(QStringLiteral("A"), QStringLiteral("1.0"));
        ta.sourceRef = gitlab(QStringLiteral("g/a"));
        ta.trackedVersion = QStringLiteral("2.0");
        InstalledAddon tb = onDisk(QStringLiteral("B"), QStringLiteral("1.0"));
        tb.sourceRef = gitlab(QStringLiteral("g/b"));
        tb.trackedVersion = QStringLiteral("1.0");

        QList<AddonRow> before = buildInstalledRows(
            {onDisk(QStringLiteral("A"), QStringLiteral("1.0")), onDisk(QStringLiteral("B"), QStringLiteral("1.0"))},
            {ta, tb}, {});
        for (AddonRow &r : before) { // what an update check wrote into the rows
            r.sources.setActiveVersion(QStringLiteral("2.0"));
            r.update.latestVersion = QStringLiteral("2.0");
            r.update.hasUpdate = true;
            r.operation.phase = RowPhase::UpdateAvailable;
        }
        before[1].selection.selected = true;

        const QList<AddonRow> after = buildInstalledRows(
            {onDisk(QStringLiteral("A"), QStringLiteral("2.0")), onDisk(QStringLiteral("B"), QStringLiteral("1.0"))},
            {ta, tb}, before);
        QCOMPARE(int(after.size()), 2);
        QCOMPARE(named(after, QStringLiteral("A")).operation.phase, RowPhase::UpToDate);
        QVERIFY(!named(after, QStringLiteral("A")).update.hasUpdate);
        QCOMPARE(named(after, QStringLiteral("B")).operation.phase, RowPhase::UpdateAvailable);
        QVERIFY(named(after, QStringLiteral("B")).update.hasUpdate);
        QCOMPARE(named(after, QStringLiteral("B")).update.latestVersion, QStringLiteral("2.0"));
        QVERIFY(named(after, QStringLiteral("B")).selection.selected);
    }

    void rescanKeepsMatchedAndPickedSources()
    {
        InstalledAddon t = onDisk(QStringLiteral("A"), QStringLiteral("1.0"));
        t.sourceRef = gitlab(QStringLiteral("g/a"));

        QList<AddonRow> before =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {t}, {});
        // The check matched the addon on alloder.ru and the user picked that source.
        before[0].sources.add({.ref = alloder(QStringLiteral("42")), .version = QStringLiteral("1.5")});
        QVERIFY(before[0].sources.activate(1));
        before[0].update.latestVersion = QStringLiteral("1.5");

        const QList<AddonRow> after =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {t}, before);
        const AddonRow a = named(after, QStringLiteral("A"));
        QCOMPARE(int(a.sources.size()), 2);
        QCOMPARE(a.sources.all().at(0).ref, gitlab(QStringLiteral("g/a"))); // provenance stays first
        const auto active = a.sources.activeIndex();
        QVERIFY(active);
        QCOMPARE(*active, 1);
        QCOMPARE(a.source(), alloder(QStringLiteral("42")));
        QCOMPARE(a.source(), a.sources.all().at(*active).ref); // the mirror invariant
        QCOMPARE(a.update.latestVersion, QStringLiteral("1.5"));
        QCOMPARE(a.operation.phase, RowPhase::UpdateAvailable);
    }

    void rescanDropsStateOfVanishedAddonsAndMarksMissing()
    {
        InstalledAddon t = onDisk(QStringLiteral("Gone"), QStringLiteral("1.0"));
        t.sourceRef = gitlab(QStringLiteral("g/gone"));
        t.trackedVersion = QStringLiteral("1.0");
        QList<AddonRow> before =
            buildInstalledRows({onDisk(QStringLiteral("Gone"), QStringLiteral("1.0"))}, {t}, {});
        before[0].selection.selected = true;
        before[0].update.latestVersion = QStringLiteral("9.0");
        before[0].sources.setActiveVersion(QStringLiteral("9.0"));

        const QList<AddonRow> after = buildInstalledRows({}, {t}, before);
        QCOMPARE(int(after.size()), 1);
        QVERIFY(after.at(0).missing);
        QCOMPARE(after.at(0).operation.phase, RowPhase::Missing);
        QVERIFY(!after.at(0).selection.selected); // a missing row cannot stay ticked
        QVERIFY(buildInstalledRows({}, {}, before).isEmpty());
    }

    void rescanDoesNotTransferSelectionToANewFolder()
    {
        auto old = installed(u"Shared"_s);
        old.installed.path = u"Addons/Alternate"_s;
        old.selection.selected = true;
        old.sources.add({.ref = alloder(u"17"_s), .version = u"2"_s});
        const auto after = buildInstalledRows({onDisk(old.installed.name, u"1"_s)}, {}, {old});
        QCOMPARE(after.size(), 1);
        QVERIFY(!after.first().selection.selected);
        QVERIFY(after.first().sources.isEmpty());
    }

    void neverCheckedRowStaysIdle()
    {
        const QList<AddonRow> first =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {}, {});
        const QList<AddonRow> again =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {}, first);
        QCOMPARE(again.at(0).operation.phase, RowPhase::Idle);
        QVERIFY(again.at(0).sources.isEmpty());
        QVERIFY(!again.at(0).source().isValid());
    }

    void updateOfferedConsistently()
    {
        // One definition for the update check, the source picker and the rescan.
        QVERIFY(isNewerVersion(QStringLiteral("1.0"), QStringLiteral("1.1")));
        QVERIFY(!isNewerVersion(QStringLiteral("1.1"), QStringLiteral("1.1")));
        QVERIFY(!isNewerVersion(QStringLiteral("2.0"), QStringLiteral("1.1")));
        QVERIFY(!isNewerVersion(QStringLiteral("1.0"), QString()));
        QVERIFY(isNewerVersion(QString(), QStringLiteral("1.0")));
        QVERIFY(isNewerVersion(QStringLiteral("dev 1a2b3c4"), QStringLiteral("dev 9f8e7d6")));
        QVERIFY(!isNewerVersion(QStringLiteral("dev 1a2b3c4"), QStringLiteral("dev 1a2b3c4")));

        AddonTableModel m;
        AddonRow r = installed(QStringLiteral("A"));
        r.installed.trackedVersion = QStringLiteral("dev 1a2b3c4");
        r.operation.phase = RowPhase::UpToDate;
        r.sources = {{.ref = gitlab(QStringLiteral("g/a")), .version = QStringLiteral("dev 1a2b3c4")},
                     {.ref = gitlab(QStringLiteral("g/fork")), .version = QStringLiteral("dev 9f8e7d6")},};
        m.setRows({r});
        // Picking the other source: a different commit is an update there, exactly
        // as the update check would report it.
        QVERIFY(m.setData(m.index(0, col(TableColumn::Source)), 1, AddonTableModel::ActiveSourceRole));
        QCOMPARE(m.rowAt(0)->operation.phase, RowPhase::UpdateAvailable);
    }

    void modelHonoursTheItemModelContract()
    {
        // QAbstractItemModelTester checks every signal the model emits against
        // what it then reports (row counts, index validity, change ranges) and
        // fails the test on any inconsistency.
        AddonTableModel m;
        const QAbstractItemModelTester tester(&m, QAbstractItemModelTester::FailureReportingMode::QtTest);

        AddonRow a = installed(QStringLiteral("A"));
        a.sources = {{.ref = gitlab(QStringLiteral("g/a")), .version = QStringLiteral("1.0")},
                     {.ref = alloder(QStringLiteral("1")), .version = QStringLiteral("2.0")},};
        a.installed.trackedVersion = QStringLiteral("1.0");
        m.setRows({a, installed(QStringLiteral("B")), catalog(QStringLiteral("C"))});
        QCOMPARE(m.rowCount(), 3);
        QCOMPARE(m.columnCount(), kTableColumnCount);

        QVERIFY(m.updateRow(QStringLiteral("B"), [](AddonRow &r) { r.operation.phase = RowPhase::Checking; }));
        QVERIFY(!m.updateRow(QStringLiteral("nobody"), [](AddonRow &) {}));
        QVERIFY(m.setData(m.index(0, col(TableColumn::Name)), Qt::Checked, Qt::CheckStateRole));
        QVERIFY(m.setData(m.index(0, col(TableColumn::Source)), 1, AddonTableModel::ActiveSourceRole));
        QVERIFY(!m.setData(m.index(0, col(TableColumn::Source)), 7, AddonTableModel::ActiveSourceRole));
        QVERIFY(!m.setData(QModelIndex(), Qt::Checked, Qt::CheckStateRole)); // an invalid index changes nothing
        m.clearSelection();
        QVERIFY(m.selectedNames().isEmpty());
        m.themeChanged();
        m.setRows({});
        m.themeChanged(); // an empty model has nothing to announce
        QCOMPARE(m.rowCount(), 0);
    }

    void sourceListKeepsTheActiveSourceInTheList()
    {
        SourceList list;
        QVERIFY(list.isEmpty());
        QVERIFY(list.active() == nullptr);
        QVERIFY(!list.activeRef().isValid()); // no source is an invalid reference, not a crash
        QVERIFY(!list.activate(0));
        list.setActiveVersion(QStringLiteral("1.0")); // nothing to set it on

        const SourceRef gl = gitlab(QStringLiteral("g/a"));
        const SourceRef al = alloder(QStringLiteral("7"));
        list.add({.ref = gl, .version = QStringLiteral("1.0")});
        list.add({.ref = al, .version = QString()});
        QCOMPARE(list.size(), 2);
        QCOMPARE(list.activeRef(), gl); // the first source is the one in use

        // A source is listed once: adding it again updates it in place…
        list.add({.ref = al, .version = QStringLiteral("2.0")});
        QCOMPARE(list.size(), 2);
        QCOMPARE(list.all().at(1).version, QStringLiteral("2.0"));
        // …and an empty version does not erase a known one.
        list.add({.ref = al, .version = QString()});
        QCOMPARE(list.all().at(1).version, QStringLiteral("2.0"));

        QVERIFY(!list.activate(2));
        QVERIFY(!list.activate(-1));
        QVERIFY(!list.activate(gitlab(QStringLiteral("g/other"))));
        QCOMPARE(list.activeRef(), gl); // a refused activation changes nothing
        QVERIFY(list.activate(al));
        QCOMPARE(list.activeIndex(), 1);
        list.setActiveVersion(QStringLiteral("2.1"));
        QCOMPARE(list.active()->version, QStringLiteral("2.1"));

        // Reordering keeps the same source in use, wherever it lands.
        list.orderBy([](const CatalogOffer &s) { return s.ref.type == SourceType::Alloder ? 0 : 1; });
        QCOMPARE(list.all().at(0).ref, al);
        QCOMPARE(list.activeRef(), al);
        QCOMPARE(list.activeIndex(), 0);
    }

    void sourceListCollapsesGitLabProjectVariants()
    {
        // The same GitLab project as a release and as a branch is one addon:
        // the variant replaces the old entry in place and becomes the active
        // source, whatever the id spelling or the host's case.
        SourceList list;
        SourceRef release = gitlab(QStringLiteral("18"));
        SourceRef branch = release;
        branch.branch = QStringLiteral("main");
        list.add({.ref = release, .version = QStringLiteral("v1")});
        QCOMPARE(list.size(), 1);
        QCOMPARE(list.activeRef(), release);
        list.add({.ref = branch, .version = QStringLiteral("dev aaaaaaaa")});
        QCOMPARE(list.size(), 1); // collapsed, not appended
        QCOMPARE(list.activeRef(), branch); // the replacement is what a check just saw
        QCOMPARE(list.all().first().version, QStringLiteral("dev aaaaaaaa"));

        // A different project is a different source.
        SourceRef other = release;
        other.projectId = QStringLiteral("23");
        list.add({.ref = other, .version = QStringLiteral("v2")});
        QCOMPARE(list.size(), 2);

        // Host case alone must not split a project into two sources.
        SourceList hosts;
        SourceRef lower = gitlab(QStringLiteral("18"));
        SourceRef upper = lower;
        upper.host = QStringLiteral("GITLAB.example");
        upper.branch = QStringLiteral("main");
        hosts.add({.ref = lower, .version = QStringLiteral("v1")});
        hosts.add({.ref = upper, .version = QStringLiteral("dev bbbbbbbb")});
        QCOMPARE(hosts.size(), 1);
        QCOMPARE(hosts.activeRef(), upper);

        // Replacing a non-active entry keeps the active choice and its index.
        SourceList mixed;
        const SourceRef alloderRef = alloder(QStringLiteral("7"));
        mixed.add({.ref = release, .version = QStringLiteral("v1")});
        mixed.add({.ref = alloderRef, .version = QStringLiteral("2.0")});
        QVERIFY(mixed.activate(alloderRef));
        QCOMPARE(mixed.activeIndex(), 1);
        mixed.add({.ref = branch, .version = QStringLiteral("dev cccccccc")});
        QCOMPARE(mixed.size(), 2);
        QCOMPARE(mixed.activeRef(), alloderRef);
        QCOMPARE(mixed.activeIndex(), 1);
        QCOMPARE(mixed.all().first().ref, branch);

        // Switching back to the release variant must not inherit the branch's
        // version; a variant of the same branch keeps its known version.
        mixed.add({.ref = release, .version = {}});
        QCOMPARE(mixed.size(), 2);
        QCOMPARE(mixed.all().first().ref, release);
        QCOMPARE(mixed.all().first().version, QString());

        SourceRef variant = branch;
        variant.assetPattern = u"*.pak"_s;
        mixed.add({.ref = branch, .version = u"dev dddddddd"_s});
        mixed.add({.ref = variant, .version = {}});
        QCOMPARE(mixed.all().first().ref, variant);
        QCOMPARE(mixed.all().first().version, u"dev dddddddd"_s);
        QCOMPARE(mixed.activeRef(), alloderRef);
    }

    void branchInstallDoesNotShowReleaseTagAsAvailable()
    {
        SourceRef release = gitlab(u"18"_s);
        SourceRef branch = release;
        branch.branch = u"dev"_s;
        const QString branchSha(40, u'a');
        const QString releaseTag = u"v1.2.3"_s;

        AddonInfo offer;
        offer.name = u"Meter"_s;
        offer.sourceRef = release;
        offer.latestVersion = releaseTag;

        InstalledAddon tracked;
        tracked.name = u"Meter"_s;
        tracked.folderName = u"Meter"_s;
        tracked.path = u"/tmp/Meter"_s;
        tracked.trackedVersion = u"dev aaaaaaaa"_s;
        tracked.revision = branchSha;
        tracked.sourceRef = branch;

        QList<AddonRow> installedRows = buildInstalledRows(
            {tracked}, {tracked}, {});
        QVERIFY(installedRows.size() == 1);
        // Remembered release variant checked earlier, then the tracked branch ref replaces it.
        installedRows[0].sources.add({.ref = release, .version = releaseTag});
        installedRows[0].sources.add({.ref = branch, .version = {}, .revision = branchSha});
        QVERIFY(installedRows[0].sources.activate(branch));

        const QList<AddonRow> browse = buildCatalogRows({offer}, installedRows, {});
        QCOMPARE(browse.size(), 1);
        const AddonRow &row = browse.first();
        QCOMPARE(row.source(), branch);
        QVERIFY(row.update.latestVersion != releaseTag);
        QVERIFY(row.update.latestVersion.isEmpty());
        QVERIFY(!row.update.hasUpdate);
        QVERIFY(!row.updateAvailable());
        QCOMPARE(row.operation.phase, RowPhase::UpToDate);

        AddonTableModel model;
        model.setRows(browse);
        QCOMPARE(model.data(model.index(0, col(TableColumn::Available)), Qt::DisplayRole).toString(), QString());

        InstalledAddon onRelease = tracked;
        onRelease.sourceRef = release;
        onRelease.trackedVersion = u"v1.2.0"_s;
        onRelease.revision.clear();
        QList<AddonRow> releaseInstalled = buildInstalledRows({onRelease}, {onRelease}, {});
        releaseInstalled[0].sources.add({.ref = release, .version = releaseTag});
        releaseInstalled[0].update.latestVersion = releaseTag;
        const QList<AddonRow> releaseBrowse = buildCatalogRows({offer}, releaseInstalled, {});
        QCOMPARE(releaseBrowse.size(), 1);
        QCOMPARE(releaseBrowse.first().update.latestVersion, releaseTag);
        QVERIFY(releaseBrowse.first().update.hasUpdate);
        QVERIFY(releaseBrowse.first().updateAvailable());
        QCOMPARE(releaseBrowse.first().operation.phase, RowPhase::UpdateAvailable);
    }

    void rescanFollowsANewTrackedSource()
    {
        // Tracked from GitLab, with alloder found as an alternative. The user then
        // installs the addon from alloder: the database now says alloder, and that
        // newer decision wins over the source that merely was in use before.
        InstalledAddon t = onDisk(QStringLiteral("A"), QStringLiteral("1.0"));
        t.sourceRef = gitlab(QStringLiteral("g/a"));
        QList<AddonRow> before = buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {t}, {});
        before[0].sources.add({.ref = alloder(QStringLiteral("42")), .version = QStringLiteral("1.5")});
        QCOMPARE(before[0].source(), gitlab(QStringLiteral("g/a")));

        t.sourceRef = alloder(QStringLiteral("42"));
        t.trackedVersion = QStringLiteral("1.5");
        const QList<AddonRow> after =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.5"))}, {t}, before);
        const AddonRow a = named(after, QStringLiteral("A"));
        QCOMPARE(a.source(), alloder(QStringLiteral("42")));
        QCOMPARE(a.sources.size(), 2); // GitLab stays on offer in the picker
        QCOMPARE(a.update.latestVersion, QStringLiteral("1.5"));
        QVERIFY(!a.update.hasUpdate);
    }

    void rescanFollowsATrackedSourceVariantSwitch()
    {
        // The tracked GitLab project moved from the release ref to a branch ref
        // (e.g. after a branch switch rewrote provenance). The remembered release
        // source is a variant of the same project and must not clobber the fresh
        // database ref during the rescan's carry-over.
        InstalledAddon t = onDisk(QStringLiteral("A"), QStringLiteral("1.0"));
        t.sourceRef = gitlab(QStringLiteral("g/a"));
        QList<AddonRow> before =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {t}, {});
        before[0].sources.add({.ref = alloder(QStringLiteral("42")), .version = QStringLiteral("1.5")});
        QVERIFY(before[0].sources.activate(alloder(QStringLiteral("42"))));

        SourceRef branch = gitlab(QStringLiteral("g/a"));
        branch.branch = QStringLiteral("main");
        t.sourceRef = branch;
        t.trackedVersion = QStringLiteral("dev 1a2b3c4");
        const QList<AddonRow> after =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {t}, before);
        const AddonRow a = named(after, QStringLiteral("A"));
        QCOMPARE(a.source(), branch); // the database's branch ref wins
        QCOMPARE(a.sources.size(), 2); // the alloder mirror is still offered
        QCOMPARE(a.sources.all().at(1).ref, alloder(QStringLiteral("42")));
        QVERIFY(!a.update.hasUpdate); // no stale check result invents an update for the new variant

        // Switching back to the release ref likewise activates the release variant.
        t.sourceRef = gitlab(QStringLiteral("g/a"));
        t.trackedVersion = QStringLiteral("1.0");
        const QList<AddonRow> backToRelease =
            buildInstalledRows({onDisk(QStringLiteral("A"), QStringLiteral("1.0"))}, {t}, after);
        const AddonRow r = named(backToRelease, QStringLiteral("A"));
        QCOMPARE(r.source(), t.sourceRef);
        QCOMPARE(r.sources.size(), 2);
    }
};

QTEST_GUILESS_MAIN(TstModel)
#include "tst_model.moc"

// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AppPaths.h"
#include "core/FsUtil.h"
#include "core/Database.h"
#include "providers/GitHubProvider.h"
#include "ui/ActivityDialog.h"
#include "ui/AlloderDialog.h"
#include "ui/AddonController.h"
#include "ui/AddonEncoding.h"
#include "ui/SettingsKeys.h"
#include "ui/AddonDelegate.h"
#include "ui/AddonPage.h"
#include "ui/BackupDialog.h"
#include "ui/BranchDialog.h"
#include "ui/BackupCoordinator.h"
#include <QComboBox>
#include <QRadioButton>
#include "ui/CatalogAction.h"
#include "ui/CatalogCard.h"
#include "ui/CatalogRows.h"
#include "ui/DescriptionBrowser.h"
#include "ui/InstallCoordinator.h"
#include "ui/MainWindow.h"
#include "ui/SettingsDialog.h"

#include "FakeHttpClient.h"
#include "TestZip.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSettings>
#include <QSortFilterProxyModel>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QThreadPool>
#include <QTimer>
#include <QVariant>
#include <QtTest>

#include <QCoro/QCoroTimer>

#include <algorithm>
#include <chrono>

using namespace aam;
using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

namespace {
QString html4(const QString &src)
{
    return QStringLiteral("<p>text</p><img src=\"%1\">").arg(src);
}

// A FakeHttpClient whose answers for one URL substring arrive late: the
// request suspends on a timer, so a dialog can be exercised in the window
// between request and reply (user picks, window closes) deterministically.
class DelayedHttpClient : public FakeHttpClient {
public:
    QString delayedPart;

    QCoro::Task<Result<HttpResponse>> get(HttpRequest req, std::stop_token token) override
    {
        if (req.url.toString().contains(delayedPart)) {
            QTimer timer;
            timer.setSingleShot(true);
            timer.start(150ms);
            co_await qCoro(timer).waitForTimeout();
        }
        co_return co_await FakeHttpClient::get(std::move(req), std::move(token));
    }
};

// The branch-install preview the branch dialog hands to the coordinator:
// a branch archive at an exact commit, with the deployment revision recorded.
[[nodiscard]] ReleaseInfo branchPreview(const QString &archiveUrl, const QString &mainSha)
{
    ReleaseInfo preview;
    preview.version = u"dev "_s + mainSha.left(8);
    preview.assets = {{.name = u"main-"_s + mainSha.left(8) + u".zip"_s,
                       .url = QUrl(archiveUrl), .size = 0,},};
    preview.deployment = DeploymentPlan{.manifest = std::nullopt, .revision = mainSha, .dependencies = {}};
    return preview;
}

[[nodiscard]] SourceRef gitlabRef(const QString &project)
{
    SourceRef ref;
    ref.type = SourceType::GitLab;
    ref.host = u"gitlab.test"_s;
    ref.projectId = project;
    return ref;
}
} // namespace

class TstUi : public QObject {
    Q_OBJECT
private slots:
    void alloderReview()
    {
        const AlloderTerms terms{.text = u"Current terms"_s, .edition = u"Edition 1"_s, .digest = u"hash"_s};
        const QList<AlloderNotice> notices{
            {.title = u"Meter"_s, .author = u"Alice"_s, .license = u"MIT"_s},
            {.title = u"Other"_s, .author = u"Bob"_s, .license = {}},
        };
        AlloderDialog first(terms, notices, false);
        auto *check = first.findChild<QCheckBox *>();
        QVERIFY(check);
        auto *buttons = first.findChild<QDialogButtonBox *>();
        QVERIFY(buttons);
        auto *proceed = buttons->buttons().first();
        if (buttons->buttonRole(proceed) != QDialogButtonBox::AcceptRole)
            proceed = buttons->buttons().last();
        QVERIFY(!proceed->isEnabled());
        check->setChecked(true);
        QVERIFY(proceed->isEnabled());
        auto *licenses = first.findChild<DescriptionBrowser *>(u"alloderLicenses"_s);
        QVERIFY(licenses);
        QVERIFY(licenses->toPlainText().contains(u"Alice"_s));
        QVERIFY(licenses->toPlainText().contains(u"MIT"_s));
        QVERIFY(licenses->toPlainText().contains(u"Bob"_s));
        AlloderDialog repeat(terms, notices, true);
        QVERIFY(!repeat.findChild<QCheckBox *>());
    }

    void descriptionLoadsNoResources_data();
    void descriptionLoadsNoResources();
    void onlyWebLinksAreOpened_data();
    void onlyWebLinksAreOpened();
    void narrowActionColumn();
    void checkInstalledRow();
    void unknownCatalogVersion();
    void branchDialog();
    void branchDialogKeepsUserChoiceOnLateReply();
    void branchDialogKeepsDependencyAcrossMainBranchSwitch();
    void branchDialogFetchesExplicitBranchWhenBranchListFails();
    void branchDialogBusyUntilRepliesDrain();
    void retryReplaysFailedBranchChoice();
    void retryDroppedWhenRowSourceChanged();
    void parallelInstallsSerializeOnDestination();
    void restoreReconcilesProvenance();
    void profileSwitchDropsOldScan();
    void backupUsesTrackedSource();
    void backupPreviewAndActivity();
    void encodingDetection();
    void encodingFirstRun();
    void encodingMigration();
    void failedEncodingReadStopsMigration_data();
    void failedEncodingReadStopsMigration();
    void failedEncodingWriteRollsBackPreferences();
    void catalogSettingsAndMirrorConsent();
    void startupDuringRestore_data();
    void startupDuringRestore();
    void startupCheckSurvivesSlowFirstScan();
    void settingsRejectionKeepsProfileAndPreferences();
    void branchChoiceSurvivesProfileReset();
};

void TstUi::descriptionLoadsNoResources_data()
{
    QTest::addColumn<bool>("asUrl");
    QTest::newRow("file-url") << true; // <img src="file:///…">
    QTest::newRow("bare-path") << false; // <img src="/…"> — what a UNC path looks like to Qt
}

void TstUi::descriptionLoadsNoResources()
{
    QFETCH(bool, asUrl);

    // A real 4x4 image on disk, named by the description's HTML.
    const QTemporaryDir tmp;
    const QString png = tmp.filePath(QStringLiteral("local.png"));
    QImage img(4, 4, QImage::Format_RGB32);
    img.fill(Qt::red);
    QVERIFY(img.save(png));
    const QString src = asUrl ? QUrl::fromLocalFile(png).toString() : png;
    const auto shownImage = [&src](QTextEdit &edit) {
        edit.setHtml(html4(src));
        edit.document()->size(); // lay out, which is when the image is fetched
        return edit.document()->resource(QTextDocument::ImageResource, QUrl(src)).value<QImage>();
    };

    // The hazard is real: a plain browser reads the file off the disk. (A bare
    // Windows path is the exception that proves nothing either way: "Z:/…" is
    // taken for a URL with scheme "z", so only the URL form is shown there.)
#ifdef Q_OS_WIN
    const bool plainBrowserReadsIt = asUrl;
#else
    const bool plainBrowserReadsIt = true;
#endif
    if (plainBrowserReadsIt) {
        QTextBrowser plain;
        QCOMPARE(shownImage(plain).size(), QSize(4, 4));
    }

    DescriptionBrowser browser;
    QCOMPARE(shownImage(browser).size(), QSize(1, 1)); // the blank stand-in, not the file
    QVERIFY(browser.toPlainText().contains(QStringLiteral("text")));
    QCOMPARE(browser.loadResource(QTextDocument::ImageResource, QUrl::fromLocalFile(png)).value<QImage>().size(),
             QSize(1, 1));
    QVERIFY(browser.loadResource(QTextDocument::StyleSheetResource, QUrl::fromLocalFile(png))
                .toByteArray()
                .isEmpty());
    QVERIFY(!browser.openLinks());
    QVERIFY(!browser.openExternalLinks());
}

void TstUi::onlyWebLinksAreOpened_data()
{
    QTest::addColumn<QString>("link");
    QTest::addColumn<bool>("web");
    QTest::newRow("https") << QStringLiteral("https://alloder.ru/addon/1") << true;
    QTest::newRow("http") << QStringLiteral("http://example.org/") << true;
    QTest::newRow("upper") << QStringLiteral("HTTPS://example.org/") << true;
    QTest::newRow("file") << QStringLiteral("file:///C:/Windows/System32/calc.exe") << false;
    QTest::newRow("unc") << QStringLiteral("file://evil.test/share/x") << false;
    QTest::newRow("javascript") << QStringLiteral("javascript:alert(1)") << false;
    QTest::newRow("custom-scheme") << QStringLiteral("ms-msdt:/id") << false;
    QTest::newRow("mailto") << QStringLiteral("mailto:a@b.c") << false;
    QTest::newRow("relative") << QStringLiteral("page.html") << false;
    QTest::newRow("no-host") << QStringLiteral("https:///path") << false;
    QTest::newRow("empty") << QString() << false;
}

void TstUi::onlyWebLinksAreOpened()
{
    QFETCH(QString, link);
    QFETCH(bool, web);
    QCOMPARE(DescriptionBrowser::isWebLink(QUrl(link)), web);
}

void TstUi::narrowActionColumn()
{
    AddonTableModel model;
    AddonRow installedRow;
    installedRow.installed.name = QStringLiteral("Example");
    model.setRows({installedRow});
    const AddonDelegate delegate;
    QImage canvas(36, 38, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(Qt::transparent);
    QPainter painter(&canvas);
    QStyleOptionViewItem option;
    // At 30 px the menu leaves only 2 px for a button with 8 px padding.
    for (int width = 26; width <= canvas.width(); ++width) {
        option.rect = QRect(0, 0, width, canvas.height());
        delegate.paint(&painter, option, model.index(0, col(TableColumn::Action)));
    }
    QVERIFY(painter.end());
}

void TstUi::checkInstalledRow()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldName = QCoreApplication::applicationName();
    const auto testMode = QStandardPaths::isTestModeEnabled();
    const auto restore = qScopeGuard([&] {
        QCoreApplication::setApplicationName(oldName);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    const auto addonsRoot = [&tmp] { return tmp.filePath(u"Addons"_s); };
    const auto root = addonsRoot();
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    for (const auto &name : {u"First"_s, u"Second"_s}) {
        InstalledAddon item;
        item.name = name;
        item.folderName = name;
        item.path = root + u'/' + name;
        const auto ref = registry.github().parseRef(u"Author/" + name);
        QVERIFY(ref);
        item.sourceRef = *ref;
        QVERIFY(FsUtil::writeFileAtomic(item.path + u"/" + test::kManifestFile, test::manifest(name)));
        QVERIFY(db.upsert(item));
    }
    http.on(u"/releases?"_s, 200,
            R"([{"tag_name":"v2","assets":[{"name":"m.zip","browser_download_url":"https://x/m.zip"}]}])");
    MainWindow window;
    auto *controller = window.controller();
    auto *model = controller->installedModel();
    auto *timer = window.findChild<QTimer *>(u"startupCheck"_s);
    QVERIFY(timer);
    timer->start(60'000);
    QSignalSpy fullChecks(controller, &AddonController::updateCheckStarted);
    // Keep the real table, scanner and coordinator, with an isolated provider registry.
    InstallCoordinator installer(http, db, registry, model, controller->operationManager(),
                                 addonsRoot, [] { return TextEncoding::Utf8; });
    QVERIFY(disconnect(controller, &AddonController::manualCheckReady, nullptr, nullptr));
    QStringList observed;
    connect(controller, &AddonController::manualCheckReady, &installer, [&](std::optional<QString> name) {
        observed.append(name.value_or(u"*"_s));
        if (!name && !controller->busy()) {
            // Complete a busy interval before the event loop deletes the startup timer.
            const BusyScope operation(controller->operationManager());
        }
        installer.checkForUpdates(controller->operationManager()->token(), InstallCoordinator::Check::Manual,
                                  std::move(name));
    });
    QTRY_VERIFY(!controller->busy());
    QCOMPARE(model->rowCount(), 2);
    auto *tabs = window.findChild<QTabWidget *>();
    QVERIFY(tabs);
    auto *page = qobject_cast<AddonPage *>(tabs->widget(0));
    QVERIFY(page);
    page->view()->sortByColumn(col(TableColumn::Name), Qt::DescendingOrder);
    auto *proxy = page->proxy();
    const auto click = [&] {
        const auto action = proxy->index(0, col(TableColumn::Action));
        QCOMPARE(action.data(AddonTableModel::NameRole).toString(), u"Second"_s);
        QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
        QVERIFY(page->view()->itemDelegate()->editorEvent(&space, proxy, {}, action));
    };

    // Exercise the click while the old rows are still shown during a scan.
    connect(controller, &AddonController::busyChanged, controller, [&](bool) {
        click();
        controller->cancel();
    }, Qt::SingleShotConnection);
    controller->rescan();
    QTRY_VERIFY(!controller->busy());
    QVERIFY(http.requested.isEmpty());
    connect(controller, &AddonController::busyChanged, controller, click, Qt::SingleShotConnection);
    controller->rescan();
    QTRY_VERIFY(!controller->busy());
    QCOMPARE(http.requested.size(), 1);
    QVERIFY(http.requested.first().contains(u"/repos/Author/Second/releases?"));
    QVERIFY(model->findByName(u"Second"_s));
    QVERIFY(model->findByName(u"First"_s));
    QCOMPARE(model->findByName(u"Second"_s)->operation.phase, RowPhase::UpdateAvailable);
    QCOMPARE(model->findByName(u"First"_s)->operation.phase, RowPhase::Idle);
    QCOMPARE(fullChecks.size(), 0);

    controller->checkForUpdates();
    QVERIFY(!timer->isActive());
    QTRY_VERIFY(!controller->busy());
    QCOMPARE(fullChecks.size(), 1);
    QCOMPARE(model->findByName(u"First"_s)->operation.phase, RowPhase::UpdateAvailable);
    QCOMPARE(http.requested.filter(u"/repos/Author/First/releases?"_s).size(), 1);

    observed.clear();
    // Queue clicks at scan start, before a fast worker can finish synchronously.
    connect(controller, &AddonController::busyChanged, controller, [controller](bool) {
        controller->checkForUpdates(u"First"_s);
        controller->checkForUpdates(u"Second"_s);
        controller->checkForUpdates(u"First"_s);
    }, Qt::SingleShotConnection);
    controller->rescan();
    QTRY_VERIFY(!controller->busy());
    QCOMPARE(observed, QStringList({u"First"_s, u"Second"_s}));

    observed.clear();
    connect(controller, &AddonController::busyChanged, controller, [controller](bool) {
        controller->checkForUpdates(u"First"_s);
        controller->checkForUpdates();
        controller->checkForUpdates(u"Second"_s);
    }, Qt::SingleShotConnection);
    controller->rescan();
    QTRY_VERIFY(!controller->busy());
    QCOMPARE(observed, QStringList{u"*"_s});
}

void TstUi::unknownCatalogVersion()
{
    using namespace Qt::StringLiterals;
    AddonTableModel model;
    AddonRow row;
    row.catalog.emplace().name = u"Example"_s;
    row.installed.trackedVersion = u"1.0"_s;
    row.operation.phase = RowPhase::UpToDate;
    SourceRef source;
    source.type = SourceType::GitHub;
    source.owner = u"Example"_s;
    source.repo = row.name();
    row.sources.add({.ref = source, .version = row.installed.version()});
    source.owner = u"Other"_s;
    row.sources.add({.ref = source, .version = {}});
    model.setRows({row});
    QVERIFY(model.setData(model.index(0, col(TableColumn::Source)), 1, AddonTableModel::ActiveSourceRole));
    const auto *selected = model.rowAt(0);
    QVERIFY(selected);
    QVERIFY(selected->update.latestVersion.isEmpty());
    QCOMPARE(catalogAction(selected->operation.phase, selected->update.hasUpdate), CatalogAction::Reinstall);
    const auto request = catalogRequest(selected);
    QVERIFY(request);
    QVERIFY(request != catalogRequest(&row)); // same name, different source
    auto refreshed = *selected;
    refreshed.operation.phase = RowPhase::NotInstalled;
    QVERIFY(request != catalogRequest(&refreshed)); // same source, different action
    refreshed.ambiguous = true;
    QVERIFY(!catalogRequest(&refreshed));
    CatalogCard card(nullptr);
    card.showRow(selected);
    const auto *action = card.findChild<QPushButton *>(u"primary"_s);
    QVERIFY(action);
    QCOMPARE(action->text(), u"Reinstall"_s);
    AddonDelegate delegate;
    QAbstractItemDelegate &handler = delegate;
    const QSignalSpy clicks(&delegate, &AddonDelegate::actionClicked);
    QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
    QVERIFY(handler.editorEvent(&space, &model, {}, model.index(0, col(TableColumn::Action))));
    QCOMPARE(clicks.size(), 1);
    row.ambiguous = true;
    model.setRows({row});
    card.showRow(model.rowAt(0));
    QVERIFY(action->isHidden());
    QVERIFY(!handler.editorEvent(&space, &model, {}, model.index(0, col(TableColumn::Action))));
    QCOMPARE(clicks.size(), 1);
}

void TstUi::backupPreviewAndActivity()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldName = QCoreApplication::applicationName();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restore = qScopeGuard([&] {
        QCoreApplication::setApplicationName(oldName);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    AddonController controller;
    controller.useAddonsRootForThisRun(tmp.path());
    controller.setBackupRoot(tmp.path());
    QWidget parent;
    ActivityDialog activity(&controller, &parent);
    const auto *log = activity.findChild<QPlainTextEdit *>();
    QVERIFY(log);
    QVERIFY(log->maximumBlockCount() > 0);
    for (int i = 0; i < 600; ++i)
        emit controller.status(QString::number(i));
    QVERIFY(log->blockCount() <= log->maximumBlockCount());
    const auto history = log->toPlainText();
    emit controller.progressStatus(u"10%"_s);
    emit controller.progressStatus(u"20%"_s);
    QCOMPARE(log->toPlainText(), history);
    const auto *progress = activity.findChild<QLabel *>();
    QVERIFY(progress);
    QCOMPARE(progress->text(), u"20%"_s);

    const auto zip = tmp.filePath(u"sample.zip"_s);
    QVERIFY(test::makeZip(zip, {{u"Addons/A/one.txt"_s, "1"}}));
    BackupDialog dialog(&controller, {}, &parent);
    dialog.show();
    const auto buttons = dialog.findChildren<QPushButton *>();
    const auto cancel = std::ranges::find(buttons, u"Cancel operation"_s, &QPushButton::text);
    QVERIFY(cancel != buttons.end());
    const auto *confirm = dialog.findChild<QPushButton *>(u"primary"_s);
    QVERIFY(confirm);
    // The watcher delivers its result on the UI thread, after this cancellation.
    emit controller.previewReady(zip);
    QVERIFY((*cancel)->isVisible());
    (*cancel)->click();
    QTRY_VERIFY((*cancel)->isHidden());
    QVERIFY(!confirm->isEnabled());
    emit controller.previewReady(zip);
    QTRY_VERIFY(confirm->isEnabled());
    emit controller.previewReady(zip);
    dialog.reject();
    QTRY_VERIFY(!dialog.isVisible());
}

void TstUi::branchDialog()
{
    using namespace Qt::StringLiterals;
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider gl(http, tokens);
    auto ref = gl.parseRef(u"gitlab:gitlab.test/group/meter@main"_s);
    QVERIFY(ref);
    http.on(u"releases/permalink/latest"_s, 200,
            R"({"tag_name":"v1","assets":{"links":[{"name":"a.zip","url":"https://gitlab.test/a.zip"}]}})");
    http.on(u"branches/main"_s, 200,
            R"({"name":"main","commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}})");
    http.on(u"files/.aam.json"_s, 200, R"({
        "schemaVersion":1,"name":"Meter","addonDir":".",
        "dependencies":[{"project":"group/lib","commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "destination":"Lib","files":["a.lua"]}]})");
    http.on(u"lib/repository/branches?"_s, 200,
            R"([{"name":"dev","commit":{"id":"cccccccccccccccccccccccccccccccccccccccc"}}])");
    http.on(u"branches?"_s, 200,
            R"([{"name":"main","default":true,"commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}}])");
    const auto project = u"group/lib"_s;
    const auto mainSha = u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s;
    const auto configSha = u"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"_s;
    const auto devSha = u"cccccccccccccccccccccccccccccccccccccccc"_s;
    ref->dependencyBranches.insert(project, u"dev"_s);
    OperationManager busy;
    BranchDialog dialog(gl, *ref, &busy, nullptr);
    dialog.show();
    QTRY_COMPARE(dialog.findChildren<QComboBox *>().size(), 2);
    const auto boxes = dialog.findChildren<QComboBox *>();
    auto *dep = boxes.last();
    QTRY_COMPARE(dep->count(), 2);
    // The branch list reply restored the configured dependency branch.
    const auto chosen = dialog.choice();
    QVERIFY(chosen);
    QCOMPARE(chosen->ref.branch, u"main"_s);
    QCOMPARE(chosen->ref.dependencyBranches.value(project), u"dev"_s);
    QVERIFY(chosen->preview.deployment);
    QCOMPARE(chosen->preview.deployment->revision, mainSha);
    QCOMPARE(chosen->preview.deployment->dependencies.value(project).revision, devSha);
    QCOMPARE(chosen->preview.deployment->dependencies.value(project).archive.query(),
             u"sha="_s + devSha);
    // Pinned variant: index 0 → the configuration commit, no branch override.
    dep->setCurrentIndex(0);
    const auto pinned = dialog.choice();
    QVERIFY(pinned);
    QVERIFY(pinned->ref.dependencyBranches.isEmpty());
    QCOMPARE(pinned->preview.deployment->dependencies.value(project).revision, configSha);
    QCOMPARE(pinned->preview.deployment->dependencies.value(project).archive.query(), u"sha="_s + configSha);
    // The row model compares deployment SHAs, never an empty map key.
    const auto depShas = [&] {
        Revisions revisions;
        for (const auto &[p, d] : chosen->preview.deployment->dependencies.asKeyValueRange())
            revisions.insert(p, d.revision);
        return revisions;
    };
    AddonRow row;
    row.installed.trackedVersion = row.update.latestVersion = chosen->preview.version;
    row.installed.revision = pinned->preview.deployment->revision;
    row.installed.revisions = depShas();
    row.sources.add({.ref = chosen->ref, .version = chosen->preview.version,
                     .revisions = depShas(), .revision = chosen->preview.deployment->revision,});
    QVERIFY(!row.updateAvailable()); // identical SHAs → up to date despite "dev" versions
    row.installed.revisions.insert(project, configSha); // the dependency moved
    QVERIFY(row.updateAvailable());
    const auto radios = dialog.findChildren<QRadioButton *>();
    QCOMPARE(radios.size(), 2);
    radios.first()->click();
    const auto release = dialog.choice();
    QVERIFY(release);
    QVERIFY(release->ref.branch.isEmpty());
    QVERIFY(release->ref.dependencyBranches.isEmpty());
    QCOMPARE(release->preview.version, u"v1"_s);
    QVERIFY(release->preview.deployment == std::nullopt); // a release has no deployment
}

void TstUi::branchDialogKeepsUserChoiceOnLateReply()
{
    using namespace Qt::StringLiterals;
    DelayedHttpClient http;
    http.delayedPart = u"lib/repository/branches?"_s;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider gl(http, tokens);
    auto ref = gl.parseRef(u"gitlab:gitlab.test/group/meter@main"_s);
    QVERIFY(ref);
    http.on(u"releases/permalink/latest"_s, 200,
            R"({"tag_name":"v1","assets":{"links":[{"name":"a.zip","url":"https://gitlab.test/a.zip"}]}})");
    http.on(u"branches/main"_s, 200,
            R"({"name":"main","commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}})");
    http.on(u"files/.aam.json"_s, 200, R"({
        "schemaVersion":1,"name":"Meter","addonDir":".",
        "dependencies":[{"project":"group/lib","commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "destination":"Lib","files":["a.lua"]}]})");
    http.on(u"lib/repository/branches?"_s, 200,
            R"([{"name":"dev","commit":{"id":"cccccccccccccccccccccccccccccccccccccccc"}}])");
    http.on(u"branches?"_s, 200,
            R"([{"name":"main","default":true,"commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}}])");
    const auto project = u"group/lib"_s;
    const auto configSha = u"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"_s;
    const auto devSha = u"cccccccccccccccccccccccccccccccccccccccc"_s;
    ref->dependencyBranches.insert(project, u"dev"_s);
    {
        OperationManager busy;
        BranchDialog dialog(gl, *ref, &busy, nullptr);
        dialog.show();
        QTRY_COMPARE(dialog.findChildren<QComboBox *>().size(), 2);
        auto *dep = dialog.findChildren<QComboBox *>().last();
        QCOMPARE(dep->count(), 1); // the branch list has not arrived: not ready
        QVERIFY(!dialog.choice());
        // The user explicitly picks "From configuration" before the list lands.
        dep->setCurrentIndex(0);
        emit dep->activated(0);
        QTRY_COMPARE(dep->count(), 2); // the late reply fills the box…
        QVERIFY(dialog.choice());
        QVERIFY(dialog.choice()->ref.dependencyBranches.isEmpty()); // …around the user's pick
        QCOMPARE(dialog.choice()->preview.deployment->dependencies.value(project).revision, configSha);
    }
    {
        // Without a user pick the late reply restores the configured branch.
        OperationManager busy;
        BranchDialog dialog(gl, *ref, &busy, nullptr);
        dialog.show();
        auto *dep = dialog.findChildren<QComboBox *>().last();
        QTRY_COMPARE(dep->count(), 2);
        const auto choice = dialog.choice();
        QVERIFY(choice);
        QCOMPARE(choice->ref.dependencyBranches.value(project), u"dev"_s);
        QCOMPARE(choice->preview.deployment->dependencies.value(project).revision, devSha);
    }
}

void TstUi::branchDialogKeepsDependencyAcrossMainBranchSwitch()
{
    using namespace Qt::StringLiterals;
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider gl(http, tokens);
    auto ref = gl.parseRef(u"gitlab:gitlab.test/group/meter@main"_s);
    QVERIFY(ref);
    const QString mainSha(40, u'a');
    const QString featureSha(40, u'd');
    const QString configSha(40, u'b');
    const QString devSha(40, u'c');
    http.on(u"releases/permalink/latest"_s, 200,
            R"({"tag_name":"v1","assets":{"links":[{"name":"a.zip","url":"https://gitlab.test/a.zip"}]}})");
    http.on(u"branches/main"_s, 200,
            uR"({"name":"main","commit":{"id":"%1"}})"_s.arg(mainSha).toUtf8());
    http.on(u"branches/feature"_s, 200,
            uR"({"name":"feature","commit":{"id":"%1"}})"_s.arg(featureSha).toUtf8());
    http.on(u"files/.aam.json"_s, 200, uR"({
        "schemaVersion":1,"name":"Meter","addonDir":".",
        "dependencies":[{"project":"group/lib","commit":"%1",
            "destination":"Lib","files":["a.lua"]}]})"_s.arg(configSha).toUtf8());
    http.on(u"lib/repository/branches?"_s, 200,
            uR"([{"name":"dev","commit":{"id":"%1"}}])"_s.arg(devSha).toUtf8());
    http.on(u"branches?"_s, 200,
            uR"([{"name":"main","default":true,"commit":{"id":"%1"}},)"
            uR"({"name":"feature","commit":{"id":"%2"}}])"_s.arg(mainSha, featureSha).toUtf8());

    OperationManager busy;
    BranchDialog dialog(gl, *ref, &busy, nullptr);
    dialog.show();
    auto *names = dialog.findChild<QComboBox *>(u"branchNames"_s);
    QVERIFY(names);
    QTRY_COMPARE(dialog.findChildren<QComboBox *>().size(), 2);
    auto *dep = dialog.findChildren<QComboBox *>().last();
    QTRY_COMPARE(dep->count(), 2);
    dep->setCurrentIndex(dep->findText(u"dev"_s));
    QVERIFY(dialog.choice());
    QCOMPARE(dialog.choice()->ref.dependencyBranches.value(u"group/lib"_s), u"dev"_s);

    names->setCurrentIndex(names->findText(u"feature"_s));
    QTRY_VERIFY(dialog.choice() && dialog.choice()->ref.branch == u"feature"_s
                && dialog.choice()->ref.dependencyBranches.value(u"group/lib"_s) == u"dev"_s);
    dep = dialog.findChildren<QComboBox *>().last();
    QCOMPARE(dep->currentIndex() > 0, true);
    QCOMPARE(dep->currentText(), u"dev"_s);
    const auto choice = dialog.choice();
    QVERIFY(choice);
    QCOMPARE(choice->preview.deployment->revision, featureSha);
    QCOMPARE(choice->preview.deployment->dependencies.value(u"group/lib"_s).revision, devSha);
    QCOMPARE(choice->preview.deployment->dependencies.value(u"group/lib"_s).archive.query(), u"sha="_s + devSha);
}

void TstUi::branchDialogFetchesExplicitBranchWhenBranchListFails()
{
    using namespace Qt::StringLiterals;
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider gl(http, tokens);
    auto ref = gitlabRef(u"group/meter"_s);
    ref.branch = u"dev"_s;
    const QString devSha(40, u'c');
    http.on(u"releases/permalink/latest"_s, 200,
            R"({"tag_name":"v1","assets":{"links":[{"name":"a.zip","url":"https://gitlab.test/a.zip"}]}})");
    http.failOn(u"repository/branches?"_s);
    http.on(u"branches/dev"_s, 200,
            uR"({"name":"dev","commit":{"id":"%1","title":"tip"}})"_s.arg(devSha).toUtf8());

    OperationManager busy;
    BranchDialog dialog(gl, ref, &busy, nullptr);
    dialog.show();
    QTRY_VERIFY(dialog.choice().has_value());
    const auto choice = dialog.choice();
    QVERIFY(choice);
    QCOMPARE(choice->ref.branch, u"dev"_s);
    QCOMPARE(choice->preview.version, u"dev "_s + devSha.left(8));
    QVERIFY(std::ranges::any_of(http.requested, [](const QString &url) { return url.contains(u"branches/dev"_s); }));
}

void TstUi::branchDialogBusyUntilRepliesDrain()
{
    using namespace Qt::StringLiterals;
    DelayedHttpClient http;
    http.delayedPart = u"repository/branches?"_s; // the branch lists, main and dependency
    TokenStore tokens(TokenStore::Backing::Memory);
    GitLabProvider gl(http, tokens);
    auto ref = gl.parseRef(u"gitlab:gitlab.test/group/meter@main"_s);
    QVERIFY(ref);
    http.on(u"releases/permalink/latest"_s, 200,
            R"({"tag_name":"v1","assets":{"links":[{"name":"a.zip","url":"https://gitlab.test/a.zip"}]}})");
    http.on(u"branches/main"_s, 200,
            R"({"name":"main","commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}})");
    http.on(u"files/.aam.json"_s, 200, R"({
        "schemaVersion":1,"name":"Meter","addonDir":".",
        "dependencies":[{"project":"group/lib","commit":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "destination":"Lib","files":["a.lua"]}]})");
    http.on(u"lib/repository/branches?"_s, 200,
            R"([{"name":"dev","commit":{"id":"cccccccccccccccccccccccccccccccccccccccc"}}])");
    http.on(u"branches?"_s, 200,
            R"([{"name":"main","default":true,"commit":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}}])");
    OperationManager busy;
    auto *dialog = new BranchDialog(gl, *ref, &busy, nullptr);
    dialog->show();
    QVERIFY(busy.isBusy()); // requests are in flight
    dialog->deleteLater();
    QCoreApplication::sendPostedEvents(dialog, QEvent::DeferredDelete);
    QVERIFY(busy.isBusy()); // the delayed replies have not run yet
    QTRY_VERIFY(!busy.isBusy()); // once they drain, the busy flag releases
    QCoreApplication::processEvents();
    QVERIFY(!busy.isBusy());
}

void TstUi::retryReplaysFailedBranchChoice()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString addons = tmp.filePath(u"Addons"_s);
    QVERIFY(QDir().mkpath(addons));
    Database db;
    QVERIFY(db.open(tmp.filePath(u"a.db"_s)));
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);

    // The row's folder on disk differs from the manifest name: a row install
    // must write into the row's folder and keep the database key.
    const auto mainSha = u"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s;
    const SourceRef releaseRef = gitlabRef(u"group/meter"_s);
    SourceRef branchRef = releaseRef;
    branchRef.branch = u"main"_s;

    InstalledAddon tracked;
    tracked.name = u"Meter"_s;
    tracked.folderName = u"Meter-main"_s;
    tracked.path = addons + u"/Meter-main"_s;
    tracked.trackedVersion = u"v1"_s;
    tracked.sourceRef = releaseRef;
    QVERIFY(db.upsert(tracked));

    AddonTableModel model;
    AddonRow row;
    row.installed = tracked;
    row.installed.managed = true;
    row.sources.add({.ref = releaseRef, .version = tracked.trackedVersion});
    model.setRows({row});

    const QString zip = tmp.filePath(u"branch.zip"_s);
    QVERIFY(test::makeZip(zip, {{u"Meter/AddonDesc.(UIAddon).xdb"_s, test::manifest(u"Meter"_s)}}));
    QFile zipFile(zip);
    QVERIFY(zipFile.open(QIODevice::ReadOnly));
    const QByteArray zipBytes = zipFile.readAll();
    QVERIFY(!zipBytes.isEmpty());

    const auto preview = branchPreview(u"https://gitlab.test/group/meter/archive.zip?sha="_s + mainSha, mainSha);
    OperationManager busy;
    InstallCoordinator coordinator(http, db, registry, &model, &busy, [&] { return QString(addons); },
                                   [] { return TextEncoding::Utf8; });
    QEventLoop settle;
    connect(&busy, &OperationManager::busyChanged, &settle, [&settle](bool active) {
        if (!active)
            settle.quit();
    });
    const auto drain = [&] {
        if (busy.isBusy())
            settle.exec();
    };
    const auto archiveGets = [&] {
        return std::ranges::count_if(http.requested, [](const QString &url) { return url.contains(u"archive.zip"_s); });
    };
    const auto askedForLatestRelease = [&] {
        return std::ranges::any_of(http.requested, [](const QString &url) {
            return url.contains(u"releases/permalink/latest"_s);
        });
    };

    // The branch archive download fails: the choice is remembered for retry.
    http.failOn(u"archive.zip"_s);
    coordinator.install(branchRef, {}, u"Meter"_s, preview);
    drain();
    QCOMPARE(archiveGets(), 1);
    const auto failed = db.get(tracked.name);
    QVERIFY(failed);
    QCOMPARE(failed->trackedVersion, u"v1"_s); // provenance untouched by the failure
    QVERIFY(failed->revision.isEmpty());

    // A plain preview-less install() for the same row name is NOT the Reinstall
    // entry path: it must not silently replay the remembered branch choice.
    http.failOn(u"releases/permalink/latest"_s);
    coordinator.install(releaseRef, {}, tracked.name, std::nullopt);
    drain();
    QCOMPARE(archiveGets(), 1);
    QVERIFY(askedForLatestRelease());

    // Reinstall replays the exact branch choice (AddonController::reinstall's
    // entry point): the remembered choice wins over the release ref, and the
    // release endpoint is never asked again.
    http.failing.clear();
    http.on(u"archive.zip"_s, 200, zipBytes);
    const auto requestedBeforeReinstall = http.requested.size();
    coordinator.reinstallRow(tracked.name, {});
    drain();
    QCOMPARE(archiveGets(), 2);
    QVERIFY(std::ranges::none_of(http.requested.begin() + static_cast<qsizetype>(requestedBeforeReinstall),
                                 http.requested.end(),
                                 [](const QString &url) { return url.contains(u"releases/permalink/latest"_s); }));
    const auto updated = db.get(tracked.name);
    QVERIFY(updated);
    QCOMPARE(updated->revision, mainSha); // branch SHA recorded, not the old release
    QCOMPARE(updated->trackedVersion, preview.version);
    QCOMPARE(updated->sourceRef, branchRef);
    QCOMPARE(updated->folderName, u"Meter-main"_s);
    QVERIFY(QFileInfo::exists(addons + u"/Meter-main/"_s + QString::fromLatin1(test::kManifestFile)));

    // Success cleared the record: the next row action uses the tracked source.
    coordinator.installOrUpdateRow(tracked.name, {});
    drain();
    QVERIFY(askedForLatestRelease());
    QCOMPARE(archiveGets(), 2); // no third replay

    // A cancelled install stores no retry either.
    InstallCoordinator fresh(http, db, registry, &model, &busy, [&] { return QString(addons); },
                             [] { return TextEncoding::Utf8; });
    std::stop_source cancelled;
    cancelled.request_stop();
    const auto before = http.requested.size();
    fresh.install(branchRef, cancelled.get_token(), tracked.name, preview);
    drain();
    fresh.installOrUpdateRow(tracked.name, {});
    drain();
    QVERIFY(http.requested.size() > before); // fell back to fetching the tracked release

    // A new explicit choice with a preview replaces the remembered retry: a
    // later Reinstall replays the NEW choice, never the old branch ref.
    InstallCoordinator chooser(http, db, registry, &model, &busy, [&] { return QString(addons); },
                               [] { return TextEncoding::Utf8; });
    const QString otherSha(40, u'f');
    const auto otherPreview = branchPreview(u"https://gitlab.test/group/meter/archive.zip?sha="_s + otherSha, otherSha);
    const auto shaRequests = [&http](const QString &sha) {
        return std::ranges::count_if(http.requested, [&sha](const QString &url) { return url.contains(sha); });
    };
    const auto aBefore = shaRequests(mainSha);
    http.failOn(u"archive.zip"_s);
    chooser.install(branchRef, {}, tracked.name, preview); // fails → record remembers the aaaa choice
    drain();
    http.failing.clear();
    http.failOn(u"sha="_s + otherSha);
    chooser.install(branchRef, {}, tracked.name, otherPreview); // explicit new choice fails → replaces the record
    drain();
    http.failing.clear();
    const auto beforeReinstall = http.requested.size();
    chooser.reinstallRow(tracked.name, {}); // Reinstall: replays the ffff choice
    drain();
    QCOMPARE(shaRequests(otherSha), 2);    // its own attempt + the replay
    QCOMPARE(shaRequests(mainSha), aBefore + 1); // the replaced choice was never replayed
    QVERIFY(http.requested.size() > beforeReinstall);
}

void TstUi::retryDroppedWhenRowSourceChanged()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString addons = tmp.filePath(u"Addons"_s);
    QVERIFY(QDir().mkpath(addons));
    Database db;
    QVERIFY(db.open(tmp.filePath(u"a.db"_s)));
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);

    const SourceRef releaseRef = gitlabRef(u"group/meter"_s);
    SourceRef branchRef = releaseRef;
    branchRef.branch = u"main"_s;
    SourceRef githubRef;
    githubRef.type = SourceType::GitHub;
    githubRef.host = u"github.com"_s;
    githubRef.owner = u"Other"_s;
    githubRef.repo = u"Meter"_s;

    InstalledAddon tracked;
    tracked.name = u"Meter"_s;
    tracked.folderName = u"Meter"_s;
    tracked.path = addons + u"/Meter"_s;
    tracked.trackedVersion = u"v1"_s;
    tracked.sourceRef = releaseRef;
    QVERIFY(db.upsert(tracked));

    AddonTableModel model;
    AddonRow row;
    row.installed = tracked;
    row.installed.managed = true;
    row.sources.add({.ref = releaseRef, .version = tracked.trackedVersion});
    row.sources.add({.ref = githubRef, .version = u"v2"_s});
    model.setRows({row});

    const QString zip = tmp.filePath(u"gh.zip"_s);
    QVERIFY(test::makeZip(zip, {{u"Meter/AddonDesc.(UIAddon).xdb"_s, test::manifest(u"Meter"_s)}}));
    QFile zipFile(zip);
    QVERIFY(zipFile.open(QIODevice::ReadOnly));
    const QByteArray zipBytes = zipFile.readAll();
    QVERIFY(!zipBytes.isEmpty());

    const QString mainSha(40, u'a');
    const auto preview = branchPreview(u"https://gitlab.test/group/meter/archive.zip?sha="_s + mainSha, mainSha);
    OperationManager busy;
    InstallCoordinator coordinator(http, db, registry, &model, &busy, [&] { return QString(addons); },
                                   [] { return TextEncoding::Utf8; });
    QEventLoop settle;
    connect(&busy, &OperationManager::busyChanged, &settle, [&settle](bool active) {
        if (!active)
            settle.quit();
    });
    const auto drain = [&] {
        if (busy.isBusy())
            settle.exec();
    };
    const auto archiveGets = [&] {
        return std::ranges::count_if(http.requested, [](const QString &url) { return url.contains(u"archive.zip"_s); });
    };

    http.failOn(u"archive.zip"_s);
    coordinator.install(branchRef, {}, u"Meter"_s, preview);
    drain();
    QCOMPARE(archiveGets(), 1);

    // The user switches the row's source through the Source-column role.
    QVERIFY(model.setData(model.index(0, col(TableColumn::Source)), 1, AddonTableModel::ActiveSourceRole));
    QCOMPARE(model.findByName(u"Meter"_s)->source(), githubRef);

    http.failing.clear();
    http.on(u"repos/Other/Meter/releases"_s, 200,
            R"([{"tag_name":"v2","assets":[{"name":"gh.zip","browser_download_url":"https://github.test/gh.zip"}]}])");
    http.on(u"https://github.test/gh.zip"_s, 200, zipBytes);
    coordinator.installOrUpdateRow(u"Meter"_s, {});
    drain();

    QCOMPARE(archiveGets(), 1); // the failed branch archive was never replayed
    QVERIFY(std::ranges::any_of(http.requested, [](const QString &url) { return url.contains(u"repos/Other/Meter/releases"_s); }));
    QVERIFY(std::ranges::any_of(http.requested, [](const QString &url) { return url.contains(u"https://github.test/gh.zip"_s); }));
    const auto updated = db.get(tracked.name);
    QVERIFY(updated);
    QCOMPARE(updated->sourceRef, githubRef);
    QCOMPARE(updated->trackedVersion, u"v2"_s);
}

void TstUi::parallelInstallsSerializeOnDestination()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString addons = tmp.filePath(u"Addons"_s);
    QVERIFY(QDir().mkpath(addons));
    Database db;
    QVERIFY(db.open(tmp.filePath(u"a.db"_s)));
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);

    const QString shaA(40, u'a');
    const QString shaB(40, u'b');
    SourceRef refA = gitlabRef(u"18"_s); // numeric id…
    refA.branch = u"main"_s;
    SourceRef refB = gitlabRef(u"group/meter"_s); // …and the same project by path
    refB.branch = u"main"_s;

    const auto zipFor = [&](const QString &name) {
        const QString path = tmp.filePath(name + u".zip"_s);
        return test::makeZip(path, {{name + u"/AddonDesc.(UIAddon).xdb"_s, test::manifest(name)}})
                   ? path : QString();
    };
    const QString zipA = zipFor(u"MeterA"_s);
    const QString zipB = zipFor(u"MeterB"_s);
    QVERIFY(!zipA.isEmpty() && !zipB.isEmpty());
    const auto bytes = [](const QString &path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    http.on(u"/dl/a.zip"_s, 200, bytes(zipA));
    http.on(u"/dl/b.zip"_s, 200, bytes(zipB));

    AddonTableModel model;
    for (const QString &name : {u"MeterA"_s, u"MeterB"_s}) {
        InstalledAddon tracked;
        tracked.name = name;
        tracked.folderName = name;
        tracked.path = addons + u'/' + name;
        tracked.trackedVersion = u"v1"_s;
        tracked.sourceRef = name == u"MeterA"_s ? SourceRef(refA) : SourceRef(refB);
        QVERIFY(db.upsert(tracked));
        AddonRow row;
        row.installed = tracked;
        row.installed.managed = true;
        row.sources.add({.ref = tracked.sourceRef, .version = tracked.trackedVersion});
        auto rows = model.rows();
        rows.append(std::move(row));
        model.setRows(std::move(rows));
    }

    OperationManager busy;
    InstallCoordinator coordinator(http, db, registry, &model, &busy, [&] { return QString(addons); },
                                   [] { return TextEncoding::Utf8; });
    const auto previewA = branchPreview(u"https://gitlab.test/dl/a.zip"_s, shaA);
    const auto previewB = branchPreview(u"https://gitlab.test/dl/b.zip"_s, shaB);
    const auto got = [&http](const QString &part) {
        return std::ranges::any_of(http.requestedUrls, [&part](const QUrl &url) {
            return url.toString().contains(part);
        });
    };

    // An install with an unknown destination (a catalog/URL install) locks the
    // catalog: a row install started while it runs is refused, not queued.
    QStringList skipped;
    QObject::connect(&coordinator, &InstallCoordinator::status, &coordinator,
                     [&skipped](const QString &msg) {
        if (msg.contains(u"skipped"_s))
            skipped << msg;
    });
    bool reentered = false;
    http.duringGet = [&] {
        if (reentered)
            return;
        reentered = true;
        coordinator.install(refB, {}, u"MeterB"_s, previewB); // must be skipped
    };
    coordinator.install(refA, {}, {}, previewA); // no row: destination unknown
    QTRY_VERIFY(!busy.isBusy());
    http.duringGet = nullptr;
    QVERIFY(!got(u"/dl/b.zip"_s)); // the second install never downloaded
    QVERIFY(!skipped.isEmpty());
    QVERIFY(QFileInfo::exists(addons + u"/MeterA/"_s + QString::fromLatin1(test::kManifestFile)));
    QVERIFY(!QFileInfo::exists(addons + u"/MeterB/"_s + QString::fromLatin1(test::kManifestFile)));

    // …while two row installs with distinct known folders can overlap: the
    // second starts from inside the first's download and both complete.
    bool overlapped = false;
    reentered = false;
    http.duringGet = [&] {
        if (reentered)
            return;
        reentered = true;
        coordinator.install(refB, {}, u"MeterB"_s, previewB);
        overlapped = got(u"/dl/b.zip"_s); // B finished while A was still downloading
    };
    coordinator.install(refA, {}, u"MeterA"_s, previewA);
    QTRY_VERIFY(!busy.isBusy());
    http.duringGet = nullptr;
    QVERIFY(overlapped);
    QVERIFY(got(u"/dl/a.zip"_s));
    QVERIFY(QFileInfo::exists(addons + u"/MeterB/"_s + QString::fromLatin1(test::kManifestFile)));
}

void TstUi::profileSwitchDropsOldScan()
{
    const QTemporaryDir tmp;
    const auto oldName = QCoreApplication::applicationName();
    const auto testMode = QStandardPaths::isTestModeEnabled();
    const auto restore = qScopeGuard([&] {
        QCoreApplication::setApplicationName(oldName);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    const auto first = tmp.filePath(u"live/Addons"_s);
    const auto second = tmp.filePath(u"test/Addons"_s);
    QVERIFY(FsUtil::writeFileAtomic(first + u"/One/" + test::kManifestFile, test::manifest(u"One"_s)));
    QVERIFY(FsUtil::writeFileAtomic(second + u"/Two/" + test::kManifestFile, test::manifest(u"Two"_s)));
    AddonController controller;
    QVERIFY(controller.selectProfile(first));
    controller.setBackupRoot(tmp.filePath(u"copies"_s));
    QVERIFY(controller.selectProfile(second));
    QTRY_VERIFY(!controller.busy());
    const auto *installed = controller.installedModel();
    QCOMPARE(installed->rowCount(), 1);
    QCOMPARE(installed->rowAt(0)->name(), u"Two"_s);
    QVERIFY(controller.backupRoot() != tmp.filePath(u"copies"_s));
    controller.restoreFromFile(tmp.filePath(u"missing.zip"_s));
    QVERIFY(!controller.selectProfile(first));
    QTRY_VERIFY(!controller.busy());
    QVERIFY(controller.selectProfile(first));
    QTRY_VERIFY(!controller.busy());
    QCOMPARE(controller.backupRoot(), tmp.filePath(u"copies"_s));
    QCOMPARE(installed->rowAt(0)->name(), u"One"_s);
}

void TstUi::backupUsesTrackedSource()
{
    const QTemporaryDir tmp;
    const auto root = tmp.filePath(u"Addons"_s);
    Database db;
    QVERIFY(db.open(u":memory:"_s));
    QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
    InstalledAddon item;
    item.name = u"Meter"_s;
    item.folderName = u"Meter-main"_s;
    item.path = root + u"/Meter-main";
    item.sourceRef = gitlabRef(u"18"_s);
    item.trackedVersion = u"2.0"_s;
    QVERIFY(db.upsert(item));
    QVERIFY(FsUtil::writeFileAtomic(item.path + u"/file", "old"));
    AddonRow row;
    row.installed = item;
    row.sources.add({.ref = gitlabRef(u"23"_s), .version = u"1.0"_s});
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    AddonTableModel model;
    model.setRows({row});
    OperationManager busy;
    BackupCoordinator coordinator(http, tokens, db, &model, &busy, [root] { return QString(root); });
    coordinator.setBackupRoot(tmp.path());
    coordinator.backupAll({});
    QTRY_VERIFY(!busy.isBusy());
    const auto files = QDir(tmp.path()).entryList({u"*.zip"_s}, QDir::Files);
    QCOMPARE(files.size(), 1);
    const auto contents = BackupService::inspect(tmp.filePath(files.first()));
    QVERIFY(contents);
    QCOMPARE(contents->entries.size(), 1U);
    QCOMPARE(contents->entries.front().source, item.sourceRef);
    QCOMPARE(contents->entries.front().version, item.trackedVersion);
}

void TstUi::restoreReconcilesProvenance()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString addons = tmp.filePath(u"Addons"_s);
    QVERIFY(QDir().mkpath(addons));
    Database db;
    QVERIFY(db.open(tmp.filePath(u"a.db"_s)));

    SourceRef backupSource = gitlabRef(u"18"_s);
    backupSource.branch = u"main"_s;

    // Tracked with a stale higher version and SHAs the restored files cannot
    // match, from a source the backup disagrees with. The manifest name is
    // "Meter" but the folder is "Meter-main" — reconciliation must match by
    // folder, and the row named after the folder ("Meter-main" below, a
    // different addon in "OtherFolder") must not be touched.
    InstalledAddon stale;
    stale.name = u"Meter"_s;
    stale.folderName = u"Meter-main"_s;
    stale.path = addons + u"/Meter-main"_s;
    stale.trackedVersion = u"v9.9.9"_s;
    stale.revision = QString(40, u'd');
    stale.revisions.insert(u"group/lib"_s, QString(40, u'e'));
    stale.sourceRef.type = SourceType::GitHub;
    QVERIFY(db.upsert(stale));

    InstalledAddon namesake;
    namesake.name = u"Meter-main"_s; // manifest name equals the restored folder
    namesake.folderName = u"OtherFolder"_s;
    namesake.path = addons + u"/OtherFolder"_s;
    namesake.trackedVersion = u"v3.3.3"_s;
    namesake.revision = QString(40, u'c');
    namesake.sourceRef.type = SourceType::GitHub;
    QVERIFY(db.upsert(namesake));

    // A second row whose folder differs only by letter case must not turn an
    // exact unique folder match into an ambiguous one (nor be touched itself).
    InstalledAddon caseTwin;
    caseTwin.name = u"meter-main"_s;
    caseTwin.folderName = u"meter-main"_s;
    caseTwin.path = addons + u"/meter-main"_s;
    caseTwin.trackedVersion = u"v7.7.7"_s;
    caseTwin.sourceRef.type = SourceType::GitHub;
    QVERIFY(db.upsert(caseTwin));

    QJsonObject entry;
    entry.insert(u"name"_s, stale.folderName); // Entry::name is the folder name
    entry.insert(u"version"_s, u"v1.0"_s);
    entry.insert(u"source"_s, backupSource.toJson());
    QJsonObject manifest;
    manifest.insert(u"schema"_s, BackupService::kSchema);
    manifest.insert(u"toolVersion"_s, u"test"_s);
    manifest.insert(u"createdAt"_s, u"2026-01-01T00:00:00Z"_s);
    manifest.insert(u"addons"_s, QJsonArray{entry});
    const QString zip = tmp.filePath(u"backup.zip"_s);
    QVERIFY(test::makeZip(zip, {{QString::fromLatin1(BackupService::kManifestName), QJsonDocument(manifest).toJson()},
                                {u"Configs/Meter-main/user.cfg"_s, "settings"},
                                {u"Addons/Meter-main/AddonDesc.(UIAddon).xdb"_s, test::manifest(stale.name)}}));

    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    AddonTableModel model;
    OperationManager busy;
    BackupCoordinator coordinator(http, tokens, db, &model, &busy, [&] { return QString(addons); });
    QSignalSpy rescans(&coordinator, &BackupCoordinator::needsRescan);
    coordinator.restore(zip, BackupService::Selection{{stale.folderName, BackupService::Parts::Settings}}, {});
    QTRY_VERIFY(!busy.isBusy());
    QCOMPARE(rescans.size(), 1);
    const auto unchanged = db.get(stale.name);
    QVERIFY(unchanged);
    QCOMPARE(unchanged->sourceRef, stale.sourceRef);
    QCOMPARE(unchanged->trackedVersion, stale.trackedVersion);
    QCOMPARE(unchanged->revision, stale.revision);
    QCOMPARE(unchanged->revisions, stale.revisions);
    QVERIFY(QFileInfo::exists(tmp.filePath(u"Configs/Meter-main/user.cfg"_s)));
    QVERIFY(!QFileInfo::exists(stale.path));
    rescans.clear();
    coordinator.restore(zip, std::nullopt, {});
    QTRY_VERIFY(!busy.isBusy());
    QCOMPARE(rescans.size(), 1);
    const auto row = db.get(stale.name);
    QVERIFY(row);
    QCOMPARE(row->trackedVersion, u"v1.0"_s); // the backed-up version, not the stale one
    QVERIFY(row->revision.isEmpty());         // no SHAs may survive the restore
    QVERIFY(row->revisions.isEmpty());
    QCOMPARE(row->sourceRef, backupSource);
    const auto untouched = db.get(namesake.name);
    QVERIFY(untouched);
    QCOMPARE(untouched->trackedVersion, u"v3.3.3"_s); // matched by folder, not by name
    QCOMPARE(untouched->revision, namesake.revision);
    QCOMPARE(untouched->sourceRef.type, SourceType::GitHub);
    const auto twin = db.get(caseTwin.name);
    QVERIFY(twin);
    QCOMPARE(twin->trackedVersion, u"v7.7.7"_s);
    QVERIFY(QFileInfo::exists(addons + u"/Meter-main/"_s + QString::fromLatin1(test::kManifestFile)));
}

void TstUi::encodingDetection()
{
    QCOMPARE(AddonEncoding::fromCodePage(u"1251"), TextEncoding::Cp1251);
    QCOMPARE(AddonEncoding::fromCodePage(u"65001"), TextEncoding::Utf8);
    QVERIFY(!AddonEncoding::fromCodePage(u"1252"));
    QVERIFY(!AddonEncoding::fromCodePage(u""));
    QVERIFY(!AddonEncoding::fromCodePage(u"65001x"));
    QCOMPARE(AddonEncoding::resolve(EncodingMode::Automatic, {}), TextEncoding::Cp1251);
    QCOMPARE(AddonEncoding::resolve(EncodingMode::Automatic, TextEncoding::Utf8), TextEncoding::Utf8);
    QCOMPARE(AddonEncoding::resolve(EncodingMode::Automatic, TextEncoding::Cp1251), TextEncoding::Cp1251);
    QCOMPARE(AddonEncoding::resolve(EncodingMode::Cp1251, TextEncoding::Utf8), TextEncoding::Cp1251);
    QCOMPARE(AddonEncoding::resolve(EncodingMode::Utf8, TextEncoding::Cp1251), TextEncoding::Utf8);
}

void TstUi::encodingFirstRun()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldName = QCoreApplication::applicationName();
    const auto restore = qScopeGuard([&] { QCoreApplication::setApplicationName(oldName); });
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    for (const auto detected : {TextEncoding::Utf8, TextEncoding::Cp1251}) {
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        QVERIFY(AddonEncoding::prepare(db, detected).value_or(false));
        QVERIFY(AddonEncoding::load(db) == EncodingMode::Automatic);
        QCOMPARE(db.setting(SettingsKeys::kCp1251), detected == TextEncoding::Cp1251 ? u"1"_s : u"0"_s);
        QVERIFY(AddonEncoding::prepare(db, {}).value_or(false));
        QVERIFY(AddonEncoding::load(db) == EncodingMode::Automatic);
        QCOMPARE(db.setting(SettingsKeys::kCp1251), u"1"_s);
    }

    Database db;
    QVERIFY(db.open(u":memory:"_s));
    // Rejecting setup must leave an empty profile so a restart asks again.
    bool offeredDefault = false;
    const QObject context;
    QTimer::singleShot(0, &context, [&offeredDefault] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        const auto *combo = dialog->findChild<QComboBox *>();
        offeredDefault = combo && combo->currentData().value<EncodingMode>() == EncodingMode::Cp1251;
        dialog->reject();
    });
    QVERIFY(!AddonEncoding::prepare(db, {}).value_or(true));
    QVERIFY(offeredDefault);
    QVERIFY(!db.hasProfileData().value_or(true));
    QTimer::singleShot(0, &context, [] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        if (auto *combo = dialog->findChild<QComboBox *>())
            combo->setCurrentIndex(1);
        dialog->accept();
    });
    QVERIFY(AddonEncoding::prepare(db, {}).value_or(false));
    QVERIFY(AddonEncoding::load(db) == EncodingMode::Utf8);
    QVERIFY(AddonEncoding::prepare(db, TextEncoding::Cp1251).value_or(false));
    QVERIFY(AddonEncoding::load(db) == EncodingMode::Utf8);
}

void TstUi::encodingMigration()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    for (const auto &legacy : {QString(), u"0"_s, u"1"_s, u"invalid"_s}) {
        Database db;
        QVERIFY(db.open(u":memory:"_s));
        QVERIFY(db.setSetting(SettingsKeys::kAddonsRoot, tmp.path()));
        if (!legacy.isNull())
            QVERIFY(db.setSetting(SettingsKeys::kCp1251, legacy));
        QVERIFY(AddonEncoding::prepare(db, TextEncoding::Utf8).value_or(false));
        QVERIFY(AddonEncoding::load(db) == (legacy == u"0" ? EncodingMode::Utf8 : EncodingMode::Cp1251));
        QCOMPARE(db.setting(SettingsKeys::kCp1251), legacy == u"0" ? u"0"_s : u"1"_s);
        QVERIFY(AddonEncoding::save(db, EncodingMode::Automatic, TextEncoding::Utf8));
        QVERIFY(AddonEncoding::load(db) == EncodingMode::Automatic);
        QVERIFY(AddonEncoding::save(db, EncodingMode::Cp1251, TextEncoding::Utf8));
        QVERIFY(AddonEncoding::load(db) == EncodingMode::Cp1251);
    }
    Database closed;
    QVERIFY(!AddonEncoding::prepare(closed, {}));
    QVERIFY(!AddonEncoding::save(closed, EncodingMode::Automatic, {}));
}

void TstUi::failedEncodingReadStopsMigration_data()
{
    QTest::addColumn<QString>("key");
    QTest::newRow("automatic") << QString(SettingsKeys::kAutoEncoding);
    QTest::newRow("legacy") << QString(SettingsKeys::kCp1251);
}

void TstUi::failedEncodingReadStopsMigration()
{
    QFETCH(QString, key);
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto path = tmp.filePath(u"profile.db"_s);
    Database db;
    QVERIFY(db.open(path));
    QVERIFY(AddonEncoding::save(db, EncodingMode::Automatic, TextEncoding::Cp1251));
    const auto name = u"encoding-read"_s;
    const auto cleanup = qScopeGuard([&name] { QSqlDatabase::removeDatabase(name); });
    auto raw = QSqlDatabase::addDatabase(u"QSQLITE"_s, name);
    raw.setDatabaseName(path);
    QVERIFY2(raw.open(), qPrintable(raw.lastError().text()));
    QSqlQuery query(raw);
    // EXISTS still works. Reading the selected value raises an integer overflow.
    QVERIFY(query.exec(u"ALTER TABLE settings RENAME TO original_settings"_s));
    QVERIFY(query.exec(u"CREATE VIEW settings AS SELECT key, CASE WHEN key='%1' "
                       "THEN abs(-9223372036854775808) ELSE value END AS value FROM original_settings"_s.arg(key)));
    QVERIFY(db.hasProfileData().value_or(false));
    QVERIFY(!AddonEncoding::load(db));
    const auto ready = AddonEncoding::prepare(db, TextEncoding::Utf8);
    QVERIFY(!ready);
    QCOMPARE(ready.error().kind, Error::Kind::Io);
    QVERIFY(query.exec(u"DROP VIEW settings"_s));
    QVERIFY(query.exec(u"ALTER TABLE original_settings RENAME TO settings"_s));
    QVERIFY(AddonEncoding::load(db) == EncodingMode::Automatic);
    QCOMPARE(db.setting(SettingsKeys::kCp1251), u"1"_s);
}

void TstUi::failedEncodingWriteRollsBackPreferences()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldName = QCoreApplication::applicationName();
    const auto oldOrg = QCoreApplication::organizationName();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restore = qScopeGuard([&] {
        QCoreApplication::setApplicationName(oldName);
        QCoreApplication::setOrganizationName(oldOrg);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    QCoreApplication::setOrganizationName(u"AllodsAddonManagerTests"_s);
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.setSetting(SettingsKeys::kCp1251, u"1"_s));
    const auto name = u"encoding-write"_s;
    const auto cleanup = qScopeGuard([&name] { QSqlDatabase::removeDatabase(name); });
    auto raw = QSqlDatabase::addDatabase(u"QSQLITE"_s, name);
    raw.setDatabaseName(AppPaths::databaseFile());
    QVERIFY2(raw.open(), qPrintable(raw.lastError().text()));
    QSqlQuery query(raw);
    QVERIFY(query.exec(u"CREATE TRIGGER reject_cp BEFORE INSERT ON settings WHEN NEW.key = 'cp1251' "
                       "BEGIN SELECT RAISE(ABORT, 'rejected'); END"_s));

    AddonController controller;
    const bool autoUpdate = UpdateChecker::autoUpdateEnabled();
    bool warned = false;
    SettingsDialog dialog(&controller);
    auto *picker = dialog.findChild<QCheckBox *>(u"gitlabBranchPicker"_s);
    auto *encoding = dialog.findChild<QComboBox *>(u"addonEncoding"_s);
    auto *updates = dialog.findChild<QCheckBox *>(u"appAutoUpdate"_s);
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    QVERIFY(picker && encoding && updates && buttons);
    auto *ok = buttons->button(QDialogButtonBox::Ok);
    QVERIFY(ok);
    QVERIFY(!picker->isChecked());
    picker->setChecked(true);
    updates->setChecked(!autoUpdate);
    encoding->setCurrentIndex(encoding->findData(QVariant::fromValue(EncodingMode::Utf8)));
    QTimer::singleShot(0, &dialog, [&warned] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            warned = true;
            box->accept();
        }
    });
    ok->click();
    QVERIFY(warned);
    QVERIFY(dialog.result() != QDialog::Accepted);
    dialog.reject();
    QVERIFY(!controller.catalogSettings().branchPicker);
    QCOMPARE(controller.encodingMode(), EncodingMode::Cp1251);
    QCOMPARE(UpdateChecker::autoUpdateEnabled(), autoUpdate);
    QVERIFY(db.setting(SettingsKeys::kAutoEncoding).isNull());
    QCOMPARE(db.setting(SettingsKeys::kCp1251), u"1"_s);
    QVERIFY(db.setting(u"githubAuthors"_s).isNull());
}

void TstUi::catalogSettingsAndMirrorConsent()
{
    using namespace Qt::StringLiterals;
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldName = QCoreApplication::applicationName();
    const auto oldOrg = QCoreApplication::organizationName();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restore = qScopeGuard([&] {
        QCoreApplication::setApplicationName(oldName);
        QCoreApplication::setOrganizationName(oldOrg);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    QCoreApplication::setOrganizationName(u"AllodsAddonManagerTests"_s);
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.setSetting(u"addonsRoot"_s, tmp.path()));
    InstalledAddon old;
    old.name = u"ModernUI"_s;
    old.folderName = old.name;
    old.trackedVersion = u"v3.22.1"_s;
    old.sourceRef.type = SourceType::GitLab;
    old.sourceRef.host = u"gitlab.timurlyashev.su"_s;
    old.sourceRef.projectId = u"18"_s;
    QVERIFY(db.upsert(old));
    {
        AddonController controller;
        SettingsDialog dialog(&controller);
        auto *encoding = dialog.findChild<QComboBox *>(u"addonEncoding"_s);
        QVERIFY(encoding);
        QCOMPARE(encoding->count(), 3);
        QCOMPARE(encoding->currentData().value<EncodingMode>(), EncodingMode::Cp1251);
        encoding->setCurrentIndex(encoding->findData(QVariant::fromValue(EncodingMode::Automatic)));
        QVERIFY(encoding->currentText().contains(u"Automatic"));
        QVERIFY(encoding->currentText().contains(controller.detectedEncoding() == TextEncoding::Utf8 ? u"UTF-8"_s : u"Windows-1251"_s));
        encoding->setCurrentIndex(encoding->findData(QVariant::fromValue(EncodingMode::Cp1251)));
        QCOMPARE(encoding->currentText(), u"Windows-1251 (CP1251)"_s);
        auto *picker = dialog.findChild<QCheckBox *>(u"gitlabBranchPicker"_s);
        QVERIFY(picker);
        QVERIFY(!picker->isChecked());
        auto *ns = dialog.findChild<QLineEdit *>(u"gitlabBrowseNamespace"_s);
        auto *hint = dialog.findChild<QLabel *>(u"gitlabNamespaceHint"_s);
        QVERIFY(ns && hint);
        ns->clear();
        QVERIFY(hint->isHidden());
        picker->setChecked(true);
        QVERIFY(!hint->isHidden());
        ns->setText(u"team"_s);
        QVERIFY(hint->isHidden());
        auto *list = dialog.findChild<QListWidget *>();
        QVERIFY(list);
        QCOMPARE(list->count(), 4);
        list->setCurrentRow(0);
        const auto buttons = dialog.findChildren<QPushButton *>();
        const auto click = [&buttons](QStringView label) {
            const auto button = std::ranges::find(buttons, label, &QPushButton::text);
            if (button == buttons.end())
                return false;
            (*button)->click();
            return true;
        };
        QVERIFY(click(u"Down"));
        QCOMPARE(list->currentRow(), 1);
        QCOMPARE(list->model()->index(0, 0).data().toString(), u"OLDodin"_s);
        QVERIFY(click(u"Up"));
        QCOMPARE(list->currentRow(), 0);
        QVERIFY(click(u"Remove"));
        QCOMPARE(list->count(), 3);
        QVERIFY(click(u"Restore defaults"));
        QCOMPARE(list->count(), 4);
        QCOMPARE(list->model()->index(0, 0).data().toString(), u"Hersir612"_s);
        list->setCurrentRow(0);
        QVERIFY(click(u"Remove"));
        QCOMPARE(list->count(), 3);
        auto *box = dialog.findChild<QDialogButtonBox *>();
        QVERIFY(box);
        auto *ok = box->button(QDialogButtonBox::Ok);
        QVERIFY(ok);
        ok->click();
        QCOMPARE(controller.githubMirrors(), QStringList{u"Hersir612/ModernUI"_s});
        controller.switchToMirrors({});
        QCOMPARE(db.get(old.name).value_or(InstalledAddon{}).sourceRef, old.sourceRef);
    }
    AddonController reopened;
    QVERIFY(reopened.catalogSettings().branchPicker);
    QCOMPARE(reopened.catalogSettings().nameSpace, u"team"_s);
    {
        AddonPage catalog(AddonPage::Kind::Catalog, &reopened, nullptr);
        AddonRow modern;
        modern.catalog.emplace().name = old.name;
        SourceRef gh;
        gh.type = SourceType::GitHub;
        gh.owner = u"Hersir612"_s;
        gh.repo = old.name;
        modern.sources.add({.ref = gh, .version = u"3.22.1"_s});
        modern.sources.add({.ref = old.sourceRef, .version = u"3.22.1"_s});
        AddonRow other;
        other.catalog.emplace().name = u"Other"_s;
        gh.repo = other.name();
        other.sources.add({.ref = gh, .version = u"1.0"_s});
        reopened.browseModel()->setRows({modern, other});
        auto *filter = catalog.findChild<QComboBox *>(u"sourceFilter"_s);
        QVERIFY(filter);
        QCOMPARE(catalog.proxy()->rowCount(), 2);
        filter->setCurrentIndex(filter->findData(std::to_underlying(SourceType::GitLab)));
        QCOMPARE(catalog.proxy()->rowCount(), 1);
        QCOMPARE(catalog.proxy()->index(0, 0).data(AddonTableModel::NameRole).toString(), old.name);
        QCOMPARE(reopened.browseModel()->rowAt(0)->source().type, SourceType::GitHub);
    }
    {
        const bool current = UpdateChecker::autoUpdateEnabled();
        SettingsDialog settings(&reopened);
        auto *encoding = settings.findChild<QComboBox *>(u"addonEncoding"_s);
        QVERIFY(encoding);
        QCOMPARE(encoding->currentData().value<EncodingMode>(), EncodingMode::Cp1251);
        encoding->setCurrentIndex(encoding->findData(QVariant::fromValue(EncodingMode::Utf8)));
        auto *check = settings.findChild<QCheckBox *>(u"appAutoUpdate"_s);
        QVERIFY(check);
        check->setChecked(!current);
        settings.reject();
        QCOMPARE(reopened.encodingMode(), EncodingMode::Cp1251);
        QCOMPARE(UpdateChecker::autoUpdateEnabled(), current);
        AddonPage page(AddonPage::Kind::Installed, &reopened, nullptr);
        AddonRow first;
        first.installed.name = u"AAA"_s;
        first.installed.author = u"Someone"_s;
        first.selection.selected = true;
        AddonRow second;
        second.installed.name = u"BBB"_s;
        second.selection.selected = true;
        reopened.installedModel()->setRows({first, second});
        page.search()->setText(u"some"_s);
        QCOMPARE(page.checkedNames(), QStringList{first.installed.name});
        page.resetFilters();
        QCOMPARE(page.checkedNames(), QStringList({first.installed.name, second.installed.name}));
        second.installed.name = first.installed.name;
        reopened.installedModel()->setRows({first, second});
        page.search()->setText(u"some"_s);
        QCOMPARE(page.proxy()->rowCount(), 1);
        QVERIFY(page.checkedNames().isEmpty());
        QVERIFY(!page.proxy()->setData(page.proxy()->index(0, 0), Qt::Checked, Qt::CheckStateRole));
    }
    QCOMPARE(reopened.catalogSettings().authors, QStringList({u"OLDodin"_s, u"Alfa-ao"_s, u"sbulatnikov"_s}));
    FakeHttpClient http;
    TokenStore tokens(TokenStore::Backing::Memory);
    ProviderRegistry registry(http, tokens);
    auto &gh = registry.github();
    gh.configure({u"Hersir612"_s}, {});
    AddonRow installedRow;
    installedRow.installed = old;
    installedRow.installed.managed = true;
    installedRow.sources.add({.ref = old.sourceRef, .version = old.trackedVersion});
    auto *browse = reopened.browseModel();
    browse->setRows(buildCatalogRows(gh.catalog(old.name), {installedRow}, gh.authors()));
    QCOMPARE(browse->rowCount(), 1);
    QCOMPARE(browse->rowAt(0)->source(), old.sourceRef);
    // Confirm from inside an older install, then cancel before its first HTTP request.
    reopened.installedModel()->setRows({installedRow});
    bool attempted = false;
    connect(reopened.installedModel(), &QAbstractItemModel::dataChanged, &reopened, [&] {
        attempted = true;
        reopened.switchToMirrors(reopened.githubMirrors());
        reopened.cancel();
    }, Qt::SingleShotConnection);
    reopened.installOrUpdateRow(old.name);
    QVERIFY(attempted);
    QVERIFY(QTest::qWaitFor([&reopened] { return !reopened.hasActiveOperations(); }));
    const auto unchanged = db.get(old.name);
    QVERIFY(unchanged);
    QCOMPARE(unchanged->sourceRef, old.sourceRef);

    reopened.switchToMirrors(reopened.githubMirrors());
    QVERIFY(QTest::qWaitFor([&reopened] { return !reopened.hasActiveOperations(); }));
    QVERIFY(reopened.githubMirrors().isEmpty());
    const auto saved = db.get(old.name);
    QVERIFY(saved);
    QCOMPARE(saved->sourceRef.type, SourceType::GitHub);
    QCOMPARE(saved->sourceRef.displayId(), u"Hersir612/ModernUI"_s);
    QCOMPARE(saved->trackedVersion, old.trackedVersion);
    QCOMPARE(saved->folderName, old.folderName);
    QCOMPARE(browse->rowCount(), 1);
    QCOMPARE(browse->rowAt(0)->source(), saved->sourceRef);

    // Refresh while the folder is missing and only the old GitLab namespace is browsed.
    AddonInfo legacy;
    legacy.name = old.name;
    legacy.sourceRef = old.sourceRef;
    browse->setRows(buildCatalogRows({legacy}, reopened.installedModel()->rows(), {}));
    QCOMPARE(browse->rowCount(), 1);
    QCOMPARE(browse->rowAt(0)->operation.phase, RowPhase::NotInstalled);
    const auto reinstall = browse->rowAt(0)->source();
    QCOMPARE(reinstall, saved->sourceRef);

    // Reinstall from the still-open row and check the actual provenance write.
    QFile zip(tmp.filePath(u"ModernUI.zip"_s));
    const auto entry = old.name + u'/' + test::kManifestFile;
    QVERIFY(test::makeZip(zip.fileName(), {{entry, test::manifest(old.name)}}));
    QVERIFY(zip.open(QIODevice::ReadOnly));
    const auto bytes = zip.readAll();
    QCOMPARE(zip.error(), QFileDevice::NoError);
    QCOMPARE(bytes.size(), zip.size());
    http.on(u"/ModernUI/releases?"_s, 200,
            R"([{"tag_name":"v3.23","assets":[{"name":"ModernUI.zip","browser_download_url":"https://x/ModernUI.zip"}]}])");
    http.on(u"/ModernUI.zip"_s, 200, bytes);
    OperationManager busy;
    InstallCoordinator installer(http, db, registry, reopened.installedModel(), &busy,
                                 [&tmp] { return tmp.path(); }, [] { return TextEncoding::Utf8; });
    bool installing = false;
    http.duringDownload = [&] { installing = installer.installing(); };
    QEventLoop completion;
    connect(&busy, &OperationManager::busyChanged, &completion, [&completion](bool active) {
        if (!active)
            completion.quit();
    });
    installer.install(reinstall, {});
    if (busy.isBusy())
        completion.exec();
    QVERIFY(!busy.isBusy());
    QVERIFY(installing);
    QVERIFY(!installer.installing());
    const auto updated = db.get(old.name);
    QVERIFY(updated);
    QCOMPARE(updated->sourceRef, saved->sourceRef);
    QCOMPARE(updated->trackedVersion, u"v3.23"_s);
    QVERIFY(QFileInfo::exists(tmp.filePath(entry)));
}

void TstUi::startupDuringRestore_data()
{
    QTest::addColumn<bool>("closeWindow");
    QTest::addColumn<bool>("manual");
    QTest::newRow("close waits for restore") << true << false;
    QTest::newRow("wait for idle") << false << false;
    QTest::newRow("manual check satisfies pending request") << false << true;
}

void TstUi::startupDuringRestore()
{
    QFETCH(bool, closeWindow);
    QFETCH(bool, manual);
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldFormat = QSettings::defaultFormat();
    const auto oldName = QCoreApplication::applicationName();
    const auto oldOrg = QCoreApplication::organizationName();
    const bool quitOnClose = QApplication::quitOnLastWindowClosed();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restoreApp = qScopeGuard([&] {
        QSettings::setDefaultFormat(oldFormat);
        QCoreApplication::setApplicationName(oldName);
        QCoreApplication::setOrganizationName(oldOrg);
        QApplication::setQuitOnLastWindowClosed(quitOnClose);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tmp.path());
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    QCoreApplication::setOrganizationName(QStringLiteral("AllodsAddonManagerTests"));
    QApplication::setQuitOnLastWindowClosed(false);
    QStandardPaths::setTestModeEnabled(true);

    // A restore (even a failed one) ends with a rescan. Keep a tracked,
    // missing addon across that reset so a check never contacts a provider.
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.selectProfile(tmp.path(), ProfileSelection::Remember));
    InstalledAddon missing;
    missing.name = QStringLiteral("Missing");
    missing.folderName = missing.name;
    missing.sourceRef.type = SourceType::GitHub;
    QVERIFY(db.upsert(missing));
    MainWindow window;
    QTRY_COMPARE(window.controller()->installedModel()->rowCount(), 1);

    QThreadPool *pool = QThreadPool::globalInstance();
    const int oldThreadCount = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    const auto restorePool = qScopeGuard([pool, oldThreadCount] { pool->setMaxThreadCount(oldThreadCount); });
    QSemaphore started;
    QSemaphore resume;
    pool->start([&] {
        started.release();
        resume.acquire();
    });
    auto releaseWorker = qScopeGuard([&] {
        resume.release();
        pool->waitForDone();
    });
    QVERIFY(started.tryAcquire(1, 5000));

    window.show();
    window.controller()->restoreFromFile(tmp.filePath(QStringLiteral("missing.zip")));
    QVERIFY(window.controller()->hasActiveOperations());
    QSignalSpy checks(window.controller(), &AddonController::updateCheckStarted);
    auto *timer = window.findChild<QTimer *>(QStringLiteral("startupCheck"));
    QVERIFY(timer);
    QSignalSpy due(timer, &QTimer::timeout);
    timer->start(0);
    QTRY_COMPARE(due.size(), 1);
    QCOMPARE(checks.size(), 0);
    if (closeWindow) {
        QVERIFY(!window.close());
        QVERIFY(window.isVisible());
    }
    if (manual)
        window.controller()->checkForUpdates();

    resume.release();
    releaseWorker.dismiss();
    QTRY_VERIFY(!window.controller()->hasActiveOperations());
    if (closeWindow)
        QTRY_VERIFY(!window.isVisible());
    QTRY_COMPARE(checks.size(), closeWindow ? 0 : 1);
    QCoreApplication::processEvents();
    QCOMPARE(checks.size(), closeWindow ? 0 : 1);
    if (manual)
        QCOMPARE(due.size(), 1);
}


void TstUi::startupCheckSurvivesSlowFirstScan()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldFormat = QSettings::defaultFormat();
    const auto oldName = QCoreApplication::applicationName();
    const auto oldOrg = QCoreApplication::organizationName();
    const bool quitOnClose = QApplication::quitOnLastWindowClosed();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restoreApp = qScopeGuard([&] {
        QSettings::setDefaultFormat(oldFormat);
        QCoreApplication::setApplicationName(oldName);
        QCoreApplication::setOrganizationName(oldOrg);
        QApplication::setQuitOnLastWindowClosed(quitOnClose);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tmp.path());
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    QCoreApplication::setOrganizationName(QStringLiteral("AllodsAddonManagerTests"));
    QApplication::setQuitOnLastWindowClosed(false);
    QStandardPaths::setTestModeEnabled(true);

    const auto root = tmp.filePath(u"Game/data/Mods/Addons"_s);
    QVERIFY(QDir().mkpath(root));
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.selectProfile(root, ProfileSelection::Remember));
    InstalledAddon missing;
    missing.name = u"Missing"_s;
    missing.folderName = missing.name;
    missing.sourceRef.type = SourceType::GitHub;
    QVERIFY(db.upsert(missing));

    QThreadPool *pool = QThreadPool::globalInstance();
    const int oldThreadCount = pool->maxThreadCount();
    pool->setMaxThreadCount(1);
    const auto restorePool = qScopeGuard([pool, oldThreadCount] { pool->setMaxThreadCount(oldThreadCount); });
    QSemaphore started;
    QSemaphore resume;
    pool->start([&] {
        started.release();
        resume.acquire();
    });
    auto releaseWorker = qScopeGuard([&] {
        resume.release();
        pool->waitForDone();
    });
    QVERIFY(started.tryAcquire(1, 5000));

    MainWindow window;
    window.show();
    QSignalSpy checks(window.controller(), &AddonController::updateCheckStarted);
    QTest::qWait(1000); // longer than the 700 ms startup delay
    auto *timer = window.findChild<QTimer *>(u"startupCheck"_s);
    QVERIFY2(timer != nullptr, "startup check timer was discarded while the initial scan was running");
    QCOMPARE(checks.size(), 0);

    resume.release();
    releaseWorker.dismiss();
    QTRY_COMPARE(checks.size(), 1);
}

void TstUi::settingsRejectionKeepsProfileAndPreferences()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldFormat = QSettings::defaultFormat();
    const auto oldName = QCoreApplication::applicationName();
    const auto oldOrg = QCoreApplication::organizationName();
    const bool quitOnClose = QApplication::quitOnLastWindowClosed();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restoreApp = qScopeGuard([&] {
        QSettings::setDefaultFormat(oldFormat);
        QCoreApplication::setApplicationName(oldName);
        QCoreApplication::setOrganizationName(oldOrg);
        QApplication::setQuitOnLastWindowClosed(quitOnClose);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tmp.path());
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    QCoreApplication::setOrganizationName(QStringLiteral("AllodsAddonManagerTests"));
    QApplication::setQuitOnLastWindowClosed(false);
    QStandardPaths::setTestModeEnabled(true);

    const auto rootA = tmp.filePath(u"A/data/Mods/Addons"_s);
    const auto rootB = tmp.filePath(u"B/data/Mods/Addons"_s);
    const auto backupA = tmp.filePath(u"backupA"_s);
    const auto backupB = tmp.filePath(u"backupB"_s);
    QVERIFY(QDir().mkpath(rootA));
    QVERIFY(QDir().mkpath(rootB));
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.selectProfile(rootA, ProfileSelection::Remember));
    QVERIFY(db.setSettings({{u"autoAddonEncoding"_s, u"0"_s}, {u"cp1251"_s, u"1"_s},
                            {u"backupRoot"_s, backupA}, {u"githubAuthors"_s, u"bad login"_s}}));
    QVERIFY(db.selectProfile(rootB, ProfileSelection::Remember));
    QVERIFY(db.setSettings({{u"autoAddonEncoding"_s, u"0"_s}, {u"cp1251"_s, u"0"_s},
                            {u"backupRoot"_s, backupB}}));
    QVERIFY(db.selectProfile(rootA, ProfileSelection::Remember));
    const auto profileA = db.profileId();
    const auto canonicalA = QFileInfo(rootA).canonicalFilePath();
    const auto canonicalB = QFileInfo(rootB).canonicalFilePath();

    AddonController controller;
    QCOMPARE(controller.profileId(), profileA);
    SettingsDialog dialog(&controller);
    dialog.show();
    QLineEdit *pathField = nullptr;
    for (auto *field : dialog.findChildren<QLineEdit *>()) {
        if (field->text() == controller.addonsRoot())
            pathField = field;
    }
    QVERIFY(pathField);
    auto *backupField = dialog.findChild<QLineEdit *>(u"backupRoot"_s);
    QVERIFY(backupField);
    pathField->clear();
    QCOMPARE(backupField->text(), backupA);
    pathField->setText(u" " + canonicalA);
    QCOMPARE(backupField->text(), backupA);
    pathField->setText(canonicalB);
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    QVERIFY(buttons);
    auto *ok = buttons->button(QDialogButtonBox::Ok);
    QVERIFY(ok);

    QTimer::singleShot(0, &dialog, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->button(QMessageBox::No)->click();
    });
    ok->click();
    // Rejecting the author replacement never switched to B or overwrote its fields.
    QCOMPARE(controller.profileId(), profileA);
    QCOMPARE(controller.addonsRoot(), canonicalA);
    QCOMPARE(controller.encodingMode(), EncodingMode::Cp1251);
    QCOMPARE(controller.backupRoot(), backupA);

    QTimer::singleShot(0, &dialog, [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->button(QMessageBox::Yes)->click();
    });
    ok->click();
    // Switching to an existing profile keeps that profile's encoding and backup folder.
    QCOMPARE(controller.addonsRoot(), canonicalB);
    QVERIFY(controller.profileId() != profileA);
    QCOMPARE(controller.encodingMode(), EncodingMode::Utf8);
    QCOMPARE(controller.backupRoot(), backupB);
    QTRY_VERIFY(!controller.busy());

    SettingsDialog edit(&controller);
    auto *name = edit.findChild<QLineEdit *>(u"profileName"_s);
    auto *folder = edit.findChild<QLineEdit *>(u"backupRoot"_s);
    auto *encoding = edit.findChild<QComboBox *>(u"addonEncoding"_s);
    auto *editButtons = edit.findChild<QDialogButtonBox *>();
    QVERIFY(name && folder && encoding && editButtons);
    name->setText(u"Тестовый клиент"_s);
    name->setModified(true);
    folder->setText(tmp.filePath(u"changed"_s));
    encoding->setCurrentIndex(encoding->findData(QVariant::fromValue(EncodingMode::Cp1251)));
    editButtons->button(QDialogButtonBox::Ok)->click();
    QCOMPARE(edit.result(), QDialog::Accepted);
    QCOMPARE(controller.encodingMode(), EncodingMode::Cp1251);
    AddonController reopened;
    QCOMPARE(reopened.addonsRoot(), canonicalB);
    QCOMPARE(reopened.encodingMode(), EncodingMode::Cp1251);
    QCOMPARE(reopened.backupRoot(), tmp.filePath(u"changed"_s));
    const auto profiles = reopened.profiles();
    const auto profile = std::ranges::find(profiles, reopened.profileId(), &Profile::id);
    QVERIFY(profile != profiles.end());
    QCOMPARE(profile->name, u"Тестовый клиент"_s);
    QCOMPARE(db.setting(u"backupRoot"_s), backupA);
}

void TstUi::branchChoiceSurvivesProfileReset()
{
    const QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto oldFormat = QSettings::defaultFormat();
    const auto oldName = QCoreApplication::applicationName();
    const auto oldOrg = QCoreApplication::organizationName();
    const bool quitOnClose = QApplication::quitOnLastWindowClosed();
    const bool testMode = QStandardPaths::isTestModeEnabled();
    const auto restoreApp = qScopeGuard([&] {
        QSettings::setDefaultFormat(oldFormat);
        QCoreApplication::setApplicationName(oldName);
        QCoreApplication::setOrganizationName(oldOrg);
        QApplication::setQuitOnLastWindowClosed(quitOnClose);
        QStandardPaths::setTestModeEnabled(testMode);
    });
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, tmp.path());
    QCoreApplication::setApplicationName(QFileInfo(tmp.path()).fileName());
    QCoreApplication::setOrganizationName(QStringLiteral("AllodsAddonManagerTests"));
    QApplication::setQuitOnLastWindowClosed(false);
    QStandardPaths::setTestModeEnabled(true);

    const auto game = tmp.filePath(u"Game"_s);
    QVERIFY(QDir().mkpath(game + u"/data/Mods/Addons"_s));
    Database db;
    QVERIFY(db.open(AppPaths::databaseFile()));
    QVERIFY(db.selectProfile(tmp.filePath(u"absent"_s), ProfileSelection::Remember));
    QVERIFY(db.setSetting(u"gitlabBranchPicker"_s, u"1"_s));

    MainWindow window;
    AddonRow row;
    row.catalog.emplace().name = u"MyGitLab"_s;
    SourceRef ref;
    ref.type = SourceType::GitLab;
    ref.host = u"example.invalid"_s;
    ref.projectId = u"1"_s;
    CatalogOffer offer;
    offer.ref = ref;
    row.sources.add(offer);
    row.operation.phase = RowPhase::NotInstalled;
    auto *model = window.controller()->browseModel();
    model->setRows({row});
    window.selectFirstBrowseRow();

    bool folderAccepted = false;
    QTimer modalTimer;
    modalTimer.setInterval(25ms);
    QObject::connect(&modalTimer, &QTimer::timeout, &window, [&] {
        auto *modal = QApplication::activeModalWidget();
        if (!modal)
            return;
        if (auto *files = qobject_cast<QFileDialog *>(modal)) {
            if (!folderAccepted) {
                folderAccepted = true;
                files->setDirectory(game);
                static_cast<QDialog *>(files)->done(QDialog::Accepted);
            }
            return;
        }
        // Reject once BranchDialog's fetch coroutines have drained (busy is
        // false) so no detached network coroutine frame outlives the test.
        if (auto *dialog = qobject_cast<QDialog *>(modal); dialog && !window.controller()->busy())
            dialog->reject();
    });
    modalTimer.start();
    QElapsedTimer clock;
    clock.start();
    QTimer guard;
    guard.setInterval(200ms);
    QObject::connect(&guard, &QTimer::timeout, &window, [&] {
        if (clock.elapsed() < 8000)
            return;
        for (auto *widget : QApplication::topLevelWidgets())
            if (auto *dialog = qobject_cast<QDialog *>(widget); dialog && dialog->isVisible())
                dialog->reject();
    });
    guard.start();

    auto *card = window.findChild<CatalogCard *>();
    QVERIFY(card);
    emit card->branchRequested();
    QVERIFY(folderAccepted);
    window.controller()->stopForShutdown();
    QTRY_VERIFY(!window.controller()->busy());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QTest::qWait(50);
}

QTEST_MAIN(TstUi)
#include "tst_ui.moc"

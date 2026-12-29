// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/MainWindow.h"
#include "application/InstallService.h"
#include "ui/SettingsKeys.h"

#include "core/BackupService.h"
#include "core/update/UpdateLauncher.h"
#include "ui/AddonController.h"
#include "ui/AddonDelegate.h"
#include "ui/CatalogAction.h"
#include "ui/CatalogCard.h"
#include "ui/ActivityDialog.h"
#include "ui/Theme.h"
#include "ui/AddonTableModel.h"
#include "ui/CheckBoxHeader.h"
#include "ui/SettingsDialog.h"
#include "ui/AddonPage.h"
#include "ui/BackupDialog.h"
#include "ui/BranchDialog.h"
#include "core/AddonMatch.h"
#include "core/PathDetector.h"

#include <QDialog>
#include <QComboBox>
#include <QSignalBlocker>
#include <QScrollBar>
#include <QShortcut>

#include <QAction>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QStyleHints>
#include <QMessageBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QPalette>
#include <QMenu>
#include <QDesktopServices>
#include <QIcon>
#include <QItemSelectionModel>
#include <QPersistentModelIndex>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QSizePolicy>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QStatusBar>
#include <QTabWidget>
#include <QTableView>
#include <QTimer>
#include <QToolBar>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <chrono>

using namespace aam;
using namespace std::chrono_literals;

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(tr("Allods Addon Manager"));
    resize(1080, 680);
    setStyleSheet(Theme::windowCss());

    m_controller = new AddonController(this);

    buildToolbar();

    m_tabs = new QTabWidget(this);
    m_tabs->setContentsMargins(12, 0, 12, 0);
    m_installedPage = new AddonPage(AddonPage::Kind::Installed, m_controller, m_tabs);
    m_updatesPage = new AddonPage(AddonPage::Kind::Updates, m_controller, m_tabs);
    m_installedView = m_installedPage->view();
    m_updatesView = m_updatesPage->view();
    m_tabs->addTab(buildAddonTable(m_installedPage), tr("Installed"));
    m_tabs->addTab(buildAddonTable(m_updatesPage), tr("Updates"));
    m_tabs->addTab(buildBrowseTab(), tr("Browse"));
    m_summary = new QLabel(this);
    statusBar()->addWidget(m_summary, 1);
    const auto refresh = [this] { updateSummary(); };
    for (const auto *model : {m_controller->installedModel(), m_controller->browseModel()}) {
        connect(model, &QAbstractItemModel::modelReset, this, refresh);
        connect(model, &QAbstractItemModel::dataChanged, this, refresh);
    }
    connect(m_controller, &AddonController::busyChanged, this, refresh);
    const auto *find = new QShortcut(QKeySequence::Find, this);
    connect(find, &QShortcut::activated, this, [this] {
        if (auto *page = qobject_cast<AddonPage *>(m_tabs->currentWidget()))
            page->focusSearch();
    });
    const auto *reset = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    connect(reset, &QShortcut::activated, this, [this] {
        if (auto *page = qobject_cast<AddonPage *>(m_tabs->currentWidget()))
            page->resetFilters();
    });
    setCentralWidget(m_tabs);

    m_busyBar = new QProgressBar(this);
    m_busyBar->setRange(0, 0); // indeterminate
    m_busyBar->setMaximumWidth(140);
    m_busyBar->hide();
    statusBar()->addPermanentWidget(m_busyBar);

    auto *mirrors = new QPushButton(tr("Switch to GitHub…"), this);
    statusBar()->addPermanentWidget(mirrors);
    connect(m_controller, &AddonController::busyChanged, mirrors, &QWidget::setDisabled);
    const auto updateMirrors = [this, mirrors] {
        mirrors->setVisible(!m_controller->githubMirrors().isEmpty());
    };
    connect(m_controller->installedModel(), &QAbstractItemModel::modelReset, this, updateMirrors);
    updateMirrors();
    connect(mirrors, &QPushButton::clicked, this, [this] {
        const auto names = m_controller->githubMirrors();
        const auto prompt = tr("Use these GitHub mirrors for future updates? Installed files will stay unchanged.\n\n%1")
                                .arg(names.join(QLatin1Char('\n')));
        if (QMessageBox::question(this, tr("Switch to GitHub"), prompt,
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
            m_controller->switchToMirrors(names);
    });

    // App self-update: a status-bar button that appears when a verified update is
    // staged and waiting for a restart to apply.
    m_restartButton = new QPushButton(tr("Restart to update"), this);
    m_restartButton->setStyleSheet(Theme::accentButtonCss());
    // Follow a light/dark switch made while the app is running.
    connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this, [this] {
        setStyleSheet(Theme::windowCss());
        m_restartButton->setStyleSheet(Theme::accentButtonCss());
        m_controller->installedModel()->themeChanged();
        m_controller->browseModel()->themeChanged();
    });
    m_restartButton->hide();
    statusBar()->addPermanentWidget(m_restartButton);
    connect(m_restartButton, &QPushButton::clicked, this, &MainWindow::applyAppUpdate);

    auto *updater = m_controller->updater();
    connect(updater, &UpdateChecker::readyToApply, this, [this](const QString &v) {
        m_restartButton->setText(tr("Restart to update → %1").arg(v));
        m_restartButton->show();
        statusBar()->showMessage(tr("Update %1 downloaded — restart to apply.").arg(v), 0);
    });
    if (updater->hasStagedUpdate()) { // a prior session already staged one
        m_restartButton->setText(tr("Restart to update → %1").arg(UpdateChecker::stagedVersion()));
        m_restartButton->show();
    }
    updater->startAuto(); // arm the randomized background check

    m_journal = new ActivityDialog(m_controller, this);
    statusBar()->addPermanentWidget(m_journal->button());
    const auto showStatus = [this](const QString &msg) {
        statusBar()->showMessage(fontMetrics().elidedText(msg, Qt::ElideRight, qMax(100, width() - 320)), 6000);
    };
    connect(m_controller, &AddonController::status, this, showStatus);
    connect(m_controller, &AddonController::progressStatus, this, showStatus);
    connect(m_controller, &AddonController::recoveryRequired, this, &MainWindow::showFileRecovery);
    connect(m_controller, &AddonController::busyChanged, m_busyBar, &QWidget::setVisible);
    connect(m_controller, &AddonController::busyChanged, m_cancelAction, &QAction::setEnabled);
    connect(m_controller, &AddonController::busyChanged, this, &MainWindow::resumeCloseIfIdle);
    connect(updater, &UpdateChecker::stateChanged, this, &MainWindow::resumeCloseIfIdle);

    connect(m_tabs, &QTabWidget::currentChanged, this, [this](int idx) {
        if (idx == 2 && !m_catalogLoaded) { // Browse tab, lazy first load
            m_catalogLoaded = true;
            setBrowseLoading();
            m_controller->loadCatalog(QString());
        }
    });

    restoreUiState(); // window size, column widths, splitter, last tab (may load Browse)

    checkRecovery();
    connect(m_controller, &AddonController::profileActivated, this, &MainWindow::checkRecovery);
    m_controller->rescan();
    // Shown last so the scan's own status line does not replace it.
    if (!m_controller->startupProblem().isEmpty())
        emit m_controller->status(m_controller->startupProblem());
    scheduleStartupCheck();
}

void MainWindow::scheduleStartupCheck()
{
    // Restoring Browse can keep the catalog busy past the initial delay. An
    // asynchronous first scan can also still have an empty model at that point,
    // so only judge rowCount once the controller is idle.
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setObjectName(QStringLiteral("startupCheck"));
    connect(m_controller, &AddonController::busyChanged, timer, [timer](bool busy) {
        if (!busy && !timer->isActive())
            timer->start(0ms);
    });
    const auto finish = [this, timer] {
        // A synchronous check can become idle before deferred deletion runs.
        disconnect(m_controller, &AddonController::busyChanged, timer, nullptr);
        timer->stop();
        timer->deleteLater();
    };
    connect(m_controller, &AddonController::updateCheckStarted, timer, finish);
    connect(timer, &QTimer::timeout, this, [this, finish] {
        if (m_closePending) {
            finish();
            return;
        }
        if (m_controller->busy())
            return; // The next idle transition restarts this single-shot timer.
        if (m_controller->installedModel()->rowCount() == 0) {
            finish();
            return;
        }
        m_controller->checkOnStartup();
    });
    timer->start(700ms);
}

void MainWindow::showBrowseTab(const QString &query)
{
    m_catalogLoaded = true; // we load explicitly below — skip the lazy currentChanged load
    if (m_searchEdit)
        m_searchEdit->setText(query);
    m_tabs->setCurrentIndex(2);
    setBrowseLoading();
    m_controller->loadCatalog(query);
}

void MainWindow::selectFirstBrowseRow()
{
    if (m_browseView && m_browseView->model()->rowCount() > 0)
        m_browseView->setCurrentIndex(
            m_browseView->model()->index(0, 0)); // fires currentRowChanged → detail pane
}

void MainWindow::checkRecovery()
{
    auto result = m_controller->recoverFiles();
    if (result)
        return;
    if (result.error().kind == Error::Kind::RecoveryRequired) {
        if (QMessageBox::question(this, tr("Recover interrupted operation"), result.error().message,
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
        result = m_controller->recoverFiles(ConfirmRecovery::Yes);
    }
    if (!result)
        QMessageBox::warning(this, tr("Recover interrupted operation"), result.error().message);
}

void MainWindow::buildToolbar()
{
    auto *tb = addToolBar(tr("Main"));
    tb->setObjectName(QStringLiteral("mainToolbar")); // so saveState()/restoreState() work
    tb->setMovable(false);

    tb->setIconSize(QSize(18, 18));
    tb->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    auto *title = new QLabel(tr("Allods Addon Manager"), tb);
    title->setObjectName(QStringLiteral("brand"));
    tb->addWidget(title);
    auto *spacer = new QWidget(tb);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    tb->addWidget(spacer);
    auto *profiles = new QComboBox(tb);
    profiles->setObjectName(QStringLiteral("clientProfile"));
    profiles->setAccessibleName(tr("Game client"));
    profiles->setMaximumWidth(205);
    const auto refreshProfiles = [this, profiles] {
        const QSignalBlocker blocker(profiles);
        profiles->clear();
        for (const auto &profile : m_controller->profiles()) {
            if (profile.root.isEmpty() && profile.id != m_controller->profileId())
                continue;
            profiles->addItem(profile.name, profile.root);
            profiles->setItemData(profiles->count() - 1, profile.root, Qt::ToolTipRole);
        }
        profiles->setCurrentIndex(std::max(0, profiles->findData(m_controller->addonsRoot())));
        profiles->insertSeparator(profiles->count());
        profiles->addItem(tr("Manage profiles…"));
        profiles->setToolTip(m_controller->addonsRoot());
    };
    refreshProfiles();
    connect(m_controller, &AddonController::profilesChanged, this, refreshProfiles);
    connect(m_controller, &AddonController::busyChanged, profiles, &QWidget::setDisabled);
    connect(profiles, &QComboBox::activated, this, [this, profiles, refreshProfiles](int index) {
        if (index == profiles->count() - 1)
            openSettings();
        else if (!profiles->itemData(index).toString().isEmpty())
            m_controller->setAddonsRoot(profiles->itemData(index).toString());
        refreshProfiles();
    });
    tb->addWidget(profiles);
    const auto *rescan = new QShortcut(QKeySequence::Refresh, this);
    connect(rescan, &QShortcut::activated, this, [this] {
        if (!m_controller->busy())
            m_controller->rescan();
    });
    m_cancelAction = tb->addAction(tr("Cancel"), m_controller, &AddonController::cancel);
    m_cancelAction->setVisible(false);
    connect(m_controller, &AddonController::busyChanged, m_cancelAction, &QAction::setVisible);
    const auto *backups = tb->addAction(Theme::icon(Theme::Symbol::Archive), tr("Backups"), this, [this] {
        if (!m_controller->rootReady()) {
            setupRoot();
            if (!m_controller->rootReady())
                return;
        }
        const auto *page = qobject_cast<AddonPage *>(m_tabs->currentWidget());
        BackupDialog dialog(m_controller, page ? page->checkedNames() : QStringList(), this);
        dialog.exec();
    });
    connect(m_controller, &AddonController::busyChanged, backups, &QAction::setDisabled);
    auto *addUrl = tb->addAction(Theme::icon(Theme::Symbol::Add), tr("Add by URL…"), this, &MainWindow::promptAddByUrl);
    addUrl->setShortcut(QKeySequence::New);
    auto *settings = tb->addAction(Theme::icon(Theme::Symbol::Settings), tr("Settings…"), this, &MainWindow::openSettings);
    connect(m_controller, &AddonController::busyChanged, settings, &QAction::setDisabled);
    settings->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Comma));
    settings->setToolTip(tr("Paths, language, cloud backups, tokens and app updates (Ctrl+,)"));
}

AddonDelegate *MainWindow::configureView(QTableView *view)
{
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::SingleSelection);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->setShowGrid(false);
    view->setAlternatingRowColors(true); // easier to scan a wide row
    view->setMouseTracking(true);
    view->verticalHeader()->setVisible(false);
    view->verticalHeader()->setDefaultSectionSize(qMax(38, view->fontMetrics().height() + 16));
    auto *delegate = new AddonDelegate(view);
    view->setItemDelegate(delegate);

    auto *h = view->horizontalHeader();
    h->setSectionResizeMode(col(TableColumn::Name), QHeaderView::Stretch);
    h->setSectionResizeMode(col(TableColumn::Current), QHeaderView::Interactive);
    h->setSectionResizeMode(col(TableColumn::Available), QHeaderView::Interactive);
    h->setSectionResizeMode(col(TableColumn::Source), QHeaderView::Interactive);
    h->setSectionResizeMode(col(TableColumn::Action), QHeaderView::Interactive);
    view->setColumnWidth(col(TableColumn::Current), 110);
    view->setColumnWidth(col(TableColumn::Available), 145);
    view->setColumnWidth(col(TableColumn::Source), 110);
    view->setColumnWidth(col(TableColumn::Action), 186); // room for "Переустановить"
    return delegate;
}

QWidget *MainWindow::buildAddonTable(AddonPage *page)
{
    auto *view = page->view();
    installSelectAllHeader(view);
    const AddonDelegate *delegate = configureView(view);
    view->setSortingEnabled(true);
    view->sortByColumn(col(TableColumn::Name), Qt::AscendingOrder);

    connect(delegate, &AddonDelegate::moreClicked, this, [this, view](const QModelIndex &index) {
        showAddonContextMenu(view, view->visualRect(index).center());
    });
    connect(delegate, &AddonDelegate::actionClicked, this, [this](const QModelIndex &index) {
        if (index.data(AddonTableModel::AmbiguousRole).toBool())
            return;
        if (!index.data(AddonTableModel::ActiveSourceRole).isValid()) {
            bindSource(index);
            return;
        }
        if (index.data(AddonTableModel::PhaseRole).toInt() == std::to_underlying(RowPhase::Idle))
            m_controller->checkForUpdates(index.data(AddonTableModel::NameRole).toString());
        else
            m_controller->installOrUpdateRow(index.data(AddonTableModel::NameRole).toString());
    });

    view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(view, &QTableView::customContextMenuRequested, this,
            [this, view](const QPoint &pos) { showAddonContextMenu(view, pos); });
    installPlaceholder(view, {});
    if (page == m_installedPage) {
        m_welcome = new QWidget(page);
        auto *welcome = new QVBoxLayout(m_welcome);
        welcome->addStretch();
        m_welcomeTitle = new QLabel(m_welcome);
        m_welcomeTitle->setObjectName(QStringLiteral("heading"));
        welcome->addWidget(m_welcomeTitle, 0, Qt::AlignCenter);
        auto *hint = new QLabel(tr("Choose your Allods Online installation to manage addons."), m_welcome);
        welcome->addWidget(hint, 0, Qt::AlignCenter);
        auto *buttons = new QHBoxLayout;
        buttons->addStretch();
        const auto add = [this, buttons](const QString &label, std::invocable auto fn) {
            auto *b = new QPushButton(label, m_welcome);
            connect(b, &QPushButton::clicked, this, fn);
            buttons->addWidget(b);
            return b;
        };
        add(tr("Find game"), [this] {
            const auto paths = PathDetector::detectCandidates();
            if (paths.isEmpty()) {
                QMessageBox::information(this, tr("Find game"), tr("Game not found. Choose its folder manually."));
                return;
            }
            const auto path = QInputDialog::getItem(this, tr("Find game"), tr("Addons folder:"), paths, 0, false);
            if (!path.isEmpty())
                m_controller->setAddonsRoot(path);
        })->setObjectName(QStringLiteral("primary"));
        add(tr("Choose game folder…"), [this] { setupRoot(); });
        add(tr("Choose Addons folder…"), [this] {
            const auto path = QFileDialog::getExistingDirectory(this, tr("Choose Addons folder…"));
            if (!path.isEmpty())
                m_controller->setAddonsRoot(path);
        });
        buttons->addStretch();
        welcome->addLayout(buttons);
        welcome->addStretch();
        page->body()->addWidget(m_welcome);
    }
    return page;
}

void MainWindow::setupRoot()
{
    const auto path = QFileDialog::getExistingDirectory(this, tr("Choose game folder…"));
    if (path.isEmpty())
        return;
    if (const auto root = PathDetector::findAddonsRoot(path))
        m_controller->setAddonsRoot(*root);
    else
        QMessageBox::warning(this, tr("Choose game folder…"), tr("Game not found. Choose its folder manually."));
}

void MainWindow::updateSummary()
{
    int updates = 0;
    int errors = 0;
    int installed = 0;
    for (const auto &row : m_controller->installedModel()->rows()) {
        updates += row.update.hasUpdate && !row.ambiguous ? 1 : 0;
        installed += row.missing ? 0 : 1;
        errors += row.ambiguous || row.operation.phase == RowPhase::CheckError || row.operation.phase == RowPhase::Error ? 1 : 0;
    }
    const bool ready = m_controller->rootReady();
    m_installedView->setVisible(ready);
    m_welcome->setVisible(!ready);
    const auto *commands = m_installedPage->commands();
    for (int i = 0; i < commands->count(); ++i)
        commands->itemAt(i)->widget()->setVisible(ready);
    m_welcomeTitle->setText(m_controller->addonsRoot().isEmpty() ? tr("Set up your game") : tr("Addons folder unavailable"));
    m_tabs->setTabText(0, tr("Installed") + QStringLiteral("  %1").arg(installed));
    m_tabs->setTabText(1, tr("Updates") + QStringLiteral("  %1").arg(updates));
    m_tabs->setTabText(2, tr("Browse") + (m_catalogLoaded ? QStringLiteral("  %1").arg(m_controller->browseModel()->rowCount()) : QString()));
    m_summary->setText(ready ? tr("Installed %1 · updates %2 · errors %3").arg(installed).arg(updates).arg(errors)
                             : m_welcomeTitle->text());
    refreshPlaceholder(m_installedView);
    refreshPlaceholder(m_updatesView);
}

QWidget *MainWindow::buildBrowseTab()
{
    auto *page = new AddonPage(AddonPage::Kind::Catalog, m_controller, m_tabs);
    m_catalogPage = page;
    auto *layout = page->body();
    auto *notice = new QLabel(page);
    notice->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    notice->hide();
    layout->addWidget(notice);
    connect(m_controller, &AddonController::catalogNotice, notice, [notice](const QString &message) {
        notice->setText(message);
        notice->setVisible(!message.isEmpty());
    });
    m_searchEdit = page->search();
    auto *searchBtn = new QPushButton(tr("Search"), page);
    searchBtn->setObjectName(QStringLiteral("primary"));
    page->commands()->insertWidget(1, searchBtn);
    m_browseView = page->view();
    m_browseProxy = page->proxy();
    const AddonDelegate *browseViewDelegate = configureView(m_browseView);
    m_browseView->setColumnWidth(col(TableColumn::Action), 126);
    m_browseView->setColumnWidth(col(TableColumn::Current), 90);
    m_browseView->setSortingEnabled(true);
    // Keep the catalog's natural (relevance) order until the user clicks a header.
    m_browseView->horizontalHeader()->setSortIndicator(-1, Qt::AscendingOrder);
    m_browseProxy->sort(-1);

    auto *detail = new CatalogCard(page);
    m_card = detail;
    connect(detail, &CatalogCard::branchRequested, this, [this] {
        const auto *row = m_controller->browseModel()->rowAt(m_pendingDetailRow);
        if (!row || row->ambiguous || row->name() != m_selectedBrowseName)
            return;
        // The catalog spelling can differ from the installed row's manifest
        // name ("Modern UI" vs "ModernUI"): chooseBranch resolves it.
        chooseBranch(row->source(), row->name());
    });
    connect(detail, &CatalogCard::actionRequested, this, &MainWindow::runCatalogAction);
    connect(m_controller, &AddonController::catalogDetailsReady, detail, &CatalogCard::showDetails);
    auto *toggle = new QPushButton(tr("Details"), page);
    toggle->setCheckable(true);
    toggle->setChecked(true);
    page->commands()->addWidget(toggle);
    connect(toggle, &QPushButton::toggled, detail, &QWidget::setVisible);
    m_browseSplit = new QSplitter(Qt::Vertical, page);
    m_browseSplit->addWidget(m_browseView);
    m_browseSplit->addWidget(detail);
    m_browseSplit->setStretchFactor(0, 3);
    m_browseSplit->setStretchFactor(1, 1);
    m_browseSplit->setHandleWidth(10);
    m_browseSplit->setChildrenCollapsible(false);
    layout->addWidget(m_browseSplit, 1);
    page->installEventFilter(this);

    // Debounce the (networked) detail fetch so arrow-key navigation through the
    // list doesn't fire a request + screenshot downloads for every row passed.
    m_detailTimer = new QTimer(this);
    m_detailTimer->setSingleShot(true);
    m_detailTimer->setInterval(250ms);
    connect(m_detailTimer, &QTimer::timeout, this, [this] {
        // The row index was taken a debounce ago; a search may have replaced the
        // list since. Fetch only if that row is still the addon that is selected.
        if (!m_closePending && m_pendingDetailRow >= 0
            && m_controller->browseModel()->nameAt(m_pendingDetailRow) == m_selectedBrowseName)
            m_controller->fetchCatalogDetails(m_pendingDetailRow);
    });
    connect(m_browseView->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
            [this](const QModelIndex &current, const QModelIndex &) { updateBrowseDetail(current); });

    // A background refresh can reorder the catalog while the user is reading
    // a description. Restore the selection by name after the proxy resets.
    connect(m_browseProxy, &QAbstractItemModel::modelAboutToBeReset, this, [this] {
        m_catalogScroll = m_browseView->verticalScrollBar()->value();
    });
    connect(m_browseProxy, &QAbstractItemModel::dataChanged, this, [this] {
        updateBrowseDetail(m_browseView->currentIndex());
    });
    connect(m_controller->browseModel(), &QAbstractItemModel::modelReset, this, [this] {
        if (m_selectedBrowseName.isEmpty()) {
            selectFirstBrowseRow();
            return;
        }
        const auto matches = m_browseProxy->match(m_browseProxy->index(0, 0), AddonTableModel::NameRole,
                                                   m_selectedBrowseName, 1, Qt::MatchFixedString);
        if (!matches.isEmpty()) {
            m_browseView->setCurrentIndex(matches.first());
            m_browseView->verticalScrollBar()->setValue(m_catalogScroll);
        } else {
            updateBrowseDetail({});
        }
    });

    const auto doSearch = [this] {
        setBrowseLoading();
        m_controller->loadCatalog(m_searchEdit->text().trimmed());
    };
    connect(m_searchEdit, &QLineEdit::textChanged, this, [doSearch](const QString &text) {
        if (text.isEmpty())
            doSearch();
    });
    connect(searchBtn, &QPushButton::clicked, this, doSearch);
    connect(m_searchEdit, &QLineEdit::returnPressed, this, doSearch);

    connect(browseViewDelegate, &AddonDelegate::actionClicked, this, [this](const QModelIndex &index) {
        m_browseView->setCurrentIndex(index);
        runCatalogAction();
    });
    installPlaceholder(m_browseView, tr("Nothing found."));
    return page;
}

void MainWindow::updateBrowseDetail(const QModelIndex &current)
{
    m_detailTimer->stop();
    m_pendingDetailRow = current.isValid() ? m_browseProxy->mapToSource(current).row() : -1;
    const auto *row = m_controller->browseModel()->rowAt(m_pendingDetailRow);
    m_selectedBrowseName = row ? row->name() : QString();
    m_card->showRow(row, m_controller->catalogSettings().branchPicker);
    if (row)
        m_detailTimer->start();
}

void MainWindow::showAddonContextMenu(QTableView *view, const QPoint &pos)
{
    const QPersistentModelIndex index(view->indexAt(pos));
    if (!index.isValid())
        return;
    const QString name = index.data(AddonTableModel::NameRole).toString();

    QMenu menu(this);
    const auto *row = m_controller->installedModel()->findByName(name);
    if (!row)
        return;
    if (row->source().type == SourceType::GitLab && m_controller->catalogSettings().branchPicker)
        menu.addAction(tr("Choose branch…"), this, [this, index, name, source = row->source()] {
            if (index.isValid())
                chooseBranch(source, name);
        });
    if (row->source().isValid())
        menu.addAction(tr("Reinstall"), this, [this, index, name] {
            if (index.isValid())
                m_controller->reinstall(name);
        });
    else if (!row->missing)
        menu.addAction(tr("Link source…"), this, [this, index] { bindSource(index); });
    if (!row->installed.path.isEmpty())
        menu.addAction(tr("Open folder"), this, [path = row->installed.path] { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); });
    menu.addSeparator();
    menu.addAction(tr("Remove %1").arg(name), this, [this, index] { confirmRemove(index); });
    menu.exec(view->viewport()->mapToGlobal(pos));
}

void MainWindow::confirmRemove(const QPersistentModelIndex &index)
{
    if (!index.isValid())
        return;
    const auto name = index.data(AddonTableModel::NameRole).toString();
    const auto answer = QMessageBox::question(
        this, tr("Remove addon"),
        tr("Remove \"%1\"? Its files will be deleted from the Addons folder.").arg(name),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    // A rescan during either nested dialog invalidates the original target.
    if (answer == QMessageBox::Yes && index.isValid())
        m_controller->removeAddon(name);
}

void MainWindow::promptAddByUrl()
{
    if (!m_controller->rootReady())
        setupRoot();
    if (!m_controller->rootReady())
        return;
    bool ok = false;
    const QString input = QInputDialog::getText(
        this, tr("Add addon by URL"),
        tr("GitHub (owner/repo or URL), GitLab (URL or gitlab:host/id), or alloder.ru URL:"),
        QLineEdit::Normal, QString(), &ok);
    if (!ok || input.trimmed().isEmpty())
        return;
    const auto &gitlab = m_controller->gitlab();
    if (m_controller->catalogSettings().branchPicker && gitlab.canHandle(input)) {
        const QUrl url = QUrl::fromUserInput(input.trimmed());
        const QString marker = QStringLiteral("/-/tree/");
        const bool treeUrl = url.path().contains(marker);
        QUrl projectUrl = url;
        if (treeUrl)
            projectUrl.setPath(url.path().section(marker, 0, 0));
        auto ref = gitlab.parseRef(treeUrl ? projectUrl.toString() : input.trimmed());
        if (ref) {
            if (treeUrl && ref->branch.isEmpty())
                ref->branch = url.path().section(marker, 1);
            chooseBranch(*ref);
            return;
        }
    }
    m_controller->addByUrl(input.trimmed());
}

void MainWindow::chooseBranch(SourceRef source, QString installedName)
{
    if (source.type != SourceType::GitLab)
        return;
    // Own the title before setupRoot() can switch profile and reset the browse model.
    const QString title = std::move(installedName);
    if (!m_controller->rootReady())
        setupRoot();
    if (!m_controller->rootReady() || m_closePending)
        return;
    const auto target = InstallService::catalogTarget(m_controller->installedModel()->inventory(), source, title);
    if (!target) {
        QMessageBox::warning(this, tr("Choose branch…"), target.error().message);
        return;
    }
    const QString rowName = target->value_or(QString());
    const auto root = m_controller->addonsRoot();
    BranchDialog dialog(m_controller->gitlab(), std::move(source), m_controller->operationManager(), this);
    if (dialog.exec() != QDialog::Accepted || m_closePending || m_controller->addonsRoot() != root)
        return;
    if (const auto choice = dialog.choice())
        m_controller->installChoice(*choice, rowName);
}

void MainWindow::bindSource(const QPersistentModelIndex &index)
{
    if (!index.isValid())
        return;
    const auto name = index.data(AddonTableModel::NameRole).toString();
    const auto text = QInputDialog::getText(this, tr("Link source…"), tr("Repository URL for %1").arg(name));
    if (index.isValid() && !text.trimmed().isEmpty())
        m_controller->bindSource(name, text.trimmed());
}

void MainWindow::runCatalogAction()
{
    const auto currentRow = [this] {
        return m_browseProxy->mapToSource(m_browseView->currentIndex()).row();
    };
    const auto *model = m_controller->browseModel();
    const auto request = catalogRequest(model->rowAt(currentRow()));
    if (!request || request->name != m_selectedBrowseName)
        return;
    if (!m_controller->rootReady())
        setupRoot();
    const int row = currentRow();
    if (!m_closePending && m_controller->rootReady() && request == catalogRequest(model->rowAt(row)))
        m_controller->installCatalogRow(row);
}

void MainWindow::adaptDetail()
{
    const auto orientation = m_catalogPage->width() >= 1100 ? Qt::Horizontal : Qt::Vertical;
    if (m_browseSplit->orientation() == orientation)
        return;
    QSettings settings;
    const bool wide = orientation == Qt::Horizontal;
    settings.setValue(wide ? SettingsKeys::kBrowseSplit : SettingsKeys::kWideSplit, m_browseSplit->saveState());
    m_browseSplit->setOrientation(orientation);
    const auto key = wide ? SettingsKeys::kWideSplit : SettingsKeys::kBrowseSplit;
    if (!m_browseSplit->restoreState(settings.value(key).toByteArray()))
        m_browseSplit->setSizes(wide ? QList<int>{730, 360} : QList<int>{320, 220});
}

void MainWindow::openSettings()
{
    const auto profile = m_controller->profileId();
    SettingsDialog dialog(m_controller, this);
    if (dialog.exec() == QDialog::Accepted) {
        if (m_controller->profileId() == profile)
            m_controller->rescan();
        if (m_catalogLoaded)
            m_controller->loadCatalog(m_searchEdit->text());
    }
}

void MainWindow::applyAppUpdate()
{
    // Hands off to the external helper and quits; the helper swaps files and
    // relaunches. Returns false on platforms where self-apply isn't wired up.
    if (!m_controller->updater()->applyStagedUpdate()) {
        QMessageBox::information(
            this, tr("Update ready"),
            tr("The update has been downloaded and verified but could not be applied "
               "automatically. It is staged at:\n\n%1")
                .arg(UpdateChecker::stagedDir()));
    }
}

void MainWindow::installPlaceholder(QTableView *view, const QString &emptyText)
{
    auto *label = new QLabel(emptyText, view->viewport());
    label->setAlignment(Qt::AlignCenter);
    label->setWordWrap(true);
    label->setAttribute(Qt::WA_TransparentForMouseEvents); // clicks pass through to the view
    label->setForegroundRole(QPalette::Text);
    label->setGeometry(view->viewport()->rect());
    m_placeholders.append({.view = view, .label = label, .emptyText = emptyText});

    view->viewport()->installEventFilter(this); // keep the label centered on resize
    const auto refresh = [this, view] { refreshPlaceholder(view); };
    const QAbstractItemModel *model = view->model();
    connect(model, &QAbstractItemModel::modelReset, this, refresh);
    connect(model, &QAbstractItemModel::rowsInserted, this, refresh);
    connect(model, &QAbstractItemModel::rowsRemoved, this, refresh);
    connect(model, &QAbstractItemModel::layoutChanged, this, refresh);
    refreshPlaceholder(view);
}

void MainWindow::refreshPlaceholder(QTableView *view)
{
    for (const Placeholder &p : m_placeholders) {
        if (p.view != view)
            continue;
        QString text = p.emptyText;
        if (view == m_installedView || view == m_updatesView) {
            const bool installed = view == m_installedView;
            const auto *page = installed ? m_installedPage : m_updatesPage;
            if (!m_controller->rootReady())
                text = tr("Choose a game folder on the Installed tab.");
            else if (page->filtered())
                text = tr("Nothing found.");
            else if (m_controller->installedModel()->rowCount() == 0)
                text = tr("No addons installed yet. Open Browse to find some.");
            else if (!installed)
                text = m_controller->busy() ? tr("Working…") : tr("No available updates found.");
        }
        p.label->setText(text);
        p.label->setVisible(view->model()->rowCount() == 0);
        p.label->raise();
        return;
    }
}

void MainWindow::setBrowseLoading()
{
    for (const Placeholder &p : m_placeholders) {
        if (p.view != m_browseView)
            continue;
        if (m_browseProxy->rowCount() > 0)
            return;
        p.label->setText(tr("Loading catalog…"));
        p.label->setGeometry(p.view->viewport()->rect());
        p.label->setVisible(true);
        p.label->raise();
        return;
    }
}

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
    if (event->type() == QEvent::Resize) {
        if (obj == m_catalogPage && m_browseSplit)
            adaptDetail();
        for (const Placeholder &p : m_placeholders)
            if (p.view->viewport() == obj)
                p.label->setGeometry(p.view->viewport()->rect());
    }
    return QMainWindow::eventFilter(obj, event);
}

void MainWindow::restoreUiState()
{
    QSettings s;
    const auto get = [&s](QLatin1StringView key) { return s.value(key).toByteArray(); };
    if (s.contains(SettingsKeys::kWindowGeometry))
        restoreGeometry(get(SettingsKeys::kWindowGeometry));
    if (s.contains(SettingsKeys::kWindowState))
        restoreState(get(SettingsKeys::kWindowState));
    if (s.contains(SettingsKeys::kInstalledHeader))
        m_installedView->horizontalHeader()->restoreState(get(SettingsKeys::kInstalledHeader));
    if (s.contains(SettingsKeys::kUpdatesHeader))
        m_updatesView->horizontalHeader()->restoreState(get(SettingsKeys::kUpdatesHeader));
    if (s.contains(SettingsKeys::kBrowseHeader))
        m_browseView->horizontalHeader()->restoreState(get(SettingsKeys::kBrowseHeader));
    m_browseView->setColumnHidden(col(TableColumn::Current), false);
    for (auto *view : {m_installedView, m_updatesView, m_browseView}) {
        auto *header = view->horizontalHeader();
        header->setSectionResizeMode(col(TableColumn::Name), QHeaderView::Stretch);
        for (int i = 1; i < kTableColumnCount; ++i)
            header->setSectionResizeMode(i, QHeaderView::Interactive);
        view->sortByColumn(header->sortIndicatorSection(), header->sortIndicatorOrder());
    }
    if (m_browseSplit && s.contains(SettingsKeys::kBrowseSplit))
        m_browseSplit->restoreState(get(SettingsKeys::kBrowseSplit));
    if (s.contains(SettingsKeys::kCurrentTab))
        m_tabs->setCurrentIndex(s.value(SettingsKeys::kCurrentTab).toInt());
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (!m_closePending) {
        m_closePending = true;
        m_detailTimer->stop();
        m_controller->stopForShutdown();
    }
    if (m_controller->hasActiveOperations() || m_openRecoveryDialogs > 0) {
        // Keep the controller and its network manager alive until cancelled
        // replies and worker futures have resumed and unwound their coroutines.
        setEnabled(false);
        event->ignore();
        return;
    }
    QSettings s;
    s.setValue(SettingsKeys::kWindowGeometry, saveGeometry());
    s.setValue(SettingsKeys::kWindowState, saveState());
    s.setValue(SettingsKeys::kCurrentTab, m_tabs->currentIndex());
    s.setValue(SettingsKeys::kInstalledHeader,
               m_installedView->horizontalHeader()->saveState());
    s.setValue(SettingsKeys::kUpdatesHeader, m_updatesView->horizontalHeader()->saveState());
    s.setValue(SettingsKeys::kBrowseHeader, m_browseView->horizontalHeader()->saveState());
    if (m_browseSplit)
        s.setValue(m_browseSplit->orientation() == Qt::Horizontal ? SettingsKeys::kWideSplit : SettingsKeys::kBrowseSplit, m_browseSplit->saveState());
    QMainWindow::closeEvent(event);
}

void MainWindow::resumeCloseIfIdle()
{
    if (m_closePending && !m_controller->hasActiveOperations() && m_openRecoveryDialogs == 0)
        QTimer::singleShot(0ms, this, &QWidget::close);
}

void MainWindow::showFileRecovery(const Error &error)
{
    if (!error.fileRecovery)
        return;
    QStringList details{error.message};
    for (const QString &path : error.fileRecovery->replacements)
        details << tr("Cannot remove the replacement at %1").arg(path);
    for (const auto &original : error.fileRecovery->originals)
        details << tr("Restore %1 from %2").arg(original.target, original.savedAt);
    auto *box = new QMessageBox(QMessageBox::Warning, tr("File recovery required"),
                                details.join(QLatin1Char('\n')), QMessageBox::Ok, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    ++m_openRecoveryDialogs;
    connect(box, &QMessageBox::finished, this, [this] {
        --m_openRecoveryDialogs;
        resumeCloseIfIdle();
    });
    box->open();
}

void MainWindow::installSelectAllHeader(QTableView *view)
{
    auto *header = new CheckBoxHeader(col(TableColumn::Name), view);
    view->setHorizontalHeader(header);
    connect(header, &CheckBoxHeader::toggled, this,
            [view](bool nowChecked) { setAllRowsChecked(view, nowChecked); });

    // Keep the header box in sync as individual rows are (un)ticked or the list changes.
    const auto sync = [view, header] { syncHeaderCheckState(view, header); };
    const QAbstractItemModel *m = view->model();
    connect(m, &QAbstractItemModel::dataChanged, this, sync);
    connect(m, &QAbstractItemModel::modelReset, this, sync);
    connect(m, &QAbstractItemModel::layoutChanged, this, sync);
    connect(m, &QAbstractItemModel::rowsInserted, this, sync);
    connect(m, &QAbstractItemModel::rowsRemoved, this, sync);
    syncHeaderCheckState(view, header);
}

void MainWindow::setAllRowsChecked(QTableView *view, bool checked)
{
    QAbstractItemModel *m = view->model();
    const auto state = checked ? Qt::Checked : Qt::Unchecked;
    for (int r = 0; r < m->rowCount(); ++r) {
        const QModelIndex idx = m->index(r, col(TableColumn::Name));
        if (idx.flags().testFlag(Qt::ItemIsUserCheckable))
            m->setData(idx, state, Qt::CheckStateRole);
    }
}

void MainWindow::syncHeaderCheckState(QTableView *view, CheckBoxHeader *header)
{
    const QAbstractItemModel *m = view->model();
    int selectable = 0;
    int checked = 0;
    for (int r = 0; r < m->rowCount(); ++r) {
        const QModelIndex idx = m->index(r, col(TableColumn::Name));
        if (!idx.flags().testFlag(Qt::ItemIsUserCheckable))
            continue;
        ++selectable;
        if (idx.data(Qt::CheckStateRole).toInt() == Qt::Checked)
            ++checked;
    }
    Qt::CheckState state = Qt::Unchecked;
    if (selectable > 0 && checked == selectable)
        state = Qt::Checked;
    else if (checked > 0)
        state = Qt::PartiallyChecked;
    header->setCheckState(state);
}

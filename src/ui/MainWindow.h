// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QMainWindow>
#include <QList>

class QAction;
class QCloseEvent;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QModelIndex;
class QProgressBar;
class QPersistentModelIndex;
class QPoint;
class QPushButton;
class QScrollArea;
class QSortFilterProxyModel;
class QSplitter;
class QTabWidget;
class QTableView;
class QTimer;

namespace aam {
class AddonController;
class AddonDelegate;
class AddonPage;
class ActivityDialog;
class CheckBoxHeader;
class CatalogCard;
struct Error;
struct SourceRef;
}

// WoWUp-style top-level window: Installed / Updates / Browse tabs with a toolbar
// (Rescan, Check Updates, Update All, Add by URL, Settings). All behaviour lives
// in AddonController; this class is wiring and layout.
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);

    [[nodiscard]] aam::AddonController *controller() const { return m_controller; }
    void showBrowseTab(const QString &query = {}); // used by the --shot debug path
    void selectFirstBrowseRow();                   // --shot helper: populate the detail pane

    bool eventFilter(QObject *obj, QEvent *event) override; // recenters empty-state labels

protected:
    void closeEvent(QCloseEvent *event) override;           // persists window/column/tab state

private:
    void buildToolbar();
    void checkRecovery();
    void scheduleStartupCheck();
    // A sortable table over the installed model behind `proxy`, wired for the
    // row actions; shared by the Installed and Updates tabs.
    QWidget *buildAddonTable(aam::AddonPage *page);
    void updateSummary();
    void setupRoot();
    void adaptDetail();
    void bindSource(const QPersistentModelIndex &index);
    void runCatalogAction();
    void chooseBranch(aam::SourceRef source, QString installedName = {});
    QWidget *buildBrowseTab();
    // Applies the shared table look and returns the delegate it installed.
    static aam::AddonDelegate *configureView(QTableView *view);
    void openSettings();
    void promptAddByUrl();
    void updateBrowseDetail(const QModelIndex &current); // fill the catalog detail pane
    void showAddonContextMenu(QTableView *view, const QPoint &pos); // Installed / Updates rows
    void confirmRemove(const QPersistentModelIndex &index);                       // ask, then remove an addon
    void applyAppUpdate(); // restart into the staged self-update
    void showFileRecovery(const aam::Error &error);
    void resumeCloseIfIdle();

    // "Select all" header checkbox (Installed / Updates tabs).
    void installSelectAllHeader(QTableView *view);
    static void setAllRowsChecked(QTableView *view, bool checked);
    static void syncHeaderCheckState(QTableView *view, aam::CheckBoxHeader *header);

    // Empty-state overlays: a centered label shown over a view's viewport when it
    // has no rows ("no addons", "all up to date", "nothing found" / "loading…").
    void installPlaceholder(QTableView *view, const QString &emptyText);
    void refreshPlaceholder(QTableView *view);
    void setBrowseLoading(); // show "loading catalog…" until the next model reset
    void restoreUiState();   // window geometry, column widths, splitter, last tab

    aam::AddonController *m_controller = nullptr;
    QTabWidget *m_tabs = nullptr;
    aam::AddonPage *m_installedPage = nullptr;
    aam::AddonPage *m_updatesPage = nullptr;
    aam::AddonPage *m_catalogPage = nullptr;
    QWidget *m_welcome = nullptr;
    QLabel *m_welcomeTitle = nullptr;
    QLabel *m_summary = nullptr;
    aam::ActivityDialog *m_journal = nullptr;
    aam::CatalogCard *m_card = nullptr;
    int m_catalogScroll = 0;
    QTableView *m_installedView = nullptr;
    QTableView *m_updatesView = nullptr;
    QTableView *m_browseView = nullptr;
    QSortFilterProxyModel *m_browseProxy = nullptr; // makes catalog headers sortable
    QSplitter *m_browseSplit = nullptr;
    struct Placeholder {
        QTableView *view = nullptr;
        QLabel *label = nullptr;
        QString emptyText;
    };
    QList<Placeholder> m_placeholders;
    QString m_selectedBrowseName;          // guards stale async details
    QTimer *m_detailTimer = nullptr;       // debounces the detail fetch on selection
    int m_pendingDetailRow = -1;           // row the debounce timer will fetch
    QLineEdit *m_searchEdit = nullptr;
    QProgressBar *m_busyBar = nullptr;
    QAction *m_cancelAction = nullptr;
    QPushButton *m_restartButton = nullptr;
    bool m_catalogLoaded = false;
    bool m_closePending = false;
    int m_openRecoveryDialogs = 0;
};

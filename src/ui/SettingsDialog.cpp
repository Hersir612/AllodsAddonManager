// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/SettingsDialog.h"
#include "ui/SettingsKeys.h"
#include "application/BackupService.h"
#include "core/Defaults.h"

#include "ui/Theme.h"
#include "ui/AlloderDialog.h"
#include "ui/QtChild.h"

#include "core/PathDetector.h"
#include "core/RemoteStorage.h"
#include "core/TokenStore.h"
#include "core/update/UpdateChecker.h"
#include "providers/Catalog.h"
#include "providers/GitHubProvider.h"
#include "ui/AddonController.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QSettings>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QInputDialog>
#include <QMessageBox>
#include <QPalette>
#include <QProcess>
#include <QPushButton>
#include <QTabWidget>
#include <QUrl>
#include <QVariant>
#include <QFileInfo>
#include <QScrollArea>

#include <concepts>
#include <memory>
#include <stop_token>

namespace aam {

SettingsDialog::SettingsDialog(AddonController *controller, QWidget *parent)
    : QDialog(parent), m_controller(controller)
{
    setWindowTitle(tr("Settings"));
    resize(730, 540);

    m_tabs = new QTabWidget(this);
    const auto tab = [this](QWidget *page, const QString &label) {
        auto *scroll = new QScrollArea(m_tabs);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setWidget(page);
        m_tabs->addTab(scroll, label);
    };
    tab(buildGeneralPage(), tr("General"));
    tab(buildSourcesPage(), tr("Sources"));
    tab(buildCloudPage(), tr("Cloud backups"));
    tab(buildUpdatesPage(), tr("App updates"));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::apply);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(m_tabs);
    m_problem = new QLabel(this);
    m_problem->setWordWrap(true);
    m_problem->hide();
    layout->addWidget(m_problem);
    layout->addWidget(buttons);
}

QWidget *SettingsDialog::buildGeneralPage()
{
    auto *generalPage = new QWidget(this);
    auto *general = new QFormLayout(generalPage);

    // Interface language. Applied on the next launch (the UI is built once at
    // startup from the chosen language).
    m_language = new QComboBox(this);
    m_language->addItem(tr("System default"), QString(SettingsKeys::kLanguageSystem));
    m_language->addItem(QStringLiteral("English"), QStringLiteral("en"));
    m_language->addItem(QString::fromUtf8("Русский"), QStringLiteral("ru"));
    const QString curLang = QSettings().value(SettingsKeys::kUiLanguage,
                                               QString(SettingsKeys::kLanguageSystem)).toString();
    const int langIdx = m_language->findData(curLang);
    m_language->setCurrentIndex(langIdx >= 0 ? langIdx : 0);
    general->addRow(tr("Language:"), m_language);

    m_path = new QLineEdit(m_controller->addonsRoot(), this);
    addProfileControls(general);
    auto *browse = new QPushButton(tr("Browse…"), this);
    connect(browse, &QPushButton::clicked, this, &SettingsDialog::browseForFolder);
    auto *pickGame = new QPushButton(tr("Game folder…"), this);
    pickGame->setToolTip(tr("Pick the Allods Online folder (the one with bin\\AOGame.exe); "
                            "the addons path is derived from it."));
    connect(pickGame, &QPushButton::clicked, this, &SettingsDialog::browseForGameFolder);
    auto *pathRow = new QHBoxLayout;
    pathRow->addWidget(m_path);
    pathRow->addWidget(browse);
    pathRow->addWidget(pickGame);
    general->addRow(tr("Addons folder:"), pathRow);

    const auto configured = m_controller->configuredBackupRoot();
    const auto fallback = BackupService::defaultDirectory(m_controller->profileId());
    m_backupPath = new QLineEdit(configured, this);
    m_backupPath->setPlaceholderText(fallback);
    connect(m_path, &QLineEdit::textChanged, this, [this, configured, fallback](const QString &path) {
        const auto root = path.trimmed();
        const bool current = root.isEmpty() || QFileInfo(root) == QFileInfo(m_controller->addonsRoot());
        if (!m_backupPath->isModified())
            m_backupPath->setText(current ? configured : QString());
        m_backupPath->setPlaceholderText(current ? fallback : QString());
    });
    m_backupPath->setObjectName(QStringLiteral("backupRoot"));
    m_backupPath->setToolTip(tr("Where 'Backup All' / 'Backup Selected' write their .zip files."));
    auto *browseBackup = new QPushButton(tr("Browse…"), this);
    connect(browseBackup, &QPushButton::clicked, this, &SettingsDialog::browseForBackupFolder);
    auto *backupRow = new QHBoxLayout;
    backupRow->addWidget(m_backupPath);
    backupRow->addWidget(browseBackup);
    general->addRow(tr("Backups folder:"), backupRow);

    m_addonEncoding = new QComboBox(this);
    m_addonEncoding->setObjectName(QStringLiteral("addonEncoding"));
    const auto detected = m_controller->detectedEncoding();
    const auto autoLabel = detected
        ? tr("Automatic (%1)").arg(*detected == TextEncoding::Utf8 ? QStringLiteral("UTF-8") : QStringLiteral("Windows-1251"))
        : tr("Automatic (default: Windows-1251)");
    m_addonEncoding->addItem(autoLabel, QVariant::fromValue(EncodingMode::Automatic));
    m_addonEncoding->addItem(QStringLiteral("Windows-1251 (CP1251)"), QVariant::fromValue(EncodingMode::Cp1251));
    m_addonEncoding->addItem(QStringLiteral("UTF-8"), QVariant::fromValue(EncodingMode::Utf8));
    m_addonEncoding->setCurrentIndex(m_addonEncoding->findData(QVariant::fromValue(m_controller->encodingMode())));
    general->addRow(tr("Addon encoding:"), m_addonEncoding);
    auto *hint = new QLabel(tr("Applies to Russian text when you install, reinstall or update an addon."), this);
    hint->setWordWrap(true);
    general->addRow(QString(), hint);
    return generalPage;
}

void SettingsDialog::addProfileControls(QFormLayout *layout)
{
    m_profileName = new QLineEdit(this);
    m_profileName->setObjectName(QStringLiteral("profileName"));
    for (const auto &profile : m_controller->profiles()) {
        if (profile.id == m_controller->profileId())
            m_profileName->setText(profile.name);
    }
    auto *row = new QHBoxLayout;
    row->addWidget(m_profileName);
    auto *add = new QPushButton(tr("Add profile…"), this);
    auto *remove = new QPushButton(tr("Remove profile…"), this);
    row->addWidget(add);
    row->addWidget(remove);
    layout->addRow(tr("Client name:"), row);
    connect(add, &QPushButton::clicked, this, [this] {
        const auto dir = QFileDialog::getExistingDirectory(this, tr("Select the Addons folder"));
        if (dir.isEmpty() || QFileInfo(dir) == QFileInfo(m_controller->addonsRoot()))
            return;
        m_path->setText(dir);
        m_profileName->clear();
        m_backupPath->clear();
        m_backupPath->setPlaceholderText({});
        m_profileName->setFocus();
    });
    connect(remove, &QPushButton::clicked, this, &SettingsDialog::removeProfile);
    if (m_controller->unassigned().isEmpty())
        return;
    auto *assign = new QPushButton(tr("Link an unassigned installation…"), this);
    layout->addRow(assign);
    connect(assign, &QPushButton::clicked, this, [this, assign] {
        const auto name = QInputDialog::getItem(this, tr("Link to current client"), tr("Addon:"),
                                                 m_controller->unassigned(), 0, false);
        if (name.isEmpty())
            return;
        const auto folder = QInputDialog::getText(this, tr("Link to current client"), tr("Folder in %1").arg(m_controller->addonsRoot()),
                                                  QLineEdit::Normal, name);
        if (folder.isEmpty())
            return;
        if (auto result = m_controller->assign(name, folder); !result)
            QMessageBox::warning(this, tr("Settings"), result.error().message);
        assign->setEnabled(!m_controller->unassigned().isEmpty());
    });
}

void SettingsDialog::removeProfile()
{
    QStringList choices;
    QMap<QString, qint64> ids;
    for (const auto &profile : m_controller->profiles()) {
        if (profile.id != m_controller->profileId() && !profile.root.isEmpty()) {
            const auto label = profile.name + QStringLiteral(" — ") + profile.root;
            choices << label;
            ids.insert(label, profile.id);
        }
    }
    if (choices.isEmpty()) {
        QMessageBox::information(this, tr("Settings"), tr("Switch to a different profile before removing this one."));
        return;
    }
    const auto label = QInputDialog::getItem(this, tr("Remove profile…"), tr("Inactive client:"), choices, 0, false);
    if (!ids.contains(label) || QMessageBox::question(this, tr("Remove profile…"),
            tr("Delete the records for %1 now? Game files and backups will be kept.").arg(label),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    if (const auto result = m_controller->deleteProfile(ids.value(label)); !result)
        QMessageBox::warning(this, tr("Settings"), result.error().message);
}

QWidget *SettingsDialog::buildSourcesPage()
{
    auto *sourcesPage = new QWidget(this);
    auto *sources = new QFormLayout(sourcesPage);

    sources->addRow(new QLabel(tr("<b>GitHub</b> · Drag authors to change priority."), sourcesPage));
    const auto config = m_controller->catalogSettings();
    m_authors = new QListWidget(this);
    m_authors->addItems(config.authors);
    m_authors->setDragDropMode(QAbstractItemView::InternalMove);
    auto *authors = new QHBoxLayout;
    authors->addWidget(m_authors);
    auto *actions = new QVBoxLayout;
    authors->addLayout(actions);
    const auto button = [this, actions](const QString &text, std::invocable auto onClick) {
        auto *action = new QPushButton(text, this);
        actions->addWidget(action);
        connect(action, &QPushButton::clicked, this, onClick);
    };
    button(tr("Add…"), [this] {
        if (m_authors->count() >= CatalogSettings::kMaxAuthors) {
            QMessageBox::warning(this, tr("GitHub"),
                                 tr("You can add up to %1 GitHub authors.").arg(CatalogSettings::kMaxAuthors));
            return;
        }
        const auto name = QInputDialog::getText(this, tr("GitHub"), tr("User or organization:")).trimmed();
        if (name.isEmpty())
            return;
        if (!GitHubProvider::validAuthor(name) || !m_authors->findItems(name, Qt::MatchFixedString).isEmpty()) {
            QMessageBox::warning(this, tr("GitHub"), tr("Invalid or duplicate GitHub login."));
            return;
        }
        m_authors->addItem(name);
        m_authors->setCurrentRow(m_authors->count() - 1);
    });
    button(tr("Remove"), [this] {
        if (const int row = m_authors->currentRow(); row >= 0)
            m_authors->model()->removeRow(row);
    });
    const auto move = [this](int offset) {
        const int row = m_authors->currentRow();
        if (row < 0 || row + offset < 0 || row + offset >= m_authors->count())
            return;
        // moveRow takes the insertion position before removal of the original.
        const int before = offset < 0 ? row - 1 : row + 2;
        if (m_authors->model()->moveRow({}, row, {}, before))
            m_authors->setCurrentRow(row + offset);
    };
    button(tr("Up"), [move] { move(-1); });
    button(tr("Down"), [move] { move(1); });
    button(tr("Restore defaults"), [this] {
        m_authors->clear();
        m_authors->addItems(QString(Defaults::kGitHubAuthors).split(QLatin1Char(',')));
    });
    sources->addRow(tr("GitHub authors (in priority order):"), authors);

    m_githubToken = new QLineEdit(m_controller->tokens()->token(Defaults::kGitHubHost), this);
    m_githubToken->setEchoMode(QLineEdit::Password);
    m_githubToken->setPlaceholderText(tr("optional — raises GitHub rate limits"));
    sources->addRow(tr("GitHub token:"), m_githubToken);

    sources->addRow(new QLabel(tr("<b>GitLab</b> · Leave namespace empty to disable discovery."), sourcesPage));
    m_gitlabHost = new QLineEdit(config.host, this);
    sources->addRow(tr("GitLab host:"), m_gitlabHost);
    m_gitlabToken = new QLineEdit(m_controller->tokens()->token(m_gitlabHost->text()), this);
    m_gitlabToken->setEchoMode(QLineEdit::Password);
    m_gitlabToken->setPlaceholderText(tr("PRIVATE-TOKEN (read_api + read_repository)"));
    sources->addRow(tr("GitLab token:"), m_gitlabToken);
    connect(m_gitlabHost, &QLineEdit::textChanged, this, [this](const QString &host) {
        m_gitlabToken->setText(m_controller->tokens()->token(host));
    });

    m_gitlabNamespace = new QLineEdit(config.nameSpace, this);
    m_gitlabNamespace->setObjectName(QStringLiteral("gitlabBrowseNamespace"));
    m_gitlabNamespace->setPlaceholderText(tr("user/group whose addon repos to list in Browse"));
    sources->addRow(tr("GitLab browse namespace:"), m_gitlabNamespace);
    m_branchPicker = new QCheckBox(tr("Allow installation from GitLab branches"), sourcesPage);
    m_branchPicker->setObjectName(QStringLiteral("gitlabBranchPicker"));
    m_branchPicker->setChecked(config.branchPicker);
    m_branchPicker->setToolTip(tr("Choose a branch per addon. Turning this off keeps installed branches tracking updates."));
    sources->addRow(QString(), m_branchPicker);
    auto *hint = new QLabel(tr("GitLab browsing is off. Enter a user or group above (for example, team) to list projects. You can also add a project by URL and choose its branch."), sourcesPage);
    hint->setObjectName(QStringLiteral("gitlabNamespaceHint"));
    hint->setWordWrap(true);
    sources->addRow(hint);
    const auto refreshHint = [this, hint] {
        hint->setVisible(m_branchPicker->isChecked() && m_gitlabNamespace->text().trimmed().isEmpty());
    };
    connect(m_branchPicker, &QCheckBox::toggled, hint, refreshHint);
    connect(m_gitlabNamespace, &QLineEdit::textChanged, hint, refreshHint);
    refreshHint();
    buildAlloderActions(*sources, *sourcesPage);
    return sourcesPage;
}

void SettingsDialog::buildAlloderActions(QFormLayout &sources, QWidget &sourcesPage)
{
    auto alloder = std::make_unique<QHBoxLayout>();
    auto *view = makeQtChild<QPushButton>(sourcesPage, tr("View user agreement…"));
    auto *revoke = makeQtChild<QPushButton>(sourcesPage, tr("Withdraw consent"));
    alloder->addWidget(view);
    alloder->addWidget(revoke);
    connect(view, &QPushButton::clicked, this, [this, view] {
        view->setEnabled(false);
        const std::stop_source stop;
        const auto closed = connect(this, &QDialog::finished, this, [source = stop] mutable { source.request_stop(); });
        QCoro::connect(m_controller->alloderTerms(stop.get_token()), this, [this, view, closed](Result<AlloderTerms> terms) {
            QObject::disconnect(QMetaObject::Connection(closed));
            view->setEnabled(true);
            if (!terms && terms.error().kind == Error::Kind::Cancelled)
                return;
            if (!terms) {
                QMessageBox::warning(this, tr("Alloder.ru"), tr("Cannot load the current user agreement."));
                return;
            }
            AlloderDialog dialog(*terms, {}, false, this);
            dialog.exec();
        });
    });
    connect(revoke, &QPushButton::clicked, this, [this, revoke] {
        if (const auto result = m_controller->revokeAlloder(); !result) {
            QMessageBox::warning(this, tr("Alloder.ru"), result.error().message);
            return;
        }
        revoke->setText(tr("Consent withdrawn"));
        revoke->setEnabled(false);
    });
    sources.addRow(QStringLiteral("Alloder.ru"), alloder.release());
}

QWidget *SettingsDialog::buildCloudPage()
{
    auto *cloudPage = new QWidget(this);
    auto *cloud = new QFormLayout(cloudPage);

    m_cloud = cloud;
    const RemoteConfig rc = m_controller->remoteConfig();
    m_remoteKind = new QComboBox(this);
    m_remoteKind->addItem(tr("Local only"), remoteKindKey(RemoteKind::None));
    m_remoteKind->addItem(remoteKindName(RemoteKind::YandexDisk), remoteKindKey(RemoteKind::YandexDisk));
    m_remoteKind->addItem(remoteKindName(RemoteKind::Nextcloud), remoteKindKey(RemoteKind::Nextcloud));
    m_remoteKind->setCurrentIndex(m_remoteKind->findData(remoteKindKey(rc.kind)));
    cloud->addRow(tr("Cloud backups:"), m_remoteKind);

    m_remoteUrl = new QLineEdit(rc.kind == RemoteKind::Nextcloud ? rc.baseUrl : QString(), this);
    m_remoteUrl->setPlaceholderText(tr("https://cloud.example.com"));
    m_remoteUrlLabel = new QLabel(tr("Nextcloud server URL:"), this);
    cloud->addRow(m_remoteUrlLabel, m_remoteUrl);

    m_remoteUser = new QLineEdit(rc.username, this);
    m_remoteUser->setPlaceholderText(tr("account login"));
    cloud->addRow(tr("Cloud username:"), m_remoteUser);

    m_remotePassword = new QLineEdit(rc.password, this);
    m_remotePassword->setEchoMode(QLineEdit::Password);
    m_remotePassword->setPlaceholderText(tr("WebDAV app password (not the account password)"));
    cloud->addRow(tr("Cloud app password:"), m_remotePassword);

    m_remoteDir = new QLineEdit(rc.remoteDir, this);
    m_remoteDir->setPlaceholderText(QStringLiteral("AllodsAddonBackups"));
    cloud->addRow(tr("Cloud folder:"), m_remoteDir);

    connect(m_remoteKind, &QComboBox::currentIndexChanged, this,
            &SettingsDialog::updateRemoteFields);
    updateRemoteFields();
    return cloudPage;
}

QWidget *SettingsDialog::buildUpdatesPage()
{
    auto *updatesPage = new QWidget(this);
    auto *updates = new QFormLayout(updatesPage);

    UpdateChecker *updater = m_controller->updater();

    m_autoUpdate = new QCheckBox(tr("Automatically check for application updates"), this);
    m_autoUpdate->setObjectName(QStringLiteral("appAutoUpdate"));
    m_autoUpdate->setChecked(UpdateChecker::autoUpdateEnabled());

    updates->addRow(tr("App updates:"), m_autoUpdate);
    auto *sources = new QLabel(tr("If GitLab is unavailable, the manager checks GitHub Releases."), updatesPage);
    sources->setWordWrap(true);
    updates->addRow(sources);

    auto *checkBtn = new QPushButton(tr("Check now"), this);
    m_updateStatus = new QLabel(tr("Current version: %1").arg(QApplication::applicationVersion()),
                                this);
    m_updateStatus->setWordWrap(true);
    auto *updRow = new QHBoxLayout;
    updRow->addWidget(checkBtn);
    updRow->addWidget(m_updateStatus, 1);
    updates->addRow(QString(), updRow);

    // The button checks or cancels an active request until an update is staged,
    // then "Restart to update" (a plain manual restart does NOT apply the update —
    // the helper must do the swap, so the button is the way to trigger it).
    const auto showReady = [checkBtn] {
        checkBtn->setText(tr("Restart to update"));
        checkBtn->setStyleSheet(Theme::accentButtonCss());
    };
    connect(checkBtn, &QPushButton::clicked, this, [this, updater] {
        if (updater->isBusy()) {
            updater->cancel();
            return;
        }
        if (updater->state() == UpdateChecker::State::ReadyToApply || updater->hasStagedUpdate()) {
            if (!updater->applyStagedUpdate())
                QMessageBox::information(this, tr("Update ready"),
                                         tr("The update is staged at:\n\n%1")
                                             .arg(UpdateChecker::stagedDir()));
        } else {
            updater->checkNow();
        }
    });
    if (updater->hasStagedUpdate()) { // a prior session already downloaded one
        showReady();
        m_updateStatus->setText(tr("Update %1 ready — click to restart and apply.")
                                    .arg(UpdateChecker::stagedVersion()));
    }

    const auto showState = [this, checkBtn, updater, showReady](UpdateChecker::State s) {
        checkBtn->setText(updater->isBusy() ? tr("Cancel") : tr("Check now"));
        if (!updater->isBusy() && updater->hasStagedUpdate())
            showReady();
        switch (s) {
        case UpdateChecker::State::Idle:
            m_updateStatus->setText(tr("Cancelled"));
            break;
        case UpdateChecker::State::Checking:
            m_updateStatus->setText(tr("Checking for updates…"));
            break;
        case UpdateChecker::State::UpToDate:
            m_updateStatus->setText(tr("You are up to date (%1).")
                                        .arg(QApplication::applicationVersion()));
            break;
        case UpdateChecker::State::Downloading:
            m_updateStatus->setText(tr("Downloading update…"));
            break;
        case UpdateChecker::State::ReadyToApply:
            m_updateStatus->setText(tr("Update ready — click Restart to apply."));
            showReady();
            break;
        default:
            break;
        }
    };
    connect(updater, &UpdateChecker::stateChanged, this, showState);
    if (updater->isBusy())
        showState(updater->state());
    connect(updater, &UpdateChecker::progress, this, [this](qint64 r, qint64 t) {
        if (t > 0)
            m_updateStatus->setText(tr("Downloading update… %1%").arg(r * 100 / t));
    });
    connect(updater, &UpdateChecker::updateAvailable, this, [this](const QString &v) {
        m_updateStatus->setText(tr("Version %1 available — downloading…").arg(v));
    });
    connect(updater, &UpdateChecker::failed, this, [this](const Error &error) {
        QString m = error.message;
        if (error.kind == Error::Kind::NotFound)
            m = tr("The Windows update is not yet available on GitHub. Try again later.");
        else if (error.kind == Error::Kind::Integrity || error.kind == Error::Kind::Parse)
            m = tr("Invalid release information, package signature or version.");
        m_updateStatus->setText(tr("Update check failed: %1").arg(m));
    });
    return updatesPage;
}

void SettingsDialog::browseForFolder()
{
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Select the Addons folder"),
                                                          m_path->text());
    if (!dir.isEmpty())
        m_path->setText(dir);
}

void SettingsDialog::browseForGameFolder()
{
    const QString dir = QFileDialog::getExistingDirectory(
        this, tr("Select the Allods Online game folder"), m_path->text());
    if (dir.isEmpty())
        return;
    const QString addons = PathDetector::resolveAddonsRoot(dir);
    m_path->setText(addons.isEmpty() ? dir : addons);
}

void SettingsDialog::browseForBackupFolder()
{
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Select the backups folder"),
                                                          m_backupPath->text());
    if (!dir.isEmpty()) {
        m_backupPath->setText(dir);
        m_backupPath->setModified(true);
    }
}

void SettingsDialog::updateRemoteFields()
{
    const RemoteKind kind = remoteKindFromKey(m_remoteKind->currentData().toString());
    const bool cloud = kind != RemoteKind::None;
    // The server URL only applies to Nextcloud (Yandex's WebDAV host is fixed).
    const bool needsUrl = kind == RemoteKind::Nextcloud;
    m_cloud->setRowVisible(m_remoteUrl, needsUrl);
    for (auto *field : {m_remoteUser, m_remotePassword, m_remoteDir})
        m_cloud->setRowVisible(field, cloud);
}

bool SettingsDialog::validFields()
{
    const auto problem = [this](int tab, QLineEdit *field, const QString &message) {
        m_tabs->setCurrentIndex(tab);
        field->setFocus();
        m_problem->setText(message);
        m_problem->show();
        return false;
    };
    for (auto *field : {m_path, m_backupPath}) {
        const auto text = field->text().trimmed();
        const QFileInfo dir(text);
        if (!text.isEmpty() && (!dir.isAbsolute() || (dir.exists() && (!dir.isDir() || !dir.isWritable()))))
            return problem(0, field, tr("Choose a writable folder with an absolute path."));
    }
    const auto kind = remoteKindFromKey(m_remoteKind->currentData().toString());
    const QUrl url(m_remoteUrl->text().trimmed());
    if (kind == RemoteKind::Nextcloud && (url.host().isEmpty() ||
        (url.scheme() != QLatin1String("https") && url.scheme() != QLatin1String("http"))))
        return problem(2, m_remoteUrl, tr("Enter the Nextcloud server URL."));
    if (kind != RemoteKind::None && m_remoteUser->text().trimmed().isEmpty())
        return problem(2, m_remoteUser, tr("Enter your cloud account login."));
    if (!m_gitlabNamespace->text().trimmed().isEmpty() && m_gitlabHost->text().trimmed().isEmpty())
        return problem(1, m_gitlabHost, tr("Enter the GitLab host."));
    m_problem->hide();
    return true;
}

std::optional<CatalogSettings::InvalidAuthors> SettingsDialog::authorPolicy(const CatalogSettings &config)
{
    // Resolve interactive validation before switching the profile, so answering
    // "No" never leaves another profile active or partially reconfigured.
    const auto policy = CatalogSettings::InvalidAuthors::Preserve;
    const auto valid = m_controller->validatePreferences(config, policy);
    if (valid || valid.error().kind != Error::Kind::Parse)
        return policy;
    const auto answer = QMessageBox::question(
        this, tr("GitHub"),
        tr("%1\nReplace the saved GitHub author list with the list shown in Sources?").arg(valid.error().message),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return std::nullopt;
    return CatalogSettings::InvalidAuthors::Replace;
}

void SettingsDialog::apply()
{
    if (!validFields())
        return;
    QStringList authors;
    for (int i = 0; i < m_authors->count(); ++i)
        authors << m_authors->item(i)->text();
    const CatalogSettings config{.authors = authors, .host = m_gitlabHost->text().trimmed(),
                                 .nameSpace = m_gitlabNamespace->text().trimmed(),
                                 .branchPicker = m_branchPicker->isChecked(),};
    const auto policy = authorPolicy(config);
    if (!policy)
        return;
    const auto name = m_profileName->text().trimmed();
    const AddonController::ClientEdit edit{
        .root = m_path->text().trimmed(),
        .name = m_profileName->isModified() && !name.isEmpty() ? std::optional(name) : std::nullopt,
        .backupRoot = m_backupPath->text().trimmed(),
        .encoding = m_addonEncoding->currentData().value<EncodingMode>(),
    };
    if (const auto saved = m_controller->savePreferences(config, edit, *policy); !saved) {
        QMessageBox::warning(this, tr("Settings"), saved.error().message);
        return;
    }

    if (m_autoUpdate->isChecked() != UpdateChecker::autoUpdateEnabled())
        m_controller->updater()->setAutoUpdateEnabled(m_autoUpdate->isChecked());

    // Language is persisted to QSettings (read at startup by installTranslations);
    // a change takes effect on the next launch.
    const QString newLang = m_language->currentData().toString();
    QSettings settings;
    const QString oldLang =
        settings.value(SettingsKeys::kUiLanguage, QString(SettingsKeys::kLanguageSystem)).toString();
    settings.setValue(SettingsKeys::kUiLanguage, newLang);
    const bool langChanged = (newLang != oldLang);

    RemoteConfig rc;
    rc.kind = remoteKindFromKey(m_remoteKind->currentData().toString());
    rc.baseUrl = rc.kind == RemoteKind::Nextcloud ? m_remoteUrl->text().trimmed() : QString();
    rc.username = m_remoteUser->text().trimmed();
    rc.password = m_remotePassword->text();
    rc.remoteDir = m_remoteDir->text().trimmed();
    m_controller->setRemoteConfig(rc);

    auto stored = m_controller->tokens()->setToken(Defaults::kGitHubHost,
                                                   m_githubToken->text().trimmed());
    if (stored && !m_gitlabHost->text().trimmed().isEmpty())
        stored = m_controller->tokens()->setToken(m_gitlabHost->text().trimmed(),
                                                  m_gitlabToken->text().trimmed());
    if (!stored)
        QMessageBox::warning(this, tr("Settings"),
                             tr("The access tokens could not be saved:\n%1").arg(stored.error().message));

    // A language switch only takes effect on the next launch (the UI is built once
    // at startup). Offer to restart right away rather than make the user do it.
    if (langChanged) {
        const auto answer = QMessageBox::question(
            this, tr("Language"),
            tr("The language change takes effect after a restart. Restart now?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer == QMessageBox::Yes) {
            QProcess::startDetached(QApplication::applicationFilePath(),
                                    QApplication::arguments().mid(1));
            QApplication::quit();
        }
    }
    accept();
}

} // namespace aam

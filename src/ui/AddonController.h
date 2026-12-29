// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/BackupService.h"
#include "core/Database.h"
#include "core/QNetworkClient.h"
#include "core/RemoteStorage.h"
#include "core/TokenStore.h"
#include "core/update/UpdateChecker.h"
#include "providers/ProviderRegistry.h"
#include "providers/Catalog.h"
#include "ui/AddonTableModel.h"
#include "ui/AddonEncoding.h"
#include "application/OperationManager.h"
#include "application/ProfileService.h"
#include "application/AlloderTerms.h"

#include <QObject>

#include <memory>
#include <optional>
#include <stop_token>

namespace aam {

class BackupCoordinator;
class CatalogService;
class InstallCoordinator;

// Owns the services, the two table models, and the in-flight QCoro tasks. All
// user actions funnel through here; it mutates the models, which the views and
// delegate render. Lives on the UI thread.
class AddonController : public QObject {
    Q_OBJECT
public:
    explicit AddonController(QObject *parent = nullptr);
    ~AddonController() override;
    AddonController(const AddonController &) = delete("owns the running coordinators");
    AddonController &operator=(const AddonController &) = delete("owns the running coordinators");
    AddonController(AddonController &&) = delete("owns the running coordinators");
    AddonController &operator=(AddonController &&) = delete("owns the running coordinators");

    [[nodiscard]] AddonTableModel *installedModel() noexcept { return &m_installed; }
    [[nodiscard]] AddonTableModel *browseModel() noexcept; // owned by CatalogService
    [[nodiscard]] TokenStore *tokens() noexcept { return &m_tokens; }
    [[nodiscard]] UpdateChecker *updater() noexcept { return m_updater.get(); }
    [[nodiscard]] bool busy() const { return m_busy.isBusy(); }
    [[nodiscard]] bool hasActiveOperations() const noexcept;
    void stopForShutdown();

    [[nodiscard]] const QString &addonsRoot() const noexcept { return m_addonsRoot; }
    [[nodiscard]] bool rootReady() const;
    [[nodiscard]] EncodingMode encodingMode() const noexcept { return m_encodingMode; }
    [[nodiscard]] std::optional<TextEncoding> detectedEncoding() const noexcept { return m_detected; }
    [[nodiscard]] OperationManager *operationManager() noexcept { return &m_busy; }
    void setAddonsRoot(const QString &path);
    [[nodiscard]] QList<Profile> profiles() const { return m_db.profiles(); }
    [[nodiscard]] qint64 profileId() const { return m_db.profileId(); }
    [[nodiscard]] Result<void> selectProfile(const QString &path, ProfileSelection selection = ProfileSelection::Remember);
    [[nodiscard]] Result<void> renameProfile(qint64 id, const QString &name);
    [[nodiscard]] Result<void> deleteProfile(qint64 id);
    [[nodiscard]] QStringList unassigned() const { return m_db.unassigned(); }
    [[nodiscard]] Result<void> assign(const QString &name, const QString &folder);
    [[nodiscard]] Result<void> recoverFiles(ConfirmRecovery confirm = ConfirmRecovery::No) { return m_db.recoverFiles(confirm); }
    // Look at another addons folder without saving it as the user's choice.
    void useAddonsRootForThisRun(const QString &path);

    [[nodiscard]] QCoro::Task<Result<AlloderTerms>> alloderTerms(std::stop_token token);
    [[nodiscard]] Result<void> revokeAlloder() { return AlloderTerms::revoke(m_db); }
    [[nodiscard]] CatalogSettings catalogSettings() const;
    [[nodiscard]] GitLabProvider &gitlab() noexcept { return m_registry.gitlab(); }
    void installChoice(const InstallChoice &choice, const QString &rowName);
    [[nodiscard]] Result<void> validatePreferences(
        const CatalogSettings &config,
        CatalogSettings::InvalidAuthors policy = CatalogSettings::InvalidAuthors::Preserve) const;
    struct ClientEdit {
        QString root;
        std::optional<QString> name;
        QString backupRoot;
        EncodingMode encoding = EncodingMode::Automatic;
    };
    [[nodiscard]] Result<void> savePreferences(
        const CatalogSettings &config, const ClientEdit &client,
        CatalogSettings::InvalidAuthors policy = CatalogSettings::InvalidAuthors::Preserve);
    [[nodiscard]] QStringList githubMirrors() const;
    void switchToMirrors(const QStringList &confirmed);

    // Folder backups are written into (default: <Documents>/AllodsAddonBackups).
    [[nodiscard]] QString configuredBackupRoot() const;
    [[nodiscard]] QString backupRoot() const;
    void setBackupRoot(const QString &path);

    // Cloud backup storage (Yandex.Disk / Nextcloud over WebDAV). When a cloud is
    // configured, backups are also uploaded there and can be restored from there.
    [[nodiscard]] RemoteConfig remoteConfig() const;          // password pulled from TokenStore
    void setRemoteConfig(const RemoteConfig &c); // persists settings + password
    [[nodiscard]] bool hasRemote() const { return remoteConfig().isCloud(); }

    // Database or saved catalog settings problems discovered at startup.
    [[nodiscard]] const QString &startupProblem() const noexcept { return m_startupProblem; }

public slots:
    void rescan();
    void bindSource(const QString &name, const QString &input);
    void reinstall(const QString &name);

    void checkForUpdates(std::optional<QString> name = std::nullopt);
    void checkOnStartup();
    void updateAll();
    void updateSelected(const QStringList &names); // install/update only the checkbox-selected addons
    void installOrUpdateRow(const QString &name); // Installed / Updates tabs
    void installCatalogRow(int browseRow);        // Browse tab
    void addByUrl(const QString &input);
    void removeAddon(const QString &name);
    void loadCatalog(const QString &query);
    void fetchCatalogDetails(int browseRow);      // async screenshots + version history
    void backupAll();                             // back up every installed addon
    void backupSelected(const QStringList &names);
    void restoreFromFile(const QString &zip, std::optional<BackupService::Selection> selection = std::nullopt);
    void fetchRemoteBackups();
    void previewRemote(const QString &name);
    void clearPreview();
    void cancel(); // abort in-flight downloads / extraction / update check

signals:
    void status(const QString &msg);
    void progressStatus(const QString &msg);
    void catalogNotice(const QString &message);
    void recoveryRequired(const aam::Error &error);
    void busyChanged(bool busy);
    void updateCheckStarted();
    void manualCheckReady(std::optional<QString> name);
    void profilesChanged();
    void profileActivated();
    void remoteBackupsListed(const QList<WebDavStorage::RemoteFile> &files, const QString &error);
    void previewReady(const QString &path);
    void backupCreated();
    // Result of fetchCatalogDetails(): local thumbnail file paths + a pre-rendered
    // version-history HTML fragment, tagged with the addon name (to drop stale ones).
    void catalogDetailsReady(const QString &name, const QStringList &screenshotPaths, const QString &versionsHtml,
                             const AlloderNotice &notice);

private:
    void activateClient(const ProfileService::Context &context);
    void loadInitialProfile();
    void selectInitialCandidate();
    void report(const Result<void> &saved); // a failed settings write, to the status bar

    QNetworkClient m_http;
    TokenStore m_tokens;
    ProviderRegistry m_registry{m_http, m_tokens};
    Database m_db;
    AddonTableModel m_installed;
    OperationManager m_busy; // shared with the coordinators
    // Read by the coordinators through the callbacks they are given, so declared
    // before them.
    QString m_addonsRoot;
    QString m_startupProblem;
    const std::optional<TextEncoding> m_detected = AddonEncoding::detect();
    EncodingMode m_encodingMode = EncodingMode::Cp1251;
    quint64 m_scanGeneration = 0;
    bool m_scanning = false;
    // A full check (nullopt) supersedes all pending individual checks.
    QList<std::optional<QString>> m_checksAfterScan;
    std::optional<SourceRef> m_pendingCatalogInstall;
    // Concerns extracted from this controller; it stays a facade + composition root
    // and keeps owning the installed model + the rescan/provenance logic.
    //
    // They hold references to the services above, so they are owned here rather
    // than by the QObject parent tree: members are destroyed in reverse order,
    // which takes these down first. (As QObject children they would outlive the
    // services they refer to — children are deleted after the members.)
    std::unique_ptr<BackupCoordinator> m_backup;   // backup / restore / cloud
    std::unique_ptr<CatalogService> m_catalog;     // Browse catalog + details
    std::unique_ptr<InstallCoordinator> m_install; // install / update / check / remove
    std::unique_ptr<UpdateChecker> m_updater; // refers to m_http and the registry: destroyed before them
};

} // namespace aam

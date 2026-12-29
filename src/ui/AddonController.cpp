// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonController.h"
#include "ui/SettingsKeys.h"
#include "core/Defaults.h"
#include "application/InstallService.h"
#include "application/ProfileService.h"
#include "core/AppPaths.h"

#include "core/ISourceProvider.h"
#include "core/InstalledScanner.h"
#include "core/PathDetector.h"
#include "providers/GitHubProvider.h"
#include "providers/GitLabProvider.h"
#include "ui/BackupCoordinator.h"
#include "ui/CatalogService.h"
#include "ui/InstallCoordinator.h"
#include "ui/InstalledRows.h"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QFuture>
#include <QStandardPaths>

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <optional>
#include <utility>

namespace aam {

QCoro::Task<Result<AlloderTerms>> AddonController::alloderTerms(std::stop_token token)
{
    const BusyScope guard(&m_busy);
    std::stop_source operation;
    const auto requestStop = [&operation] { operation.request_stop(); };
    const std::stop_callback onClose(token, requestStop);
    const std::stop_callback onShutdown(m_busy.token(), requestStop);
    co_return co_await AlloderTerms::fetch(&m_http, operation.get_token());
}

bool AddonController::hasActiveOperations() const noexcept
{
    return m_busy.isBusy() || m_updater->isBusy();
}

void AddonController::stopForShutdown()
{
    m_checksAfterScan.clear();
    m_busy.shutdown();
    m_catalog->cancel();
    m_updater->stopForShutdown();
}

void AddonController::loadInitialProfile()
{
    if (!m_db.open(AppPaths::databaseFile())) {
        m_startupProblem = QStringLiteral("Could not open the addon database.");
        return;
    }
    // Select the client profile before reading profile-scoped encoding so a
    // profile created by the CLI does not inherit empty profile 1's settings.
    m_addonsRoot = m_db.setting(SettingsKeys::kAddonsRoot);
    if (m_addonsRoot.isEmpty())
        selectInitialCandidate();
    const auto encoding = AddonEncoding::load(m_db);
    if (!encoding) {
        m_startupProblem = encoding.error().message;
        return;
    }
    m_encodingMode = *encoding;
    if (const auto authors = CatalogSettings::loadAuthors(m_db); !authors)
        m_startupProblem = authors.error().message;
}

void AddonController::selectInitialCandidate()
{
    QStringList candidates;
    for (const auto &profile : m_db.profiles()) {
        if (!profile.root.isEmpty())
            candidates << profile.root;
    }
    if (candidates.isEmpty())
        candidates = PathDetector::detectCandidates();
    if (candidates.size() != 1)
        return;
    const auto context = ProfileService::select(m_db, candidates.first(), ProfileService::Selection::Remember);
    if (context)
        m_addonsRoot = context->root;
    else
        m_startupProblem = context.error().message;
}

void AddonController::cancel()
{
    m_checksAfterScan.clear();
    m_busy.cancel();
    m_catalog->cancel();         // a catalog search shows as busy too
    emit status(tr("Cancelling…"));
}

AddonController::AddonController(QObject *parent)
    : QObject(parent)
{
    loadInitialProfile();

    // Self-update: the manager's own GitLab repo is its update feed. Resolve the
    // provider here (the composition root) and inject it, so core/update needs no
    // dependency on the providers registry.
    const QString updateRepo = Defaults::kSelfUpdateRepo;
    m_updater = std::make_unique<UpdateChecker>(m_http, m_registry.gitlab(), updateRepo,
                                                QApplication::applicationVersion());

    catalogSettings().apply(m_registry);

    // Backup / restore / cloud is its own coordinator; the controller stays a
    // facade over it. It shares this object's services and operation manager, reads the
    // current Addons folder lazily, and asks for a rescan after a restore.
    m_backup = std::make_unique<BackupCoordinator>(m_http, m_tokens, m_db, &m_installed, &m_busy,
                                                   [this] { return m_addonsRoot; });
    connect(m_backup.get(), &BackupCoordinator::status, this, &AddonController::status);
    connect(m_backup.get(), &BackupCoordinator::progressStatus, this, &AddonController::progressStatus);
    connect(m_backup.get(), &BackupCoordinator::recoveryRequired, this, &AddonController::recoveryRequired);
    connect(m_backup.get(), &BackupCoordinator::remoteBackupsListed, this,
            &AddonController::remoteBackupsListed);
    connect(m_backup.get(), &BackupCoordinator::needsRescan, this, &AddonController::rescan);

    connect(m_backup.get(), &BackupCoordinator::previewReady, this, &AddonController::previewReady);
    connect(m_backup.get(), &BackupCoordinator::backupCreated, this, &AddonController::backupCreated);

    // Browse catalog (its own model + detail fetch).
    m_catalog = std::make_unique<CatalogService>(
        m_registry, m_http, &m_installed, &m_busy,
        QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation)).filePath(QStringLiteral("shots")));
    connect(m_catalog.get(), &CatalogService::catalogNotice, this, &AddonController::catalogNotice);
    connect(m_catalog.get(), &CatalogService::status, this, &AddonController::status);
    connect(m_catalog.get(), &CatalogService::catalogDetailsReady, this,
            &AddonController::catalogDetailsReady);

    // Install / update / check / remove. Reads the current Addons folder + encoding
    // lazily and asks for a rescan once the on-disk set changes.
    m_install = std::make_unique<InstallCoordinator>(
        m_http, m_db, m_registry, &m_installed, &m_busy, [this] { return m_addonsRoot; },
        [this] { return AddonEncoding::resolve(m_encodingMode, m_detected); });
    connect(this, &AddonController::manualCheckReady, m_install.get(), [this](std::optional<QString> name) {
        m_install->checkForUpdates(m_busy.token(), InstallCoordinator::Check::Manual, std::move(name));
    });
    connect(m_install.get(), &InstallCoordinator::status, this, &AddonController::status);
    connect(m_install.get(), &InstallCoordinator::progressStatus, this, &AddonController::progressStatus);
    connect(m_install.get(), &InstallCoordinator::recoveryRequired, this, &AddonController::recoveryRequired);
    connect(m_install.get(), &InstallCoordinator::gitLabInstalled, this, [this](const InstallOutcome &outcome) {
        for (const auto &addon : outcome.installed) {
            m_installed.updateRow(addon.name, [&addon](AddonRow &row) {
                row.installed = addon;
                row.sources.add({.ref = addon.sourceRef, .version = addon.trackedVersion,
                                 .revisions = addon.revisions.isEmpty() ? std::optional<Revisions>()
                                                                        : std::optional(addon.revisions),
                                 .revision = addon.revision,});
                row.sources.activate(addon.sourceRef);
                row.selection.sourceChosen = false;
            });
        }
        m_catalog->rebind({outcome.installed.begin(), outcome.installed.end()});
    });
    connect(m_install.get(), &InstallCoordinator::releaseChecked, m_catalog.get(), &CatalogService::releaseChecked);
    connect(m_install.get(), &InstallCoordinator::needsRescan, this, &AddonController::rescan);

    // One busy indicator for work from the controller and all coordinators.
    connect(&m_busy, &OperationManager::busyChanged, this, &AddonController::busyChanged);
}

AddonController::~AddonController() = default;

AddonTableModel *AddonController::browseModel() noexcept { return m_catalog->model(); }

CatalogSettings AddonController::catalogSettings() const
{
    return CatalogSettings::load(m_db);
}

Result<void> AddonController::validatePreferences(
    const CatalogSettings &config, CatalogSettings::InvalidAuthors policy) const
{
    const auto values = config.settings(m_db, policy);
    if (!values)
        return std::unexpected(values.error());
    return {};
}

Result<void> AddonController::savePreferences(const CatalogSettings &config, const ClientEdit &client,
                                              CatalogSettings::InvalidAuthors policy)
{
    auto values = config.settings(m_db, policy);
    if (!values)
        return std::unexpected(values.error());
    if (m_busy.mutating())
        return std::unexpected(Error::io(tr("Wait for the file operation to finish.")));
    Database::ProfileEdit edit{.root = client.root, .name = client.name,
                               .values = AddonEncoding::settings(client.encoding, m_detected),};
    edit.values.append({SettingsKeys::kBackupRoot, client.backupRoot});
    const auto previousId = profileId();
    const auto context = ProfileService::savePreferences(m_db, std::move(*values), edit);
    if (!context)
        return std::unexpected(context.error());
    if (context->id != previousId || context->root != m_addonsRoot) {
        activateClient(*context);
    } else {
        m_encodingMode = client.encoding;
        if (client.name)
            emit profilesChanged();
    }
    const auto previous = m_registry.github().authors();
    config.apply(m_registry);
    if (previous != m_registry.github().authors())
        m_install->authorsChanged(m_registry.github().authors());
    return {};
}

namespace {
[[nodiscard]] bool hasDuplicate(const AddonTableModel &model, const QString &name)
{
    return std::ranges::any_of(model.rows(), [&name](const AddonRow &row) {
        return row.ambiguous && row.name() == name;
    });
}
} // namespace

QStringList AddonController::githubMirrors() const
{
    QStringList names;
    for (const auto &addon : mirrorCandidates(m_db.all()))
        if (!hasDuplicate(m_installed, addon.name))
            names << addon.sourceRef.displayId();
    return names;
}

void AddonController::switchToMirrors(const QStringList &confirmed)
{
    // A previous install must finish its provenance write before migration.
    // Re-check here because the confirmation dialog runs a nested event loop.
    if (m_install->installing())
        return;
    auto changes = mirrorCandidates(m_db.all());
    changes.removeIf([&](const auto &addon) {
        return hasDuplicate(m_installed, addon.name) || !confirmed.contains(addon.sourceRef.displayId());
    });
    if (changes.isEmpty())
        return;
    const auto saved = m_db.upsertMany(changes);
    if (!saved) {
        emit status(saved.error().message);
        return;
    }
    rescan();
    m_catalog->rebind(changes);
    checkForUpdates();
}

// --- Backup / cloud: thin facade over BackupCoordinator ----------------------
QString AddonController::configuredBackupRoot() const { return m_db.setting(SettingsKeys::kBackupRoot); }

QString AddonController::backupRoot() const { return m_backup->backupRoot(); }
void AddonController::setBackupRoot(const QString &path) { m_backup->setBackupRoot(path); }
RemoteConfig AddonController::remoteConfig() const { return m_backup->remoteConfig(); }
void AddonController::setRemoteConfig(const RemoteConfig &c) { m_backup->setRemoteConfig(c); }

void AddonController::setAddonsRoot(const QString &path)
{
    if (path != m_addonsRoot)
        report(selectProfile(path));
}

void AddonController::useAddonsRootForThisRun(const QString &path)
{
    report(selectProfile(path, ProfileSelection::Session));
}

Result<void> AddonController::selectProfile(const QString &path, ProfileSelection selection)
{
    if (m_busy.mutating())
        return std::unexpected(Error::io(tr("Wait for the file operation to finish.")));
    const auto context = ProfileService::select(m_db, path, selection);
    if (!context)
        return std::unexpected(context.error());
    activateClient(*context);
    return {};
}

void AddonController::activateClient(const ProfileService::Context &context)
{
    m_busy.cancel();
    m_checksAfterScan.clear();
    m_pendingCatalogInstall.reset();
    m_install->resetProfile();
    m_backup->clearPreview();
    m_addonsRoot = context.root;
    m_encodingMode = context.encoding == TextEncoding::Utf8 ? EncodingMode::Utf8 : EncodingMode::Cp1251;
    if (context.automatic)
        m_encodingMode = EncodingMode::Automatic;
    m_installed.setRows({});
    m_catalog->resetProfile();
    emit profilesChanged();
    emit profileActivated();
    rescan();
}

Result<void> AddonController::renameProfile(qint64 id, const QString &name)
{
    auto result = m_db.renameProfile(id, name);
    if (result)
        emit profilesChanged();
    return result;
}

Result<void> AddonController::deleteProfile(qint64 id)
{
    auto result = m_db.deleteProfile(id);
    if (result)
        emit profilesChanged();
    return result;
}

Result<void> AddonController::assign(const QString &name, const QString &folder)
{
    if (m_busy.mutating())
        return std::unexpected(Error::io(tr("Wait for the file operation to finish.")));
    auto result = m_db.assign(name, folder);
    if (result)
        rescan();
    return result;
}

void AddonController::report(const Result<void> &saved)
{
    if (!saved)
        emit status(tr("Could not save the setting: %1").arg(saved.error().message));
}

bool AddonController::rootReady() const
{
    const QFileInfo dir(m_addonsRoot);
    if (!dir.isAbsolute())
        return false;
    if (dir.exists())
        return dir.isDir() && dir.isReadable() && dir.isWritable();
    const auto found = PathDetector::findAddonsRoot(m_addonsRoot);
    return found && *found == QDir::cleanPath(m_addonsRoot);
}

void AddonController::bindSource(const QString &name, const QString &input)
{
    const auto *row = m_installed.findByName(name);
    const auto *provider = m_registry.resolve(input);
    if (!row || !provider || row->installed.path.isEmpty()) {
        emit status(tr("Unrecognized source"));
        return;
    }
    const auto ref = provider->parseRef(input);
    if (!ref) {
        emit status(ref.error().message);
        return;
    }
    InstalledAddon addon;
    addon.name = name;
    addon.path = row->installed.path;
    addon.folderName = QFileInfo(row->installed.path).fileName();
    addon.sourceRef = *ref;
    addon.trackedVersion = row->installed.version();
    if (auto result = m_db.upsert(addon); !result) {
        emit status(result.error().message);
        return;
    }
    rescan();
    checkForUpdates(std::move(addon.name));
}

void AddonController::installChoice(const InstallChoice &choice, const QString &rowName)
{
    if (rootReady() && (rowName.isEmpty() || m_installed.findByName(rowName)))
        m_install->install(choice.ref, m_busy.token(), rowName, choice.preview);
}

void AddonController::reinstall(const QString &name)
{
    const auto *row = m_installed.findByName(name);
    if (row && row->source().isValid() && rootReady())
        m_install->reinstallRow(name, m_busy.token());
}

void AddonController::rescan()
{
    const auto generation = ++m_scanGeneration;
    m_scanning = rootReady();
    if (!m_scanning) {
        m_checksAfterScan.clear();
        m_installed.setRows({});
        if (m_catalog->hasOffers())
            m_catalog->syncInstalled();
        return;
    }
    const auto profile = m_db.profileId();
    m_busy.begin();
    auto scan = QtConcurrent::run([root = m_addonsRoot] { return InstalledScanner::scan(root); });
    scan.then(this, [this, generation, profile](const QList<InstalledAddon> &scanned) {
        const bool current = generation == m_scanGeneration && profile == m_db.profileId();
        if (current) {
            m_scanning = false;
            m_installed.setRows(buildInstalledRows(scanned, m_db.all(), m_installed.rows()));
            if (m_catalog->hasOffers())
                m_catalog->syncInstalled();
            const auto token = m_busy.token();
            for (auto &name : std::exchange(m_checksAfterScan, {})) {
                if (token.stop_requested())
                    break;
                emit manualCheckReady(std::move(name));
            }
        }
        m_busy.end();
        if (current && m_pendingCatalogInstall) {
            auto requestedSource = std::move(*m_pendingCatalogInstall);
            m_pendingCatalogInstall.reset();
            QMetaObject::invokeMethod(this, [this, source = std::move(requestedSource)] mutable {
                if (rootReady() && !m_busy.mutating())
                    m_install->install(source, m_busy.token(), {});
            }, Qt::QueuedConnection);
        }
    });
}

// Install / update / check / remove all delegate to the coordinator, passing the
// shared stop token so the global Cancel still aborts them.
void AddonController::checkOnStartup()
{
    emit updateCheckStarted();
    m_install->checkForUpdates(m_busy.token(), InstallCoordinator::Check::Background);
}

void AddonController::checkForUpdates(std::optional<QString> name)
{
    // Only a full check supersedes the pending startup check.
    if (!name)
        emit updateCheckStarted();
    if (m_scanning) {
        if (!name)
            m_checksAfterScan.clear();
        if (m_checksAfterScan.isEmpty() || (m_checksAfterScan.first() && !m_checksAfterScan.contains(name)))
            m_checksAfterScan.append(std::move(name));
        return;
    }
    emit manualCheckReady(std::move(name));
}
void AddonController::updateAll() { m_install->updateAll(m_busy.token()); }
void AddonController::updateSelected(const QStringList &names) { m_install->updateSelected(names, m_busy.token()); }
void AddonController::installOrUpdateRow(const QString &name)
{
    m_install->installOrUpdateRow(name, m_busy.token());
}
void AddonController::installCatalogRow(int browseRow)
{
    const AddonRow *r = m_catalog->model()->rowAt(browseRow);
    if (!r || r->ambiguous || !r->source().isValid() || !rootReady())
        return;
    const SourceRef source = r->source();
    if (m_scanning) {
        // Keep the click until the initial/asynchronous scan finishes and the
        // target folders are known; never drop it or aim from partial state.
        m_pendingCatalogInstall = source;
        return;
    }
    // A catalog offer installs the whole package. plan() still reuses each
    // present component's actual folder through existingFolders.
    m_install->install(source, m_busy.token(), {});
}
void AddonController::addByUrl(const QString &input)
{
    if (!m_scanning && rootReady())
        m_install->addByUrl(input, m_busy.token());
}
void AddonController::removeAddon(const QString &name) { m_install->removeAddon(name); }

// Browse catalog delegates to its service.
void AddonController::loadCatalog(const QString &query) { m_catalog->loadCatalog(query); }
void AddonController::fetchCatalogDetails(int browseRow)
{
    m_catalog->fetchCatalogDetails(browseRow);
}

// Backup / restore / cloud all delegate to the coordinator, passing the shared
// stop token so the global Cancel still aborts them.
void AddonController::backupAll() { m_backup->backupAll(m_busy.token()); }
void AddonController::backupSelected(const QStringList &names) { m_backup->backupSelected(names, m_busy.token()); }
void AddonController::restoreFromFile(const QString &zip, std::optional<BackupService::Selection> selection)
{
    m_backup->restore(zip, std::move(selection), m_busy.token());
}
void AddonController::fetchRemoteBackups() { m_backup->fetchRemoteBackups(m_busy.token()); }
void AddonController::clearPreview() { m_backup->clearPreview(); }
void AddonController::previewRemote(const QString &name)
{
    m_backup->previewRemote(name, m_busy.token());
}

} // namespace aam

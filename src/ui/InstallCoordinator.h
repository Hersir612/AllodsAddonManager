// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Installer.h"

#include <QCoro/QCoroTask>
#include <QDateTime>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <chrono>
#include <functional>
#include <optional>
#include <stop_token>
#include <vector>

namespace aam {

class ProviderRegistry;
class IHttpClient;
class Database;
class AddonTableModel;
class BusyTracker;
struct RowSource;

// Owns the install / update / check / remove concern, extracted from
// AddonController. It mutates the installed model in place during an operation and
// asks for a full rescan (needsRescan) once the on-disk set changes. Owns the
// Installer; the controller stays a thin facade and keeps owning the model + the
// rescan/provenance logic.
class InstallCoordinator : public QObject {
    Q_OBJECT
public:
    InstallCoordinator(IHttpClient &http, Database &db, ProviderRegistry &registry,
                       AddonTableModel *installed, BusyTracker *busy,
                       std::move_only_function<QString()> addonsRoot, std::move_only_function<TextEncoding()> localeEncoding,
                       QObject *parent = nullptr);

    ~InstallCoordinator() override;
    InstallCoordinator(const InstallCoordinator &) = delete("owns pending operations");
    InstallCoordinator &operator=(const InstallCoordinator &) = delete("owns pending operations");
    InstallCoordinator(InstallCoordinator &&) = delete("owns pending operations");
    InstallCoordinator &operator=(InstallCoordinator &&) = delete("owns pending operations");

    enum class Check { Manual, Background };
    void checkForUpdates(std::stop_token token, Check kind = Check::Manual, std::optional<QString> name = std::nullopt);
    void authorsChanged(const QStringList &authors);
    [[nodiscard]] bool installing() const noexcept { return !m_inFlight.isEmpty(); }
    void updateAll(std::stop_token token);
    void updateSelected(const QStringList &names, std::stop_token token); // checkbox-selected addons only
    void installOrUpdateRow(const QString &name, std::stop_token token);
    void reinstallRow(const QString &name, std::stop_token token); // context-menu Reinstall: replays a failed branch choice
    void install(SourceRef ref, std::stop_token token, QString name = {}, std::optional<ReleaseInfo> preview = {}); // install a catalog row
    void addByUrl(const QString &input, std::stop_token token);
    void removeAddon(const QString &name);

signals:
    void status(const QString &msg);
    void progressStatus(const QString &msg);
    void recoveryRequired(const aam::Error &error);
    void releaseChecked(const RowSource &source, const QDateTime &publishedAt);
    void gitLabInstalled(const InstallOutcome &outcome);
    void needsRescan(); // the on-disk addon set changed

private:
    // One installed addon whose source is to be asked for its latest release.
    struct Target {
        QString name;
        SourceRef ref;
        QString path;
    };
    [[nodiscard]] std::vector<Target> rowsToCheck(const std::optional<QString> &name) const;
    // Write the outcome of one check into the addon's row.
    void applyCheckResult(const Target &item, const Result<ReleaseInfo> &latest, QStringList &warnings);

    QCoro::Task<void> doCheckForUpdates(std::stop_token global, std::stop_source check, Check kind,
                                        std::optional<QString> name);
    QCoro::Task<QStringList> checkTargets(std::vector<Target> items, std::stop_token token,
                                         std::chrono::steady_clock::time_point since);
    QCoro::Task<QStringList> reconcileSources(std::stop_token token);
    enum class Outcome { Updated, Failed, Skipped, Cancelled };
    QCoro::Task<Outcome> doInstall(SourceRef ref, QString rowName, std::stop_token token,
                                QString batchLabel = {}, std::optional<ReleaseInfo> preview = {});
    QCoro::Task<Outcome> runPreparedInstall(InstallRequest request, SourceRef ref, QString rowName,
                                            QString batchLabel, std::optional<ReleaseInfo> preview, std::stop_token token);
    void releaseInstallLocks(const QStringList &keys, const QString &folderKey);
    void noteInstallResult(const QString &rowName, const SourceRef &ref, const std::optional<ReleaseInfo> &preview,
                           Outcome result);
    [[nodiscard]] std::optional<InstallChoice> retryChoiceFor(const QString &name, const SourceRef &rowSource);
    QCoro::Task<void> doUpdate(std::optional<QStringList> names, std::stop_token token);    // Show one progress report in the addon's row (if it has one) and the status bar.
    void showProgress(const QString &rowName, const QString &batchLabel, const InstallProgress &progress);
    // Show why an install stopped: in the row (if any) and the status bar.
    [[nodiscard]] Outcome reportFailure(const QString &rowName, const Error &error);
    QCoro::Task<void> doAddByUrl(QString input, std::stop_token token);
    // The status-bar wording of one progress report, in the UI language.
    [[nodiscard]] static QString progressText(const InstallProgress &progress);

    ProviderRegistry &m_registry;
    AddonTableModel *m_installed;
    BusyTracker *m_busy;
    std::move_only_function<QString()> m_addonsRoot;
    std::move_only_function<TextEncoding()> m_localeEncoding;
    Installer m_installer;
    std::stop_source m_lifetime;
    std::stop_source m_checkStop; // supersede checks without cancelling an install
    QSet<QString> m_inFlight; // addons with an install running (row name, or source id)
    // A failed branch install remembers the exact choice so the row's retry
    // replays it instead of falling back to the old tracked release.
    struct RetryRecord {
        InstallChoice choice;
        QString rowName;
        SourceRef rowSource;
    };
    QMap<QString, RetryRecord> m_pendingRetry; // installed row name → remembered choice
    // Parallel installs may not write the same destination: the case-folded
    // folder each running install lands in, and how many run with their
    // destination not yet known (catalog rows, URL adds).
    QSet<QString> m_busyFolders;
    int m_unknownTargetInstalls = 0;
};

} // namespace aam

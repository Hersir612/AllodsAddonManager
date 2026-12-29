// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/OperationManager.h"

#include "application/InstallService.h"
#include "application/UpdateService.h"

#include <QCoro/QCoroTask>
#include <QDateTime>
#include <QList>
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

// Owns the install / update / check / remove concern, extracted from
// AddonController. It mutates the installed model in place during an operation and
// asks for a full rescan (needsRescan) once the on-disk set changes. Owns the
// Installer; the controller stays a thin facade and keeps owning the model + the
// rescan/provenance logic.
class InstallCoordinator : public QObject {
    Q_OBJECT
public:
    InstallCoordinator(IHttpClient &http, Database &db, ProviderRegistry &registry,
                       AddonTableModel *installed, OperationManager *busy,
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
    [[nodiscard]] bool installing() const noexcept { return m_busy->mutating(); }
    void resetProfile();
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
    void releaseChecked(const CatalogOffer &source, const QDateTime &publishedAt);
    void gitLabInstalled(const InstallOutcome &outcome);
    void needsRescan(); // the on-disk addon set changed

private:
    using Target = UpdateService::Target;
    [[nodiscard]] std::vector<Target> rowsToCheck(const std::optional<QString> &name) const;
    // Write the outcome of one check into the addon's row.
    void applyCheckResult(const Target &item, const Result<ReleaseInfo> &latest, QStringList &warnings);

    QCoro::Task<void> runChecks(std::stop_source check);
    QCoro::Task<void> doCheckForUpdates(std::stop_token global, std::stop_source check, Check kind,
                                        std::optional<QString> name);
    QCoro::Task<QStringList> reconcileSources(std::stop_token token);
    using Outcome = InstallService::Outcome;
    enum class Scope { Single, Batch };
    struct Reviewed {
        ReleaseInfo release;
        AlloderApproval approval;
    };
    using Reviews = QMap<QString, Result<Reviewed>>;
    [[nodiscard]] QCoro::Task<Reviews> reviewAlloder(QList<SourceRef> refs, std::stop_token token);
    [[nodiscard]] QCoro::Task<Result<AlloderApproval>> approveAlloder(QList<AlloderNotice> notices,
                                                                     std::stop_token token);
    [[nodiscard]] std::optional<QCoro::Task<Outcome>> startUpdate(const Target &target, const Reviews &reviews,
                                                                  const std::stop_token &token, const QString &label);
    void reportDownloadError(Error &error, SourceType type);
    [[nodiscard]] Installer::ProgressFn trackDownload(const QString &rowName, const QString &batchLabel);
    void recordAlloderInstall(const InstallOutcome &outcome, const ReleaseInfo &release);
    QCoro::Task<Outcome> doInstall(SourceRef ref, QString rowName, std::stop_token token, Scope scope = Scope::Single,
                                   QString batchLabel = {}, std::optional<ReleaseInfo> preview = {},
                                   std::optional<AlloderApproval> approval = {});
    [[nodiscard]] bool canUpdate(const Target &target) const;
    void reportInstalled(const InstallOutcome &outcome, const std::optional<ReleaseInfo> &preview, const QString &batchLabel, Scope scope);
    [[nodiscard]] std::vector<Target> updateTargets(const std::optional<QStringList> &names) const;
    QCoro::Task<void> doUpdate(std::optional<QStringList> names, std::stop_token token);
    // Show one progress report in the addon's row (if it has one) and the status bar.
    void showProgress(const QString &rowName, const QString &batchLabel, const InstallProgress &progress);
    // Show why an install stopped: in the row (if any) and the status bar.
    [[nodiscard]] Outcome reportFailure(const QString &rowName, const Error &error, Scope scope);
    QCoro::Task<void> doAddByUrl(QString input, std::stop_token token);
    // The status-bar wording of one progress report, in the UI language.
    [[nodiscard]] static QString progressText(const InstallProgress &progress);

    IHttpClient &m_http;
    Database &m_db;
    ProviderRegistry &m_registry;
    AddonTableModel *m_installed;
    OperationManager *m_busy;
    std::move_only_function<QString()> m_addonsRoot;
    std::move_only_function<TextEncoding()> m_localeEncoding;
    Installer m_installer;
    std::stop_source m_lifetime;
    struct CheckRequest {
        std::stop_token token;
        Check kind = Check::Manual;
        std::optional<QString> name;
    };
    QList<CheckRequest> m_checks;
    QSet<QString> m_alloderInstalledDuringCheck;
    std::stop_source m_checkStop; // supersede checks without cancelling an install
    InstallService::RetryChoices m_retries;
    InstallService::AlloderDownloads m_downloads;
};

} // namespace aam

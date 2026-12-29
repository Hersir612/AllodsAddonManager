// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/AlloderTerms.h"
#include "application/OperationManager.h"
#include "application/UpdateService.h"
#include "core/Installer.h"

#include <chrono>

namespace aam {
class ISourceProvider;

namespace InstallService {
// Rate limits are enforced at the service. Pause retries locally after a 429.
class AlloderDownloads {
public:
    using Clock = std::chrono::steady_clock;
    [[nodiscard]] bool available(Clock::time_point now = Clock::now()) const;
    void throttle(Clock::time_point now = Clock::now());

private:
    static constexpr auto kWindow = std::chrono::minutes(1);
    std::optional<Clock::time_point> m_resume;
};

// Catalog names may be localized or use different word separators. An explicit
// row selection, in contrast, must still exist under the original identity.
[[nodiscard]] Result<std::optional<QString>> catalogTarget(const QList<InstalledAddon> &inventory, const SourceRef &source,
                                                           const QString &title);
[[nodiscard]] Result<void> plan(InstallRequest &request, const QList<InstalledAddon> &inventory,
                                 const std::optional<QString> &selected = std::nullopt);

// Hold the source, row and folder across release lookup and deployment. An
// unknown destination (for instance a new bundle) requires exclusive access.
class Reservation {
public:
    Reservation(OperationManager &manager, const InstallRequest &request);
    ~Reservation();
    Reservation(const Reservation &) = delete("owns an operation reservation");
    Reservation &operator=(const Reservation &) = delete("owns an operation reservation");
    Reservation(Reservation &&) = delete("owns an operation reservation");
    Reservation &operator=(Reservation &&) = delete("owns an operation reservation");
    [[nodiscard]] bool acquired() const { return !m_manager.isNull(); }

private:
    QPointer<OperationManager> m_manager;
    QStringList m_keys;
    QString m_folder;
};

struct Events {
    std::move_only_function<void(const ReleaseInfo &)> resolved;
    Installer::ProgressFn progress;
    std::optional<AlloderApproval> alloder = std::nullopt;
};

enum class Stage { Fetch, Install };
struct Failure {
    Stage stage = Stage::Fetch;
    Error error;
};
using ResultOfInstall = std::expected<InstallOutcome, Failure>;

// Both frontends pass the same planned request. An explicit preview is pinned
// to the exact release the user confirmed, including its deployment revisions.
[[nodiscard]] QCoro::Task<ResultOfInstall> execute(Installer installer, ISourceProvider *provider,
                                                  InstallRequest request, std::optional<ReleaseInfo> preview,
                                                  Events events, std::stop_token token = {});

enum class Outcome { Updated, Failed, Skipped, Cancelled };
class RetryChoices {
public:
    [[nodiscard]] std::optional<InstallChoice> lookup(const UpdateService::Target &row);
    void record(const UpdateService::Target &row, const SourceRef &ref,
                const std::optional<ReleaseInfo> &preview, Outcome outcome);
    void forget(const QString &name) { m_choices.remove(name); }
    void clear() { m_choices.clear(); }

private:
    struct Record {
        InstallChoice choice;
        SourceRef source;
        QString path;
    };
    QMap<QString, Record> m_choices;
};

struct BatchResult {
    qsizetype updated = 0;
    qsizetype skipped = 0;
    qsizetype failed = 0;
    qsizetype cancelled = 0;

    [[nodiscard]] bool needsRescan() const { return updated > 0 || cancelled > 0; }
};

// Revalidate each snapshot against the live inventory just before starting it.
// A missing task means the row has changed or no longer needs the update.
using StartUpdate = std::move_only_function<std::optional<QCoro::Task<Outcome>>(
    const UpdateService::Target &, qsizetype position, qsizetype total)>;
[[nodiscard]] QCoro::Task<BatchResult> updateBatch(std::vector<UpdateService::Target> targets,
                                                   std::optional<QStringList> selected,
                                                   std::stop_token token, StartUpdate start);
} // namespace InstallService
} // namespace aam

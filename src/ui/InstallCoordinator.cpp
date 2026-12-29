// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/InstallCoordinator.h"
#include "core/HttpStatus.h"

#include "application/InstallService.h"
#include "core/Http.h"
#include "core/ISourceProvider.h"
#include "providers/GitHubProvider.h"
#include "providers/AlloderProvider.h"
#include "ui/AlloderDialog.h"
#include <QApplication>
#include "providers/ProviderRegistry.h"
#include "ui/AddonTableModel.h"
#include "application/OperationManager.h"

#include <QFileInfo>
#include <QPointer>
#include <QScopeGuard>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

namespace aam {

InstallCoordinator::InstallCoordinator(IHttpClient &http, Database &db, ProviderRegistry &registry,
                                       AddonTableModel *installed, OperationManager *busy,
                                       std::move_only_function<QString()> addonsRoot,
                                       std::move_only_function<TextEncoding()> localeEncoding, QObject *parent)
    : QObject(parent), m_http(http), m_db(db), m_registry(registry), m_installed(installed), m_busy(busy),
      m_addonsRoot(std::move(addonsRoot)), m_localeEncoding(std::move(localeEncoding)), m_installer(http, db)
{
}

InstallCoordinator::~InstallCoordinator()
{
    m_checkStop.request_stop();
    m_lifetime.request_stop();
}

QString InstallCoordinator::progressText(const InstallProgress &progress)
{
    switch (progress.phase) {
    case InstallPhase::Downloading:
        return tr("Downloading %1").arg(progress.subject);
    case InstallPhase::Extracting:
        return tr("Extracting");
    case InstallPhase::Finalizing:
        return tr("Finalizing %1").arg(progress.subject);
    }
    return {};
}

void InstallCoordinator::checkForUpdates(std::stop_token token, Check kind, std::optional<QString> name)
{
    if (token.stop_requested())
        return;
    if (name && !m_checks.isEmpty() && !m_checkStop.stop_requested()) {
        const auto covered = [&](const CheckRequest &request) {
            return request.token == token && (request.name == name || (!request.name && request.kind == Check::Manual));
        };
        if (!std::ranges::any_of(m_checks, covered))
            m_checks.append({.token = std::move(token), .kind = kind, .name = std::move(name)});
        return;
    }
    m_checkStop.request_stop();
    m_checkStop = std::stop_source();
    m_checks = {{.token = std::move(token), .kind = kind, .name = std::move(name)}};
    QCoro::connect(runChecks(m_checkStop), this, [] {});
}

QCoro::Task<void> InstallCoordinator::runChecks(std::stop_source check)
{
    const QPointer<InstallCoordinator> self(this);
    const BusyScope guard(m_busy);
    // Keep the busy interval continuous, including between queued row checks.
    // A replacing full check owns its own queue and cancellation source.
    while (self && m_checkStop == check && !check.stop_requested() && !m_checks.isEmpty()) {
        const auto request = m_checks.constFirst();
        if (!request.token.stop_requested())
            co_await doCheckForUpdates(request.token, check, request.kind, request.name);
        if (!self || m_checkStop != check)
            co_return;
        m_checks.removeFirst();
    }
    if (self && m_checkStop == check)
        m_checks.clear();
}

void InstallCoordinator::updateAll(std::stop_token token)
{
    QCoro::connect(doUpdate(std::nullopt, std::move(token)), this, [] {});
}

void InstallCoordinator::updateSelected(const QStringList &names, std::stop_token token)
{
    if (names.isEmpty()) {
        emit status(tr("No addons selected"));
        return;
    }
    QCoro::connect(doUpdate(names, std::move(token)), this, [] {});
}

void InstallCoordinator::installOrUpdateRow(const QString &name, std::stop_token token)
{
    const auto *r = m_installed->findByName(name);
    if (!r)
        return;
    if (r->operation.phase == RowPhase::CheckError) {
        checkForUpdates(std::move(token), Check::Manual, name);
        return;
    }
    if (!r->source().isValid()) {
        emit status(tr("%1 has no known source — add it by URL").arg(name));
        return;
    }
    reinstallRow(name, std::move(token));
}

void InstallCoordinator::reinstallRow(const QString &name, std::stop_token token)
{
    const auto *r = m_installed->findByName(name);
    if (!r)
        return;
    const auto retry = m_retries.lookup({.name = name, .ref = r->source(), .path = r->installed.path});
    if (retry)
        QCoro::connect(doInstall(retry->ref, name, std::move(token), Scope::Single, {}, retry->preview), this, [](Outcome) {});
    else
        QCoro::connect(doInstall(r->source(), name, std::move(token)), this, [](Outcome) {});
}

void InstallCoordinator::install(SourceRef ref, std::stop_token token, QString name, std::optional<ReleaseInfo> preview)
{
    if (preview && !name.isEmpty())
        // A new explicit choice (from the branch dialog) replaces a
        // remembered retry; cancelling it must not resurrect the old one.
        m_retries.forget(name);
    QCoro::connect(doInstall(std::move(ref), std::move(name), std::move(token), Scope::Single, {}, std::move(preview)), this, [](Outcome) {});
}

void InstallCoordinator::addByUrl(const QString &input, std::stop_token token)
{
    QCoro::connect(doAddByUrl(input, std::move(token)), this, [] {});
}

void InstallCoordinator::removeAddon(const QString &name)
{
    const AddonRow *row = m_installed->findByName(name);
    if (!row || installing())
        return;
    // The row is keyed by the manifest name; the folder on disk may be called
    // something else (a hand-installed "Foo-main"), so delete what the scan found.
    std::optional<FolderName> folder;
    if (!row->installed.path.isEmpty()) {
        folder = FolderName::parse(QFileInfo(row->installed.path).fileName());
        if (!folder) {
            emit status(tr("Cannot remove %1: unexpected folder name").arg(name));
            return;
        }
    }
    const QStringList keys{QStringLiteral("remove")};
    if (!m_busy->acquire(keys))
        return;
    const auto unlock = qScopeGuard([manager = QPointer(m_busy), keys] {
        if (manager)
            manager->release(keys);
    });
    const auto root = m_addonsRoot();
    const BusyScope guard(m_busy);
    const auto e = m_installer.uninstall(name, folder, root);
    emit status(e ? tr("Removed %1").arg(name) : e.error().message);
    if (!e && e.error().kind == Error::Kind::RecoveryRequired)
        emit recoveryRequired(e.error());
    emit needsRescan();
}

namespace {
void restoreCheckPhase(AddonRow &row)
{
    if (row.update.latestVersion.isEmpty())
        row.operation.phase = RowPhase::Idle;
    else
        row.operation.phase = row.update.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
}

void clearCheckingRows(AddonTableModel &model)
{
    auto rows = model.rows();
    bool changed = false;
    for (auto &row : rows) {
        if (row.operation.checking) {
            row.operation.checking = false;
            changed = true;
        }
    }
    if (changed)
        model.setRows(std::move(rows));
}

void retainSources(AddonRow &row, const QStringList &authors)
{
    const bool same = row.sources.retainAuthors(row.installed, authors);
    if (!same) {
        row.selection.sourceChosen = false;
        const auto *active = row.sources.active();
        row.update.latestVersion = active ? active->version : QString();
        row.update.hasUpdate = row.updateAvailable();
        row.operation.message.clear();
    }
    row.operation.checking = false;
    if (!same && !row.missing)
        restoreCheckPhase(row);
}

void addMatches(AddonRow &row, const std::vector<AddonInfo> &matches, const std::vector<AddonInfo> &alternatives)
{
    // Keep the database binding or explicit picker choice. Never make
    // the first of several equally likely repositories an update target.
    if (!row.installed.managed && !row.selection.sourceChosen) {
        row.sources = {};
        row.update.latestVersion.clear();
        row.update.hasUpdate = false;
        row.operation.phase = RowPhase::Idle;
        row.operation.message.clear();
    }
    row.sources.addMatches(matches, alternatives);
}

[[nodiscard]] QString checkMessage(const QStringList &warnings, const QString &fallback)
{
    return warnings.isEmpty() ? fallback : warnings.join(QStringLiteral(" · "));
}
} // namespace

void InstallCoordinator::authorsChanged(const QStringList &authors)
{
    m_checkStop.request_stop();
    auto rows = m_installed->rows();
    for (auto &row : rows)
        retainSources(row, authors);
    m_installed->setRows(std::move(rows));
}

QCoro::Task<QStringList> InstallCoordinator::reconcileSources(std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    QList<InstalledAddon> pending;
    for (const auto &row : m_installed->rows()) {
        if (!row.missing && !row.ambiguous)
            pending.append(row.installed);
    }
    const auto apply = [self](const InstalledAddon &item, const auto &matches, const auto &alternatives) {
        if (self) {
            self->m_installed->updateRow(item.name, [&](AddonRow &row) {
                if (row.installed.sourceRef.type == SourceType::Alloder
                    && self->m_alloderInstalledDuringCheck.contains(row.installed.sourceRef.addonId))
                    return;
                if (!row.missing && row.installed.path == item.path)
                    addMatches(row, matches, alternatives);
            });
        }
    };
    co_return co_await UpdateService::discover(&m_registry, std::move(pending), token, apply);
}

void InstallCoordinator::applyCheckResult(const Target &item, const Result<ReleaseInfo> &latest, QStringList &warnings)
{
    const auto *current = m_installed->findByName(item.name);
    if (!current || current->installed.path != item.path || current->missing)
        return;
    // A replacement may have the same ID, version and path. An older response
    // must not supersede the installed file, even via another row of the bundle.
    if (item.ref.type == SourceType::Alloder && m_alloderInstalledDuringCheck.contains(item.ref.addonId)) {
        m_installed->updateRow(item.name, [](AddonRow &row) { row.operation.checking = false; });
        return;
    }
    if (!latest) {
        warnings << item.name + QStringLiteral(" · ") + latest.error().message;
        m_installed->updateRow(item.name, [&item, &latest](AddonRow &r) {
            if (r.source() != item.ref)
                return;
            r.operation.checking = false;
            r.operation.phase = RowPhase::CheckError;
            r.update.hasUpdate = false;
            r.operation.message = latest.error().message;
        });
        return;
    }
    const auto checked = UpdateService::checkedOffer(item.ref, *latest);
    const QPointer<InstallCoordinator> self(this);
    m_installed->updateRow(item.name, [&checked](AddonRow &r) {
        // Remembered for the source that was asked. The user may have switched
        // the picker while the request was out: the answer is then about another
        // source than the one now in use, and says nothing about this row's state.
        if (!r.sources.contains(checked.ref))
            return;
        r.sources.add(checked);
        if (r.source() != checked.ref)
            return;
        r.operation.checking = false;
        r.operation.message.clear();
        r.update.latestVersion = checked.version;
        r.update.hasUpdate = r.updateAvailable();
        r.operation.phase = r.update.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
    });
    if (self)
        emit releaseChecked(checked, latest->publishedAt);
}

std::vector<InstallCoordinator::Target> InstallCoordinator::rowsToCheck(const std::optional<QString> &name) const
{
    std::vector<Target> items;
    for (const AddonRow &r : m_installed->rows()) {
        if (!r.ambiguous && r.source().isValid() && !r.missing && (!name || *name == r.installed.name))
            items.push_back({
                .name = r.installed.name,
                .ref = r.source(),
                .path = r.installed.path,
            });
    }
    return items;
}

QCoro::Task<void> InstallCoordinator::doCheckForUpdates(std::stop_token global, std::stop_source check, Check kind,
                                                         std::optional<QString> name)
{
    const auto since = kind == Check::Manual ? std::optional(std::chrono::steady_clock::now()) : std::nullopt;
    const QPointer<InstallCoordinator> self(this);
    std::stop_source active;
    const auto cancel = [&active] { active.request_stop(); };
    const std::stop_callback forwardCancel(global, cancel);
    const std::stop_callback superseded(check.get_token(), cancel);
    const auto token = active.get_token();
    // A replacement check inherits any Checking rows from its predecessor.
    // Cancel can arrive during source discovery, before we see those rows.
    const auto onCancel = qScopeGuard([self, global, check] {
        if (self && global.stop_requested() && self->m_checkStop == check) {
            clearCheckingRows(*self->m_installed);
            if (self)
                emit self->status(tr("Cancelled"));
        }
    });
    QStringList warnings;
    m_alloderInstalledDuringCheck.clear();
    if (!name)
        warnings = co_await reconcileSources(token);
    else
        clearCheckingRows(*m_installed);
    if (!self || token.stop_requested())
        co_return;

    auto items = rowsToCheck(name);
    if (items.empty()) {
        emit status(checkMessage(warnings, tr("Nothing to check")));
        co_return;
    }

    for (const auto &it : items)
        m_installed->updateRow(it.name, [](AddonRow &r) { r.operation.checking = true; });

    const auto checked = [self, &warnings](const Target &item, const Result<ReleaseInfo> &latest) {
        if (self)
            self->applyCheckResult(item, latest, warnings);
    };
    co_await UpdateService::check(&m_registry, std::move(items), token, since, checked);
    if (self && !token.stop_requested()) {
        warnings.removeDuplicates();
        emit status(checkMessage(warnings, tr("Update check complete")));
    }
}

void InstallCoordinator::showProgress(const QString &rowName, const QString &batchLabel,
                                      const InstallProgress &progress)
{
    const QString text = progressText(progress);
    // No such row (an install from Browse or by URL) is simply nothing to update.
    m_installed->updateRow(rowName, [&progress, &text](AddonRow &r) {
        r.operation.phase = progress.phase == InstallPhase::Downloading ? RowPhase::Downloading : RowPhase::Installing;
        r.operation.message = text;
        r.operation.percent = progress.percent;
    });
    emit progressStatus(batchLabel + (progress.percent ? QStringLiteral("%1 %2%").arg(text).arg(*progress.percent) : text));
}

InstallCoordinator::Outcome InstallCoordinator::reportFailure(const QString &rowName, const Error &error, Scope scope)
{
    if (error.kind == Error::Kind::Cancelled) {
        if (scope == Scope::Single && !rowName.isEmpty())
            emit needsRescan(); // reset the row to its on-disk state
        emit status(tr("Cancelled"));
        return Outcome::Cancelled;
    }
    m_installed->updateRow(rowName, [&error](AddonRow &r) {
        r.operation.phase = RowPhase::Error;
        r.operation.message = error.message;
    });
    emit status(error.message);
    if (error.kind == Error::Kind::RecoveryRequired)
        emit recoveryRequired(error);
    return Outcome::Failed;
}

namespace {
Error downloadLimit()
{
    return Error::rateLimited(InstallCoordinator::tr("Alloder.ru download limit reached. Try again later."));
}

Error missingCard(const Result<ReleaseInfo> &release)
{
    return release ? Error::parse(InstallCoordinator::tr("Missing Alloder.ru metadata.")) : release.error();
}

QCoro::Task<InstallService::Outcome> completed(InstallService::Outcome outcome)
{
    co_return outcome;
}
} // namespace

QCoro::Task<InstallCoordinator::Reviews> InstallCoordinator::reviewAlloder(QList<SourceRef> refs, std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    Reviews reviews;
    QMap<QString, ReleaseInfo> releases;
    QList<AlloderNotice> notices;
    std::optional<Error> blocked;
    if (!m_downloads.available())
        blocked = downloadLimit();
    for (const auto &ref : std::as_const(refs)) {
        if (token.stop_requested())
            co_return Reviews{};
        if (releases.contains(ref.addonId) || reviews.contains(ref.addonId))
            continue;
        if (blocked) {
            reviews.insert(ref.addonId, std::unexpected(*blocked));
            continue;
        }
        auto release = co_await m_registry.alloder().fetchLatest(ref, token);
        if (!self || token.stop_requested())
            co_return Reviews{};
        if (!release || !release->alloder) {
            auto error = missingCard(release);
            if (error.kind == Error::Kind::RateLimited) {
                error.message = tr("Alloder.ru request limit reached. Try again later.");
                blocked = error;
            }
            reviews.insert(ref.addonId, std::unexpected(std::move(error)));
            continue;
        }
        notices << *release->alloder;
        releases.insert(ref.addonId, *release);
    }
    if (releases.isEmpty())
        co_return reviews;
    const auto approval = co_await approveAlloder(std::move(notices), token);
    if (!self || token.stop_requested())
        co_return Reviews{};
    for (auto [id, release] : releases.asKeyValueRange()) {
        if (approval)
            reviews.insert(id, Reviewed{.release = std::move(release), .approval = *approval});
        else
            reviews.insert(id, std::unexpected(approval.error()));
    }
    co_return reviews;
}

QCoro::Task<Result<AlloderApproval>> InstallCoordinator::approveAlloder(QList<AlloderNotice> notices,
                                                                       std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    auto terms = co_await AlloderTerms::fetch(&m_http, token);
    if (!self || token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!terms)
        co_return std::unexpected(
            Error::network(tr("Cannot load the current Alloder.ru agreement. Download cancelled.")));
    const auto accepted = terms->accepted(m_db);
    if (!accepted)
        co_return std::unexpected(accepted.error());
    AlloderDialog review(*terms, notices, *accepted);
    if (review.exec() != QDialog::Accepted || !self || token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!*accepted) {
        if (auto saved = terms->accept(m_db); !saved)
            co_return std::unexpected(saved.error());
    }
    co_return AlloderApproval::check(m_db, *terms);
}

void InstallCoordinator::reportDownloadError(Error &error, SourceType type)
{
    if (type != SourceType::Alloder)
        return;
    if (error.kind == Error::Kind::Auth) {
        error.message = error.httpStatus
            ? tr("The Alloder download was refused (HTTP %1). Installed files were preserved.").arg(*error.httpStatus)
            : tr("Alloder.ru user agreement is no longer accepted. Confirm it again before downloading.");
    } else if (error.httpStatus == httpStatus::kConflict) {
        error.message = tr("The Alloder file changed. Review the current release and try again.");
    } else if (error.httpStatus == httpStatus::kTooManyRequests) {
        m_downloads.throttle();
        error.message = tr("The Alloder download was refused (HTTP 429). Try again in a minute.");
    }
}

QCoro::Task<InstallCoordinator::Outcome>
InstallCoordinator::doInstall(SourceRef ref, QString rowName, std::stop_token token, Scope scope, QString batchLabel,
                              std::optional<ReleaseInfo> preview, std::optional<AlloderApproval> approval)
{
    auto *p = m_registry.forType(ref.type);
    if (!p) {
        emit status(tr("No provider for this source"));
        co_return Outcome::Failed;
    }
    InstallRequest request;
    request.addonsRoot = m_addonsRoot();
    request.localeEncoding = m_localeEncoding();
    request.ref = ref;
    const auto selected = rowName.isEmpty() ? std::nullopt : std::optional<QString>(rowName);
    if (const auto planned = InstallService::plan(request, m_installed->inventory(), selected); !planned) {
        emit status(planned.error().message);
        co_return Outcome::Failed;
    }
    // Release the reservation before busyChanged(false) enables profile switching.
    std::optional<BusyScope> guard;
    const InstallService::Reservation reservation(*m_busy, request);
    if (!reservation.acquired()) {
        const auto label = rowName.isEmpty() ? ref.displayId() : rowName;
        emit status(tr("%1 was skipped: another install is still running").arg(label));
        co_return Outcome::Skipped;
    }

    const QPointer<InstallCoordinator> self(this);
    const auto *current = m_installed->findByName(rowName);
    const Target original{.name = rowName, .ref = current ? current->source() : ref,
                          .path = current ? current->installed.path : QString(),};
    guard.emplace(m_busy);
    if (!self)
        co_return Outcome::Cancelled;
    const std::stop_source stop;
    const auto cancel = [stop] { stop.request_stop(); };
    const std::stop_callback onDestroy(m_lifetime.get_token(), cancel);
    const std::stop_callback onCancel(token, cancel);
    m_installed->updateRow(rowName, [](AddonRow &r) {
        r.operation.checking = false;
        r.operation.phase = RowPhase::Downloading;
        r.operation.percent = 0;
    });

    if (!self)
        co_return Outcome::Cancelled;
    if (ref.type == SourceType::Alloder && !approval) {
        QList<SourceRef> refs{ref};
        const auto reviews = co_await reviewAlloder(std::move(refs), stop.get_token());
        if (!self)
            co_return Outcome::Cancelled;
        const auto reviewed = reviews.value(ref.addonId, std::unexpected(Error::cancelled()));
        if (!reviewed)
            co_return reportFailure(rowName, reviewed.error(), scope);
        preview = reviewed->release;
        approval = reviewed->approval;
    }
    // Other operations can start while a card or confirmation dialog is open.
    // The pinned preview reaches the first download report without suspending.
    const bool alloder = ref.type == SourceType::Alloder;
    if (alloder && !m_downloads.available())
        co_return reportFailure(rowName, downloadLimit(), scope);
    InstallService::Events events;
    events.alloder = std::move(approval);
    events.progress = trackDownload(rowName, batchLabel);
    const auto outcome = co_await InstallService::execute(m_installer, p, std::move(request), preview,
                                                         std::move(events), stop.get_token());
    if (!self)
        co_return Outcome::Cancelled;
    if (!outcome) {
        auto error = outcome.error().error;
        reportDownloadError(error, ref.type);
        const auto result = reportFailure(rowName, error, scope);
        if (self)
            m_retries.record(original, ref, preview, result);
        co_return result;
    }

    m_retries.record(original, ref, preview, Outcome::Updated);
    reportInstalled(*outcome, preview, batchLabel, scope);
    co_return Outcome::Updated;
}

Installer::ProgressFn InstallCoordinator::trackDownload(const QString &rowName, const QString &batchLabel)
{
    return [self = QPointer(this), rowName, batchLabel](const InstallProgress &progress) {
        if (self)
            self->showProgress(rowName, batchLabel, progress);
    };
}

void InstallCoordinator::recordAlloderInstall(const InstallOutcome &outcome, const ReleaseInfo &release)
{
    if (outcome.installed.empty())
        return;
    const auto checked = UpdateService::checkedOffer(outcome.installed.front().sourceRef, release);
    if (!m_checks.isEmpty())
        m_alloderInstalledDuringCheck.insert(checked.ref.addonId);
    const QPointer<InstallCoordinator> self(this);
    for (const auto &addon : outcome.installed) {
        m_retries.forget(addon.name);
        m_installed->updateRow(addon.name, [&addon, &checked](AddonRow &row) {
            row.installed = addon;
            row.sources.add(checked);
            row.sources.activate(addon.sourceRef);
            row.selection.sourceChosen = false;
            row.update.latestVersion = checked.version;
            row.update.hasUpdate = false;
            row.operation = {};
            row.operation.phase = RowPhase::UpToDate;
        });
        if (!self)
            return;
    }
    emit releaseChecked(checked, release.publishedAt);
}

void InstallCoordinator::reportInstalled(const InstallOutcome &outcome, const std::optional<ReleaseInfo> &preview, const QString &batchLabel,
                                         Scope scope)
{
    const QPointer<InstallCoordinator> self(this);
    if (preview && preview->alloder)
        recordAlloderInstall(outcome, *preview);
    if (!self)
        return;
    QStringList installed;
    for (const auto &a : outcome.installed)
        installed << a.name + QLatin1Char(' ') + a.trackedVersion;
    emit status(batchLabel + tr("Installed %1").arg(installed.join(QStringLiteral(", "))));
    if (!self)
        return;
    if (!outcome.installed.empty() && outcome.installed.front().sourceRef.type == SourceType::GitLab)
        emit gitLabInstalled(outcome);
    if (!self)
        return;
    if (scope == Scope::Single) {
        emit needsRescan();
    } else {
        for (const auto &addon : outcome.installed) {
            m_installed->updateRow(addon.name, [&addon](AddonRow &row) {
                row.installed = addon;
                row.selection.selected = false;
                row.update.hasUpdate = false;
                row.operation.phase = RowPhase::UpToDate;
                row.operation.percent.reset();
                row.operation.message.clear();
            });
        }
    }
}

void InstallCoordinator::resetProfile()
{
    m_checkStop.request_stop();
    m_retries.clear();
}

bool InstallCoordinator::canUpdate(const Target &target) const
{
    const auto *row = m_installed->findByName(target.name);
    return row != nullptr && !row->missing && row->installed.path == target.path && row->update.hasUpdate &&
           row->source() == target.ref;
}

std::vector<InstallCoordinator::Target> InstallCoordinator::updateTargets(const std::optional<QStringList> &names) const
{
    std::vector<Target> targets;
    for (const auto &row : m_installed->rows()) {
        if (names && !names->contains(row.installed.name))
            continue;
        if (!row.ambiguous && row.update.hasUpdate && !row.missing && row.source().isValid())
            targets.push_back({
                .name = row.installed.name,
                .ref = row.source(),
                .path = row.installed.path,
            });
    }
    return targets;
}

std::optional<QCoro::Task<InstallCoordinator::Outcome>> InstallCoordinator::startUpdate(
    const Target &target, const Reviews &reviews, const std::stop_token &token, const QString &label)
{
    if (!canUpdate(target))
        return std::nullopt;
    if (target.ref.type != SourceType::Alloder)
        return doInstall(target.ref, target.name, token, Scope::Batch, label);
    const auto reviewed = reviews.constFind(target.ref.addonId);
    if (reviewed == reviews.cend())
        return std::nullopt;
    if (!*reviewed) {
        if (reviewed->error().kind == Error::Kind::Cancelled)
            return std::nullopt;
        return completed(reportFailure(target.name, reviewed->error(), Scope::Batch));
    }
    return doInstall(target.ref, target.name, token, Scope::Batch, label, (*reviewed)->release, (*reviewed)->approval);
}

QCoro::Task<void> InstallCoordinator::doUpdate(std::optional<QStringList> names, std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    auto targets = updateTargets(names);
    const BusyScope guard(m_busy);
    QList<SourceRef> refs;
    for (const auto &target : targets)
        if (target.ref.type == SourceType::Alloder)
            refs << target.ref;
    Reviews reviews;
    if (!refs.isEmpty()) {
        reviews = co_await reviewAlloder(std::move(refs), token);
        if (!self || token.stop_requested())
            co_return;
        if (std::ranges::any_of(reviews, [](const auto &review) {
                return !review && review.error().kind == Error::Kind::Cancelled;
            }))
            emit status(tr("Alloder.ru updates skipped."));
    }
    if (!self)
        co_return;
    const auto start = [self, token, reviews](const Target &target, qsizetype position,
                                              qsizetype total) -> std::optional<QCoro::Task<Outcome>> {
        if (!self)
            return std::nullopt;
        return self->startUpdate(target, reviews, token, tr("[%1/%2] ").arg(position).arg(total));
    };
    const auto result = co_await InstallService::updateBatch(std::move(targets), std::move(names), token, start);
    if (!self)
        co_return;
    if (result.needsRescan())
        emit needsRescan();
    emit status(tr("Updated %1 · skipped %2 · failed %3 · cancelled %4")
                    .arg(result.updated).arg(result.skipped).arg(result.failed).arg(result.cancelled));
}

QCoro::Task<void> InstallCoordinator::doAddByUrl(QString input, std::stop_token token)
{
    const ISourceProvider *p = m_registry.resolve(input);
    if (!p) {
        emit status(tr("Unrecognized source: %1").arg(input));
        co_return;
    }
    const auto refE = p->parseRef(input);
    if (!refE) {
        emit status(refE.error().message);
        co_return;
    }
    co_await doInstall(*refE, QString(), token);
}

} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/InstallCoordinator.h"

#include "application/InstallService.h"
#include "core/Http.h"
#include "core/ISourceProvider.h"
#include "providers/GitHubProvider.h"
#include "providers/ProviderRegistry.h"
#include "ui/AddonTableModel.h"
#include "application/OperationManager.h"

#include <QFileInfo>
#include <QPointer>
#include <QScopeGuard>

#include <optional>
#include <utility>
#include <vector>

namespace aam {

InstallCoordinator::InstallCoordinator(IHttpClient &http, Database &db, ProviderRegistry &registry,
                                       AddonTableModel *installed, OperationManager *busy,
                                       std::move_only_function<QString()> addonsRoot,
                                       std::move_only_function<TextEncoding()> localeEncoding, QObject *parent)
    : QObject(parent)
    , m_registry(registry)
    , m_installed(installed)
    , m_busy(busy)
    , m_addonsRoot(std::move(addonsRoot))
    , m_localeEncoding(std::move(localeEncoding))
    , m_installer(http, db)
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
    m_checkStop.request_stop();
    m_checkStop = std::stop_source();
    QCoro::connect(doCheckForUpdates(std::move(token), m_checkStop, kind, std::move(name)), this, [] {});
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
    const auto since = kind == Check::Manual ? std::chrono::steady_clock::now() : GitHubProvider::CheckStart::min();
    const QPointer<InstallCoordinator> self(this);
    const std::stop_callback forwardCancel(global, [check] { check.request_stop(); });
    const auto token = check.get_token();
    const BusyScope guard(m_busy);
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

QCoro::Task<InstallCoordinator::Outcome> InstallCoordinator::doInstall(SourceRef ref, QString rowName, std::stop_token token,
                                                Scope scope, QString batchLabel, std::optional<ReleaseInfo> preview)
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
    if (const auto planned = InstallService::plan(request, m_installed->inventory(), rowName.isEmpty() ? std::nullopt : std::optional<QString>(rowName)); !planned) {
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
    InstallService::Events events;
    events.progress = [self, rowName, batchLabel](const InstallProgress &progress) {
        if (self)
            self->showProgress(rowName, batchLabel, progress);
    };
    const auto outcome = co_await InstallService::execute(m_installer, p, std::move(request), preview,
                                                         std::move(events), stop.get_token());
    if (!self)
        co_return Outcome::Cancelled;
    if (!outcome) {
        const auto result = reportFailure(rowName, outcome.error().error, scope);
        if (self)
            m_retries.record(original, ref, preview, result);
        co_return result;
    }

    m_retries.record(original, ref, preview, Outcome::Updated);
    QStringList installed;
    for (const auto &a : outcome->installed)
        installed << a.name + QLatin1Char(' ') + a.trackedVersion;
    emit status(batchLabel + tr("Installed %1").arg(installed.join(QStringLiteral(", "))));
    if (ref.type == SourceType::GitLab)
        emit gitLabInstalled(*outcome);
    if (scope == Scope::Single) {
        emit needsRescan();
    } else {
        for (const auto &addon : outcome->installed) {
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
    co_return Outcome::Updated;
}

void InstallCoordinator::resetProfile()
{
    m_checkStop.request_stop();
    m_retries.clear();
}

QCoro::Task<void> InstallCoordinator::doUpdate(std::optional<QStringList> names, std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    std::vector<Target> targets;
    for (const auto &row : m_installed->rows()) {
        if (!row.ambiguous && row.update.hasUpdate && !row.missing && row.source().isValid())
            targets.push_back({
                .name = row.installed.name,
                .ref = row.source(),
                .path = row.installed.path,
            });
    }
    const BusyScope guard(m_busy);
    const auto start = [self, token](const Target &target, qsizetype position, qsizetype total)
        -> std::optional<QCoro::Task<Outcome>> {
        if (!self)
            return std::nullopt;
        const auto *row = self->m_installed->findByName(target.name);
        if (!row || row->missing || row->installed.path != target.path || !row->update.hasUpdate || row->source() != target.ref)
            return std::nullopt;
        return self->doInstall(target.ref, target.name, token, Scope::Batch, tr("[%1/%2] ").arg(position).arg(total));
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

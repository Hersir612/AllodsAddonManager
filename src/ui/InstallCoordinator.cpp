// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/InstallCoordinator.h"

#include "core/AddonMatch.h"
#include "core/Http.h"
#include "core/ISourceProvider.h"
#include "core/Version.h"
#include "providers/Catalog.h"
#include "providers/GitHubProvider.h"
#include "providers/ProviderRegistry.h"
#include "ui/AddonTableModel.h"
#include "ui/BusyTracker.h"

#include <QFileInfo>
#include <QPointer>
#include <QScopeGuard>

#include <algorithm>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

namespace aam {

InstallCoordinator::InstallCoordinator(IHttpClient &http, Database &db, ProviderRegistry &registry,
                                       AddonTableModel *installed, BusyTracker *busy,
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
    if (r->phase == RowPhase::CheckError) {
        checkForUpdates(std::move(token), Check::Manual, name);
        return;
    }
    if (!r->source().isValid()) {
        emit status(tr("%1 has no known source — add it by URL").arg(name));
        return;
    }
    if (const auto retry = retryChoiceFor(name, r->source())) {
        // The last explicit branch choice for this row failed: retry replays it
        // exactly (same ref, same validated preview), not the old tracked release.
        // doInstall's parameters are by value: arguments are copied into its frame now.
        QCoro::connect(doInstall(retry->ref, name, std::move(token), {}, retry->preview),
                       this, [](Outcome) {});
        return;
    }
    // A fresh install of the tracked source supersedes a stale remembered choice.
    m_pendingRetry.remove(name);
    QCoro::connect(doInstall(r->source(), name, std::move(token)), this, [](Outcome) {});
}

void InstallCoordinator::reinstallRow(const QString &name, std::stop_token token)
{
    const auto *r = m_installed->findByName(name);
    if (!r)
        return;
    if (const auto retry = retryChoiceFor(name, r->source())) {
        // Reinstall of a row whose explicit branch choice failed replays the
        // remembered choice, never the old tracked release.
        QCoro::connect(doInstall(retry->ref, name, std::move(token), {}, retry->preview),
                       this, [](Outcome) {});
        return;
    }
    QCoro::connect(doInstall(r->source(), name, std::move(token)), this, [](Outcome) {});
}

void InstallCoordinator::install(SourceRef ref, std::stop_token token, QString name, std::optional<ReleaseInfo> preview)
{
    if (preview && !name.isEmpty())
        // A new explicit choice (from the branch dialog) replaces a
        // remembered retry; cancelling it must not resurrect the old one.
        m_pendingRetry.remove(name);
    QCoro::connect(doInstall(std::move(ref), std::move(name), std::move(token), {}, std::move(preview)), this, [](Outcome) {});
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
    if (!row->path.isEmpty()) {
        folder = FolderName::parse(QFileInfo(row->path).fileName());
        if (!folder) {
            emit status(tr("Cannot remove %1: unexpected folder name").arg(name));
            return;
        }
    }
    const auto e = m_installer.uninstall(name, folder, m_addonsRoot());
    emit status(e ? tr("Removed %1").arg(name) : e.error().message);
    emit needsRescan();
}

namespace {
// Dependency project → commit SHA, from a resolved deployment plan. The main
// addon's own commit is DeploymentPlan::revision, kept separately.
[[nodiscard]] Revisions dependencyRevisions(const DeploymentPlan &plan)
{
    Revisions revisions;
    for (const auto &[project, dep] : plan.dependencies.asKeyValueRange())
        revisions.insert(project, dep.revision);
    return revisions;
}

[[nodiscard]] Result<QSet<QString>> conflictingFolders(const AddonTableModel &model, const SourceRef &ref)
{
    QSet<QString> folders;
    const auto repo = AddonMatch::normalizeName(ref.repo);
    for (const auto &row : model.rows()) {
        if (!row.ambiguous)
            continue;
        if (row.sources.contains(ref) || (!repo.isEmpty() && repo == AddonMatch::normalizeName(row.name)))
            return std::unexpected(Error::io(
                InstallCoordinator::tr("Cannot identify %1 uniquely. Refresh the addon list.").arg(row.name)));
        // A bundle can also introduce a third copy under the manifest name.
        folders.insert(row.name.toCaseFolded());
        folders.insert(QFileInfo(row.path).fileName().toCaseFolded());
    }
    return folders;
}

[[nodiscard]] std::optional<InstallTarget> rowInstallTarget(const AddonTableModel *model, const QString &rowName)
{
    if (rowName.isEmpty())
        return std::nullopt;
    // A row install writes into the row's actual folder and keeps its DB key;
    // a brand-new catalog/URL install stays standalone (target unset).
    const auto *row = model->findByName(rowName);
    if (!row)
        return std::nullopt;
    std::optional<FolderName> folder;
    if (!row->path.isEmpty())
        folder = FolderName::parse(QFileInfo(row->path).fileName());
    return InstallTarget{.name = row->name, .folder = folder};
}

[[nodiscard]] QString targetFolderKey(const std::optional<InstallTarget> &target)
{
    if (!target)
        return {};
    return (target->folder ? target->folder->toString() : target->name).toCaseFolded();
}

[[nodiscard]] bool folderBusy(const QString &folderKey, const QSet<QString> &busyFolders, int unknownCount)
{
    if (folderKey.isEmpty())
        return unknownCount > 0 || !busyFolders.isEmpty();
    return busyFolders.contains(folderKey) || unknownCount > 0;
}

void restoreCheckPhase(AddonRow &row)
{
    if (row.latestVersion.isEmpty())
        row.phase = RowPhase::Idle;
    else
        row.phase = row.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
}

void clearCheckingRows(AddonTableModel &model)
{
    auto rows = model.rows();
    bool changed = false;
    for (auto &row : rows) {
        if (row.checking) {
            row.checking = false;
            changed = true;
        }
    }
    if (changed)
        model.setRows(std::move(rows));
}

void retainSources(AddonRow &row, const QStringList &authors)
{
    // The first managed source is the database binding, even when its author
    // is no longer browsed. Only inferred GitHub alternatives can disappear.
    SourceList retained;
    for (const auto &source : row.sources.all()) {
        if ((row.managed && retained.isEmpty()) || source.ref.type != SourceType::GitHub
            || authors.contains(source.ref.owner, Qt::CaseInsensitive))
            retained.add(source);
    }

    const bool same = retained.activate(row.source());
    if (!same) {
        row.sourceChosen = false;
        if (!row.managed && retained.size() > 1)
            retained.clearChoice();
        row.latestVersion = retained.active() ? retained.active()->version : QString();
        row.hasUpdate = isNewerVersion(row.installedVersion, row.latestVersion);
        row.message.clear();
    }
    row.sources = std::move(retained);
    row.checking = false;
    if (!same && !row.missing)
        restoreCheckPhase(row);
}

void addMatches(AddonRow &row, const std::vector<AddonInfo> &matches, const std::vector<AddonInfo> &alternatives)
{
    // Keep the database binding or explicit picker choice. Never make
    // the first of several equally likely repositories an update target.
    if (!row.managed && !row.sourceChosen) {
        row.sources = {};
        row.latestVersion.clear();
        row.hasUpdate = false;
        row.phase = RowPhase::Idle;
        row.message.clear();
    }
    const bool ambiguous = row.sources.isEmpty()
        && (matches.size() > 1 || (matches.empty() && alternatives.size() > 1));
    for (const auto *offers : {&matches, &alternatives})
        for (const auto &offer : *offers)
            row.sources.add({.ref = offer.sourceRef, .version = offer.latestVersion,
                             .prerelease = offer.prerelease, .versionOrigin = offer.versionOrigin,});
    if (ambiguous)
        row.sources.clearChoice();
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
    struct Pending {
        QString name, path, author;
    };
    std::vector<Pending> pending;
    QSet<QString> names;
    for (const auto &row : m_installed->rows()) {
        if (row.missing || row.ambiguous)
            continue;
        const QString folder = QFileInfo(row.path).fileName();
        pending.push_back({.name = row.name, .path = row.path, .author = row.author});
        if (!row.managed) {
            names.insert(AddonMatch::normalizeName(row.name));
            names.insert(AddonMatch::normalizeName(folder));
        }
    }
    QStringList warnings;
    if (pending.empty())
        co_return warnings;

    auto alloder = m_registry.forType(SourceType::Alloder)->search({}, token);
    auto &github = m_registry.github();
    if (!names.isEmpty())
        warnings = warningMessages(co_await github.refresh(token, names));
    const auto catalog = co_await alloder;
    if (!self || token.stop_requested())
        co_return warnings;
    const auto selected = github.catalog();
    for (const auto &p : pending) {
        if (!self || token.stop_requested())
            break;
        const QString folder = QFileInfo(p.path).fileName();
        const auto matches = AddonMatch::candidates(p.name, folder, p.author, selected);
        const auto alternatives = catalog ? AddonMatch::candidates(p.name, folder, p.author, *catalog)
                                          : std::vector<AddonInfo>{};
        m_installed->updateRow(p.name, [&](AddonRow &row) {
            if (row.missing || row.path != p.path)
                return;
            addMatches(row, matches, alternatives);
        });
    }
    co_return warnings;
}

void InstallCoordinator::applyCheckResult(const Target &item, const Result<ReleaseInfo> &latest, QStringList &warnings)
{
    const auto *current = m_installed->findByName(item.name);
    if (!current || current->path != item.path || current->missing)
        return;
    if (!latest) {
        warnings << item.name + QStringLiteral(" · ") + latest.error().message;
        m_installed->updateRow(item.name, [&item, &latest](AddonRow &r) {
            if (r.source() != item.ref)
                return;
            r.checking = false;
            r.phase = RowPhase::CheckError;
            r.hasUpdate = false;
            r.message = latest.error().message;
        });
        return;
    }
    const RowSource checked{.ref = item.ref, .version = latest->version, .prerelease = latest->prerelease,
                            .revisions = latest->deployment && !latest->deployment->dependencies.isEmpty()
                                ? std::optional(dependencyRevisions(*latest->deployment)) : std::nullopt,
                            .revision = latest->deployment ? latest->deployment->revision : QString(),};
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
        r.checking = false;
        r.message.clear();
        r.latestVersion = checked.version;
        r.hasUpdate = r.updateAvailable();
        r.phase = r.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
    });
    if (self)
        emit releaseChecked(checked, latest->publishedAt);
}

std::vector<InstallCoordinator::Target> InstallCoordinator::rowsToCheck(const std::optional<QString> &name) const
{
    std::vector<Target> items;
    for (const AddonRow &r : m_installed->rows()) {
        if (!r.ambiguous && r.source().isValid() && !r.missing && (!name || *name == r.name))
            items.push_back({.name = r.name, .ref = r.source(), .path = r.path});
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
        m_installed->updateRow(it.name, [](AddonRow &r) { r.checking = true; });

    warnings += co_await checkTargets(std::move(items), token, since);
    if (self && !token.stop_requested()) {
        warnings.removeDuplicates();
        emit status(checkMessage(warnings, tr("Update check complete")));
    }
}

QCoro::Task<QStringList> InstallCoordinator::checkTargets(std::vector<Target> items, std::stop_token token,
                                                           std::chrono::steady_clock::time_point since)
{
    const QPointer<InstallCoordinator> self(this);
    QStringList warnings;
    // Bounded concurrency: a batch of requests is started together and awaited
    // in order before the next batch begins.
    constexpr int kBatchSize = 4;
    using Fetch = QCoro::Task<Result<ReleaseInfo>>;
    for (const auto batch : items | std::views::chunk(kBatchSize)) {
        if (!self || token.stop_requested())
            break;
        // One slot per item of the batch; empty where the source has no provider
        // (a row restored from a database written by a build that knew more).
        std::vector<std::optional<Fetch>> fetches;
        for (const Target &item : batch) {
            if (item.ref.type == SourceType::GitHub) {
                fetches.emplace_back(m_registry.github().fetchLatestSince(item.ref, token, since));
                continue;
            }
            ISourceProvider *provider = m_registry.forType(item.ref.type);
            fetches.emplace_back(provider ? std::optional(provider->fetchLatest(item.ref, token)) : std::nullopt);
        }
        for (auto &&[item, fetch] : std::views::zip(batch, fetches)) {
            Result<ReleaseInfo> latest = std::unexpected(Error::notFound(tr("No provider for this source")));
            if (fetch)
                latest = co_await *fetch;
            if (self && !token.stop_requested())
                applyCheckResult(item, latest, warnings);
        }
    }
    co_return warnings;
}

void InstallCoordinator::showProgress(const QString &rowName, const QString &batchLabel,
                                      const InstallProgress &progress)
{
    const QString text = progressText(progress);
    // No such row (an install from Browse or by URL) is simply nothing to update.
    m_installed->updateRow(rowName, [&progress, &text](AddonRow &r) {
        r.phase = progress.phase == InstallPhase::Downloading ? RowPhase::Downloading : RowPhase::Installing;
        r.message = text;
        r.percent = progress.percent;
    });
    emit progressStatus(batchLabel + (progress.percent ? QStringLiteral("%1 %2%").arg(text).arg(*progress.percent) : text));
}

InstallCoordinator::Outcome InstallCoordinator::reportFailure(const QString &rowName, const Error &error)
{
    if (error.kind == Error::Kind::Cancelled) {
        if (!rowName.isEmpty())
            emit needsRescan(); // reset the row to its on-disk state
        emit status(tr("Cancelled"));
        return Outcome::Cancelled;
    }
    m_installed->updateRow(rowName, [&error](AddonRow &r) {
        r.phase = RowPhase::Error;
        r.message = error.message;
    });
    emit status(error.message);
    if (error.kind == Error::Kind::RecoveryRequired)
        emit recoveryRequired(error);
    return Outcome::Failed;
}

QCoro::Task<InstallCoordinator::Outcome> InstallCoordinator::doInstall(SourceRef ref, QString rowName, std::stop_token token,
                                                QString batchLabel, std::optional<ReleaseInfo> preview)
{
    const QPointer<InstallCoordinator> self(this);
    const BusyScope guard(m_busy);
    const ISourceProvider *p = m_registry.forType(ref.type);
    if (!p) {
        emit status(tr("No provider for this source"));
        co_return Outcome::Failed;
    }
    // One install per addon at a time. The row's button hides while it is busy,
    // but the context menu, Update All and Update Selected can all name the same
    // addon again; two installs of it would stage into each other.
    // An install is known by its source and, when started from a row, by the
    // row's name too — so the same addon started from Browse (by source) and
    // from Installed (by row) meet on the source.
    auto project = ref;
    project.branch.clear();
    QStringList keys{QStringLiteral("source:") + project.displayId()};
    if (!rowName.isEmpty())
        keys << QStringLiteral("row:") + rowName;
    const QString label = rowName.isEmpty() ? ref.displayId() : rowName;
    if (std::ranges::any_of(keys, [this](const QString &key) { return m_inFlight.contains(key); })) {
        emit status(tr("%1 is already being installed").arg(label));
        co_return Outcome::Skipped;
    }
    InstallRequest request;
    request.addonsRoot = m_addonsRoot();
    request.localeEncoding = m_localeEncoding();
    request.ref = ref;
    request.target = rowInstallTarget(m_installed, rowName);
    // An install that addresses an installed row knows its destination folder
    // up front (an empty folderKey means destination not yet known); two known
    // folders never overlap and unknown-destination installs serialize.
    const QString folderKey = targetFolderKey(request.target);
    if (folderBusy(folderKey, m_busyFolders, m_unknownTargetInstalls)) {
        emit status(tr("%1 was skipped: another install is still running").arg(label));
        co_return Outcome::Skipped;
    }
    if (folderKey.isEmpty())
        ++m_unknownTargetInstalls;
    else
        m_busyFolders.insert(folderKey);
    for (const QString &key : std::as_const(keys))
        m_inFlight.insert(key);
    const auto unlock = qScopeGuard([self, keys, folderKey] {
        if (self)
            self->releaseInstallLocks(keys, folderKey);
    });
    request.buildDownload = [p](const SourceRef &r, const AssetInfo &a) { return p->buildDownload(r, a); };
    auto conflicts = conflictingFolders(*m_installed, ref);
    if (!conflicts) {
        emit status(conflicts.error().message);
        co_return Outcome::Failed;
    }
    request.conflictingFolders = std::move(*conflicts);
    co_return co_await runPreparedInstall(std::move(request), std::move(ref), std::move(rowName), std::move(batchLabel),
                                          std::move(preview), token);
}

void InstallCoordinator::releaseInstallLocks(const QStringList &keys, const QString &folderKey)
{
    for (const QString &key : keys)
        m_inFlight.remove(key);
    if (folderKey.isEmpty())
        --m_unknownTargetInstalls;
    else
        m_busyFolders.remove(folderKey);
}

void InstallCoordinator::noteInstallResult(const QString &rowName, const SourceRef &ref,
                                           const std::optional<ReleaseInfo> &preview, Outcome result)
{
    // A failure with a preview remembers the exact choice for retry; success
    // and cancellation clear any remembered choice. Skips never get here.
    if (rowName.isEmpty())
        return;
    if (result == Outcome::Failed && preview) {
        const auto *row = m_installed->findByName(rowName);
        m_pendingRetry.insert(rowName,
                              RetryRecord{.choice = InstallChoice{.ref = ref, .preview = *preview}, .rowName = rowName,
                                          .rowSource = row ? row->source() : ref,});
    } else if (result == Outcome::Updated || result == Outcome::Cancelled) {
        m_pendingRetry.remove(rowName);
    }
}

std::optional<InstallChoice> InstallCoordinator::retryChoiceFor(const QString &name, const SourceRef &rowSource)
{
    const auto it = m_pendingRetry.find(name);
    if (it == m_pendingRetry.end())
        return std::nullopt;
    if (it->rowSource != rowSource) {
        m_pendingRetry.erase(it);
        return std::nullopt;
    }
    return it->choice;
}

QCoro::Task<InstallCoordinator::Outcome> InstallCoordinator::runPreparedInstall(
    InstallRequest request, SourceRef ref, QString rowName, QString batchLabel,
    std::optional<ReleaseInfo> preview, std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    ISourceProvider *p = m_registry.forType(ref.type);
    // The installer's own coroutine needs a live object until the worker has
    // stopped. Its two borrowed services belong to the controller.
    auto installer = m_installer;
    const std::stop_source stop;
    const auto cancel = [stop] { stop.request_stop(); };
    const std::stop_callback onDestroy(m_lifetime.get_token(), cancel);
    const std::stop_callback onCancel(token, cancel);
    m_installed->updateRow(rowName, [](AddonRow &r) {
        r.checking = false;
        r.phase = RowPhase::Downloading;
        r.percent = 0;
    });

    Outcome result = Outcome::Skipped;
    const auto rememberChoice = qScopeGuard([self, rowName, ref, preview, &result] {
        if (self)
            self->noteInstallResult(rowName, ref, preview, result);
    });

    Result<ReleaseInfo> release;
    if (preview)
        release = std::move(*preview);
    else
        release = co_await p->fetchLatest(ref, stop.get_token());
    if (!self)
        co_return Outcome::Cancelled;
    if (stop.stop_requested() || !release) {
        result = reportFailure(rowName, stop.stop_requested() ? Error::cancelled() : release.error());
        co_return result;
    }

    request.release = *release;
    const auto outcome = co_await installer.install(
        std::move(request),
        [self, rowName, batchLabel](const InstallProgress &progress) {
            if (self)
                self->showProgress(rowName, batchLabel, progress);
        },
        stop.get_token());
    if (!self)
        co_return Outcome::Cancelled;
    if (!outcome) {
        result = reportFailure(rowName, outcome.error());
        co_return result;
    }

    QStringList installed;
    for (const auto &a : outcome->installed)
        installed << a.name + QLatin1Char(' ') + a.trackedVersion;
    emit status(batchLabel + tr("Installed %1").arg(installed.join(QStringLiteral(", "))));
    if (ref.type == SourceType::GitLab)
        emit gitLabInstalled(*outcome);
    emit needsRescan();
    result = Outcome::Updated;
    co_return result; // refresh provenance + versions
}

QCoro::Task<void> InstallCoordinator::doUpdate(std::optional<QStringList> names, std::stop_token token)
{
    const QPointer<InstallCoordinator> self(this);
    std::vector<Target> targets;
    for (const auto &row : m_installed->rows()) {
        if (!row.ambiguous && row.hasUpdate && !row.missing && row.source().isValid() && (!names || names->contains(row.name)))
            targets.push_back({.name = row.name, .ref = row.source(), .path = row.path});
    }
    const BusyScope guard(m_busy);
    const auto total = static_cast<qsizetype>(targets.size());
    qsizetype skipped = names ? names->size() - total : 0;
    qsizetype updated = 0;
    qsizetype failed = 0;
    qsizetype cancelled = 0;
    for (const auto &[position, target] : std::views::enumerate(targets)) {
        const auto index = static_cast<qsizetype>(position);
        if (token.stop_requested()) {
            cancelled += total - index;
            break;
        }
        const auto *row = m_installed->findByName(target.name);
        if (!row || row->path != target.path || !row->hasUpdate || row->source() != target.ref) {
            ++skipped;
            continue;
        }
        const auto result = co_await doInstall(target.ref, target.name, token, tr("[%1/%2] ").arg(index + 1).arg(total));
        if (!self)
            co_return;
        switch (result) {
        case Outcome::Updated:
            ++updated;
            m_installed->updateRow(target.name, [](AddonRow &r) { r.selected = false; });
            break;
        case Outcome::Failed: ++failed; break;
        case Outcome::Skipped: ++skipped; break;
        case Outcome::Cancelled: ++cancelled; break;
        }
    }
    emit status(tr("Updated %1 · skipped %2 · failed %3 · cancelled %4")
                    .arg(updated).arg(skipped).arg(failed).arg(cancelled));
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

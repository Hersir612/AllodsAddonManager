// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Installer.h"

#include "core/AddonDescParser.h"
#include "core/ArchiveService.h"
#include "core/Database.h"
#include "core/FolderName.h"
#include "core/FsUtil.h"
#include "core/Progress.h"
#include "core/Transcoder.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFuture>
#include <QFutureWatcher>
#include <QList>
#include <QPromise>
#include <QTemporaryDir>

#include <QtConcurrent/QtConcurrentRun>

#include <QCoro/QCoroFuture>

#include <algorithm>
#include <iterator>
#include <stop_token>
#include <utility>
#include <vector>

namespace aam {

namespace {

// Result of the off-thread extraction step: each staged addon dir, or an error.
using StagedList = Installer::StagedList;
using StageResult = Result<StagedList>;

// Branch-mode structural checks: a single root whose manifest name equals the
// target row's name and, with a deployment manifest, the .aam.json name/addonDir.
[[nodiscard]] Result<void> validateBranchRoots(const InstallRequest &req, const DeploymentPlan *plan,
                                               const std::vector<AddonRoot> &roots)
{
    if (roots.size() != 1)
        return std::unexpected(Error::parse(QStringLiteral("Select a single addon with @branch:path or .aam.json")));
    const auto &root = roots.front();
    if (req.target && root.name.toString() != req.target->name)
        return std::unexpected(Error::parse(QStringLiteral("Branch contains another addon")));
    if (plan && plan->manifest) {
        const auto &config = *plan->manifest;
        const auto prefix = root.archivePrefix.section(QLatin1Char('/'), 1);
        const auto expected = config.addonDir == QLatin1String(".") ? QString() : config.addonDir + QLatin1Char('/');
        if (config.name != root.name.toString() || prefix != expected)
            return std::unexpected(Error::parse(QStringLiteral("Archive does not match .aam.json")));
    }
    return {};
}

[[nodiscard]] Result<std::vector<AddonRoot>> selectTargetRoots(const InstallRequest &req,
                                                               std::vector<AddonRoot> roots)
{
    std::vector<AddonRoot> selected;
    if (req.target) {
        const QString &wanted = req.target->name;
        std::ranges::copy_if(roots, std::back_inserter(selected), [&wanted](const AddonRoot &root) {
            return root.name.toString() == wanted;
        });
        if (selected.size() != 1)
            return std::unexpected(
                Error::parse(QStringLiteral("archive does not contain the expected target addon")));
    } else {
        selected = std::move(roots);
    }

    // A URL or a bundle can name a different addon than the selected source.
    // The check stays on the roots actually being installed; for a targeted row
    // install an explicit row folder resolves the ambiguity (A-main vs A-copy).
    const auto isConflicted = [&req](const QString &name) {
        return req.conflictingFolders.contains(name.toCaseFolded());
    };
    const auto conflict = std::ranges::find_if(selected, [&isConflicted](const AddonRoot &root) {
        return isConflicted(root.name.toString());
    });
    const bool folderResolves = req.target && req.target->folder && !isConflicted(req.target->folder->toString());
    if (conflict != selected.end() && !folderResolves)
        return std::unexpected(Error::io(QStringLiteral("ambiguous addon folder: %1").arg(conflict->name.toString())));
    return selected;
}

[[nodiscard]] Result<void> validateBranchSelection(const InstallRequest &req,
                                                   const std::vector<AddonRoot> &selected)
{
    if (!req.release.deployment && req.ref.branch.isEmpty())
        return {};
    // A branch install deploys under the manifest <Name>. A root without one
    // — named after the project-<sha> wrapper folder instead — has no identity.
    const auto unnamed = std::ranges::find_if(selected, [](const AddonRoot &root) {
        return !root.hasExplicitName;
    });
    if (unnamed != selected.end())
        return std::unexpected(Error::parse(
            QStringLiteral("branch archive must declare an addon <Name> in its manifest")));
    return validateBranchRoots(req, req.release.deployment ? &*req.release.deployment : nullptr, selected);
}

bool looksLikeZip(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray magic = f.read(4);
    return magic.size() == 4 && magic.at(0) == 'P' && magic.at(1) == 'K'
        && static_cast<uchar>(magic.at(2)) == 0x03 && static_cast<uchar>(magic.at(3)) == 0x04;
}

} // namespace

namespace {

// What the extraction worker is given. Values only: it runs on another thread
// and shares nothing with the caller but the stop token.
struct StageJob {
    QString archivePath;
    std::vector<AddonRoot> roots;
    QString stageDir;
    TextEncoding localeEncoding = TextEncoding::Utf8;
    std::stop_token token;
    std::optional<DeploymentPlan> deployment;
    QString version;
    QMap<QString, QString> downloads;
};

// Extract every addon of the archive into the staging directory (blocking:
// libarchive + file IO). Progress is counted in files through `promise`.
StageResult stageAddons(const StageJob &job, QPromise<StageResult> &promise)
{
    StagedList staged;
    int done = 0;
    for (const auto &root : job.roots) {
        const QString staging = job.stageDir + QLatin1Char('/') + root.name.toString();
        const auto extracted =
            ArchiveService::extractSubtree(job.archivePath, root, staging, [&](qint64 files) {
                promise.setProgressValue(done + static_cast<int>(files));
                return !job.token.stop_requested(); // false aborts on cancel
            }, DeploymentPlan::filter(job.deployment));
        if (!extracted)
            return std::unexpected(extracted.error());
        if (job.deployment) {
            const BranchStage branch{.directory = staging, .name = root.name.toString(), .version = job.version,
                                     .downloads = job.downloads, .token = job.token,};
            if (auto result = finishBranch(*job.deployment, branch); !result)
                return std::unexpected(result.error());
        }
        // A release may only have one archive. Convert in staging before committing.
        if (const auto transcoded = Transcoder::transcodeRusLua(staging, job.localeEncoding); !transcoded)
            return std::unexpected(transcoded.error());
        done += root.entryCount;
        staged.emplace_back(root, staging);
        if (job.deployment)
            staged.back().first.manifestVersion = AddonDescParser::parseFile(
                staging + QLatin1Char('/') + QString(AddonDescParser::kManifestFileName)).version;
    }
    return staged;
}

} // namespace

namespace {

// The Error for an asset download the server refused, by what the user can do
// about it.
Error downloadError(int status)
{
    switch (status) {
    case 401:
    case 403:
        return Error::auth(QStringLiteral("download refused — check the access token for this source"))
            .withStatus(status);
    case 404:
        return Error::notFound(QStringLiteral("the release file is no longer there")).withStatus(status);
    case 429:
        return Error::rateLimited(QStringLiteral("download refused — rate limit reached")).withStatus(status);
    default:
        return Error::http(status, QStringLiteral("download failed"));
    }
}

} // namespace

QCoro::Task<Result<void>> Installer::download(HttpRequest request, QString assetName, QString partPath,
                                              Reporter report, std::stop_token token)
{
    report(InstallPhase::Downloading, assetName, std::nullopt);
    const auto response = co_await m_http.download(
        std::move(request), partPath,
        [report, assetName](qint64 received, qint64 total) {
            report(InstallPhase::Downloading, assetName, percentOf(received, total));
        },
        token);
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!response)
        co_return std::unexpected(response.error());
    if (!response->ok())
        co_return std::unexpected(downloadError(response->status));
    if (!looksLikeZip(partPath))
        co_return std::unexpected(Error::parse(QStringLiteral("downloaded file is not a zip/pak archive")));
    co_return {};
}

namespace {
enum class Targeted { No, Yes };

constexpr Qt::CaseSensitivity kPathCaseSensitivity = FsUtil::kPathCaseSensitivity;

[[nodiscard]] bool sameInstallPath(const QString &left, const QString &right)
{
    return QDir::cleanPath(left).compare(QDir::cleanPath(right), kPathCaseSensitivity) == 0;
}

[[nodiscard]] QString commitFolderName(const InstallRequest &req, const AddonRoot &root, const Database &db)
{
    if (!req.target)
        return req.existingFolders.value(root.name.toString(), root.name.toString());
    if (req.target->folder)
        return req.target->folder->toString();
    if (const auto stored = db.get(req.target->name)) {
        if (const auto folder = FolderName::parse(stored->folderName))
            return folder->toString();
    }
    return root.name.toString();
}

[[nodiscard]] Result<void> applyFolderOwnership(
    QList<std::pair<QString, QString>> &owners, InstalledAddon &a, Targeted targeted)
{
    // A case-only rename reuses the existing DB key (and folder casing) only when
    // no exact-name row exists and both resolve to the same folder on this filesystem.
    const bool hasExactRow = std::ranges::any_of(owners, [&a](const auto &owner) {
        return owner.first == a.name;
    });
    if (!hasExactRow && targeted == Targeted::No) {
        const auto twin = std::ranges::find_if(owners, [&a](const auto &owner) {
            return owner.first.compare(a.name, Qt::CaseInsensitive) == 0
                && sameInstallPath(owner.second, a.path);
        });
        if (twin != owners.end()) {
            const QString cleanTwin = QDir::cleanPath(twin->second);
            a.name = twin->first;
            a.folderName = QFileInfo(cleanTwin).fileName();
            a.path = cleanTwin;
        }
    }
    for (const auto &[otherName, otherPath] : std::as_const(owners)) {
        if (otherName != a.name && sameInstallPath(otherPath, a.path))
            return std::unexpected(Error::io(
                QStringLiteral("install path %1 belongs to another addon").arg(a.path)));
    }
    owners.append({a.name, a.path});
    return {};
}
} // namespace

Result<InstallOutcome> Installer::commit(const InstallRequest &req, const StagedList &staged,
                                         const Reporter &report)
{
    auto owners = m_db.installPathOwners();
    if (!owners)
        return std::unexpected(owners.error());
    const QString rootPath = QDir::cleanPath(req.addonsRoot);
    // Hold on to the original directories until SQLite commits the whole bundle.
    std::vector<FsUtil::FileSwap> swaps;
    InstallOutcome outcome;
    for (const auto &[root, stagingDir] : staged) {
        InstalledAddon a;
        // A targeted install keeps the row's identity: the DB primary key (the
        // row name) and the row's actual folder, which may differ from the
        // manifest name ("Foo-main" for manifest "Foo").
        a.name = req.target ? req.target->name : root.name.toString();
        a.folderName = commitFolderName(req, root, m_db);
        a.path = QDir::cleanPath(rootPath + QLatin1Char('/') + a.folderName);
        a.manifestVersion = root.manifestVersion;
        a.sourceRef = req.ref;
        a.trackedVersion = req.release.version;
        if (req.ref.type == SourceType::Alloder && req.release.alloder)
            a.revision = req.release.alloder->revision;
        if (req.release.deployment) {
            a.revision = req.release.deployment->revision;
            for (const auto &[project, dep] : req.release.deployment->dependencies.asKeyValueRange())
                a.revisions.insert(project, dep.revision);
        }
        a.managed = true;
        report(InstallPhase::Finalizing, a.name, std::nullopt);
        // The staged tree lands in one folder: a targeted install's folder must
        // be a direct child of <Addons>, and no folder may belong to another DB row.
        if (!FolderName::parse(a.folderName) || QDir::cleanPath(QFileInfo(a.path).absolutePath()) != rootPath)
            return std::unexpected(Error::parse(QStringLiteral("invalid install folder: %1").arg(a.folderName)));
        if (const auto owned = applyFolderOwnership(*owners, a, req.target ? Targeted::Yes : Targeted::No); !owned)
            return std::unexpected(owned.error());
        const bool duplicateTarget = std::ranges::any_of(swaps, [&a](const auto &entry) {
            return sameInstallPath(entry.target, a.path);
        });
        if (duplicateTarget)
            return std::unexpected(
                Error::parse(QStringLiteral("duplicate install folder in bundle: %1").arg(a.folderName)));
        swaps.push_back(FsUtil::FileSwap{.staging = stagingDir, .target = a.path});
        outcome.installed.push_back(std::move(a));
    }
    if (const auto committed = m_db.applyFiles(swaps, outcome.installed); !committed)
        return std::unexpected(committed.error());
    return outcome;
}

QCoro::Task<Result<InstallOutcome>> Installer::install(
    InstallRequest req, ProgressFn onProgress, std::stop_token token)
{
    const auto profile = m_db.profileId();
    const Reporter report = [&onProgress](InstallPhase phase, const QString &subject, std::optional<int> percent) {
        if (onProgress)
            onProgress(InstallProgress{.phase = phase, .subject = subject, .percent = percent});
    };

    const auto asset = req.release.pickArchive(req.ref.assetPattern, req.localeEncoding);
    if (!asset)
        co_return std::unexpected(Error::notFound(QStringLiteral("release has no downloadable archive")));
    if (!req.buildDownload)
        co_return std::unexpected(Error::parse(QStringLiteral("no download builder for source")));
    // The asset URL is text from the source's API. Addon code is fetched over
    // https or not at all — not http, and not file:, qrc: or data:, which the
    // network stack would serve just as readily.
    if (asset->url.scheme().compare(QLatin1StringView("https"), Qt::CaseInsensitive) != 0)
        co_return std::unexpected(
            Error::parse(QStringLiteral("refusing to download from a non-https address: %1").arg(asset->url.toString())));

    // Everything transient lives under <Addons>/.staging, on the same volume as
    // the targets so the final move is a rename. The download and the staging
    // tree get generated names — an asset name is a label from the network (on
    // GitLab free text, elsewhere a tag or branch that may contain '/'), not a
    // file name — and both remove themselves on every way out of this function.
    const QString stagingRoot = QDir::cleanPath(req.addonsRoot) + QStringLiteral("/.staging");
    if (!QDir().mkpath(stagingRoot))
        co_return std::unexpected(Error::io(QStringLiteral("cannot write to %1").arg(stagingRoot)));
    const FsUtil::ScratchFile part(stagingRoot + QStringLiteral("/download-XXXXXX.part"));
    if (!part.isValid())
        co_return std::unexpected(Error::io(QStringLiteral("cannot write to %1").arg(stagingRoot)));
    const QString &partPath = part.path();

    if (const auto downloaded =
            co_await download(req.buildDownload(req.ref, *asset), asset->name, partPath, report, token);
        !downloaded)
        co_return std::unexpected(downloaded.error());

    const auto inspection = QtConcurrent::run([partPath, plan = req.release.deployment] {
        return ArchiveService::inspect(partPath, DeploymentPlan::filter(plan));
    });
    auto roots = co_await qCoro(inspection).takeResult();
    if (token.stop_requested())
        co_return std::unexpected(Error::cancelled());
    if (!roots)
        co_return std::unexpected(roots.error());

    // A targeted request stages only its matching root; branch mode also checks
    // manifest identity and .aam.json agreement before any download or swap.
    auto selectedRoots = selectTargetRoots(req, std::move(*roots));
    if (!selectedRoots)
        co_return std::unexpected(selectedRoots.error());
    if (const auto valid = validateBranchSelection(req, *selectedRoots); !valid)
        co_return std::unexpected(valid.error());
    std::vector<AddonRoot> selected = std::move(*selectedRoots);

    const QTemporaryDir stage(stagingRoot + QStringLiteral("/stage-XXXXXX"));
    if (!stage.isValid())
        co_return std::unexpected(Error::io(QStringLiteral("cannot write to %1").arg(stagingRoot)));

    QMap<QString, QString> downloads;
    if (const auto &plan = req.release.deployment) {
        for (const auto &[project, dep] : plan->dependencies.asKeyValueRange()) {
            if (!isHttpsOn(dep.archive, req.ref.host))
                co_return std::unexpected(Error::parse(QStringLiteral("Invalid dependency origin")));
            const auto path = stage.filePath(QStringLiteral(".dependency-%1.zip").arg(downloads.size()));
            const AssetInfo dependency{.name = project, .url = dep.archive};
            const auto result = co_await download(req.buildDownload(req.ref, dependency), project, path, report, token);
            if (!result)
                co_return std::unexpected(result.error());
            downloads.insert(project, path);
        }
    }

    // Extraction runs OFF the UI thread. The worker touches only the archive, the
    // staging dir and value types — never the model, widgets or the DB. Progress
    // is marshalled back via a QFutureWatcher; completion is co_awaited (resumes
    // on the UI thread).
    //
    // The worker is cancelled through the stop token, never through the future:
    // a cancelled QFuture drops the result its promise is given, and awaiting it
    // then reads a result that is not there. This worker always reports one.
    const int totalEntries = std::ranges::fold_left(selected, 0, [](int sum, const AddonRoot &r) {
        return sum + r.entryCount;
    });
    report(InstallPhase::Extracting, QString(), 0);
    const QFuture<StageResult> future = QtConcurrent::run(
        [job = StageJob{.archivePath = partPath,
                        .roots = std::move(selected),
                        .stageDir = stage.path(),
                        .localeEncoding = req.localeEncoding,
                        .token = token,
                        .deployment = req.release.deployment,
                        .version = req.release.version,
                        .downloads = std::move(downloads),},
         totalEntries](QPromise<StageResult> &promise) {
            promise.setProgressRange(0, std::max(totalEntries, 1));
            promise.addResult(stageAddons(job, promise));
        });

    QFutureWatcher<StageResult> watcher;
    QObject::connect(&watcher, &QFutureWatcherBase::progressValueChanged, &watcher,
                     [&report, totalEntries](int filesDone) {
                         report(InstallPhase::Extracting, QString(),
                                percentOf(filesDone, totalEntries).value_or(0));
                     });
    watcher.setFuture(future);

    const StageResult staged = co_await qCoro(future).takeResult();
    if (!staged)
        co_return std::unexpected(staged.error());
    if (token.stop_requested()) // cancelled after the last file was written
        co_return std::unexpected(Error::cancelled());

    // Back on the UI thread.
    if (m_db.profileId() != profile)
        co_return std::unexpected(Error::cancelled());
    co_return commit(req, *staged, report);
}

Result<void> Installer::uninstall(const QString &name,
                                                const std::optional<FolderName> &folder,
                                                const QString &addonsRoot)
{
    if (folder) {
        const QString target = addonsRoot + QLatin1Char('/') + folder->toString();
        return m_db.applyFiles({FsUtil::FileSwap{.staging = std::nullopt, .target = target}}, {}, name);
    }
    return m_db.remove(name);
}

} // namespace aam

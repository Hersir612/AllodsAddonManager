// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/InstallService.h"
#include "core/HttpStatus.h"
#include "core/AddonMatch.h"
#include "core/FsUtil.h"
#include "core/ISourceProvider.h"

#include "providers/Catalog.h"

#include <QFileInfo>

#include <algorithm>
#include <ranges>

namespace aam::InstallService {
using namespace Qt::StringLiterals;

bool AlloderDownloads::available(Clock::time_point now) const
{
    return !m_resume || now >= *m_resume;
}

void AlloderDownloads::throttle(Clock::time_point now)
{
    m_resume = now + kWindow;
}

Result<std::optional<QString>> catalogTarget(const QList<InstalledAddon> &inventory, const SourceRef &source, const QString &title)
{
    const auto titleKey = AddonMatch::normalizeName(title);
    const auto repoKey = AddonMatch::normalizeName(source.repo);
    QStringList names;
    QStringList bound;
    for (const auto &item : inventory) {
        const auto key = AddonMatch::normalizeName(item.name);
        if ((!titleKey.isEmpty() && titleKey == key) || (!repoKey.isEmpty() && repoKey == key))
            names << item.name;
        if (item.sourceRef.isValid() && sameCatalogSource(item.sourceRef, source))
            bound << item.name;
    }
    const auto &matches = names.isEmpty() ? bound : names;
    if (matches.size() > 1)
        return std::unexpected(Error::io(u"Choose an installed addon before updating %1"_s.arg(title)));
    if (matches.isEmpty())
        return std::optional<QString>{};
    return matches.front();
}

namespace {
std::optional<FolderName> noteExistingFolder(InstallRequest &request, const InstalledAddon &item, const QString &folder)
{
    const auto parsed = FolderName::parse(folder);
    // Only folders present on disk may be reused as destinations. A physical
    // folder with a different manifest (e.g. "Foo" holding Bar) is protected
    // from an untargeted install whose root happens to be named "Foo".
    if (!item.path.isEmpty() && parsed) {
        request.existingFolders.insert(item.name, parsed->toString());
        if (FsUtil::pathKey(folder) != FsUtil::pathKey(item.name))
            request.conflictingFolders.insert(folder.toCaseFolded());
    }
    return parsed;
}
} // namespace

Result<void> plan(InstallRequest &request, const QList<InstalledAddon> &inventory,
                  const std::optional<QString> &selected)
{
    QHash<QString, int> counts;
    for (const auto &item : inventory)
        ++counts.tryEmplace(item.name.toCaseFolded(), 0).iterator.value();
    for (const auto &item : inventory) {
        const auto key = item.name.toCaseFolded();
        const auto folder = item.path.isEmpty() ? item.folderName : QFileInfo(item.path).fileName();
        if (counts.value(key) > 1) {
            if ((selected && item.name == *selected) || (!selected && (item.sourceRef == request.ref
                || (!request.ref.repo.isEmpty() && AddonMatch::normalizeName(request.ref.repo) == AddonMatch::normalizeName(item.name)))))
                return std::unexpected(Error::io(u"Ambiguous addon: %1"_s.arg(item.name)));
            request.conflictingFolders.insert(key);
            request.conflictingFolders.insert(folder.toCaseFolded());
            continue;
        }
        const auto parsed = noteExistingFolder(request, item, folder);
        if (selected && item.name == *selected) {
            if (!parsed && !folder.isEmpty())
                return std::unexpected(Error::io(u"Invalid addon folder: %1"_s.arg(folder)));
            request.target = InstallTarget{.name = *selected, .folder = parsed};
        }
    }
    if (selected && !request.target)
        return std::unexpected(Error::notFound(u"Selected addon is no longer installed"_s));
    return {};
}

Reservation::Reservation(OperationManager &manager, const InstallRequest &request)
{
    auto project = request.ref;
    project.branch.clear();
    m_keys << u"source:"_s + project.displayId().toCaseFolded();
    if (const auto &target = request.target) {
        m_keys << u"row:"_s + target->name.toCaseFolded();
        m_folder = (target->folder ? target->folder->toString() : target->name).toCaseFolded();
    }
    if (manager.acquire(m_keys, m_folder))
        m_manager = &manager;
}

Reservation::~Reservation()
{
    if (m_manager)
        m_manager->release(m_keys, m_folder);
}

namespace {
void explainDownloadError(Error &error, SourceType type)
{
    const auto status = error.httpStatus.value_or(0);
    if (type == SourceType::Alloder && status == httpStatus::kConflict)
        error.message = u"The Alloder file changed. Review the current release and try again."_s;
    if (type == SourceType::Alloder && (status == httpStatus::kUnauthorized || status == httpStatus::kForbidden)) {
        error = Error::auth(
                    u"The Alloder download was refused (HTTP %1). The installed version was preserved."_s.arg(
                        status))
                    .withStatus(status);
    }
}
} // namespace

QCoro::Task<ResultOfInstall> execute(Installer installer, ISourceProvider *provider, InstallRequest request,
                                     std::optional<ReleaseInfo> preview, Events events, std::stop_token token)
{
    if (token.stop_requested())
        co_return std::unexpected(Failure{.stage = Stage::Fetch, .error = Error::cancelled()});
    if (request.ref.type == SourceType::Alloder && (!preview || !preview->alloder))
        co_return std::unexpected(
            Failure{.stage = Stage::Fetch, .error = Error::cancelled(u"Alloder.ru agreement required"_s)});
    if (preview) {
        request.release = std::move(*preview);
    } else {
        auto release = co_await provider->fetchLatest(request.ref, token);
        if (!release || token.stop_requested())
            co_return std::unexpected(Failure{.stage = Stage::Fetch,
                                              .error = token.stop_requested() ? Error::cancelled() : release.error(),});
        request.release = std::move(*release);
    }
    if (events.resolved)
        events.resolved(request.release);
    if (token.stop_requested())
        co_return std::unexpected(Failure{.stage = Stage::Install, .error = Error::cancelled()});
    // A second instance can withdraw consent or accept a different edition
    // while earlier files of this batch are being installed.
    if (request.ref.type == SourceType::Alloder) {
        if (!events.alloder)
            co_return std::unexpected(
                Failure{.stage = Stage::Fetch, .error = Error::cancelled(u"Alloder.ru agreement required"_s)});
        if (const auto valid = events.alloder->verify(); !valid)
            co_return std::unexpected(Failure{.stage = Stage::Install, .error = valid.error()});
    }
    request.buildDownload = [provider](const SourceRef &r, const AssetInfo &a) { return provider->buildDownload(r, a); };
    const auto source = request.ref.type;
    auto result = co_await installer.install(std::move(request), std::move(events.progress), token);
    if (!result) {
        auto error = std::move(result.error());
        explainDownloadError(error, source);
        co_return std::unexpected(Failure{.stage = Stage::Install, .error = std::move(error)});
    }
    co_return std::move(*result);
}

std::optional<InstallChoice> RetryChoices::lookup(const UpdateService::Target &row)
{
    const auto it = m_choices.find(row.name);
    if (it == m_choices.end())
        return std::nullopt;
    if (it->source != row.ref || it->path != row.path) {
        m_choices.erase(it);
        return std::nullopt;
    }
    return it->choice;
}

void RetryChoices::record(const UpdateService::Target &row, const SourceRef &ref,
                          const std::optional<ReleaseInfo> &preview, Outcome outcome)
{
    if (row.name.isEmpty())
        return;
    if (outcome == Outcome::Failed && preview)
        m_choices.insert(row.name, Record{.choice = {.ref = ref, .preview = *preview}, .source = row.ref, .path = row.path});
    else if (outcome == Outcome::Updated || outcome == Outcome::Cancelled)
        forget(row.name);
}

QCoro::Task<BatchResult> updateBatch(std::vector<UpdateService::Target> targets, std::optional<QStringList> selected,
                                     std::stop_token token, StartUpdate start)
{
    BatchResult result;
    if (selected) {
        QSet<QString> remaining(selected->cbegin(), selected->cend());
        std::erase_if(targets, [&remaining](const auto &target) { return !remaining.remove(target.name); });
        result.skipped = remaining.size();
    }
    const auto total = static_cast<qsizetype>(targets.size());
    for (const auto &[index, target] : std::views::enumerate(targets)) {
        if (token.stop_requested()) {
            result.cancelled += total - index;
            break;
        }
        auto task = start(target, index + 1, total);
        if (!task) {
            ++result.skipped;
            continue;
        }
        switch (co_await *task) {
        case Outcome::Updated: ++result.updated; break;
        case Outcome::Failed: ++result.failed; break;
        case Outcome::Skipped: ++result.skipped; break;
        case Outcome::Cancelled: ++result.cancelled; break;
        }
    }
    co_return result;
}
} // namespace aam::InstallService

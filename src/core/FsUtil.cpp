// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/FsUtil.h"

#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <map>
#include <memory>
#include <ranges>

namespace aam::FsUtil {

Result<void> swapInPlace(const QString &staging, const QString &target)
{
    return swapManyAtomic({FileSwap{.staging = staging, .target = target}});
}

namespace {

struct SwapEntry {
    struct Original {
        std::reference_wrapper<QTemporaryDir> directory;
        QString path;
    };

    QString target;
    std::optional<Original> original;
    bool installed = false;
};

[[nodiscard]] Result<void> rollbackSwaps(const std::vector<SwapEntry> &entries, Error error)
{
    Error::FileRecovery recovery;
    for (const auto &entry : std::views::reverse(entries)) {
        if (entry.installed && !QDir(entry.target).removeRecursively())
            recovery.replacements << entry.target;
        if (entry.original && !QDir().rename(entry.original->path, entry.target)) {
            entry.original->directory.get().setAutoRemove(false);
            recovery.originals.append({.target = entry.target, .savedAt = entry.original->path});
        }
    }
    if (!recovery.originals.isEmpty() || !recovery.replacements.isEmpty()) {
        error.kind = Error::Kind::RecoveryRequired;
        error.fileRecovery = std::move(recovery);
    }
    return std::unexpected(std::move(error));
}

[[nodiscard]] Result<void> checkSwapTargets(const std::vector<FileSwap> &pairs)
{
    for (const auto &pair : pairs) {
        if (QFileInfo(pair.target).isSymLink())
            return std::unexpected(Error::io(QStringLiteral("refusing to replace symlink: %1").arg(pair.target)));
    }
    return {};
}

[[nodiscard]] Result<void> writeJournal(const Journal &journal, const QList<Error::SavedOriginal> &plan)
{
    if (!journal)
        return {};
    return journal(plan);
}
} // namespace

Result<void> swapManyAtomic(const std::vector<FileSwap> &pairs,
                            const std::function<Result<void>()> &finalize, const Journal &journal)
{
    // Keep originals beside the targets so that all moves stay on one volume.
    // The scanner skips their generated, dot-prefixed directories.
    if (const auto checked = checkSwapTargets(pairs); !checked)
        return checked;
    std::vector<SwapEntry> done;
    done.reserve(pairs.size());
    std::map<QString, std::unique_ptr<QTemporaryDir>> asideDirs; // by the target's parent

    QList<Error::SavedOriginal> plan;
    for (const auto &pair : pairs) {
        const auto target = QFileInfo(pair.target).absoluteFilePath();
        QString aside;
        if (QFileInfo::exists(target)) {
            const QString parent = QFileInfo(target).absolutePath();
            auto &dir = asideDirs[parent];
            if (!dir)
                dir = std::make_unique<QTemporaryDir>(parent + QStringLiteral("/.aam-swap-XXXXXX"));
            if (!dir->isValid())
                return rollbackSwaps(done, Error::io(QStringLiteral("cannot move existing aside: %1").arg(target)));
            aside = dir->filePath(QString::number(plan.size()));
        }
        plan.append({.target = target, .savedAt = aside});
    }
    if (auto saved = writeJournal(journal, plan); !saved)
        return saved;
    for (const auto &swap : pairs) {
        const auto &[target, aside] = plan.at(static_cast<qsizetype>(done.size()));
        SwapEntry entry{.target = target, .original = std::nullopt};
        if (!aside.isEmpty()) {
            auto &dir = asideDirs.at(QFileInfo(target).absolutePath());
            if (!QDir().rename(target, aside))
                return rollbackSwaps(done, Error::io(QStringLiteral("cannot move existing aside: %1").arg(target)));
            entry.original = SwapEntry::Original{.directory = *dir, .path = aside};
        }
        entry.installed = swap.staging.has_value() && QDir().rename(*swap.staging, swap.target);
        done.push_back(std::move(entry));
        if (swap.staging.has_value() && !done.back().installed)
            return rollbackSwaps(done, Error::io(QStringLiteral("cannot move into place: %1").arg(target)));
    }
    if (finalize) {
        if (auto result = finalize(); !result)
            return rollbackSwaps(done, std::move(result).error());
    }
    return {};
}

namespace {

enum class Access { Default, OwnerOnly };

Result<void> writeAtomic(const QString &path, const QByteArray &bytes, Access access)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return std::unexpected(Error::io(QStringLiteral("cannot write %1: %2").arg(path, f.errorString())));
    if (access == Access::OwnerOnly
        && !f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        f.cancelWriting();
        return std::unexpected(Error::io(QStringLiteral("cannot restrict access to %1").arg(path)));
    }
    if (f.write(bytes) != bytes.size() || !f.commit())
        return std::unexpected(Error::io(QStringLiteral("cannot write %1: %2").arg(path, f.errorString())));
    return {};
}

} // namespace

ScratchFile::ScratchFile(const QString &nameTemplate)
{
    QTemporaryFile unique(nameTemplate);
    unique.setAutoRemove(false); // this object removes it; `unique` only picks the name
    if (unique.open())
        m_path = unique.fileName();
    // `unique` is destroyed here, which is what actually closes the file.
}

ScratchFile::~ScratchFile()
{
    if (!m_path.isEmpty())
        QFile::remove(m_path);
}

bool ScratchFile::commitAs(const QString &finalPath)
{
    if (m_path.isEmpty() || !QFile::rename(m_path, finalPath))
        return false;
    m_path.clear();
    return true;
}

Result<void> writeFileAtomic(const QString &path, const QByteArray &bytes)
{
    return writeAtomic(path, bytes, Access::Default);
}

Result<void> writeSecretFile(const QString &path, const QByteArray &bytes)
{
    return writeAtomic(path, bytes, Access::OwnerOnly);
}

} // namespace aam::FsUtil

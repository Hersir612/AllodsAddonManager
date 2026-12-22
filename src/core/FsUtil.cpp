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
    return swapManyAtomic({{staging, target}});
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

} // namespace

Result<void> swapManyAtomic(const std::vector<std::pair<QString, QString>> &pairs,
                            const std::function<Result<void>()> &finalize)
{
    // Keep originals beside the targets so that all moves stay on one volume.
    // The scanner skips their generated, dot-prefixed directories.
    std::vector<SwapEntry> done;
    done.reserve(pairs.size());
    std::map<QString, std::unique_ptr<QTemporaryDir>> asideDirs; // by the target's parent

    for (const auto &[staging, target] : pairs) {
        SwapEntry entry{.target = target, .original = std::nullopt};
        if (QFileInfo::exists(target)) {
            const QString parent = QFileInfo(target).absolutePath();
            auto &dir = asideDirs[parent];
            if (!dir)
                dir = std::make_unique<QTemporaryDir>(parent + QStringLiteral("/.aam-swap-XXXXXX"));
            if (!dir->isValid())
                return rollbackSwaps(done, Error::io(QStringLiteral("cannot move existing aside: %1").arg(target)));
            QString aside = dir->filePath(QString::number(done.size()));
            if (!QDir().rename(target, aside))
                return rollbackSwaps(done, Error::io(QStringLiteral("cannot move existing aside: %1").arg(target)));
            entry.original = SwapEntry::Original{.directory = *dir, .path = std::move(aside)};
        }
        entry.installed = QDir().rename(staging, target);
        done.push_back(std::move(entry));
        if (!done.back().installed)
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

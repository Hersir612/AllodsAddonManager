// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"

#include <QByteArray>
#include <QString>

#include <Qt>

#include <expected>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace aam::FsUtil {

inline constexpr Qt::CaseSensitivity kPathCaseSensitivity =
#ifdef Q_OS_WIN
    Qt::CaseInsensitive;
#else
    Qt::CaseSensitive;
#endif

[[nodiscard]] inline QString pathKey(const QString &name)
{
    return kPathCaseSensitivity == Qt::CaseInsensitive ? name.toCaseFolded() : name;
}

struct FileSwap {
    std::optional<QString> staging; // nullopt removes the target
    QString target;
};

// Replace `target` with `staging` (both on the same volume). One swap of swapManyAtomic.
[[nodiscard]] Result<void> swapInPlace(const QString &staging, const QString &target);

// The journal receives every original location (empty for new folders) before
// any target is changed. Symlink targets are refused before journaling.
using Journal = std::function<Result<void>(const QList<Error::SavedOriginal> &)>;

// Swap the FileSwap entries in order and run `finalize` before discarding
// the originals. If a swap or finalize fails, undo the swaps in reverse order.
// If an original cannot be restored, keep it in its generated scratch directory
// and include its recovery path in the error.
[[nodiscard]] Result<void>
swapManyAtomic(const std::vector<FileSwap> &pairs,
               const std::function<Result<void>()> &finalize = {}, const Journal &journal = {});

// Replace `path` with `bytes` atomically: the bytes go to a temporary file in
// the same directory that is renamed over `path` only once fully written and
// flushed, so a failure (full disk, crash) leaves the previous file intact.
[[nodiscard]] Result<void> writeFileAtomic(const QString &path, const QByteArray &bytes);

// writeFileAtomic for a secret (token store, private key): the file is readable
// and writable by its owner only, and is never visible with wider permissions —
// they are set on the temporary file before a byte of the secret is written.
[[nodiscard]] Result<void> writeSecretFile(const QString &path, const QByteArray &bytes);

// A file with a unique name that exists for as long as this object does and is
// removed with it — unless it has been moved to its final name with commitAs().
//
// QTemporaryFile is not used for this on purpose: it keeps its file open for
// the whole of its life (close() does not release the handle), and on Windows a
// file that is open cannot be renamed. Here the file is created, closed, and
// left for others to open by name.
class ScratchFile {
public:
    // Creates the file from `nameTemplate`, a path whose file name contains
    // "XXXXXX" (replaced to make the name unique). isValid() says whether it
    // could be created.
    explicit ScratchFile(const QString &nameTemplate);
    ~ScratchFile();
    ScratchFile(const ScratchFile &) = delete("owns a file on disk");
    ScratchFile &operator=(const ScratchFile &) = delete("owns a file on disk");
    ScratchFile(ScratchFile &&) = delete("owns a file on disk");
    ScratchFile &operator=(ScratchFile &&) = delete("owns a file on disk");

    [[nodiscard]] bool isValid() const noexcept { return !m_path.isEmpty(); }
    [[nodiscard]] const QString &path() const noexcept { return m_path; }

    // Move the file to `finalPath` (same volume) and stop owning it. False, with
    // the file still owned and due for removal, when the move fails — for one,
    // because `finalPath` already exists.
    [[nodiscard]] bool commitAs(const QString &finalPath);

private:
    QString m_path; // empty: nothing to remove
};

} // namespace aam::FsUtil

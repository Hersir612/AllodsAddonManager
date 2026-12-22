// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/CHandle.h"
#include "core/Error.h"

#include <QByteArray>
#include <QIODevice>
#include <QString>

#include <archive.h>
#include <archive_entry.h>

#include <expected>

// libarchive plumbing shared by ArchiveService (addon downloads) and
// BackupService (backup zips). Both read archives that did not come from this
// program, so every helper here bounds what it reads.
namespace aam::ArchiveIo {

using Reader = CHandle<struct archive, archive_read_free>;
using Writer = CHandle<struct archive, archive_write_free>;
using Entry = CHandle<struct archive_entry, archive_entry_free>;

// An addon manifest is a few hundred bytes of XML and a backup manifest a few
// KiB of JSON; 1 MiB is three orders of magnitude of headroom and still nothing
// to hold in memory.
inline constexpr qint64 kMaxManifestBytes = 1LL * 1024 * 1024;

// The largest addons are tens of MiB and a full backup a few hundred. 4 GiB
// stops a decompression bomb from filling the game volume while leaving every
// real archive far below the limit.
inline constexpr qint64 kMaxExtractedBytes = 4LL * 1024 * 1024 * 1024;

// Entry names are kept in memory while an archive is inspected; a real addon
// has hundreds of files, a backup of everything some tens of thousands.
inline constexpr int kMaxEntries = 200'000;

// Bytes still allowed to be written by one extraction.
class ExtractBudget {
public:
    explicit constexpr ExtractBudget(qint64 bytes = kMaxExtractedBytes) noexcept : m_left(bytes) {}

    // False once the archive has produced more than the budget allows.
    [[nodiscard]] constexpr bool take(qint64 bytes) noexcept
    {
        if (bytes < 0 || bytes > m_left)
            return false;
        m_left -= bytes;
        return true;
    }

private:
    qint64 m_left;
};

[[nodiscard]] Result<Reader> openRead(const QString &path);
// The caller keeps the opened device alive until the writer has been destroyed.
[[nodiscard]] Result<Writer> openWriteZip(QIODevice &output);

// Advance to the next entry. True with `entry` set; false at the end of the
// archive; an Error when the archive is damaged — which must not be mistaken
// for its end, or half an archive would pass for a whole one. (A warning, such
// as a name that does not convert to the locale, still yields the entry.)
[[nodiscard]] Result<bool> nextEntry(struct archive *a, struct archive_entry *&entry);

// The entry's path with '\' folded to '/' and any leading "./" or "/" removed.
// The result is still untrusted: it may contain "..", ':' and the like.
[[nodiscard]] QString entryName(struct archive_entry *entry);

[[nodiscard]] bool isDirectory(struct archive_entry *entry, const QString &name);

// The current entry's bytes; Error::parse when it is larger than `maxBytes`.
[[nodiscard]] Result<QByteArray> readEntry(struct archive *a, qint64 maxBytes);

// Stream the current entry to `outPath` (parent directory must exist). Fails on
// a short write, a read error, or when `budget` runs out; a partial file is
// removed.
[[nodiscard]] Result<void> extractEntry(struct archive *a, const QString &outPath,
                                                      ExtractBudget &budget);

} // namespace aam::ArchiveIo

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ArchiveIo.h"

#include <QByteArray>
#include <QFile>
#include <QList>
#include <QString>


#include <utility>

namespace aam::test {

// Writes a zip with the given (entry name, bytes) pairs. Entry names are written
// verbatim — tests use that to craft hostile archives.
[[nodiscard]] inline bool makeZip(const QString &path,
                                  const QList<std::pair<QString, QByteArray>> &entries)
{
    const ArchiveIo::Writer writer(archive_write_new());
    struct archive *a = writer.get();
    archive_write_set_format_zip(a);
    bool ok = archive_write_open_filename(a, QFile::encodeName(path).constData()) == ARCHIVE_OK;
    for (const auto &[name, data] : entries) {
        if (!ok)
            break;
        const ArchiveIo::Entry entry(archive_entry_new());
        archive_entry_set_pathname_utf8(entry.get(), name.toUtf8().constData());
        archive_entry_set_size(entry.get(), data.size());
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), 0644);
        ok = archive_write_header(a, entry.get()) == ARCHIVE_OK
            && archive_write_data(a, data.constData(), static_cast<size_t>(data.size())) == data.size();
    }
    return archive_write_close(a) == ARCHIVE_OK && ok;
}

[[nodiscard]] inline QByteArray manifest(const QString &name)
{
    return QStringLiteral("<UIAddon><Name>%1</Name><Version>1.0</Version></UIAddon>")
        .arg(name.toHtmlEscaped())
        .toUtf8();
}

inline constexpr QLatin1StringView kManifestFile("AddonDesc.(UIAddon).xdb");

} // namespace aam::test

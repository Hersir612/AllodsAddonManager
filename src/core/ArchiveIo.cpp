// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/ArchiveIo.h"

#include <QFile>

#include <cstddef>
#include <utility>

namespace aam::ArchiveIo {

namespace {

constexpr std::size_t kReadBlock = 16384;

QString lastError(struct archive *a)
{
    const char *msg = archive_error_string(a);
    return msg ? QString::fromUtf8(msg) : QStringLiteral("unknown error");
}

} // namespace

Result<Reader> openRead(const QString &path)
{
    Reader a(archive_read_new());
    if (!a)
        return std::unexpected(Error::io(QStringLiteral("out of memory opening archive")));
    archive_read_support_format_all(a.get());
    archive_read_support_filter_all(a.get());
    // The wide-char open on Windows so non-ASCII install paths (e.g.
    // "...\Аллоды Онлайн\...") work; elsewhere the local-8-bit path is correct.
#ifdef Q_OS_WIN
    const int rc = archive_read_open_filename_w(a.get(), path.toStdWString().c_str(), kReadBlock);
#else
    const int rc = archive_read_open_filename(a.get(), QFile::encodeName(path).constData(), kReadBlock);
#endif
    // libarchive could not make sense of the file: that is bad input, not a
    // failing disk.
    if (rc != ARCHIVE_OK)
        return std::unexpected(Error::parse(lastError(a.get())));
    return a;
}

Result<Writer> openWriteZip(QIODevice &output)
{
    Writer a(archive_write_new());
    if (!a)
        return std::unexpected(Error::io(QStringLiteral("out of memory creating archive")));
    const auto write = [](struct archive *, void *context, const void *data, std::size_t bytes) -> la_ssize_t {
        if (!std::in_range<la_ssize_t>(bytes) || !std::in_range<qint64>(bytes))
            return -1;
        const auto count = static_cast<qint64>(bytes);
        auto &device = *static_cast<QIODevice *>(context);
        if (device.write(static_cast<const char *>(data), count) != count)
            return -1;
        return static_cast<la_ssize_t>(bytes);
    };
    if (archive_write_set_format_zip(a.get()) != ARCHIVE_OK
        || archive_write_set_format_option(a.get(), "zip", "hdrcharset", "UTF-8") != ARCHIVE_OK
        || archive_write_set_bytes_in_last_block(a.get(), 1) != ARCHIVE_OK
        || archive_write_open(a.get(), &output, nullptr, write, nullptr) != ARCHIVE_OK)
        return std::unexpected(Error::io(lastError(a.get())));
    return a;
}

Result<bool> nextEntry(struct archive *a, struct archive_entry *&entry)
{
    switch (archive_read_next_header(a, &entry)) {
    case ARCHIVE_OK:
    case ARCHIVE_WARN:
        return true;
    case ARCHIVE_EOF:
        return false;
    default:
        return std::unexpected(Error::parse(QStringLiteral("damaged archive: %1").arg(lastError(a))));
    }
}

QString entryName(struct archive_entry *entry)
{
    const char *utf8 = archive_entry_pathname_utf8(entry);
    const char *local = utf8 ? nullptr : archive_entry_pathname(entry);
    QString s = utf8 ? QString::fromUtf8(utf8) : QString::fromLocal8Bit(local ? local : "");
    s.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (s.startsWith(QLatin1String("./")))
        s = s.mid(2);
    while (s.startsWith(QLatin1Char('/')))
        s = s.mid(1);
    return s;
}

bool isDirectory(struct archive_entry *entry, const QString &name)
{
    return archive_entry_filetype(entry) == AE_IFDIR || name.endsWith(QLatin1Char('/'));
}

Result<QByteArray> readEntry(struct archive *a, qint64 maxBytes)
{
    QByteArray out;
    const void *block = nullptr;
    std::size_t size = 0;
    la_int64_t offset = 0;
    int r = ARCHIVE_OK;
    while ((r = archive_read_data_block(a, &block, &size, &offset)) == ARCHIVE_OK) {
        if (std::cmp_greater(size ,maxBytes - out.size()))
            return std::unexpected(Error::parse(QStringLiteral("archive entry is implausibly large")));
        out.append(static_cast<const char *>(block), static_cast<qsizetype>(size));
    }
    if (r != ARCHIVE_EOF)
        return std::unexpected(Error::io(lastError(a)));
    return out;
}

Result<void> extractEntry(struct archive *a, const QString &outPath,
                                        ExtractBudget &budget)
{
    QFile out(outPath);
    if (!out.open(QIODevice::WriteOnly))
        return std::unexpected(Error::io(QStringLiteral("cannot write %1").arg(outPath)));

    const auto fail = [&out](Error e) -> Result<void> {
        out.close();
        out.remove();
        return std::unexpected(std::move(e));
    };

    const void *block = nullptr;
    std::size_t size = 0;
    la_int64_t offset = 0;
    int r = ARCHIVE_OK;
    while ((r = archive_read_data_block(a, &block, &size, &offset)) == ARCHIVE_OK) {
        const auto n = static_cast<qint64>(size);
        if (!budget.take(n))
            return fail(Error::parse(QStringLiteral("archive unpacks to an implausible size")));
        // A short write is a full disk; carrying on would install a truncated file.
        if (out.write(static_cast<const char *>(block), n) != n)
            return fail(Error::io(QStringLiteral("cannot write %1: %2").arg(outPath, out.errorString())));
    }
    if (r != ARCHIVE_EOF)
        return fail(Error::io(QStringLiteral("read error extracting %1: %2").arg(outPath, lastError(a))));
    if (!out.flush())
        return fail(Error::io(QStringLiteral("cannot write %1: %2").arg(outPath, out.errorString())));
    out.close();
    if (out.error() != QFileDevice::NoError)
        return fail(Error::io(QStringLiteral("cannot close %1: %2").arg(outPath, out.errorString())));
    return {};
}

} // namespace aam::ArchiveIo

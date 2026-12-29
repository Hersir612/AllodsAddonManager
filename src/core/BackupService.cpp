// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/BackupService.h"

#include "core/ArchiveIo.h"
#include "core/FolderName.h"
#include "core/FsUtil.h"

#include <QDir>
#include <QDirListing>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>

#include <algorithm>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

namespace aam {

namespace {

constexpr qint64 kChunk = 64LL * 1024;

QString clean(const QString &p) { return QDir::cleanPath(p); }

// The ZIP or its parent directories may not exist yet. Resolve the longest
// existing prefix before comparing, including aliases of the Addons directory.
[[nodiscard]] QString resolvedPath(QString path)
{
    QStringList tail;
    for (;;) {
        const QFileInfo info(path);
        const auto canonical = info.canonicalFilePath();
        if (!canonical.isEmpty()) {
            path = canonical;
            break;
        }
        const auto parent = info.path();
        if (parent == path)
            break;
        tail.prepend(info.fileName());
        path = parent;
    }
    return clean(QDir(path).absoluteFilePath(tail.join(u'/')));
}

class ArchiveLocation {
public:
    explicit ArchiveLocation(const QString &path)
        : m_absolute(clean(QFileInfo(path).absoluteFilePath())), m_resolved(resolvedPath(path))
    {}

    [[nodiscard]] Result<void> check(const QString &root, const QString &folder) const
    {
        const auto absolute = clean(QDir(root).absoluteFilePath(folder));
        if (!inside(m_absolute, absolute) && !inside(m_resolved, resolvedPath(absolute)))
            return {};
        Error error;
        error.kind = Error::Kind::BackupLocation;
        error.message = QStringLiteral("Move the ZIP outside the selected Addons and Configs folders: %1")
                            .arg(absolute);
        return std::unexpected(std::move(error));
    }

private:
    [[nodiscard]] static bool inside(const QString &path, const QString &folder)
    {
        return path.compare(folder, FsUtil::kPathCaseSensitivity) == 0
            || path.startsWith(folder + u'/', FsUtil::kPathCaseSensitivity);
    }

    QString m_absolute;
    QString m_resolved;
};

// Write one in-memory blob as a regular file entry.
bool writeBlob(struct archive *a, const QString &entryName, const QByteArray &data)
{
    const ArchiveIo::Entry e(archive_entry_new());
    if (!e)
        return false;
    archive_entry_set_pathname_utf8(e.get(), entryName.toUtf8().constData());
    archive_entry_set_size(e.get(), data.size());
    archive_entry_set_filetype(e.get(), AE_IFREG);
    archive_entry_set_perm(e.get(), 0644);
    if (archive_write_header(a, e.get()) != ARCHIVE_OK)
        return false;
    return data.isEmpty()
        || archive_write_data(a, data.constData(), static_cast<size_t>(data.size())) == data.size();
}

// Stream a file from disk into the archive under `entryName` (64 KB chunks, so
// large textures don't load whole into RAM). The entry header promises `size`
// bytes, so a file that reads short (an I/O error, or one truncated meanwhile)
// is a failure, not a shorter entry.
bool writeFile(struct archive *a, const QString &entryName, const QString &diskPath)
{
    QFile in(diskPath);
    if (!in.open(QIODevice::ReadOnly))
        return false;
    const qint64 size = in.size();

    const ArchiveIo::Entry e(archive_entry_new());
    if (!e)
        return false;
    archive_entry_set_pathname_utf8(e.get(), entryName.toUtf8().constData());
    archive_entry_set_size(e.get(), size);
    archive_entry_set_filetype(e.get(), AE_IFREG);
    archive_entry_set_perm(e.get(), 0644);
    if (archive_write_header(a, e.get()) != ARCHIVE_OK)
        return false;
    qint64 copied = 0;
    while (copied < size) {
        const QByteArray buf = in.read(std::min(kChunk, size - copied));
        if (buf.isEmpty())
            return false; // read error or the file shrank
        if (archive_write_data(a, buf.constData(), static_cast<size_t>(buf.size())) != buf.size())
            return false;
        copied += buf.size();
    }
    return true;
}

// Relative file paths (forward-slashed) under `base`, recursively. Empty if the
// directory doesn't exist.
QStringList relFiles(const QString &base)
{
    QStringList out;
    const QDir root(clean(base));
    // Regular files only, hidden ones included. Symbolic links are neither
    // followed nor listed (ResolveSymlinks is off, so a link is not a "file"):
    // a link could lead anywhere on the disk and its target is not the addon's.
    using F = QDirListing::IteratorFlag;
    for (const auto &entry : QDirListing(root.path(), F::FilesOnly | F::IncludeHidden | F::Recursive)) {
        if (!entry.isSymLink())
            out << root.relativeFilePath(entry.filePath());
    }
    out.sort(); // deterministic archive ordering
    return out;
}

enum class Section { Addons, Configs };

// One file of a backup: which tree it belongs to, whose it is, and where in it.
struct BackupPath {
    Section section = Section::Addons;
    FolderName addon;
    QString rel; // passed isSafeRelativePath
};

// Where an archive entry belongs.
//   nullopt  — not backup payload: the manifest, a directory marker, or a file
//              outside Addons/ and Configs/ (ignored).
//   error    — inside Addons/ or Configs/ but not a path this program would
//              ever write ("..", a hidden or device name, a stream colon…). A
//              backup with such an entry is refused whole: restoring it minus
//              the entry would hand back something other than what was saved.
Result<std::optional<BackupPath>> classify(const QString &name, bool isDir)
{
    Section section = Section::Addons;
    QStringView rest;
    if (name.startsWith(QLatin1StringView(BackupService::kAddonsPrefix))) {
        rest = QStringView(name).sliced(BackupService::kAddonsPrefix.size());
    } else if (name.startsWith(QLatin1StringView(BackupService::kConfigsPrefix))) {
        section = Section::Configs;
        rest = QStringView(name).sliced(BackupService::kConfigsPrefix.size());
    } else {
        return std::nullopt;
    }
    if (isDir && rest.endsWith(u'/'))
        rest.chop(1);

    const qsizetype slash = rest.indexOf(u'/');
    const QStringView addonPart = slash < 0 ? rest : rest.first(slash);
    const QStringView rel = slash < 0 ? QStringView() : rest.sliced(slash + 1);

    const auto unsafe = [&name] {
        return std::unexpected(
            Error::parse(QStringLiteral("backup contains an unsafe path: %1").arg(name)));
    };
    if (addonPart.isEmpty() && rel.isEmpty())
        return isDir ? Result<std::optional<BackupPath>>(std::nullopt) : unsafe();
    auto addon = FolderName::parse(addonPart);
    if (!addon)
        return unsafe();
    if (rel.isEmpty()) // "Addons/Foo" itself: fine as a directory, meaningless as a file
        return isDir ? Result<std::optional<BackupPath>>(std::nullopt) : unsafe();
    if (!isSafeRelativePath(rel))
        return unsafe();
    if (isDir)
        return std::nullopt;
    return BackupPath{.section = section, .addon = std::move(*addon), .rel = rel.toString()};
}

} // namespace

QString BackupService::configsRootFor(const QString &addonsRoot)
{
    // Addons and Configs are siblings under data/Mods, so the settings root is
    // the addons root's parent + "/Configs" regardless of the addons folder name.
    const QString p = clean(addonsRoot);
    if (p.isEmpty())
        return {};
    return clean(QFileInfo(p).dir().filePath(QStringLiteral("Configs")));
}

QString BackupService::modsRootFor(const QString &addonsRoot)
{
    const QString p = clean(addonsRoot);
    if (p.isEmpty())
        return {};
    return clean(QFileInfo(p).path());
}

namespace {

// One addon of a backup in the making: what to store for it and from where.
struct BackupPlan {
    BackupService::Item item;
    QStringList addonFiles;  // rel paths under Addons/<name>
    QStringList configFiles; // rel paths under Configs/<name>
};

// What there is on disk for each requested item. Items with nothing to store —
// or whose name is not a plain folder name, which has no addon behind it — are
// left out, like a missing addon.
Result<std::vector<BackupPlan>> planBackup(const QString &addonsRoot, const QString &configsRoot,
                                           const std::vector<BackupService::Item> &items, const ArchiveLocation &zip)
{
    std::vector<BackupPlan> plans;
    for (const auto &it : items) {
        if (!FolderName::parse(it.name))
            continue;
        if (auto safe = zip.check(addonsRoot, it.name); !safe)
            return std::unexpected(safe.error());
        if (auto safe = zip.check(configsRoot, it.name); !safe)
            return std::unexpected(safe.error());
        BackupPlan p{.item = it,
                     .addonFiles = relFiles(addonsRoot + QLatin1Char('/') + it.name),
                     .configFiles = relFiles(configsRoot + QLatin1Char('/') + it.name),};
        // Restore refuses a backup with a path it would not write. A file with
        // such a name can exist on disk (a ':' or a trailing dot under Linux), so
        // it is reported now, by name, rather than baked into a backup that can
        // never be restored.
        for (const QStringList *files : {&p.addonFiles, &p.configFiles}) {
            const auto bad = std::ranges::find_if_not(*files, isSafeRelativePath);
            if (bad != files->end())
                return std::unexpected(Error::io(
                    QStringLiteral("cannot back up %1: the file name \"%2\" is not portable").arg(it.name, *bad)));
        }
        if (!p.addonFiles.isEmpty() || !p.configFiles.isEmpty())
            plans.push_back(std::move(p));
    }
    return plans;
}

QByteArray manifestJson(const std::vector<BackupPlan> &plans, const QString &toolVersion)
{
    QJsonArray addons;
    for (const auto &p : plans) {
        QJsonObject o;
        o.insert(QStringLiteral("name"), p.item.name);
        o.insert(QStringLiteral("version"), p.item.version);
        if (p.item.source.isValid())
            o.insert(QStringLiteral("source"), p.item.source.toJson());
        o.insert(QStringLiteral("hasFiles"), !p.addonFiles.isEmpty());
        o.insert(QStringLiteral("hasConfig"), !p.configFiles.isEmpty());
        addons.append(o);
    }
    QJsonObject manifest;
    manifest.insert(QStringLiteral("schema"), BackupService::kSchema);
    manifest.insert(QStringLiteral("tool"), QStringLiteral("allods-addon-manager"));
    manifest.insert(QStringLiteral("toolVersion"), toolVersion);
    manifest.insert(QStringLiteral("createdAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    manifest.insert(QStringLiteral("addons"), addons);
    return QJsonDocument(manifest).toJson(QJsonDocument::Indented);
}

// Counts files as they are written and lets the caller's callback cancel.
class FileProgress {
public:
    FileProgress(const BackupService::Progress &callback, qint64 total) : m_callback(callback), m_total(total) {}

    // One more file done. False when the caller asked to stop.
    [[nodiscard]] bool step()
    {
        ++m_done;
        return !m_callback || m_callback(m_done, m_total);
    }
    [[nodiscard]] qint64 done() const noexcept { return m_done; }

private:
    const BackupService::Progress &m_callback;
    qint64 m_total;
    qint64 m_done = 0;
};

// Where one tree of an addon is read from and stored under.
struct TreeCopy {
    QString diskBase;  // <root>/<name> on disk
    QString zipPrefix; // "Addons/<name>/" or "Configs/<name>/" in the archive
};

// Add every file of one tree to the archive.
Result<void> writeTree(struct archive *a, const TreeCopy &tree, const QStringList &files,
                       FileProgress &progress)
{
    for (const QString &rel : files) {
        const QString disk = tree.diskBase + QLatin1Char('/') + rel;
        if (!writeFile(a, tree.zipPrefix + rel, disk))
            return std::unexpected(Error::io(QStringLiteral("cannot add %1 to backup").arg(disk)));
        if (!progress.step())
            return std::unexpected(Error::cancelled(QStringLiteral("backup cancelled")));
    }
    return {};
}

// Write the manifest and every planned file, then finalise the archive.
Result<void> writeBackup(struct archive *a, const std::vector<BackupPlan> &plans, const QString &addonsRoot,
                         const QString &configsRoot, const QString &toolVersion, FileProgress &progress)
{
    if (!writeBlob(a, BackupService::kManifestName, manifestJson(plans, toolVersion)))
        return std::unexpected(Error::io(QStringLiteral("cannot write backup manifest")));
    for (const auto &p : plans) {
        const QString name = p.item.name + QLatin1Char('/');
        if (auto e = writeTree(a, {.diskBase = addonsRoot + QLatin1Char('/') + p.item.name,
                                   .zipPrefix = BackupService::kAddonsPrefix + name,},
                               p.addonFiles, progress);
            !e)
            return e;
        if (auto e = writeTree(a, {.diskBase = configsRoot + QLatin1Char('/') + p.item.name,
                                   .zipPrefix = BackupService::kConfigsPrefix + name,},
                               p.configFiles, progress);
            !e)
            return e;
    }
    if (archive_write_close(a) != ARCHIVE_OK) {
        const char *msg = archive_error_string(a);
        return std::unexpected(Error::io(QStringLiteral("failed to finalize backup: %1")
                                             .arg(msg ? QString::fromUtf8(msg) : QStringLiteral("unknown error"))));
    }
    return {};
}

} // namespace

Result<BackupService::Summary> BackupService::backup(
    const QString &addonsRoot, const std::vector<Item> &items, const QString &destZip,
    const QString &toolVersion, const Progress &progress, Publish publish)
{
    const QString configsRoot = configsRootFor(addonsRoot);
    const auto planned = planBackup(addonsRoot, configsRoot, items, ArchiveLocation(destZip));
    if (!planned)
        return std::unexpected(planned.error());
    const std::vector<BackupPlan> &plans = *planned;
    if (plans.empty())
        return std::unexpected(
            Error::notFound(QStringLiteral("no addon files or settings found to back up")));
    const qint64 total = std::ranges::fold_left(plans, qint64{0}, [](qint64 sum, const BackupPlan &p) {
        return sum + p.addonFiles.size() + p.configFiles.size();
    });

    // The writer borrows the device. It closes the ZIP before QSaveFile
    // publishes it, so a failed final write or cancellation keeps the old ZIP.
    const auto directory = QFileInfo(destZip).absoluteDir();
    if (!QDir().mkpath(directory.path()))
        return std::unexpected(Error::io(QStringLiteral("cannot create backup: %1").arg(destZip)));
    std::optional<FsUtil::ScratchFile> scratch;
    if (publish == Publish::CreateNew) {
        scratch.emplace(directory.filePath(QStringLiteral(".aam-backup-XXXXXX")));
        if (!scratch->isValid())
            return std::unexpected(Error::io(QStringLiteral("cannot stage backup: %1").arg(destZip)));
    }
    QSaveFile output(scratch ? scratch->path() : destZip);
    if (!output.open(QIODevice::WriteOnly))
        return std::unexpected(Error::io(QStringLiteral("cannot create backup: %1").arg(destZip)));
    auto writer = ArchiveIo::openWriteZip(output);
    if (!writer)
        return std::unexpected(writer.error());

    FileProgress counter(progress, total);
    if (auto written = writeBackup(writer->get(), plans, addonsRoot, configsRoot, toolVersion, counter); !written)
        return std::unexpected(written.error());
    writer->reset();
    if (!output.flush() || !output.commit())
        return std::unexpected(Error::io(output.errorString()));
    if (scratch && !scratch->commitAs(destZip))
        return std::unexpected(Error::io(QStringLiteral("cannot publish new backup: %1").arg(destZip)));

    Summary r;
    r.path = clean(destZip);
    r.addonCount = std::saturating_cast<int>(std::ranges::count_if(plans, [](const BackupPlan &p) {
        return !p.addonFiles.isEmpty();
    }));
    r.fileCount = std::saturating_cast<int>(counter.done());
    return r;
}

namespace {

// What the archive's entries say it holds, before the manifest is consulted.
struct ScannedEntries {
    std::optional<QByteArray> manifestBytes;
    QSet<QString> withFiles;
    QSet<QString> withConfig;
    int fileCount = 0;
};

[[nodiscard]] Result<ScannedEntries> scanEntries(struct archive *a, const std::stop_token &token)
{
    ScannedEntries scan;
    QHash<QString, QString> spellings; // case-folded addon name → the spelling first seen
    struct archive_entry *entry = nullptr;
    for (;;) {
        if (token.stop_requested())
            return std::unexpected(Error::cancelled());
        const auto more = ArchiveIo::nextEntry(a, entry);
        if (!more)
            return std::unexpected(more.error());
        if (!*more)
            break;
        const QString name = ArchiveIo::entryName(entry);
        if (name == BackupService::kManifestName) {
            if (scan.manifestBytes)
                return std::unexpected(Error::parse(QStringLiteral("duplicate backup manifest")));
            auto bytes = ArchiveIo::readEntry(a, ArchiveIo::kMaxManifestBytes);
            if (!bytes)
                return std::unexpected(bytes.error());
            scan.manifestBytes = std::move(*bytes);
            continue;
        }
        const auto where = classify(name, ArchiveIo::isDirectory(entry, name));
        if (!where)
            return std::unexpected(where.error());
        if (!*where)
            continue;
        if (scan.fileCount >= ArchiveIo::kMaxEntries)
            return std::unexpected(Error::parse(QStringLiteral("backup has too many entries")));
        ++scan.fileCount;
        // "Foo" and "foo" are one folder on Windows. Restoring both would stage
        // them into one directory and then swap it in twice, the second swap
        // undoing the first: such a backup is refused.
        const QString addon = (*where)->addon.toString();
        const QString &spelling = *spellings.tryEmplace(addon.toCaseFolded(), addon).iterator;
        if (spelling != addon)
            return std::unexpected(Error::parse(
                QStringLiteral("backup names one addon in two spellings: %1 and %2").arg(spelling, addon)));
        ((*where)->section == Section::Addons ? scan.withFiles : scan.withConfig).insert(addon);
    }
    return scan;
}

// Fill `contents` and `byName` from the manifest — authoritative for version,
// source and timestamp. Only names that can have entries behind them are listed.
Result<void> readManifest(const QByteArray &bytes, BackupService::Contents &contents,
                          QMap<QString, BackupService::Entry> &byName)
{
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject())
        return std::unexpected(Error::parse(QStringLiteral("invalid backup manifest")));
    const QJsonObject root = document.object();
    contents.schema = root.value(QStringLiteral("schema")).toInt();
    // A later layout may route entries differently; restoring it by today's
    // rules could put files in the wrong place.
    if (contents.schema > BackupService::kSchema)
        return std::unexpected(
            Error::parse(QStringLiteral("this backup was made by a newer version of the manager")));
    if (contents.schema != BackupService::kSchema || !root.value(QStringLiteral("addons")).isArray())
        return std::unexpected(Error::parse(QStringLiteral("invalid backup manifest layout")));
    contents.toolVersion = root.value(QStringLiteral("toolVersion")).toString();
    contents.createdAt = QDateTime::fromString(root.value(QStringLiteral("createdAt")).toString(), Qt::ISODate);
    for (const auto &v : root.value(QStringLiteral("addons")).toArray()) {
        const QJsonObject o = v.toObject();
        BackupService::Entry e;
        e.name = o.value(QStringLiteral("name")).toString();
        if (!FolderName::parse(e.name))
            continue;
        e.version = o.value(QStringLiteral("version")).toString();
        const QJsonValue source = o.value(QStringLiteral("source"));
        if (source.isObject()) {
            const auto src = SourceRef::fromJson(source.toObject());
            if (src)
                e.source = *src;
        }
        byName.insert(e.name, e);
    }
    return {};
}

} // namespace

Result<BackupService::Contents> BackupService::inspect(const QString &zipPath, const std::stop_token &token)
{
    if (token.stop_requested())
        return std::unexpected(Error::cancelled());
    auto reader = ArchiveIo::openRead(zipPath);
    if (!reader)
        return std::unexpected(
            Error::parse(QStringLiteral("cannot open backup: %1").arg(reader.error().message)));
    const auto scan = scanEntries(reader->get(), token);
    if (!scan)
        return std::unexpected(scan.error());

    Contents contents;
    contents.fileCount = scan->fileCount;
    QMap<QString, Entry> byName; // ordered for stable output
    if (scan->manifestBytes) {
        if (auto e = readManifest(*scan->manifestBytes, contents, byName); !e)
            return std::unexpected(e.error());
    }
    // Cross-check / fill from actual entries (also covers a manifest-less zip).
    const auto names = scan->withFiles + scan->withConfig;
    if (names.isEmpty())
        return std::unexpected(
            Error::parse(QStringLiteral("not an addon backup (no Addons/ or Configs/ entries)")));
    for (const QString &n : names) {
        if (token.stop_requested())
            return std::unexpected(Error::cancelled());
        if (!byName.contains(n)) {
            Entry e;
            e.name = n;
            byName.insert(n, e);
        }
    }
    for (auto &e : byName) {
        if (token.stop_requested())
            return std::unexpected(Error::cancelled());
        e.hasFiles = scan->withFiles.contains(e.name);
        e.hasConfig = scan->withConfig.contains(e.name);
        contents.entries.push_back(e);
    }
    return contents;
}

namespace {

// The exact set of folders a successful restore must replace.
struct RestorePlan {
    QSet<QString> files;
    QSet<QString> settings;

    bool operator==(const RestorePlan &) const = default;
};

[[nodiscard]] RestorePlan availableParts(const BackupService::Contents &contents, const QStringList &names)
{
    RestorePlan plan;
    for (const auto &entry : contents.entries) {
        if (!names.isEmpty() && !names.contains(entry.name))
            continue;
        if (entry.hasFiles)
            plan.files.insert(entry.name);
        if (entry.hasConfig)
            plan.settings.insert(entry.name);
    }
    return plan;
}

[[nodiscard]] RestorePlan requestedParts(const BackupService::Selection &selection)
{
    RestorePlan plan;
    for (auto it = selection.cbegin(); it != selection.cend(); ++it) {
        if (*it != BackupService::Parts::Settings)
            plan.files.insert(it.key());
        if (*it != BackupService::Parts::Files)
            plan.settings.insert(it.key());
    }
    return plan;
}

[[nodiscard]] Result<RestorePlan> planRestore(const BackupService::Contents &contents, const QStringList &names,
                                               const std::optional<BackupService::Selection> &selection,
                                               const ArchiveLocation &zip, const QString &addonsRoot, const QString &configsRoot)
{
    const auto available = availableParts(contents, names);
    for (const auto &name : names)
        if (!available.files.contains(name) && !available.settings.contains(name))
            return std::unexpected(Error::notFound(QStringLiteral("addon missing from backup: %1").arg(name)));
    auto wanted = selection ? requestedParts(*selection) : available;
    if (!available.files.contains(wanted.files) || !available.settings.contains(wanted.settings))
        return std::unexpected(Error::notFound(QStringLiteral("requested components missing from backup")));
    if (wanted.files.isEmpty() && wanted.settings.isEmpty())
        return std::unexpected(Error::notFound(QStringLiteral("no requested components in backup")));

    for (const auto &name : wanted.files)
        if (auto safe = zip.check(addonsRoot, name); !safe)
            return std::unexpected(safe.error());
    for (const auto &name : wanted.settings)
        if (auto safe = zip.check(configsRoot, name); !safe)
            return std::unexpected(safe.error());
    return wanted;
}

[[nodiscard]] Result<RestorePlan> stageEntries(struct archive *a, const RestorePlan &wanted,
                                               const std::optional<QString> &addonsStage,
                                               const std::optional<QString> &configsStage, FileProgress &progress)
{
    RestorePlan staged;
    ArchiveIo::ExtractBudget budget;
    struct archive_entry *entry = nullptr;
    for (;;) {
        const auto more = ArchiveIo::nextEntry(a, entry);
        if (!more)
            return std::unexpected(more.error());
        if (!*more)
            break;
        const QString name = ArchiveIo::entryName(entry);
        const auto where = classify(name, ArchiveIo::isDirectory(entry, name));
        if (!where)
            return std::unexpected(where.error());
        if (!*where)
            continue; // manifest, directory marker or unknown entry
        const BackupPath &path = **where;
        const QString addon = path.addon.toString();
        const bool isConfig = path.section == Section::Configs;
        const auto &dir = isConfig ? configsStage : addonsStage;
        const auto &names = isConfig ? wanted.settings : wanted.files;
        if (!dir || !names.contains(addon))
            continue;

        const QString base = *dir;
        const QString outPath = base + QLatin1Char('/') + addon + QLatin1Char('/') + path.rel;
        if (!QDir().mkpath(QFileInfo(outPath).absolutePath()))
            return std::unexpected(Error::io(QStringLiteral("cannot prepare %1").arg(outPath)));
        if (auto e = ArchiveIo::extractEntry(a, outPath, budget); !e)
            return std::unexpected(e.error());
        (isConfig ? staged.settings : staged.files).insert(addon);
        if (!progress.step())
            return std::unexpected(Error::cancelled(QStringLiteral("restore cancelled")));
    }
    return staged;
}

// A selective restore can be much smaller than the ZIP. Actual writes to
// staging determine whether there is enough room before any folder is swapped.
[[nodiscard]] Result<std::optional<QTemporaryDir>> prepare(const QString &root, const QSet<QString> &names)
{
    if (names.isEmpty())
        return std::nullopt;
    if (!QDir().mkpath(root))
        return std::unexpected(Error::io(QStringLiteral("cannot create %1").arg(root)));
    QTemporaryDir dir(QDir(root).filePath(QStringLiteral(".aam-restore.XXXXXX")));
    if (!dir.isValid())
        return std::unexpected(Error::io(QStringLiteral("cannot write to %1").arg(root)));
    return dir;
}

} // namespace

Result<BackupService::PreparedRestore> BackupService::prepareRestore(
    const QString &zipPath, const QString &root, const QStringList &names,
    const std::optional<Selection> &selection, const Progress &progress, const std::stop_token &token)
{
    if (root.trimmed().isEmpty())
        return std::unexpected(Error::io(QStringLiteral("the Addons folder is not set")));
    const auto addonsRoot = clean(root);
    const auto contents = inspect(zipPath, token);
    if (!contents)
        return std::unexpected(contents.error());
    FileProgress counter(progress, contents->fileCount);
    const auto configsRoot = configsRootFor(addonsRoot);
    const auto plan = planRestore(*contents, names, selection, ArchiveLocation(zipPath), addonsRoot, configsRoot);
    if (!plan)
        return std::unexpected(plan.error());
    const auto &wanted = *plan;
    auto addons = prepare(addonsRoot, wanted.files);
    if (!addons)
        return std::unexpected(addons.error());
    auto configs = prepare(configsRoot, wanted.settings);
    if (!configs)
        return std::unexpected(configs.error());
    const auto addonsStage = addons->has_value() ? std::optional((*addons)->path()) : std::nullopt;
    const auto configsStage = configs->has_value() ? std::optional((*configs)->path()) : std::nullopt;
    PreparedRestore staging(std::move(*addons), std::move(*configs));

    auto reader = ArchiveIo::openRead(zipPath);
    if (!reader)
        return std::unexpected(reader.error());
    const auto staged = stageEntries(reader->get(), wanted, addonsStage, configsStage, counter);
    if (!staged)
        return std::unexpected(staged.error());
    if (archive_read_close(reader->get()) != ARCHIVE_OK)
        return std::unexpected(Error::io(QStringLiteral("cannot close backup: %1").arg(zipPath)));
    reader->reset();

    // The ZIP may have changed between inspection and extraction. No live
    // folder is touched until all requested components are ready to swap.
    if (*staged != wanted)
        return std::unexpected(Error::notFound(QStringLiteral("backup changed during restore")));
    for (auto entry : contents->entries) {
        std::optional<FsUtil::FileSwap> filesSwap;
        std::optional<FsUtil::FileSwap> configSwap;
        if (staged->files.contains(entry.name) && addonsStage) {
            filesSwap = FsUtil::FileSwap{.staging = QDir(*addonsStage).filePath(entry.name),
                                         .target = QDir(addonsRoot).filePath(entry.name),
            };
        }
        if (staged->settings.contains(entry.name) && configsStage) {
            configSwap = FsUtil::FileSwap{.staging = QDir(*configsStage).filePath(entry.name),
                                          .target = QDir(configsRoot).filePath(entry.name),
            };
        }
        staging.add(std::move(entry), std::move(filesSwap), std::move(configSwap));
    }
    return staging;
}

namespace {
Result<QList<BackupService::Entry>> commitRestore(const BackupService::PreparedRestore &staging)
{
    if (auto result = FsUtil::swapManyAtomic(staging.swaps()); !result)
        return std::unexpected(result.error());
    return staging.entries();
}
} // namespace

Result<QList<BackupService::Entry>> BackupService::restore(
    const QString &zipPath, const QString &addonsRoot, const QStringList &names,
    const Progress &progress)
{
    return prepareRestore(zipPath, addonsRoot, names, {}, progress).and_then(commitRestore);
}

Result<QList<BackupService::Entry>> BackupService::restoreSelected(
    const QString &zipPath, const QString &addonsRoot, const Selection &selection,
    const Progress &progress)
{
    return prepareRestore(zipPath, addonsRoot, {}, selection, progress).and_then(commitRestore);
}

} // namespace aam

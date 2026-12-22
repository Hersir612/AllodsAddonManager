// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/ArchiveService.h"

#include "core/AddonDescParser.h"
#include "core/ArchiveIo.h"
#include "core/Deployment.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <algorithm>
#include <optional>
#include <utility>

namespace aam {

namespace {

[[nodiscard]] Result<void> validateEntry(QSet<QString> &outputs, const QString &path, bool directory)
{
    if (!isSafeRelativePath(path))
        return std::unexpected(Error::parse(QStringLiteral("archive contains an unsafe path: ") + path));
    if (directory)
        return {};
    const auto key = path.toCaseFolded();
    if (outputs.contains(key))
        return std::unexpected(Error::parse(QStringLiteral("duplicate archive file: ") + path));
    outputs.insert(key);
    return {};
}

[[nodiscard]] bool selectedManifest(const DeploymentManifest &filter, const QString &name)
{
    const auto path = name.section(QLatin1Char('/'), 1);
    const auto prefix = filter.addonDir == QLatin1String(".") ? QString() : filter.addonDir + QLatin1Char('/');
    return path.startsWith(prefix) && filter.includes(path.sliced(prefix.size()));
}

QString lastSegment(const QString &prefix)
{
    const auto parts = prefix.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    return parts.isEmpty() ? QString() : parts.last();
}

// "…/AddonDesc.(UIAddon).xdb" or the bare file name — not a file whose name
// merely ends with it.
bool isManifestEntry(const QString &name, QLatin1StringView manifestName)
{
    if (!name.endsWith(manifestName))
        return false;
    const qsizetype prefixLen = name.size() - manifestName.size();
    return prefixLen == 0 || name.at(prefixLen - 1) == QLatin1Char('/');
}

} // namespace

namespace {

// One addon found in an archive: where it sits and what it is called.
struct FoundAddon {
    QString prefix; // the manifest's directory inside the archive, with trailing '/' (or empty)
    FolderName name;
    QString version;
    bool hasExplicitName = false; // the manifest carried a <Name> (not a wrapper-folder guess)
};

// The addon declared by the manifest entry the reader is positioned on (already
// known to be a manifest by its name). nullopt for a manifest at the archive
// root with no <Name>: there is nothing to call that addon.
Result<std::optional<FoundAddon>> readManifestEntry(struct archive *a, const QString &entryName,
                                                    const std::vector<FoundAddon> &alreadyFound)
{
    const auto bytes = ArchiveIo::readEntry(a, ArchiveIo::kMaxManifestBytes);
    if (!bytes)
        return std::unexpected(bytes.error());
    const AddonManifest man = AddonDescParser::parseBytes(*bytes);
    const QString prefix =
        entryName.left(entryName.size() - AddonDescParser::kManifestFileName.size()); // includes trailing '/'
    const QString rawName = man.name.isEmpty() ? lastSegment(prefix) : man.name;
    if (rawName.isEmpty())
        return std::nullopt;
    // The name becomes a folder under <Addons>. It is text from a downloaded
    // file: refuse the whole archive rather than guess a safe spelling for a
    // name that tries to leave the directory.
    auto folder = FolderName::parse(rawName);
    if (!folder)
        return std::unexpected(
            Error::parse(QStringLiteral("archive declares an unsafe addon name: %1").arg(rawName)));
    // Two addons that map to one folder cannot both be installed.
    // Windows folds case, so "Foo" and "foo" are the same folder.
    const bool duplicate = std::ranges::any_of(alreadyFound, [&folder](const FoundAddon &f) {
        return f.name.toString().compare(folder->toString(), Qt::CaseInsensitive) == 0;
    });
    if (duplicate)
        return std::unexpected(
            Error::parse(QStringLiteral("archive contains the addon %1 twice").arg(folder->toString())));
    return FoundAddon{.prefix = prefix,
                      .name = std::move(*folder),
                      .version = man.version,
                      .hasExplicitName = !man.name.isEmpty(),};
}

} // namespace

Result<std::vector<AddonRoot>> ArchiveService::inspect(const QString &archivePath, const DeploymentManifest *filter)
{
    auto reader = ArchiveIo::openRead(archivePath);
    if (!reader)
        return std::unexpected(
            Error::parse(QStringLiteral("cannot open archive: %1").arg(reader.error().message)));
    struct archive *a = reader->get();

    // One pass: record every file entry (for per-root counting) and parse each
    // manifest we hit. entryCount is filled afterwards so siblings listed before
    // the manifest still get counted.
    std::vector<FoundAddon> found;
    QStringList fileNames;
    struct archive_entry *entry = nullptr;
    for (;;) {
        const auto more = ArchiveIo::nextEntry(a, entry);
        if (!more)
            return std::unexpected(more.error());
        if (!*more)
            break;
        const QString name = ArchiveIo::entryName(entry);
        if (!ArchiveIo::isDirectory(entry, name)) {
            if (fileNames.size() >= ArchiveIo::kMaxEntries)
                return std::unexpected(Error::parse(QStringLiteral("archive has too many entries")));
            fileNames << name;
        }
        if (!isManifestEntry(name, AddonDescParser::kManifestFileName))
            continue;
        // GitLab wraps the tree in one directory. A test fixture excluded
        // from the installation must not be interpreted as another addon.
        if (filter && !selectedManifest(*filter, name))
            continue;
        auto addon = readManifestEntry(a, name, found);
        if (!addon)
            return std::unexpected(addon.error());
        if (*addon)
            found.push_back(std::move(**addon));
    }

    std::vector<AddonRoot> roots;
    for (const auto &f : found) {
        AddonRoot root{.archivePrefix = f.prefix,
                       .name = f.name,
                       .manifestVersion = f.version,
                       .hasExplicitName = f.hasExplicitName,};
        root.entryCount = static_cast<int>(std::ranges::count_if(fileNames, [&f](const QString &n) {
            return n.startsWith(f.prefix);
        }));
        roots.push_back(std::move(root));
    }

    if (roots.empty())
        return std::unexpected(Error::parse(
            QStringLiteral("archive contains no %1").arg(AddonDescParser::kManifestFileName)));
    return roots;
}

Result<void> ArchiveService::extractSubtree(
    const QString &archivePath, const AddonRoot &root, const QString &destDir,
    const std::function<bool(qint64)> &progress, const DeploymentManifest *filter)
{
    QSet<QString> outputs;
    auto reader = ArchiveIo::openRead(archivePath);
    if (!reader)
        return std::unexpected(
            Error::parse(QStringLiteral("cannot open archive: %1").arg(reader.error().message)));
    struct archive *a = reader->get();

    QDir().mkpath(destDir);
    ArchiveIo::ExtractBudget budget;
    qint64 written = 0;
    struct archive_entry *entry = nullptr;
    for (;;) {
        const auto more = ArchiveIo::nextEntry(a, entry);
        if (!more)
            return std::unexpected(more.error());
        if (!*more)
            break;
        const QString name = ArchiveIo::entryName(entry);
        if (!name.startsWith(root.archivePrefix))
            continue;
        QString rel = name.mid(root.archivePrefix.size());
        if (rel.isEmpty())
            continue; // the prefix directory entry itself
        const bool isDir = ArchiveIo::isDirectory(entry, name);
        if (rel.endsWith(QLatin1Char('/')))
            rel.chop(1);
        // Entry paths are untrusted. An archive carrying "..", a drive or stream
        // colon or a device name is refused as a whole, not installed minus the
        // odd entry: nothing legitimate ships such a path.
        if (auto valid = validateEntry(outputs, rel, isDir); !valid)
            return std::unexpected(valid.error());
        if (filter && !filter->includes(rel))
            continue;
        const QString outPath = destDir + QLatin1Char('/') + rel;
        if (isDir) {
            QDir().mkpath(outPath);
            continue;
        }

        QDir().mkpath(QFileInfo(outPath).absolutePath());
        if (auto e = ArchiveIo::extractEntry(a, outPath, budget); !e)
            return std::unexpected(e.error());
        ++written;
        if (progress && !progress(written))
            return std::unexpected(Error::cancelled(QStringLiteral("extraction cancelled")));
    }

    if (!QFileInfo::exists(destDir + QLatin1Char('/') + QLatin1String(AddonDescParser::kManifestFileName)))
        return std::unexpected(Error::parse(QStringLiteral("extraction produced no manifest")));
    return {};
}

} // namespace aam

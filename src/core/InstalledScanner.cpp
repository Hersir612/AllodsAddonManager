// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/InstalledScanner.h"

#include "core/AddonDescParser.h"
#include "core/Version.h"

#include <QDir>
#include <QFile>
#include <QStringConverter>

namespace aam {

namespace {

// Read a sidecar text file (e.g. Universe's name.txt — UTF-16LE with a BOM) and
// decode it honoring any BOM, falling back to UTF-8. Empty if missing/unreadable.
QString readSidecarText(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QByteArray raw = f.readAll();
    const auto enc = QStringConverter::encodingForData(raw).value_or(QStringConverter::Utf8);
    QStringDecoder dec(enc); // strips the BOM when present
    return QString(dec.decode(raw)).trimmed();
}

// Resolve an addon's version from the several places authors actually put it:
//   1) <version> in the manifest (when non-empty),
//   2) <revision> in the manifest (some addons version themselves there),
//   3) a version token embedded in the display name in name.txt
//      (Universe ships "Universe v.3.4.8" there with an empty <version>).
QString resolveVersion(const AddonManifest &man, const QString &addonDir)
{
    if (!man.version.isEmpty())
        return man.version;
    if (!man.revision.isEmpty())
        return man.revision;
    const QString fromName =
        extractVersionToken(readSidecarText(addonDir + QStringLiteral("/name.txt")));
    return fromName;
}

} // namespace

QList<InstalledAddon> InstalledScanner::scan(const QString &addonsRoot)
{
    QList<InstalledAddon> out;
    const QDir root(addonsRoot);
    if (!root.exists())
        return out;

    const auto entries = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const auto &fi : entries) {
        const QString folder = fi.fileName();
        if (folder.startsWith(QLatin1Char('.')))
            continue; // skip our working dirs (.staging, .aam-swap-*, .aam-restore.*)

        const QString manifestPath =
            fi.absoluteFilePath() + QLatin1Char('/')
            + QLatin1String(AddonDescParser::kManifestFileName);
        if (!QFile::exists(manifestPath))
            continue;

        const AddonManifest man = AddonDescParser::parseFile(manifestPath);
        InstalledAddon a;
        a.folderName = folder;
        a.path = fi.absoluteFilePath();
        a.name = man.name.isEmpty() ? folder : man.name;
        a.manifestVersion = resolveVersion(man, fi.absoluteFilePath());
        a.author = man.author;
        a.managed = false;
        out.append(a);
    }
    return out;
}

} // namespace aam

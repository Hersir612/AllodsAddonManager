// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QString>

namespace aam {

// Parsed fields from an addon's AddonDesc.(UIAddon).xdb manifest. This is the
// addon's on-disk identity — the only thing the game itself records. `version`
// is author-controlled (often literally "dev" in source trees), so it is a
// weak signal; provenance lives in our database, not here.
struct AddonManifest {
    // Empty unless the document was well-formed XML with a <Name>: a name is
    // what identifies an addon, so one read out of a broken file is not kept.
    // The other fields are best effort and may be set even then.
    QString name;
    QString version;  // <version> — author-controlled, often empty
    QString revision; // <revision> — some addons version themselves here (e.g. "57")
    QString author;
};

namespace AddonDescParser {

inline constexpr QLatin1StringView kManifestFileName("AddonDesc.(UIAddon).xdb");

[[nodiscard]] AddonManifest parseBytes(const QByteArray &xml);
[[nodiscard]] AddonManifest parseFile(const QString &path); // no name if unreadable

} // namespace AddonDescParser
} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"

#include <QString>
#include <QHash>
#include <QList>

#include <optional>
#include <vector>

// Heuristic matching of an installed addon to a catalog entry, so the
// manager can offer updates for addons it didn't install itself.
//
// The catalog title is frequently localized ("Карта мира"), so the reliable keys
// are the install folder name and the .pak file stem (the technical name), with
// the manifest name and author as secondary signals.
namespace aam::AddonMatch {

// Fold a name to a comparison key: letters/digits only, lower-cased, separators
// dropped ("Universe_Meter" / "Universe Meter" → "universemeter").
[[nodiscard]] QString normalizeName(const QString &s);

// The technical stem of an alloder .pak name, with the extension and the trailing
// version/hash tokens stripped ("Universe_Meter_9_5f3a9c.pak" → "UniverseMeter").
[[nodiscard]] QString pakStem(const QString &fileName);

// Build once per provider search. Posting lists store positions in catalog
// order so matching ties keep the provider's original preference.
class Index {
public:
    explicit Index(std::vector<AddonInfo> catalog);
    [[nodiscard]] std::vector<AddonInfo> candidates(const QString &name, const QString &folderName,
                                                    const QString &author) const;
private:
    std::vector<AddonInfo> m_catalog;
    QHash<QString, QList<std::size_t>> m_positions;
};

// All equally strong matches. Ties need an explicit source choice.
[[nodiscard]] std::vector<AddonInfo> candidates(const QString &name, const QString &folderName,
                                                const QString &author, const std::vector<AddonInfo> &catalog);

// Best catalog match for an installed addon, or nullopt if none is confident
// enough. `folderName` is the install directory name (the strongest signal).
[[nodiscard]] std::optional<AddonInfo> match(const QString &name, const QString &folderName,
                                             const QString &author, const std::vector<AddonInfo> &catalog);

} // namespace aam::AddonMatch


// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"
#include "ui/AddonTableModel.h"

#include <QList>

namespace aam {

// Copies with the proposed bindings. The caller must confirm before writing.
[[nodiscard]] QList<InstalledAddon> mirrorCandidates(const QList<InstalledAddon> &tracked);

// The rows of the Installed table: what is on disk (`scanned`) joined with the
// provenance database (`tracked`), plus a "missing" row for every tracked addon
// whose folder is gone.
//
// `previous` is the table as it was. A rescan happens after every install,
// removal, restore and Settings change, and must not forget what only a network
// check knows or what the user did: for a row that is still there, the latest
// version, the extra download sources found for it, the source the user picked
// and the checkbox tick are carried over, and "update available" is re-evaluated
// against the version now installed.
[[nodiscard]] QList<AddonRow> buildInstalledRows(const QList<InstalledAddon> &scanned,
                                                 const QList<InstalledAddon> &tracked,
                                                 const QList<AddonRow> &previous);

} // namespace aam

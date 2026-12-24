// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"

namespace aam::InventoryService {
// Join only within one profile. A missing installation has an empty path.
[[nodiscard]] QList<InstalledAddon> merge(QList<InstalledAddon> scanned, const QList<InstalledAddon> &tracked);
} // namespace aam::InventoryService

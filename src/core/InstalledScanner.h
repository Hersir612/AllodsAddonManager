// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"

#include <QList>
#include <QString>



namespace aam::InstalledScanner {

// Discover every addon folder under `addonsRoot` that contains an
// AddonDesc.(UIAddon).xdb manifest. Provenance is left blank (managed=false,
// sourceRef Unknown); the caller reconciles against the database.
QList<InstalledAddon> scan(const QString &addonsRoot);

} // namespace aam::InstalledScanner



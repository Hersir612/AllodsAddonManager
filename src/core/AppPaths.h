// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QLatin1StringView>
#include <QString>

// The application's identity and the files that follow from it. The GUI and the
// command line must agree on these or they would each keep their own database.
namespace aam::AppPaths {

// Organisation and application name: the slug QStandardPaths and QSettings use.
inline constexpr QLatin1StringView kAppName("allods-addon-manager");

// Give the running QCoreApplication that identity. Call once, right after
// constructing it and before anything asks for a path or a setting.
void identifyApplication();

// The provenance database, in the per-user data directory (which is created).
[[nodiscard]] QString databaseFile();

} // namespace aam::AppPaths

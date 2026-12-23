// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QLatin1StringView>

// The names settings are stored under. A key is written in one place and read
// in another; spelled twice, the two can disagree without anything failing.
namespace aam::SettingsKeys {

// --- In the provenance database (Database::setting) --------------------------
inline constexpr QLatin1StringView kAddonsRoot("addonsRoot");
inline constexpr QLatin1StringView kAutoEncoding("autoAddonEncoding");
inline constexpr QLatin1StringView kCp1251("cp1251");
inline constexpr QLatin1StringView kBackupRoot("backupRoot");

// --- In QSettings ------------------------------------------------------------
inline constexpr QLatin1StringView kUiLanguage("uiLanguage"); // "system" | "en" | "ru"
inline constexpr QLatin1StringView kLanguageSystem("system");
inline constexpr QLatin1StringView kWindowGeometry("ui/geometry");
inline constexpr QLatin1StringView kWindowState("ui/windowState");
inline constexpr QLatin1StringView kCurrentTab("ui/tab");
inline constexpr QLatin1StringView kInstalledHeader("ui/installedHeader");
inline constexpr QLatin1StringView kUpdatesHeader("ui/updatesHeader");
inline constexpr QLatin1StringView kBrowseHeader("ui/browseHeader");
inline constexpr QLatin1StringView kWideSplit("ui/wideSplit");
inline constexpr QLatin1StringView kBrowseSplit("ui/browseSplit");

} // namespace aam::SettingsKeys

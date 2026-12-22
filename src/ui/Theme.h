// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QColor>
#include <QIcon>
#include <QString>

// The few colours the app picks itself rather than taking from the palette, in a
// light and a dark variant, and the one test for which variant applies.
namespace aam::Theme {

// Whether the system is showing a dark colour scheme. Asked of the platform
// (QStyleHints::colorScheme); where the platform does not say, inferred from
// the window colour.
[[nodiscard]] bool isDark();
[[nodiscard]] QString windowCss();
enum class Symbol { Archive, Settings, Add, Search, Activity, Refresh };
[[nodiscard]] QIcon icon(Symbol symbol);

// Text colour marking "a newer version is available" in the tables.
[[nodiscard]] QColor updateAvailableText();

// Style sheet for the bold success-green "restart to update" buttons.
[[nodiscard]] QString accentButtonCss();

} // namespace aam::Theme

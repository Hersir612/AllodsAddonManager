// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/AddonEncoding.h"
#include "core/Database.h"

namespace aam::AddonEncoding {

[[nodiscard]] Result<EncodingMode> load(const Database &db);
[[nodiscard]] SettingsBatch settings(EncodingMode mode, std::optional<TextEncoding> detected);
[[nodiscard]] Result<void> save(Database &db, EncodingMode mode, std::optional<TextEncoding> detected);

// Run before constructing MainWindow. False means the first-run dialog was cancelled.
[[nodiscard]] Result<bool> prepare(Database &db, std::optional<TextEncoding> detected);

} // namespace aam::AddonEncoding

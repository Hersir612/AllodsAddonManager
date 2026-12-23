// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Database.h"
#include "core/Error.h"
#include "core/Types.h"

#include <QStringView>

#include <optional>

namespace aam {

enum class EncodingMode { Automatic, Cp1251, Utf8 };

namespace AddonEncoding {

[[nodiscard]] std::optional<TextEncoding> fromCodePage(QStringView codePage);
[[nodiscard]] std::optional<TextEncoding> detect();
[[nodiscard]] TextEncoding resolve(EncodingMode mode, std::optional<TextEncoding> detected);
[[nodiscard]] Result<EncodingMode> load(const Database &db);
[[nodiscard]] SettingsBatch settings(EncodingMode mode, std::optional<TextEncoding> detected);
[[nodiscard]] Result<void> save(Database &db, EncodingMode mode, std::optional<TextEncoding> detected);

// Run before constructing MainWindow. False means the first-run dialog was cancelled.
[[nodiscard]] Result<bool> prepare(Database &db, std::optional<TextEncoding> detected);

} // namespace AddonEncoding
} // namespace aam

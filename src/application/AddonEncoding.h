// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"

#include <QStringView>

#include <optional>

namespace aam {

enum class EncodingMode { Automatic, Cp1251, Utf8 };

namespace AddonEncoding {

[[nodiscard]] std::optional<TextEncoding> fromCodePage(QStringView codePage);
[[nodiscard]] std::optional<TextEncoding> detect();
[[nodiscard]] TextEncoding resolve(EncodingMode mode, std::optional<TextEncoding> detected);

} // namespace AddonEncoding
} // namespace aam

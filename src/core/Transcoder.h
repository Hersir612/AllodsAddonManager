// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/Types.h"

namespace aam::Transcoder {

// Convert Scripts/Locales/rus.lua in staging. Returns false if absent or already
// in the requested encoding. An unsuccessful write leaves the original intact.
[[nodiscard]] Result<bool> transcodeRusLua(const QString &addonDir, TextEncoding encoding);

} // namespace aam::Transcoder

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>

namespace aam::alloder {
// AAM clients can submit 50 IDs. The service splits them for the upstream API.
inline constexpr int kIdsPerCheck = 50;
inline constexpr int kPageSize = 100;
// Cap catalog traversal at 20,000 entries, even if the server advertises more.
inline constexpr int kMaxPages = 200;
inline constexpr auto kCatalogLifetime = std::chrono::minutes(5);
// Both ends buffer one metadata response, including the version history.
inline constexpr int kMetadataBytes = 4 * 1024 * 1024;
// A SHA-256 digest has 32 bytes, each represented by two hexadecimal digits.
inline constexpr int kDigestHexLength = 64;
} // namespace aam::alloder

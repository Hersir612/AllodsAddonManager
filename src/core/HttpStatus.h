// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Keep the wire codes usable by both the Qt client and the standalone service.
namespace aam::httpStatus {
inline constexpr int kOk = 200;
inline constexpr int kBadRequest = 400;
inline constexpr int kUnauthorized = 401;
inline constexpr int kForbidden = 403;
inline constexpr int kNotFound = 404;
inline constexpr int kMethodNotAllowed = 405;
inline constexpr int kConflict = 409;
inline constexpr int kTooManyRequests = 429;
inline constexpr int kBadGateway = 502;
inline constexpr int kServiceUnavailable = 503;
} // namespace aam::httpStatus

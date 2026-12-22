// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QtTypes>

#include <algorithm>
#include <limits>
#include <optional>

namespace aam {

// How far along `done` of `total` is, as a whole percentage in [0, 100] — or
// nullopt when the total is unknown (zero or negative, as a server that sends no
// Content-Length reports it).
//
// Both numbers may come straight from the network, so nothing here can
// overflow: a small total is scaled by multiplying (at most 99 × 100), a large
// one by dividing the total instead, and the result is clamped — a `done`
// beyond `total` is 100.
[[nodiscard]] constexpr std::optional<int> percentOf(qint64 done, qint64 total) noexcept
{
    constexpr qint64 kWhole = 100;
    if (total <= 0)
        return std::nullopt;
    if (done <= 0)
        return 0;
    if (done >= total)
        return static_cast<int>(kWhole);
    // Here 0 < done < total.
    const qint64 scaled = total < kWhole ? done * kWhole / total : done / (total / kWhole);
    return static_cast<int>(std::clamp<qint64>(scaled, 0, kWhole));
}

static_assert(percentOf(0, 10) == 0);
static_assert(percentOf(5, 10) == 50);
static_assert(percentOf(10, 10) == 100);
static_assert(percentOf(11, 10) == 100);
static_assert(percentOf(-1, 10) == 0);
static_assert(!percentOf(5, 0).has_value());
static_assert(!percentOf(5, -1).has_value());
static_assert(percentOf(1, 3) == 33);
static_assert(percentOf(250, 1000) == 25);
// done × 100 does not fit in 64 bits here; nothing is multiplied.
static_assert(percentOf(std::numeric_limits<qint64>::max(), std::numeric_limits<qint64>::max()) == 100);
static_assert(percentOf(std::numeric_limits<qint64>::max() / 2, std::numeric_limits<qint64>::max()) == 50);
static_assert(percentOf(std::numeric_limits<qint64>::max() - 1, std::numeric_limits<qint64>::max()) == 100);

} // namespace aam

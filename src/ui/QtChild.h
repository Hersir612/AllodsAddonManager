// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QWidget>

#include <concepts>
#include <memory>
#include <utility>

namespace aam {
// Qt registers the child with its parent during construction. Callers only borrow it.
template<std::derived_from<QObject> T, typename... Args>
    requires std::constructible_from<T, Args..., QWidget *>
[[nodiscard]] T *makeQtChild(QWidget &parent, Args &&...args)
{
    return std::make_unique<T>(std::forward<Args>(args)..., &parent).release();
}
} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"
#include "ui/AddonTableModel.h"

#include <QList>

#include <vector>

namespace aam {

// The rows of the Browse table for the addons the sources offered.
//
// Matching offers form a single row in catalog preference order. Managed
// addons keep the recorded source even if the folder is missing. Only those
// still on disk show the installed version and a "Reinstall" action.
[[nodiscard]] QList<AddonRow> buildCatalogRows(const std::vector<AddonInfo> &offers,
                                               const QList<AddonRow> &installed,
                                               const QStringList &authors = {});

} // namespace aam

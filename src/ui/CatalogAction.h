// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/AddonTableModel.h"

#include <QString>

#include <optional>

namespace aam {

enum class CatalogAction { Install, Update, Reinstall };

// Unlike the installed list, a catalog action always starts an installation.
// Idle means the selected source has no version to compare.
[[nodiscard]] constexpr CatalogAction catalogAction(RowPhase phase, bool hasUpdate)
{
    if (phase == RowPhase::NotInstalled)
        return CatalogAction::Install;
    return hasUpdate ? CatalogAction::Update : CatalogAction::Reinstall;
}

[[nodiscard]] QString catalogActionLabel(CatalogAction action);

// Selecting a game folder runs a nested event loop and can rebuild the catalog.
// Never turn an earlier Install click into a different operation on the new row.
struct CatalogRequest {
    QString name;
    SourceRef source;
    CatalogAction action = CatalogAction::Install;

    [[nodiscard]] bool operator==(const CatalogRequest &) const = default;
};

[[nodiscard]] inline std::optional<CatalogRequest> catalogRequest(const AddonRow *row)
{
    if (!row || row->ambiguous || !row->source().isValid())
        return std::nullopt;
    return CatalogRequest{.name = row->name(), .source = row->source(),
                          .action = catalogAction(row->operation.phase, row->update.hasUpdate),};
}

} // namespace aam

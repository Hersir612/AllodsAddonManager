// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "application/UpdateService.h"

#include <QAbstractTableModel>
#include <QDateTime>
#include <QList>

#include <functional>
#include <initializer_list>
#include <optional>
#include <utility>

namespace aam {

// Per-row lifecycle state, surfaced to the delegate via PhaseRole.
enum class RowPhase {
    Idle,            // installed, not yet checked
    Checking,        // update check in flight
    UpToDate,        // checked, current
    UpdateAvailable, // checked, newer exists
    NotInstalled,    // catalog row
    Downloading,
    Installing,
    CheckError,
    Error,
    Missing,         // tracked in the DB but its folder is gone
};

// Group metadata belongs to the catalog. An installed manifest can have a
// different title and author even when the source identifies the same addon.
struct CatalogMetadata {
    QString name;
    QString author;
    QString description;
    QString previewBody;
    QString gameVersion;
    SourceRef metadataSource;
    QDateTime updatedAt;
    QDateTime createdAt;
    QStringList tags;
    int downloads = 0;
    int downloadsMonth = 0;
};

struct RowOperation {
    RowPhase phase = RowPhase::Idle;
    QString message;
    std::optional<int> percent;
    bool checking = false; // a transient overlay on the last completed check
};

struct RowSelection {
    bool sourceChosen = false;
    bool selected = false;
};

struct AddonRow {
    InstalledAddon installed;
    std::optional<CatalogMetadata> catalog;
    SourceList sources;
    UpdateStatus update;
    RowOperation operation;
    RowSelection selection;
    bool ambiguous = false;
    bool missing = false;

    [[nodiscard]] const QString &name() const noexcept { return catalog ? catalog->name : installed.name; }
    [[nodiscard]] const CatalogOffer *alloderOffer() const noexcept;
    [[nodiscard]] const QString &author() const noexcept;
    [[nodiscard]] const SourceRef &source() const noexcept { return sources.activeRef(); }
    [[nodiscard]] bool updateAvailable() const { return update.available(installed, sources.active()); }
    [[nodiscard]] QString availableLabel() const;
};

// The columns of the addon tables, left to right. Qt's model API speaks int, so
// col() is the one place a column becomes its index.
enum class TableColumn : int { Name, Current, Available, Source, Action };
inline constexpr int kTableColumnCount = 5;
[[nodiscard]] constexpr int col(TableColumn column) noexcept { return std::to_underlying(column); }
static_assert(col(TableColumn::Action) == kTableColumnCount - 1);

// Backs both the Installed and Browse views (two instances). The Updates tab is
// a filtering proxy over the installed instance (see AddonPage).
class AddonTableModel : public QAbstractTableModel {
    Q_OBJECT
public:
    // Plain enum on purpose (docs/guideline-exceptions.md, X3).
    enum Roles { // NOLINT(cppcoreguidelines-use-enum-class) — X3
        PhaseRole = Qt::UserRole + 1,
        CatalogRole,
        AmbiguousRole,
        MissingRole,
        PercentRole,
        SourceTypeRole,
        HasUpdateRole,
        MessageRole,
        AuthorRole,
        TagsRole,
        DownloadsRole,
        DescriptionRole, // catalog description (HTML) for the Browse detail pane
        NameRole,
        SourceCountRole,  // number of alternative sources (>1 → show the picker)
        SourceNamesRole,  // QStringList of source labels for the dropdown menu
        ActiveSourceRole, // int index; set via setData to switch the active source
    };

    explicit AddonTableModel(QObject *parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex &parent = {}) const override;
    [[nodiscard]] int columnCount(const QModelIndex &parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex &index, int role) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role) override;
    [[nodiscard]] Qt::ItemFlags flags(const QModelIndex &index) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation, int role) const override;

    void setRows(QList<AddonRow> rows);
    [[nodiscard]] QList<InstalledAddon> inventory() const;
    // The light/dark scheme changed: the colours this model hands out are stale.
    void themeChanged();
    [[nodiscard]] const QList<AddonRow> &rows() const noexcept { return m_rows; }
    // Apply `mutate` to the row called `name` and announce the change. Returns
    // false, doing nothing, when there is no such row (it may have been removed
    // while the operation that wants to update it was in flight).
    bool updateRow(const QString &name, std::function_ref<void(AddonRow &)> mutate);
    [[nodiscard]] const AddonRow *rowAt(int row) const;
    // The unique row called `name`, or nullptr. Valid until the next model change.
    [[nodiscard]] const AddonRow *findByName(const QString &name) const;
    [[nodiscard]] QString nameAt(int row) const;

    // Checkbox selection (Installed/Updates tabs).
    [[nodiscard]] QStringList selectedNames() const;
    void clearSelection();

private:
    QList<AddonRow> m_rows;
};

} // namespace aam

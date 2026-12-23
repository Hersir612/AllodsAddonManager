// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"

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

// One download source for an addon (an addon may be on several at once).
struct RowSource {
    SourceRef ref;
    QString version; // latest version at this source (may be empty)
    bool prerelease = false;
    VersionOrigin versionOrigin = VersionOrigin::Current;
    std::optional<Revisions> revisions = std::nullopt; // dependency commit SHAs at this source
    QString revision{}; // main addon commit SHA (branch/deployment sources; empty for releases)
};

// The download sources known for one addon, and which of them is in use.
//
// A class because the two belong together: the active source is always one of
// the list (or there is none), and a source appears in it once. The row used to
// keep the list, an index and a copy of the active reference as three public
// fields that four different places had to remember to update in step.
class SourceList {
public:
    SourceList() = default;
    // The given sources in order, the first one in use (duplicates collapse).
    SourceList(std::initializer_list<RowSource> sources)
    {
        for (const RowSource &source : sources)
            add(source);
    }

    [[nodiscard]] const QList<RowSource> &all() const noexcept { return m_sources; }
    [[nodiscard]] qsizetype size() const noexcept { return m_sources.size(); }
    [[nodiscard]] bool isEmpty() const noexcept { return m_sources.isEmpty(); }
    [[nodiscard]] bool contains(const SourceRef &ref) const;

    // A nonempty list can be awaiting the user's choice between tied matches.
    [[nodiscard]] std::optional<int> activeIndex() const noexcept { return m_active; }
    void clearChoice() noexcept { m_active.reset(); }
    // The source in use, or nullptr when there is none.
    [[nodiscard]] const RowSource *active() const noexcept;
    // Its reference — an invalid SourceRef when there is none.
    [[nodiscard]] const SourceRef &activeRef() const noexcept;

    // Add a source at the end. One already listed (same reference) keeps its
    // place and takes the new version when that is not empty.
    void add(RowSource source);
    // Make the source at `index` / with reference `ref` the one in use. False,
    // changing nothing, when there is no such source.
    bool activate(int index);
    bool activate(const SourceRef &ref);
    // Record the latest version seen at the source in use (no-op when empty).
    void setActiveVersion(const QString &version);
    // Reorder by `rank` (lower first, ties keep their order). The source in use
    // stays the same source.
    void orderBy(std::function_ref<int(const RowSource &)> rank);

private:
    QList<RowSource> m_sources;
    std::optional<int> m_active;
};

struct AddonRow {
    QString name;
    QString author;
    QString description;      // catalog description (alloder = HTML); shown in the detail pane
    QString previewBody;      // short plain summary (fallback when description is empty)
    QString gameVersion;      // Allods patch the addon targets
    SourceRef metadataSource; // catalog offer that supplied the description and date
    QDateTime updatedAt;      // catalog: last updated
    QDateTime createdAt;      // catalog: first published
    int downloadsMonth = 0;   // catalog: downloads in the last month
    QString installedRevision;        // main addon commit SHA on disk (branch installs only)
    Revisions installedRevisions;     // dependency project -> commit SHA on disk
    [[nodiscard]] bool updateAvailable() const;
    [[nodiscard]] QString availableLabel() const;
    QString installedVersion; // empty for catalog-only rows
    QString latestVersion;
    QString message;          // error text / current phase label
    QString path;
    SourceList sources;       // all known sources; >1 → a picker in the Source column
    QStringList tags;
    int downloads = 0;
    std::optional<int> percent; // progress of the running operation; absent when unknown
    RowPhase phase = RowPhase::Idle;
    bool checking = false;  // overlay only, cancellation reveals the last completed result
    bool ambiguous = false; // multiple installed folders share the same manifest name
    bool catalog = false;
    bool managed = false;
    bool hasUpdate = false;
    bool missing = false;  // DB-tracked but folder deleted on disk
    bool sourceChosen = false; // explicit picker choice, retained across background refresh
    bool selected = false; // user-ticked checkbox (Installed/Updates tabs)

    // The source in use — an invalid SourceRef when the addon has none.
    [[nodiscard]] const SourceRef &source() const noexcept { return sources.activeRef(); }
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

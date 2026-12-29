// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonTableModel.h"

#include "ui/Theme.h"

#include <QColor>
#include <QSet>

#include <algorithm>
#include <ranges>

namespace aam {

namespace {
// Catalog rows (Browse) aren't selectable for "update"; installed ones are.
[[nodiscard]] bool isSelectable(const AddonRow &r)
{
    return !r.catalog && !r.missing && !r.ambiguous && r.operation.phase != RowPhase::NotInstalled;
}
} // namespace

const CatalogOffer *AddonRow::alloderOffer() const noexcept
{
    if (source().type == SourceType::Alloder)
        return sources.active();
    // Other providers can use Alloder details from the same catalog group.
    const auto &offers = sources.all();
    const auto found = std::ranges::find_if(offers, [](const CatalogOffer &entry) {
        return entry.ref.type == SourceType::Alloder;
    });
    return found == offers.end() ? nullptr : &*found;
}

const QString &AddonRow::author() const noexcept
{
    if (!catalog)
        return installed.author;
    if (const auto *active = sources.active(); active && active->alloder)
        return active->alloder->author;
    return catalog->author;
}

QList<InstalledAddon> AddonTableModel::inventory() const
{
    QList<InstalledAddon> items;
    items.reserve(m_rows.size());
    for (const auto &row : m_rows) {
        if (!row.catalog)
            items.append(row.installed);
    }
    return items;
}

AddonTableModel::AddonTableModel(QObject *parent)
    : QAbstractTableModel(parent)
{
}

int AddonTableModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

int AddonTableModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : kTableColumnCount;
}

namespace {

[[nodiscard]] QString versionLabel(QString version, const CatalogOffer *source)
{
    if (!source)
        return version;
    if (version.isEmpty())
        version = source->version;
    if (source->prerelease)
        version = AddonTableModel::tr("%1 (pre-release)").arg(version);
    if (source->versionOrigin == VersionOrigin::BuiltIn)
        return AddonTableModel::tr("%1 (built-in)").arg(version);
    if (source->versionOrigin == VersionOrigin::StaleCache)
        return AddonTableModel::tr("%1 (stale cache)").arg(version);
    return version;
}

} // namespace

QString AddonRow::availableLabel() const
{
    return versionLabel(update.latestVersion, sources.active());
}

namespace {

QVariant displayText(const AddonRow &r, int column)
{
    switch (column) {
    case col(TableColumn::Name):
        return r.source().branch.isEmpty() ? r.name() : r.name() + QStringLiteral("  ·  ") + r.source().branch;
    case col(TableColumn::Current): // installed version (empty for catalog-only rows)
        return r.missing ? AddonTableModel::tr("(missing)") : r.installed.version();
    case col(TableColumn::Available): // latest version (empty until checked)
        return r.availableLabel();
    default: // Source and Action are painted by the delegate
        return {};
    }
}

QString toolTip(const AddonRow &r)
{
    QStringList lines{r.name()};
    if (r.ambiguous)
        lines << AddonTableModel::tr("Several folders share this addon name. Keep only one to manage it.");
    if (!r.author().isEmpty())
        lines << AddonTableModel::tr("by %1").arg(r.author());
    if (r.source().type == SourceType::GitHub || r.source().type == SourceType::GitLab)
        lines << r.source().displayId();
    for (const auto &[project, branch] : r.source().dependencyBranches.asKeyValueRange())
        lines << project + QStringLiteral(" @ ") + branch;
    if (!r.installed.revision.isEmpty())
        lines << r.installed.revision;
    for (const auto &[project, sha] : r.installed.revisions.asKeyValueRange())
        lines << project + QStringLiteral(" · ") + sha;
    if (const auto *active = r.sources.active(); active && active->revisions && r.update.hasUpdate)
        for (const auto &[project, sha] : active->revisions->asKeyValueRange())
            lines << QStringLiteral("→ ") + project + QLatin1Char(' ') + sha;
    if (const auto *active = r.sources.active(); active && (active->prerelease || active->versionOrigin != VersionOrigin::Current))
        lines << r.availableLabel();
    if (r.catalog && !r.catalog->tags.isEmpty())
        lines << r.catalog->tags.join(QStringLiteral(", "));
    for (const QString &extra : {r.operation.message, r.installed.path})
        if (!extra.isEmpty())
            lines << extra;
    return lines.join(QLatin1Char('\n'));
}

QVariant foreground(const AddonRow &r, int column)
{
    if (r.missing)
        return QColor(Qt::gray);
    if (column == col(TableColumn::Available) && r.update.hasUpdate)
        return Theme::updateAvailableText(); // a newer version is available
    return {};
}

void refreshVersion(AddonRow &row)
{
    auto &operation = row.operation;
    operation.checking = false;
    row.update.latestVersion = row.sources.active()->version;
    row.update.hasUpdate = !row.missing && !row.installed.version().isEmpty() && row.updateAvailable();
    if (operation.phase == RowPhase::Checking || operation.phase == RowPhase::CheckError || operation.phase == RowPhase::Error)
        operation = {};
    if (operation.phase == RowPhase::UpdateAvailable || operation.phase == RowPhase::UpToDate || operation.phase == RowPhase::Idle) {
        if (row.update.latestVersion.isEmpty() || row.installed.version().isEmpty())
            operation.phase = RowPhase::Idle;
        else
            operation.phase = row.update.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
    }
}

QStringList sourceLabels(const AddonRow &r)
{
    QStringList names;
    for (const CatalogOffer &s : r.sources.all()) {
        QString label = sourceTypeName(s.ref.type);
        if (s.ref.type == SourceType::GitHub || s.ref.type == SourceType::GitLab)
            label += QStringLiteral(" · ") + s.ref.displayId();
        if (!s.version.isEmpty())
            label += QStringLiteral(" · ") + versionLabel(s.version, &s);
        names << label;
    }
    return names;
}

// The roles of our own (AddonTableModel::Roles); invalid for any other role.
QVariant customRole(const AddonRow &r, int role)
{
    switch (role) {
    case AddonTableModel::AmbiguousRole:
        return r.ambiguous;
    case AddonTableModel::CatalogRole:
        return r.catalog.has_value();
    case AddonTableModel::MissingRole:
        return r.missing;
    case AddonTableModel::PhaseRole:
        return std::to_underlying(r.operation.checking ? RowPhase::Checking : r.operation.phase);
    case AddonTableModel::PercentRole:
        return r.operation.percent ? QVariant(*r.operation.percent) : QVariant(); // invalid = unknown
    case AddonTableModel::SourceTypeRole:
        return static_cast<int>(r.source().type);
    case AddonTableModel::HasUpdateRole:
        return r.update.hasUpdate;
    case AddonTableModel::MessageRole:
        return r.operation.message;
    case AddonTableModel::AuthorRole:
        return r.author();
    case AddonTableModel::TagsRole:
        return r.catalog ? r.catalog->tags : QStringList();
    case AddonTableModel::DownloadsRole:
        return r.catalog ? r.catalog->downloads : 0;
    case AddonTableModel::DescriptionRole:
        return r.catalog ? r.catalog->description : QString();
    case AddonTableModel::NameRole:
        return r.name();
    case AddonTableModel::SourceCountRole:
        return r.sources.size();
    case AddonTableModel::SourceNamesRole:
        return sourceLabels(r);
    case AddonTableModel::ActiveSourceRole:
        if (const auto active = r.sources.activeIndex())
            return *active;
        return {};
    default:
        return {};
    }
}

} // namespace

QVariant AddonTableModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};
    const AddonRow &r = m_rows.at(index.row());

    switch (role) {
    case Qt::CheckStateRole:
        if (index.column() == col(TableColumn::Name) && isSelectable(r))
            return r.selection.selected ? Qt::Checked : Qt::Unchecked;
        return {};
    case Qt::DisplayRole:
        return displayText(r, index.column());
    case Qt::ToolTipRole:
        return toolTip(r);
    case Qt::ForegroundRole:
        return foreground(r, index.column());
    default:
        return customRole(r, role);
    }
}

bool AddonTableModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if (index.row() < 0 || index.row() >= m_rows.size())
        return false;
    AddonRow &r = *(m_rows.begin() + index.row()); // in range: checked above

    // Switch the active download source (from the Source-column dropdown).
    if (role == ActiveSourceRole) {
        if (r.ambiguous || !r.sources.activate(value.toInt()))
            return false;
        r.selection.sourceChosen = true;
        refreshVersion(r);
        emit dataChanged(this->index(index.row(), 0), this->index(index.row(), kTableColumnCount - 1));
        return true;
    }

    if (role == Qt::CheckStateRole && index.column() == col(TableColumn::Name)) {
        if (!isSelectable(r))
            return false;
        r.selection.selected = (value.toInt() == Qt::Checked);
        emit dataChanged(index, index, {Qt::CheckStateRole});
        return true;
    }
    return false;
}

Qt::ItemFlags AddonTableModel::flags(const QModelIndex &index) const
{
    Qt::ItemFlags f = QAbstractTableModel::flags(index);
    if (index.isValid() && index.column() == col(TableColumn::Name)) {
        const AddonRow *r = rowAt(index.row());
        if (r && isSelectable(*r))
            f |= Qt::ItemIsUserCheckable;
    }
    return f;
}

QStringList AddonTableModel::selectedNames() const
{
    QStringList out;
    for (const AddonRow &r : m_rows)
        if (r.selection.selected && isSelectable(r))
            out << r.name();
    return out;
}

void AddonTableModel::clearSelection()
{
    for (auto [i, row] : std::views::enumerate(m_rows)) {
        if (!row.selection.selected)
            continue;
        row.selection.selected = false;
        const QModelIndex cell = index(static_cast<int>(i), col(TableColumn::Name));
        emit dataChanged(cell, cell, {Qt::CheckStateRole});
    }
}

QVariant AddonTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (role != Qt::DisplayRole || orientation != Qt::Horizontal)
        return {};
    switch (section) {
    case col(TableColumn::Name):
        return tr("Addon");
    case col(TableColumn::Current):
        return tr("Current");
    case col(TableColumn::Available):
        return tr("Available");
    case col(TableColumn::Source):
        return tr("Source");
    case col(TableColumn::Action):
        return tr("Action");
    default:
        return {};
    }
}

void AddonTableModel::themeChanged()
{
    if (!m_rows.isEmpty())
        emit dataChanged(index(0, 0), index(rowCount() - 1, kTableColumnCount - 1), {Qt::ForegroundRole});
}

void AddonTableModel::setRows(QList<AddonRow> rows)
{
    // Determine ambiguity on the source model, before filters can hide a copy.
    QSet<QString> seen;
    QSet<QString> duplicates;
    for (const auto &row : std::as_const(rows)) {
        if (row.catalog)
            continue;
        if (seen.contains(row.name()))
            duplicates.insert(row.name());
        seen.insert(row.name());
    }
    for (auto &row : rows) {
        if (!row.catalog)
            row.ambiguous = duplicates.contains(row.name());
        if (row.ambiguous) {
            row.selection = {};
            row.update = {};
            row.operation = {};
        }
    }
    beginResetModel();
    m_rows = std::move(rows);
    endResetModel();
}

bool AddonTableModel::updateRow(const QString &name, std::function_ref<void(AddonRow &)> mutate)
{
    const auto it = std::ranges::find(m_rows, name, &AddonRow::name);
    if (it == m_rows.end() || it->ambiguous)
        return false;
    mutate(*it);
    const int row = static_cast<int>(it - m_rows.begin());
    emit dataChanged(index(row, 0), index(row, kTableColumnCount - 1));
    return true;
}

const AddonRow *AddonTableModel::rowAt(int row) const
{
    return (row >= 0 && row < m_rows.size()) ? &m_rows.at(row) : nullptr;
}

const AddonRow *AddonTableModel::findByName(const QString &name) const
{
    const auto it = std::ranges::find(m_rows, name, &AddonRow::name);
    return it == m_rows.end() || it->ambiguous ? nullptr : &*it;
}

QString AddonTableModel::nameAt(int row) const
{
    return (row >= 0 && row < m_rows.size()) ? m_rows.at(row).name() : QString();
}

} // namespace aam

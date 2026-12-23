// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonTableModel.h"

#include "core/Version.h"
#include "ui/Theme.h"

#include <QColor>
#include <QGuiApplication>
#include <QPalette>
#include <QSet>

#include <algorithm>
#include <numeric>
#include <ranges>

namespace aam {

namespace {
// Catalog rows (Browse) aren't selectable for "update"; installed ones are.
[[nodiscard]] bool isSelectable(const AddonRow &r)
{
    return !r.catalog && !r.missing && !r.ambiguous && r.phase != RowPhase::NotInstalled;
}
} // namespace

bool SourceList::contains(const SourceRef &ref) const
{
    return std::ranges::contains(m_sources, ref, &RowSource::ref);
}

const RowSource *SourceList::active() const noexcept
{
    return m_active && !m_sources.isEmpty() ? &m_sources.at(*m_active) : nullptr;
}

const SourceRef &SourceList::activeRef() const noexcept
{
    static const SourceRef kNone;
    const RowSource *source = active();
    return source ? source->ref : kNone;
}

void SourceList::add(RowSource source)
{
    if (!source.ref.isValid())
        return;
    const auto known = std::ranges::find(m_sources, source.ref, &RowSource::ref);
    if (known != m_sources.end()) {
        if (!source.version.isEmpty())
            *known = std::move(source);
        return;
    }
    if (source.ref.type == SourceType::GitLab) {
        // Release and branch variants of one GitLab project (same host and
        // projectId string — "18" and "group/meter" are different projects)
        // are one addon: keep a single entry and let the newest reference
        // replace the old one in place, so the active index stays valid.
        const auto sameProject = [&ref = source.ref](const RowSource &listed) {
            return listed.ref.type == SourceType::GitLab && listed.ref.projectId == ref.projectId
                && listed.ref.host.compare(ref.host, Qt::CaseInsensitive) == 0;
        };
        const auto it = std::ranges::find_if(m_sources, sameProject);
        if (it != m_sources.end()) {
            const bool sameVariant = it->ref.branch == source.ref.branch
                && it->ref.pathFilter == source.ref.pathFilter;
            const QString version = sameVariant ? it->version : QString(); // empty new version = "unknown"
            *it = std::move(source);
            if (it->version.isEmpty())
                it->version = version;
            return;
        }
    }
    m_sources.push_back(std::move(source));
    if (m_sources.size() == 1)
        m_active = 0;
}

bool SourceList::activate(int index)
{
    if (index < 0 || index >= m_sources.size())
        return false;
    m_active = index;
    return true;
}

bool SourceList::activate(const SourceRef &ref)
{
    const auto it = std::ranges::find(m_sources, ref, &RowSource::ref);
    return it != m_sources.end() && activate(std::saturating_cast<int>(it - m_sources.begin()));
}

void SourceList::setActiveVersion(const QString &version)
{
    if (m_active && !m_sources.isEmpty())
        (m_sources.begin() + *m_active)->version = version;
}

void SourceList::orderBy(std::function_ref<int(const RowSource &)> rank)
{
    const SourceRef inUse = activeRef();
    std::ranges::stable_sort(m_sources, {}, rank);
    if (!activate(inUse))
        clearChoice();
}

bool AddonRow::updateAvailable() const
{
    const auto *entry = sources.active();
    if (!entry)
        return isNewerVersion(installedVersion, latestVersion);
    // A deployment source (branch install / .aam.json) is current only when
    // every commit matches what is on disk: the dependency map (nullopt and
    // empty both mean "no dependencies recorded") and the main addon SHA.
    if (entry->revisions && *entry->revisions != installedRevisions)
        return true;
    if (!entry->revision.isEmpty() && entry->revision != installedRevision)
        return true;
    return isNewerVersion(installedVersion, latestVersion);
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

[[nodiscard]] QString versionLabel(QString version, const RowSource *source)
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
    return versionLabel(latestVersion, sources.active());
}

namespace {

QVariant displayText(const AddonRow &r, int column)
{
    switch (column) {
    case col(TableColumn::Name):
        return r.source().branch.isEmpty() ? r.name : r.name + QStringLiteral("  ·  ") + r.source().branch;
    case col(TableColumn::Current): // installed version (empty for catalog-only rows)
        return r.missing ? AddonTableModel::tr("(missing)") : r.installedVersion;
    case col(TableColumn::Available): // latest version (empty until checked)
        return r.availableLabel();
    default: // Source and Action are painted by the delegate
        return {};
    }
}

QString toolTip(const AddonRow &r)
{
    QStringList lines{r.name};
    if (r.ambiguous)
        lines << AddonTableModel::tr("Several folders share this addon name. Keep only one to manage it.");
    if (!r.author.isEmpty())
        lines << AddonTableModel::tr("by %1").arg(r.author);
    if (r.source().type == SourceType::GitHub || r.source().type == SourceType::GitLab)
        lines << r.source().displayId();
    for (const auto &[project, branch] : r.source().dependencyBranches.asKeyValueRange())
        lines << project + QStringLiteral(" @ ") + branch;
    if (!r.installedRevision.isEmpty())
        lines << r.installedRevision;
    for (const auto &[project, sha] : r.installedRevisions.asKeyValueRange())
        lines << project + QStringLiteral(" · ") + sha;
    if (const auto *active = r.sources.active(); active && active->revisions && r.hasUpdate)
        for (const auto &[project, sha] : active->revisions->asKeyValueRange())
            lines << QStringLiteral("→ ") + project + QLatin1Char(' ') + sha;
    if (const auto *active = r.sources.active(); active && (active->prerelease || active->versionOrigin != VersionOrigin::Current))
        lines << r.availableLabel();
    if (!r.tags.isEmpty())
        lines << r.tags.join(QStringLiteral(", "));
    for (const QString &extra : {r.message, r.path})
        if (!extra.isEmpty())
            lines << extra;
    return lines.join(QLatin1Char('\n'));
}

QVariant foreground(const AddonRow &r, int column)
{
    if (r.missing)
        return QColor(Qt::gray);
    if (column == col(TableColumn::Available) && r.hasUpdate)
        return Theme::updateAvailableText(); // a newer version is available
    return {};
}

void refreshVersion(AddonRow &row)
{
    row.checking = false;
    row.latestVersion = row.sources.active()->version;
    row.hasUpdate = !row.missing && !row.installedVersion.isEmpty() && row.updateAvailable();
    if (row.phase == RowPhase::Checking || row.phase == RowPhase::CheckError || row.phase == RowPhase::Error) {
        row.phase = RowPhase::Idle;
        row.message.clear();
    }
    if (row.phase == RowPhase::UpdateAvailable || row.phase == RowPhase::UpToDate || row.phase == RowPhase::Idle) {
        if (row.latestVersion.isEmpty() || row.installedVersion.isEmpty())
            row.phase = RowPhase::Idle;
        else
            row.phase = row.hasUpdate ? RowPhase::UpdateAvailable : RowPhase::UpToDate;
    }
}

QStringList sourceLabels(const AddonRow &r)
{
    QStringList names;
    for (const RowSource &s : r.sources.all()) {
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
        return r.catalog;
    case AddonTableModel::MissingRole:
        return r.missing;
    case AddonTableModel::PhaseRole:
        return std::to_underlying(r.checking ? RowPhase::Checking : r.phase);
    case AddonTableModel::PercentRole:
        return r.percent ? QVariant(*r.percent) : QVariant(); // invalid = unknown
    case AddonTableModel::SourceTypeRole:
        return static_cast<int>(r.source().type);
    case AddonTableModel::HasUpdateRole:
        return r.hasUpdate;
    case AddonTableModel::MessageRole:
        return r.message;
    case AddonTableModel::AuthorRole:
        return r.author;
    case AddonTableModel::TagsRole:
        return r.tags;
    case AddonTableModel::DownloadsRole:
        return r.downloads;
    case AddonTableModel::DescriptionRole:
        return r.description;
    case AddonTableModel::NameRole:
        return r.name;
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
            return r.selected ? Qt::Checked : Qt::Unchecked;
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
        r.sourceChosen = true;
        refreshVersion(r);
        emit dataChanged(this->index(index.row(), 0), this->index(index.row(), kTableColumnCount - 1));
        return true;
    }

    if (role == Qt::CheckStateRole && index.column() == col(TableColumn::Name)) {
        if (!isSelectable(r))
            return false;
        r.selected = (value.toInt() == Qt::Checked);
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
        if (r.selected && isSelectable(r))
            out << r.name;
    return out;
}

void AddonTableModel::clearSelection()
{
    for (auto [i, row] : std::views::enumerate(m_rows)) {
        if (!row.selected)
            continue;
        row.selected = false;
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
        if (seen.contains(row.name))
            duplicates.insert(row.name);
        seen.insert(row.name);
    }
    for (auto &row : rows) {
        if (!row.catalog)
            row.ambiguous = duplicates.contains(row.name);
        if (row.ambiguous) {
            row.selected = false;
            row.hasUpdate = false;
            row.checking = false;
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
    return (row >= 0 && row < m_rows.size()) ? m_rows.at(row).name : QString();
}

} // namespace aam

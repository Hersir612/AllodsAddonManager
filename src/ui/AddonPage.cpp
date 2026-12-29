// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonPage.h"

#include "ui/AddonController.h"
#include "ui/Theme.h"
#include "ui/AddonTableModel.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QSet>
#include <QVBoxLayout>

#include <algorithm>

namespace aam {
namespace {
enum class Filter { All, Updates, Issues, Local, Installed, Available };

class AddonProxy final : public QSortFilterProxyModel {
public:
    AddonProxy(AddonPage::Kind kind, QObject *parent) : QSortFilterProxyModel(parent), m_kind(kind) {}

    void apply(const QString &query, int source, Filter state)
    {
        beginFilterChange();
        m_query = query.trimmed();
        m_source = source;
        m_state = state;
        endFilterChange(Direction::Rows);
    }

protected:
    [[nodiscard]] bool filterAcceptsRow(int row, const QModelIndex &parent) const override
    {
        using M = AddonTableModel;
        const auto i = sourceModel()->index(row, 0, parent);
        const auto phase = static_cast<RowPhase>(i.data(M::PhaseRole).toInt());
        const int source = i.data(M::SourceTypeRole).toInt();
        const bool conflict = i.data(M::AmbiguousRole).toBool();
        const bool update = !conflict && i.data(M::HasUpdateRole).toBool();
        if (m_kind == AddonPage::Kind::Updates && !update)
            return false;
        if (m_source >= 0 && m_source != source) {
            // A catalog entry can offer both GitHub and GitLab. Filtering
            // should reveal the alternative without switching the source.
            if (m_kind != AddonPage::Kind::Catalog)
                return false;
            const auto *model = qobject_cast<const AddonTableModel *>(sourceModel());
            const auto *entry = model ? model->rowAt(row) : nullptr;
            if (!entry || std::ranges::none_of(entry->sources.all(), [this](const CatalogOffer &item) {
                    return std::to_underlying(item.ref.type) == m_source;
                }))
                return false;
        }
        if (m_kind != AddonPage::Kind::Catalog && !m_query.isEmpty()
            && !i.data(M::NameRole).toString().contains(m_query, Qt::CaseInsensitive)
            && !i.data(M::AuthorRole).toString().contains(m_query, Qt::CaseInsensitive))
            return false;
        switch (m_state) {
        case Filter::Updates: return update;
        case Filter::Issues:
            return conflict || phase == RowPhase::Error || phase == RowPhase::CheckError || phase == RowPhase::Missing;
        case Filter::Local: return source == std::to_underlying(SourceType::Unknown);
        case Filter::Installed: return phase != RowPhase::NotInstalled;
        case Filter::Available: return phase == RowPhase::NotInstalled;
        case Filter::All: return true;
        }
        return true;
    }

private:
    AddonPage::Kind m_kind;
    QString m_query;
    int m_source = -1;
    Filter m_state = Filter::All;
};
} // namespace

AddonPage::AddonPage(Kind kind, AddonController *controller, QWidget *parent)
    : QWidget(parent)
    , m_search(new QLineEdit(this))
    , m_source(new QComboBox(this))
    , m_state(new QComboBox(this))
    , m_commands(new QHBoxLayout)
    , m_body(new QVBoxLayout(this))
    , m_view(new QTableView(this))
    , m_proxy(new AddonProxy(kind, this))
{
    const bool catalog = kind == Kind::Catalog;
    m_body->setContentsMargins(12, 12, 12, 0);
    m_body->setSpacing(8);
    m_body->addLayout(m_commands);
    m_commands->setSpacing(8);
    m_search->addAction(Theme::icon(Theme::Symbol::Search), QLineEdit::LeadingPosition);
    m_search->setClearButtonEnabled(true);
    m_search->setMinimumWidth(84);
    m_search->setPlaceholderText(catalog ? tr("Search catalog") : tr("Name or author"));
    m_source->setObjectName(QStringLiteral("sourceFilter"));
    m_source->addItem(tr("All sources"), -1);
    for (const auto type : {SourceType::GitHub, SourceType::GitLab, SourceType::Alloder})
        m_source->addItem(sourceTypeName(type), std::to_underlying(type));
    const auto add = [this](const QString &text, Filter filter) {
        m_state->addItem(text, std::to_underlying(filter));
    };
    add(tr("All statuses"), Filter::All);
    if (kind != Kind::Updates)
        add(tr("Updates"), Filter::Updates);
    if (catalog) {
        add(tr("Installed"), Filter::Installed);
        add(tr("Not installed"), Filter::Available);
    } else {
        add(tr("Problems"), Filter::Issues);
        if (kind == Kind::Installed)
            add(tr("No source"), Filter::Local);
    }
    m_commands->addWidget(m_search, 1);
    m_commands->addWidget(m_source);
    m_commands->addWidget(m_state);
    m_proxy->setSourceModel(catalog ? controller->browseModel() : controller->installedModel());
    m_proxy->setSortCaseSensitivity(Qt::CaseInsensitive);
    m_view->setModel(m_proxy);
    const auto apply = [this] {
        auto *proxy = dynamic_cast<AddonProxy *>(m_proxy);
        Q_ASSERT(proxy);
        proxy->apply(m_search->text(), m_source->currentData().toInt(),
                     static_cast<Filter>(m_state->currentData().toInt()));
    };
    connect(m_source, &QComboBox::currentIndexChanged, this, apply);
    connect(m_state, &QComboBox::currentIndexChanged, this, apply);
    if (catalog)
        return;

    connect(m_search, &QLineEdit::textChanged, this, apply);
    buildActions(kind, controller);
}

void AddonPage::buildActions(Kind kind, AddonController *controller)
{
    auto *scan = new QPushButton(Theme::icon(Theme::Symbol::Refresh), QString(), this);
    scan->setAccessibleName(tr("Rescan"));
    scan->setToolTip(tr("Re-read the Addons folder (F5)"));
    connect(scan, &QPushButton::clicked, controller, &AddonController::rescan);
    if (kind == Kind::Updates)
        scan->hide();
    m_commands->addWidget(scan);
    auto *check = new QPushButton(tr("Check"), this);
    connect(check, &QPushButton::clicked, controller, [controller] { controller->checkForUpdates(); });
    m_commands->addWidget(check);
    auto *all = new QPushButton(tr("Update all"), this);
    all->setObjectName(QStringLiteral("primary"));
    connect(all, &QPushButton::clicked, controller, &AddonController::updateAll);
    m_commands->addWidget(all);

    auto *selection = new QWidget(this);
    auto *bar = new QHBoxLayout(selection);
    bar->setContentsMargins(0, 0, 0, 0);
    auto *selected = new QPushButton(selection);
    auto *backup = new QPushButton(selection);
    auto *clear = new QPushButton(tr("Clear selection"), selection);
    bar->addWidget(selected);
    bar->addWidget(backup);
    bar->addStretch();
    bar->addWidget(clear);
    m_body->addWidget(selection);
    m_body->addWidget(m_view, 1);
    connect(selected, &QPushButton::clicked, this, [this, controller] { controller->updateSelected(checkedNames()); });
    connect(backup, &QPushButton::clicked, this, [this, controller] { controller->backupSelected(checkedNames()); });
    connect(clear, &QPushButton::clicked, this, [this] {
        for (int r = 0; r < m_proxy->rowCount(); ++r)
            m_proxy->setData(m_proxy->index(r, 0), Qt::Unchecked, Qt::CheckStateRole);
    });
    const auto refresh = [this, controller, selection, selected, backup, all, scan, check] {
        const auto visible = checkedNames();
        const QSet<QString> names(visible.cbegin(), visible.cend());
        int count = 0;
        int marked = 0;
        int present = 0;
        for (const auto &row : controller->installedModel()->rows()) {
            if (row.ambiguous)
                continue;
            if (!row.missing)
                ++present;
            if (row.update.hasUpdate && !row.missing) {
                ++count;
                if (names.contains(row.name()))
                    ++marked;
            }
        }
        const bool idle = !controller->busy();
        all->setEnabled(idle && count > 0);
        check->setEnabled(idle && present > 0);
        scan->setEnabled(idle && controller->rootReady());
        selection->setVisible(!names.isEmpty());
        selected->setText(tr("Update selected (%1)").arg(marked));
        selected->setEnabled(idle && marked > 0);
        backup->setText(tr("Back up selected (%1)").arg(names.size()));
        backup->setEnabled(idle);
    };
    connect(m_proxy, &QAbstractItemModel::modelReset, this, refresh);
    connect(m_proxy, &QAbstractItemModel::rowsInserted, this, refresh);
    connect(m_proxy, &QAbstractItemModel::rowsRemoved, this, refresh);
    connect(controller->installedModel(), &QAbstractItemModel::dataChanged, this, refresh);
    connect(controller, &AddonController::busyChanged, this, refresh);
    refresh();
}

bool AddonPage::filtered() const
{
    return !m_search->text().isEmpty() || m_state->currentIndex() != 0 || m_source->currentIndex() != 0;
}

void AddonPage::resetFilters()
{
    m_source->setCurrentIndex(0);
    m_state->setCurrentIndex(0);
    m_search->clear();
}

void AddonPage::focusSearch()
{
    m_search->setFocus();
    m_search->selectAll();
}

QStringList AddonPage::checkedNames() const
{
    QStringList names;
    for (int row = 0; row < m_proxy->rowCount(); ++row) {
        const auto i = m_proxy->index(row, 0);
        if (!i.data(AddonTableModel::AmbiguousRole).toBool() && i.data(Qt::CheckStateRole).toInt() == Qt::Checked)
            names.append(i.data(AddonTableModel::NameRole).toString());
    }
    return names;
}
} // namespace aam

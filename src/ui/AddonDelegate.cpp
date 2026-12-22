// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AddonDelegate.h"

#include "core/Types.h"
#include "ui/AddonTableModel.h"
#include "ui/CatalogAction.h"

#include <QApplication>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QStyleOptionButton>
#include <QStyleOptionProgressBar>

namespace aam {

namespace {
constexpr int kMenuWidth = 28;
[[nodiscard]] bool isActivationKey(const QEvent *event)
{
    const auto *key = dynamic_cast<const QKeyEvent *>(event);
    return key != nullptr && key->type() == QEvent::KeyPress &&
        (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter || key->key() == Qt::Key_Space);
}

QRect menuRect(const QRect &cell)
{
    return cell.adjusted(qMax(0, cell.width() - kMenuWidth), 0, 0, 0);
}

QString actionLabel(const QModelIndex &index, const QString &fallback)
{
    if (index.data(AddonTableModel::ActiveSourceRole).isValid())
        return fallback;
    return index.data(AddonTableModel::SourceCountRole).toInt() > 0
           || index.data(AddonTableModel::MissingRole).toBool() ? QString() : AddonDelegate::tr("Link…");
}

QColor sourceColor(SourceType t)
{
    switch (t) {
    case SourceType::GitHub:
        return {0x6e, 0x54, 0x94};
    case SourceType::GitLab:
        return {0xe2, 0x43, 0x29};
    case SourceType::Alloder:
        return {0x2d, 0x8c, 0xf0};
    default:
        return {0x80, 0x80, 0x80};
    }
}

void drawBadge(QPainter *p, const QRect &cell, SourceType t, bool hasMenu, const QColor &text)
{
    QString label = sourceTypeName(t);
    if (t == SourceType::Unknown)
        label = hasMenu ? AddonDelegate::tr("Choose") : AddonDelegate::tr("Local");
    if (hasMenu)
        label += QStringLiteral("  ▾"); // hints that clicking shows other sources
    const int textW = p->fontMetrics().horizontalAdvance(label);
    QRect badge(0, 0, qMin(textW + 16, cell.width() - 2), p->fontMetrics().height() + 6);
    badge.moveCenter(cell.center());

    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    QColor tint = sourceColor(t);
    tint.setAlpha(38);
    p->setBrush(tint);
    p->setPen(Qt::NoPen);
    p->drawRoundedRect(badge, 4, 4);
    p->setPen(text);
    p->drawText(badge, Qt::AlignCenter, label);
    p->restore();
}
void chooseSource(QAbstractItemModel *model, const QModelIndex &index, const QStyleOptionViewItem &option,
                  const QPoint &point)
{
    const QStringList names = index.data(AddonTableModel::SourceNamesRole).toStringList();
    const QVariant active = index.data(AddonTableModel::ActiveSourceRole);
    // QStyleOptionViewItem::widget is const; QMenu needs a non-const parent widget.
    QMenu menu(const_cast<QWidget *>(option.widget)); // NOLINT(cppcoreguidelines-pro-type-const-cast) — X1
    for (int i = 0; i < names.size(); ++i) {
        QAction *a = menu.addAction(names.at(i));
        a->setCheckable(true);
        a->setChecked(active.isValid() && i == active.toInt());
        a->setData(i);
    }
    // The menu runs a nested event loop: a finished install can rebuild
    // the table while it is open. The row is followed with a persistent
    // index, and the choice is dropped if the row is gone.
    const QPersistentModelIndex row(index);
    const QAction *chosen = menu.exec(point);
    if (chosen && row.isValid())
        model->setData(row, chosen->data().toInt(), AddonTableModel::ActiveSourceRole);
}
void drawAction(QPainter *painter, const QStyleOptionViewItem &option, const QRect &rect,
                const QString &action, const QColor &color, RowPhase phase)
{
    const bool failed = phase == RowPhase::CheckError || phase == RowPhase::Error;
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    auto ink = color;
    if (failed && !option.state.testFlag(QStyle::State_Selected))
        ink = option.palette.base().color().lightness() > 128 ? QColor(166, 52, 33) : QColor(255, 157, 139);
    QColor fill = ink;
    fill.setAlpha(option.state.testFlag(QStyle::State_MouseOver) ? 42 : 16);
    painter->setPen(Qt::NoPen);
    painter->setBrush(fill);
    painter->drawRoundedRect(rect, 5, 5);
    painter->setPen(ink);
    painter->drawText(rect, Qt::AlignCenter, option.fontMetrics.elidedText(action, Qt::ElideRight, rect.width()));
    painter->restore();
}
} // namespace

QRect AddonDelegate::buttonRect(const QStyleOptionViewItem &option, const QString &text)
{
    // Size the button to its label (plus frame padding) so long translated
    // strings like "Переустановить" aren't clipped, clamped to the cell width.
    // With no text (the progress bar shares this rect) fall back to a fixed width.
    const int pad = 28; // horizontal room for the push-button frame + breathing space
    const int wanted = text.isEmpty()
                           ? 96
                           : QFontMetrics(option.font).horizontalAdvance(text) + pad;
    // The menu can occupy the entire cell when the action column is narrow.
    const int w = qMin(wanted, qMax(0, option.rect.width() - 8));
    const int h = qMin(26, option.rect.height() - 6);
    QRect r(0, 0, qMax(0, w), qMax(0, h));
    r.moveCenter(option.rect.center());
    return r;
}

bool AddonDelegate::phaseHasButton(RowPhase phase)
{
    switch (phase) {
    case RowPhase::Checking:
    case RowPhase::Downloading:
    case RowPhase::Installing:
        return false;
    default:
        return true;
    }
}

QString AddonDelegate::buttonLabel(const QModelIndex &index, RowPhase phase)
{
    if (index.data(AddonTableModel::CatalogRole).toBool())
        return catalogActionLabel(catalogAction(phase, index.data(AddonTableModel::HasUpdateRole).toBool()));
    switch (phase) {
    case RowPhase::UpdateAvailable:
        return tr("Update");
    case RowPhase::NotInstalled:
    case RowPhase::Missing:
        return tr("Install");
    case RowPhase::CheckError:
        return tr("Retry check");
    case RowPhase::Error:
        return tr("Retry install");
    case RowPhase::Idle:
        return tr("Check");
    case RowPhase::UpToDate:
        return {};
    default:
        return tr("Reinstall");
    }
}

void AddonDelegate::drawProgress(QPainter *painter, const QStyleOptionViewItem &cell,
                                 const QModelIndex &index, RowPhase phase)
{
    const QVariant known = index.data(AddonTableModel::PercentRole); // invalid while unknown
    const int percent = known.toInt();
    if ((phase == RowPhase::Installing || phase == RowPhase::Downloading) && known.isValid()) {
        QStyleOptionProgressBar pb;
        pb.rect = buttonRect(cell);
        pb.minimum = 0;
        pb.maximum = 100;
        pb.progress = percent;
        pb.text = QStringLiteral("%1%").arg(percent);
        pb.textVisible = true;
        pb.state = QStyle::State_Enabled;
        QApplication::style()->drawControl(QStyle::CE_ProgressBar, &pb, painter);
    } else {
        QString t = tr("Working…");
        switch (phase) {
        case RowPhase::Checking:
            t = tr("Checking…");
            break;
        case RowPhase::Downloading:
            t = tr("Downloading…");
            break;
        case RowPhase::Installing:
            t = tr("Installing…");
            break;
        default:
            break;
        }
        painter->save();
        painter->setPen(cell.palette.color(QPalette::Disabled, QPalette::Text));
        QFont f = cell.font;
        f.setItalic(true);
        painter->setFont(f);
        painter->drawText(cell.rect, Qt::AlignCenter, t);
        painter->restore();
    }
}

void AddonDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                          const QModelIndex &index) const
{
    if (index.column() == col(TableColumn::Source)) {
        QStyledItemDelegate::paint(painter, option, index); // background/selection
        const bool hasMenu = !index.data(AddonTableModel::AmbiguousRole).toBool()
            && index.data(AddonTableModel::SourceCountRole).toInt() > 1;
        drawBadge(painter, option.rect,
                  static_cast<SourceType>(index.data(AddonTableModel::SourceTypeRole).toInt()),
                  hasMenu, option.palette.color(option.state.testFlag(QStyle::State_Selected)
                                                   ? QPalette::HighlightedText : QPalette::Text));
        return;
    }

    if (index.column() == col(TableColumn::Action)) {
        QStyledItemDelegate::paint(painter, option, index); // background/selection
        const auto phase = static_cast<RowPhase>(index.data(AddonTableModel::PhaseRole).toInt());
        auto cell = option;
        const auto color = option.palette.color(option.state.testFlag(QStyle::State_Selected)
                                                ? QPalette::HighlightedText : QPalette::Text);
        if (index.data(AddonTableModel::AmbiguousRole).toBool()) {
            painter->save();
            painter->setPen(color);
            painter->drawText(cell.rect, Qt::AlignCenter, tr("Duplicate name"));
            painter->restore();
            return;
        }
        if (!index.data(AddonTableModel::CatalogRole).toBool()) {
            painter->save();
            painter->setPen(color);
            painter->drawText(menuRect(option.rect), Qt::AlignCenter, QStringLiteral("•••"));
            painter->restore();
            cell.rect.adjust(0, 0, -kMenuWidth, 0);
        }
        const auto action = actionLabel(index, buttonLabel(index, phase));
        if (action.isEmpty()) {
            const QString label = phase == RowPhase::UpToDate
                ? tr("Up to date") : QString();
            painter->save();
            painter->setPen(option.palette.color(option.state.testFlag(QStyle::State_Selected)
                                                     ? QPalette::HighlightedText : QPalette::Text));
            painter->drawText(cell.rect, Qt::AlignCenter, label);
            painter->restore();
        } else if (phaseHasButton(phase)) {
            const auto rect = buttonRect(cell, action);
            drawAction(painter, option, rect, action, color, phase);
        } else {
            drawProgress(painter, cell, index, phase);
        }
        return;
    }

    QStyledItemDelegate::paint(painter, option, index);
}

QSize AddonDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QSize s = QStyledItemDelegate::sizeHint(option, index);
    s.setHeight(qMax(34, s.height()));
    return s;
}

bool AddonDelegate::editorEvent(QEvent *event, QAbstractItemModel *model,
                                const QStyleOptionViewItem &option, const QModelIndex &index)
{
    if (index.data(AddonTableModel::AmbiguousRole).toBool())
        return false;
    const auto *mouse = dynamic_cast<QMouseEvent *>(event);
    const bool keyboard = isActivationKey(event);
    const bool clicked = mouse != nullptr && event->type() == QEvent::MouseButtonRelease && mouse->button() == Qt::LeftButton;
    // Source column: click pops a dropdown of alternative download sources.
    if (index.column() == col(TableColumn::Source) && (clicked || keyboard)
        && index.data(AddonTableModel::SourceCountRole).toInt() > 1) {
        if (keyboard && !option.widget)
            return false;
        chooseSource(model, index, option, keyboard ? option.widget->mapToGlobal(option.rect.center())
                                                    : mouse->globalPosition().toPoint());
        return true;
    }

    // Let the base class handle other columns (notably the Name checkbox, whose
    // click toggles Qt::CheckStateRole).
    if (index.column() != col(TableColumn::Action))
        return QStyledItemDelegate::editorEvent(event, model, option, index);
    const auto phase = static_cast<RowPhase>(index.data(AddonTableModel::PhaseRole).toInt());
    auto cell = option;
    if (!index.data(AddonTableModel::CatalogRole).toBool()) {
        if (clicked && menuRect(option.rect).contains(mouse->position().toPoint())) {
            emit moreClicked(index);
            return true;
        }
        cell.rect.adjust(0, 0, -kMenuWidth, 0);
    }
    const auto label = actionLabel(index, buttonLabel(index, phase));
    if (!phaseHasButton(phase) || label.isEmpty())
        return false;
    if (keyboard || (clicked && buttonRect(cell, label).contains(mouse->position().toPoint()))) {
        emit actionClicked(index);
        return true;
    }
    return false;
}

} // namespace aam

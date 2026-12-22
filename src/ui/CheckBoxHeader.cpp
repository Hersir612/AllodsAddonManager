// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/CheckBoxHeader.h"

#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionButton>

namespace aam {

CheckBoxHeader::CheckBoxHeader(int checkColumn, QWidget *parent)
    : QHeaderView(Qt::Horizontal, parent), m_col(checkColumn)
{
    setSectionsClickable(true); // keep click-to-sort working on the other columns
}

void CheckBoxHeader::setCheckState(Qt::CheckState state)
{
    if (m_state == state)
        return;
    m_state = state;
    updateSection(m_col);
}

QRect CheckBoxHeader::indicatorRect(const QRect &sectionRect) const
{
    const int w = style()->pixelMetric(QStyle::PM_IndicatorWidth);
    const int h = style()->pixelMetric(QStyle::PM_IndicatorHeight);
    const int x = sectionRect.left() + 4;
    const int y = sectionRect.top() + ((sectionRect.height() - h) / 2);
    return {x, y, w, h};
}

void CheckBoxHeader::paintSection(QPainter *painter, const QRect &rect, int logicalIndex) const
{
    painter->save();
    QHeaderView::paintSection(painter, rect, logicalIndex); // label + sort indicator
    painter->restore();
    if (logicalIndex != m_col)
        return;

    QStyleOptionButton opt;
    opt.rect = indicatorRect(rect);
    opt.state = QStyle::State_Enabled;
    switch (m_state) {
    case Qt::Checked:
        opt.state |= QStyle::State_On;
        break;
    case Qt::PartiallyChecked:
        opt.state |= QStyle::State_NoChange;
        break;
    default:
        opt.state |= QStyle::State_Off;
        break;
    }
    style()->drawPrimitive(QStyle::PE_IndicatorCheckBox, &opt, painter, this);
}

void CheckBoxHeader::mousePressEvent(QMouseEvent *event)
{
    if (logicalIndexAt(event->pos()) == m_col) {
        const QRect sect(sectionViewportPosition(m_col), 0, sectionSize(m_col), height());
        if (indicatorRect(sect).contains(event->pos())) {
            emit toggled(m_state != Qt::Checked); // unchecked/partial → select all; checked → clear
            return;                               // consume so the click doesn't also sort
        }
    }
    QHeaderView::mousePressEvent(event);
}

} // namespace aam

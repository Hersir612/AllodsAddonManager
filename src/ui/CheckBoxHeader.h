// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QHeaderView>

namespace aam {

// A horizontal header that draws a tri-state "select all" checkbox in one column
// (the Name column). Clicking the box emits toggled(); the owner flips the rows
// and calls setCheckState() to reflect the new aggregate. Clicks elsewhere fall
// through to the base header, so click-to-sort on the other columns still works.
class CheckBoxHeader : public QHeaderView {
    Q_OBJECT
public:
    explicit CheckBoxHeader(int checkColumn, QWidget *parent = nullptr);

    void setCheckState(Qt::CheckState state);

signals:
    void toggled(bool nowChecked); // user clicked the box: select-all (true) / clear-all (false)

protected:
    void paintSection(QPainter *painter, const QRect &rect, int logicalIndex) const override;
    void mousePressEvent(QMouseEvent *event) override;

private:
    [[nodiscard]] QRect indicatorRect(const QRect &sectionRect) const;

    int m_col;
    Qt::CheckState m_state = Qt::Unchecked;
};

} // namespace aam

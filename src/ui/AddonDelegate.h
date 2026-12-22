// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QStyledItemDelegate>

namespace aam {

enum class RowPhase;

// Renders the Source badge and the per-row Action cell (Install/Update/Retry
// button, or a progress bar while busy, or an "up to date" check). The button
// is a pure event source: clicks are hit-tested in editorEvent and reported via
// actionClicked; the model holds the state, this class only paints.
class AddonDelegate : public QStyledItemDelegate {
    Q_OBJECT
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;
    [[nodiscard]] QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;

signals:
    void moreClicked(const QModelIndex &index);
    void actionClicked(const QModelIndex &index);

protected:
    bool editorEvent(QEvent *event, QAbstractItemModel *model, const QStyleOptionViewItem &option,
                     const QModelIndex &index) override;

private:
    [[nodiscard]] static QRect buttonRect(const QStyleOptionViewItem &option, const QString &text = QString());
    static void drawProgress(QPainter *painter, const QStyleOptionViewItem &cell, const QModelIndex &index, RowPhase phase);
    [[nodiscard]] static bool phaseHasButton(RowPhase phase);
    [[nodiscard]] static QString buttonLabel(const QModelIndex &index, RowPhase phase);
};

} // namespace aam

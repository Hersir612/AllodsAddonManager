// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/Theme.h"

#include <QGuiApplication>
#include <QPalette>
#include <QPainter>
#include <QPixmap>
#include <QStyleHints>

namespace aam::Theme {

bool isDark()
{
    switch (QGuiApplication::styleHints()->colorScheme()) {
    case Qt::ColorScheme::Dark:
        return true;
    case Qt::ColorScheme::Light:
        return false;
    case Qt::ColorScheme::Unknown:
        break;
    }
    // Mid-grey is the dividing line between a light and a dark window.
    constexpr int kMidLightness = 128;
    return QGuiApplication::palette().color(QPalette::Window).lightness() < kMidLightness;
}

QColor updateAvailableText()
{
    // Lightened on dark themes so it stays legible against a dark row.
    return isDark() ? QColor(0x73, 0xd1, 0x6c) : QColor(0x2e, 0x7d, 0x32);
}

QIcon icon(Symbol symbol)
{
    QPixmap pixmap(48, 48);
    pixmap.fill(Qt::transparent);
    QPainter p(&pixmap);
    p.setRenderHint(QPainter::Antialiasing);
    p.scale(2, 2);
    p.setPen(QPen(QGuiApplication::palette().color(QPalette::WindowText), 1.8,
                  Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    switch (symbol) {
    case Symbol::Archive:
        p.drawRoundedRect(QRect(3, 4, 18, 5), 1, 1);
        p.drawPolyline(QPolygon{{4, 9}, {4, 20}, {20, 20}, {20, 9}});
        p.drawLine(10, 13, 14, 13);
        break;
    case Symbol::Settings:
        for (const int y : {5, 12, 19}) {
            const int x = y == 12 ? 15 : 9;
            p.drawLine(3, y, x - 2, y);
            p.drawLine(x + 2, y, 21, y);
            p.drawEllipse(QPoint(x, y), 2, 2);
        }
        break;
    case Symbol::Add:
        p.drawLine(4, 12, 20, 12);
        p.drawLine(12, 4, 12, 20);
        break;
    case Symbol::Search:
        p.drawEllipse(QPoint(10, 10), 6, 6);
        p.drawLine(15, 15, 21, 21);
        break;
    case Symbol::Activity:
        p.drawEllipse(QPoint(12, 12), 9, 9);
        p.drawPolyline(QPolygon{{12, 6}, {12, 12}, {16, 15}});
        break;
    case Symbol::Refresh:
        p.drawArc(QRect(4, 4, 16, 16), 0, 315 * 16);
        p.drawPolyline(QPolygon{{16, 13}, {18, 18}, {22, 15}});
        break;
    }
    p.end();
    return {pixmap};
}

QString windowCss()
{
    const QString border = isDark() ? QStringLiteral("#424954") : QStringLiteral("#d6dbe2");
    const QString accent = isDark() ? QStringLiteral("#8ebaff") : QStringLiteral("#225fb9");
    return QStringLiteral(R"(
        QToolBar { border: 0; spacing: 6px; padding: 6px 12px; }
        QToolBar QToolButton { padding: 5px 8px; border-radius: 5px; }
        QToolBar QToolButton:hover { background: palette(midlight); }
        QTabWidget::pane { border: 0; }
        QTabBar::tab { padding: 9px 14px; border-bottom: 2px solid %1; }
        QTabBar::tab:selected { color: %2; border-bottom-color: %2; font-weight: bold; }
        QTabBar::tab:hover:!selected { background: palette(midlight); }
        QTableView, QTextBrowser, QPlainTextEdit, QListWidget {
            background: palette(base); border: 1px solid %1; border-radius: 6px;
        }
        QHeaderView::section { padding: 7px 3px; border: 0; border-bottom: 1px solid %1;
                              background: palette(window); font-weight: bold; }
        QLineEdit, QComboBox, QPushButton { min-height: 22px; padding: 4px 8px;
            border: 1px solid %1; border-radius: 5px; background: palette(base); }
        QLineEdit:focus, QComboBox:focus, QPushButton:focus, QPushButton:hover { border-color: %2; }
        QPushButton:checked { color: %2; border-color: %2; }
        QPushButton:pressed { background: palette(midlight); }
        QPushButton#primary:enabled { color: white; background: #245eb4; border-color: #245eb4; font-weight: bold; }
        QPushButton#primary:hover { background: #184a98; }
        QLabel#heading { font-size: 15pt; font-weight: bold; }
        QLabel#brand { font-size: 12pt; font-weight: bold; padding-right: 12px; }
        QStatusBar { padding: 3px 10px; }
        QStatusBar::item { border: none; }
    )").arg(border, accent);
}

QString accentButtonCss()
{
    // Lightened on dark themes to keep contrast against a dark window.
    return QStringLiteral("font-weight:bold; color:%1;")
        .arg(isDark() ? QStringLiteral("#73d16c") : QStringLiteral("#1a7f37"));
}

} // namespace aam::Theme

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QWidget>

class QComboBox;
class QHBoxLayout;
class QLineEdit;
class QSortFilterProxyModel;
class QTableView;
class QVBoxLayout;

namespace aam {
class AddonController;

class AddonPage : public QWidget {
    Q_OBJECT
public:
    enum class Kind { Installed, Updates, Catalog };
    explicit AddonPage(Kind kind, AddonController *controller, QWidget *parent);
    [[nodiscard]] QStringList checkedNames() const;
    [[nodiscard]] bool filtered() const;
    void resetFilters();
    void focusSearch();
    [[nodiscard]] QLineEdit *search() const { return m_search; }
    [[nodiscard]] QHBoxLayout *commands() const { return m_commands; }
    [[nodiscard]] QVBoxLayout *body() const { return m_body; }
    [[nodiscard]] QTableView *view() const { return m_view; }
    [[nodiscard]] QSortFilterProxyModel *proxy() const { return m_proxy; }

private:
    void buildActions(Kind kind, AddonController *controller);
    QLineEdit *m_search;
    QComboBox *m_source;
    QComboBox *m_state;
    QHBoxLayout *m_commands;
    QVBoxLayout *m_body;
    QTableView *m_view;
    QSortFilterProxyModel *m_proxy;
};
} // namespace aam

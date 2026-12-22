// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDialog>

class QPushButton;

namespace aam {
class AddonController;

class ActivityDialog : public QDialog {
    Q_OBJECT
public:
    ActivityDialog(AddonController *controller, QWidget *parent);
    [[nodiscard]] QPushButton *button() const { return m_button; }

private:
    QPushButton *m_button;
};
} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/ActivityDialog.h"

#include "ui/AddonController.h"
#include "ui/Theme.h"

#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTime>
#include <QVBoxLayout>

namespace aam {
ActivityDialog::ActivityDialog(AddonController *controller, QWidget *parent)
    : QDialog(parent)
    , m_button(new QPushButton(Theme::icon(Theme::Symbol::Activity), tr("Activity"), parent))
{
    resize(720, 400);
    setWindowTitle(tr("Activity"));
    auto *log = new QPlainTextEdit(this);
    log->setReadOnly(true);
    // Keep at most 500 recent lines. Limit long provider messages even when
    // they contain no line breaks, for at most 2 Mi UTF-16 code units.
    constexpr int kHistoryLines = 500;
    constexpr qsizetype kMessageLimit = 4096;
    log->setMaximumBlockCount(kHistoryLines);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(log);
    auto *progress = new QLabel(this);
    progress->setTextFormat(Qt::PlainText);
    progress->setWordWrap(true);
    progress->hide();
    layout->addWidget(progress);
    auto *clear = new QPushButton(tr("Clear"), this);
    connect(clear, &QPushButton::clicked, log, &QPlainTextEdit::clear);
    layout->addWidget(clear);
    connect(m_button, &QPushButton::clicked, this, [this] {
        show();
        raise();
        activateWindow();
    });
    connect(controller, &AddonController::status, log, [log](const QString &msg) {
        log->appendPlainText(QTime::currentTime().toString() + QStringLiteral("  ") + msg.left(kMessageLimit));
    });
    connect(controller, &AddonController::progressStatus, progress, [progress](const QString &msg) {
        progress->setText(msg.left(kMessageLimit));
        progress->show();
    });
    connect(controller, &AddonController::busyChanged, progress, [progress](bool busy) {
        if (!busy)
            progress->hide();
    });
}
} // namespace aam

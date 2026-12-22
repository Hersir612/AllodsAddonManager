// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/BackupDialog.h"

#include "ui/AddonController.h"

#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <concepts>
#include <numeric>
#include <utility>

namespace aam {
namespace {
using File = WebDavStorage::RemoteFile;
void setup(QTableWidget *table, const QStringList &labels)
{
    table->setColumnCount(std::saturating_cast<int>(labels.size()));
    table->setHorizontalHeaderLabels(labels);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->verticalHeader()->hide();
    table->setShowGrid(false);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->verticalHeader()->setDefaultSectionSize(34);
}
} // namespace

BackupDialog::BackupDialog(AddonController *controller, const QStringList &names, QWidget *parent)
    : QDialog(parent)
    , m_controller(controller)
    , m_location(new QComboBox(this))
    , m_archives(new QTableWidget(this))
    , m_parts(new QTableWidget(this))
    , m_restore(new QPushButton(tr("Restore selected"), this))
    , m_cancel(new QPushButton(tr("Cancel operation"), this))
    , m_status(new QLabel(this))
    , m_tools(new QWidget(this))
{
    setWindowTitle(tr("Backups"));
    resize(960, 520);
    auto *layout = new QVBoxLayout(this);
    auto *bar = new QHBoxLayout(m_tools);
    bar->setContentsMargins(0, 0, 0, 0);
    m_location->addItems({tr("Local"), tr("Cloud")});
    bar->addWidget(m_location);
    const auto button = [this, bar](const QString &label, std::invocable auto fn) {
        auto *b = new QPushButton(label, m_tools);
        b->setAutoDefault(false);
        bar->addWidget(b);
        connect(b, &QPushButton::clicked, this, std::move(fn));
        return b;
    };
    button(tr("Refresh"), [this] { reload(); });
    button(tr("Open ZIP…"), [this] {
        const auto zip = QFileDialog::getOpenFileName(this, tr("Open ZIP…"), m_controller->backupRoot(),
                                                       tr("Backups (*.zip)"));
        if (!zip.isEmpty()) {
            m_archives->clearSelection();
            inspect(zip);
        }
    });
    bar->addStretch();
    button(tr("Back up all"), [controller] { controller->backupAll(); })
        ->setEnabled(controller->installedModel()->rowCount() > 0);
    if (!names.isEmpty())
        button(tr("Back up selected (%1)").arg(names.size()), [controller, names] { controller->backupSelected(names); });
    layout->addWidget(m_tools);
    auto *split = new QSplitter(this);
    setup(m_archives, {tr("Archive"), tr("Modified"), tr("Size")});
    setup(m_parts, {tr("Addon"), tr("Files"), tr("Settings")});
    split->addWidget(m_archives);
    split->addWidget(m_parts);
    split->setSizes({520, 400});
    layout->addWidget(split, 1);
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);
    auto *bottom = new QHBoxLayout;
    auto *close = new QPushButton(tr("Close"), this);
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        if (m_readStop.stop_possible())
            m_readStop.request_stop();
        else
            m_controller->cancel();
    });
    bottom->addWidget(m_cancel);
    bottom->addStretch();
    bottom->addWidget(close);
    bottom->addWidget(m_restore);
    m_restore->setObjectName(QStringLiteral("primary"));
    m_restore->setAutoDefault(false);
    layout->addLayout(bottom);
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_restore, &QPushButton::clicked, this, &BackupDialog::confirm);
    connect(m_parts, &QTableWidget::itemChanged, this, &BackupDialog::refresh);
    connect(m_parts->horizontalHeader(), &QHeaderView::sectionClicked, this, [this](int column) {
        toggleColumn(column);
    });
    connect(m_location, &QComboBox::currentIndexChanged, this, &BackupDialog::reload);
    connect(controller, &AddonController::busyChanged, this, &BackupDialog::refresh);
    connect(controller, &AddonController::status, m_status, &QLabel::setText);
    connect(controller, &AddonController::progressStatus, m_status, &QLabel::setText);
    connect(controller, &AddonController::backupCreated, this, [this] {
        if (m_location->currentIndex() == 0)
            reload();
    });
    connect(controller, &AddonController::remoteBackupsListed, this, [this](const QList<File> &files, const QString &error) {
        list(files);
        if (!error.isEmpty())
            m_status->setText(error);
    });
    connect(controller, &AddonController::previewReady, this, &BackupDialog::inspect);
    connect(&m_reader, &QFutureWatcherBase::finished, this, &BackupDialog::finishInspection);
    connect(m_archives, &QTableWidget::itemSelectionChanged, this, [this] {
        const auto items = m_archives->selectedItems();
        if (items.isEmpty())
            return;
        const auto name = m_archives->item(items.first()->row(), 0)->text();
        m_parts->setRowCount(0);
        refresh();
        if (m_location->currentIndex() == 0)
            inspect(QDir(m_controller->backupRoot()).filePath(name));
        else
            m_controller->previewRemote(name);
    });
    reload();
}

void BackupDialog::toggleColumn(int column)
{
    if (column == 0)
        return;
    bool select = false;
    const QSignalBlocker guard(m_parts);
    for (int r = 0; r < m_parts->rowCount(); ++r)
        if (const auto *item = m_parts->item(r, column))
            select |= item->checkState() != Qt::Checked;
    for (int r = 0; r < m_parts->rowCount(); ++r)
        if (auto *item = m_parts->item(r, column))
            item->setCheckState(select ? Qt::Checked : Qt::Unchecked);
    refresh();
}

void BackupDialog::done(int result)
{
    if (m_readStop.stop_possible() || m_controller->busy()) {
        m_pendingClose = result;
        m_readStop.request_stop();
        return;
    }
    m_controller->clearPreview();
    QDialog::done(result);
}

void BackupDialog::refresh()
{
    const bool ready = !m_controller->busy() && !m_readStop.stop_possible();
    if (ready && m_pendingClose) {
        const int result = *m_pendingClose;
        m_pendingClose.reset();
        m_controller->clearPreview();
        QDialog::done(result);
        return;
    }
    m_cancel->setVisible(!ready);
    m_archives->setEnabled(ready);
    m_tools->setEnabled(ready);
    m_parts->setEnabled(ready);
    m_restore->setEnabled(ready && !selection().isEmpty() && m_controller->rootReady());
}

void BackupDialog::reload()
{
    m_archives->setRowCount(0);
    m_parts->setRowCount(0);
    m_path.clear();
    refresh();
    if (m_location->currentIndex() != 0) {
        m_controller->fetchRemoteBackups();
        return;
    }
    QList<File> files;
    const QDir folder(m_controller->backupRoot());
    for (const auto &info : folder.entryInfoList({QStringLiteral("*.zip")}, QDir::Files))
        files.append({.name = info.fileName(), .modified = info.lastModified(), .size = info.size()});
    list(std::move(files));
}

void BackupDialog::list(QList<File> files)
{
    for (auto &file : files) {
        if (file.modified && file.modified->isValid())
            continue;
        const auto stamp = QFileInfo(file.name).completeBaseName().right(15);
        const auto date = QDateTime::fromString(stamp, QStringLiteral("yyyyMMdd-HHmmss"));
        file.modified = date.isValid() ? std::optional(date) : std::nullopt;
    }
    std::ranges::sort(files, std::greater<>(), &File::modified);
    m_archives->setRowCount(0);
    for (const auto &file : std::as_const(files)) {
        const int row = m_archives->rowCount();
        m_archives->insertRow(row);
        auto *name = new QTableWidgetItem(file.name);
        name->setToolTip(file.name);
        m_archives->setItem(row, 0, name);
        const auto date = file.modified ? QLocale().toString(file.modified->toLocalTime(), QLocale::ShortFormat)
                                        : QString();
        m_archives->setItem(row, 1, new QTableWidgetItem(date));
        m_archives->setItem(row, 2, new QTableWidgetItem(file.size ? QLocale().formattedDataSize(*file.size) : QString()));
    }
    m_status->setText(files.isEmpty() ? tr("No backups yet") : tr("Select an archive to preview it"));
}

void BackupDialog::inspect(const QString &path)
{
    m_readStop = std::stop_source{};
    const auto token = m_readStop.get_token();
    m_path = path;
    m_parts->setRowCount(0);
    m_status->setText(tr("Reading archive…"));
    refresh();
    m_reader.setFuture(QtConcurrent::run([path, token] { return BackupService::inspect(path, token); }));
}

void BackupDialog::finishInspection()
{
    const auto result = m_reader.future().takeResult();
    const auto stop = std::exchange(m_readStop, std::stop_source{std::nostopstate});
    if (stop.stop_requested()) {
        m_archives->clearSelection();
        m_status->setText(tr("Cancelled"));
    } else if (result) {
        populate(*result);
    } else {
        m_status->setText(result.error().message);
    }
    refresh();
}

void BackupDialog::populate(const BackupService::Contents &contents)
{
    const QSignalBlocker guard(m_parts);
    for (const auto &entry : contents.entries) {
        if (!entry.hasFiles && !entry.hasConfig)
            continue;
        const int row = m_parts->rowCount();
        m_parts->insertRow(row);
        auto *name = new QTableWidgetItem(entry.name + QLatin1Char(' ') + entry.version);
        name->setData(Qt::UserRole, entry.name);
        m_parts->setItem(row, 0, name);
        for (const int column : {1, 2}) {
            if (!(column == 1 ? entry.hasFiles : entry.hasConfig))
                continue;
            auto *item = new QTableWidgetItem;
            item->setCheckState(Qt::Checked);
            m_parts->setItem(row, column, item);
        }
    }
    m_status->setText(tr("%1 · Click a column heading to toggle all components.").arg(QFileInfo(m_path).fileName()));
}

BackupService::Selection BackupDialog::selection() const
{
    BackupService::Selection selected;
    using enum BackupService::Parts;
    for (int row = 0; row < m_parts->rowCount(); ++row) {
        const auto checked = [this, row](int column) {
            const auto *item = m_parts->item(row, column);
            return item && item->checkState() == Qt::Checked;
        };
        const bool files = checked(1);
        const bool settings = checked(2);
        const auto single = files ? Files : Settings;
        if (files || settings)
            selected.insert(m_parts->item(row, 0)->data(Qt::UserRole).toString(), files && settings ? Both : single);
    }
    return selected;
}

void BackupDialog::confirm()
{
    auto selected = selection();
    if (selected.isEmpty())
        return;
    QStringList lines;
    using enum BackupService::Parts;
    for (auto it = selected.cbegin(); it != selected.cend(); ++it) {
        const auto single = it.value() == Files ? tr("Files") : tr("Settings");
        const auto label = it.value() == Both ? tr("Files and settings") : single;
        lines << it.key() + QStringLiteral(" · ") + label;
    }
    lines.sort();
    QMessageBox box(QMessageBox::Warning, tr("Restore selected"), {},
                    QMessageBox::Yes | QMessageBox::No, this);
    box.setTextFormat(Qt::PlainText);
    box.setDefaultButton(QMessageBox::No);
    const QString summary = lines.join(QLatin1Char('\n'));
    const auto preview = lines.size() <= 10 ? summary : lines.mid(0, 10).join(QLatin1Char('\n')) + QStringLiteral("\n…");
    box.setText(tr("Replace selected folders in %1?\n%2")
                    .arg(BackupService::modsRootFor(m_controller->addonsRoot()), preview));
    if (lines.size() > 10)
        box.setDetailedText(summary);
    if (box.exec() == QMessageBox::Yes)
        m_controller->restoreFromFile(m_path, std::move(selected));
}
} // namespace aam

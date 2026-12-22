// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/BackupService.h"
#include "core/RemoteStorage.h"

#include <QDialog>
#include <QFutureWatcher>

#include <optional>
#include <stop_token>

class QComboBox;
class QLabel;
class QPushButton;
class QTableWidget;

namespace aam {
class AddonController;

class BackupDialog : public QDialog {
    Q_OBJECT
public:
    BackupDialog(AddonController *controller, const QStringList &names, QWidget *parent);
    void done(int result) override;

private:
    void toggleColumn(int column);
    void reload();
    void list(QList<WebDavStorage::RemoteFile> files);
    void inspect(const QString &path);
    void finishInspection();
    void populate(const BackupService::Contents &contents);
    [[nodiscard]] BackupService::Selection selection() const;
    void confirm();
    void refresh();
    AddonController *m_controller;
    QComboBox *m_location;
    QTableWidget *m_archives;
    QTableWidget *m_parts;
    QPushButton *m_restore;
    QPushButton *m_cancel;
    QLabel *m_status;
    QWidget *m_tools;
    QString m_path;
    QFutureWatcher<Result<BackupService::Contents>> m_reader;
    std::stop_source m_readStop{std::nostopstate};
    std::optional<int> m_pendingClose;
};
} // namespace aam

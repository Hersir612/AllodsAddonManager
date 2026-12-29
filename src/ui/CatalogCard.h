// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QWidget>

class QHBoxLayout;
class QLabel;
class QPushButton;
class QScrollArea;
class QTabWidget;

namespace aam {
struct AddonRow;
struct AlloderNotice;
class DescriptionBrowser;

class CatalogCard : public QWidget {
    Q_OBJECT
public:
    explicit CatalogCard(QWidget *parent);
    void showRow(const AddonRow *row, bool branchPicker = false);
    void showDetails(const QString &name, const QStringList &paths, const QString &versionsHtml,
                     const AlloderNotice &notice);

signals:
    void actionRequested();
    void branchRequested();

private:
    void clearShots();
    void showGallery(const QStringList &paths, int index);
    QTabWidget *m_detailTabs;
    DescriptionBrowser *m_history;
    DescriptionBrowser *m_license;
    QLabel *m_licenseLabel;
    void showLicense(const AlloderNotice &notice);
    DescriptionBrowser *m_browseDetail;
    QPushButton *m_catalogAction;
    QPushButton *m_branch;
    QLabel *m_catalogInfo;
    QScrollArea *m_browseShots;
    QHBoxLayout *m_shotsLayout;
    QString m_selectedBrowseName;
    QString m_selectedAlloderId;
};
} // namespace aam

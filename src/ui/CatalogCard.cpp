// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/CatalogCard.h"

#include "ui/AddonTableModel.h"
#include "ui/CatalogAction.h"
#include "ui/DescriptionBrowser.h"
#include "ui/AlloderDialog.h"
#include "ui/QtChild.h"

#include <QDialog>
#include <QImageReader>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTabWidget>
#include <QTextDocument>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace aam {
QString catalogActionLabel(CatalogAction action)
{
    if (action == CatalogAction::Install)
        return CatalogCard::tr("Install");
    return action == CatalogAction::Update ? CatalogCard::tr("Update") : CatalogCard::tr("Reinstall");
}

CatalogCard::CatalogCard(QWidget *parent)
    : QWidget(parent)
    , m_license(makeQtChild<DescriptionBrowser>(*this))
    , m_licenseLabel(makeQtChild<QLabel>(*this))
{
    auto *detailLayout = new QVBoxLayout(this);
    detailLayout->setContentsMargins(0, 0, 0, 0);
    auto *header = new QHBoxLayout;
    m_catalogInfo = new QLabel(this);
    m_catalogInfo->setTextFormat(Qt::PlainText);
    m_catalogInfo->setWordWrap(true);
    m_catalogInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    header->addWidget(m_catalogInfo, 1);
    m_branch = new QPushButton(tr("Choose branch…"), this);
    m_branch->hide();
    connect(m_branch, &QPushButton::clicked, this, &CatalogCard::branchRequested);
    header->addWidget(m_branch);
    m_catalogAction = new QPushButton(this);
    m_catalogAction->setObjectName(QStringLiteral("primary"));
    m_catalogAction->hide();
    connect(m_catalogAction, &QPushButton::clicked, this, &CatalogCard::actionRequested);
    header->addWidget(m_catalogAction);
    detailLayout->addLayout(header);
    m_licenseLabel->setTextFormat(Qt::PlainText);
    m_licenseLabel->setWordWrap(true);
    m_licenseLabel->hide();
    detailLayout->addWidget(m_licenseLabel);
    m_detailTabs = new QTabWidget(this);
    detailLayout->addWidget(m_detailTabs, 1);
    m_browseDetail = new DescriptionBrowser(this);
    m_browseDetail->document()->setDocumentMargin(12);
    m_browseDetail->setMinimumHeight(60);
    m_browseDetail->setPlaceholderText(tr("Select an addon to see its description."));
    m_detailTabs->addTab(m_browseDetail, tr("Description"));
    m_browseShots = new QScrollArea(this);
    m_browseShots->setWidgetResizable(true);
    m_browseShots->setMinimumHeight(68);
    m_browseShots->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_browseShots->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    auto *shotsInner = new QWidget(m_browseShots);
    m_shotsLayout = new QHBoxLayout(shotsInner);
    m_shotsLayout->setContentsMargins(2, 2, 2, 2);
    m_shotsLayout->addStretch();
    m_browseShots->setWidget(shotsInner);
    m_detailTabs->addTab(m_browseShots, tr("Screenshots"));
    m_history = new DescriptionBrowser(this);
    m_detailTabs->addTab(m_history, tr("History"));
    m_detailTabs->addTab(m_license, tr("License"));
    m_detailTabs->setTabVisible(3, false);
    m_detailTabs->setTabEnabled(1, false);
    m_detailTabs->setTabEnabled(2, false);
}

void CatalogCard::clearShots()
{
    const QLayoutItem *it = nullptr;
    while ((it = m_shotsLayout->takeAt(0))) {
        if (it->widget())
            it->widget()->deleteLater();
        delete it;
    }
    m_shotsLayout->addStretch();
    m_detailTabs->setTabEnabled(1, false);
}

void CatalogCard::showLicense(const AlloderNotice &notice)
{
    auto summary = notice.license.section(QLatin1Char('\n'), 0, 0);
    if (notice.licenseState == LicenseState::Pending)
        summary = tr("Details unavailable");
    else if (summary.isEmpty())
        summary = tr("Not specified");
    constexpr qsizetype kCaptionLength = 80;
    const auto caption = summary.size() > kCaptionLength ? summary.left(kCaptionLength) + QStringLiteral("…") : summary;
    m_licenseLabel->setText(tr("Alloder.ru · Author: %1 · License: %2").arg(notice.author, caption));
    m_licenseLabel->show();
    m_license->setPlainText(AlloderDialog::licenseText(notice));
    m_detailTabs->setTabVisible(3, true);
}

void CatalogCard::showRow(const AddonRow *r, bool branchPicker)
{
    m_branch->setVisible(branchPicker && r != nullptr && !r->ambiguous && r->source().type == SourceType::GitLab);
    const int scroll = r && m_selectedBrowseName == r->name() ? m_browseDetail->verticalScrollBar()->value() : 0;
    clearShots();
    m_detailTabs->setTabEnabled(2, false);
    m_history->clear();
    m_selectedAlloderId.clear();
    m_licenseLabel->hide();
    m_license->clear();
    m_detailTabs->setTabVisible(3, false);
    m_catalogAction->hide();
    m_catalogInfo->clear();
    if (!r || !r->catalog) {
        m_selectedBrowseName.clear();
        m_browseDetail->clear();
        return;
    }
    m_selectedBrowseName = r->name();
    if (const auto *alloder = r->alloderOffer()) {
        m_selectedAlloderId = alloder->ref.addonId;
        if (alloder->alloder)
            showLicense(*alloder->alloder);
    }
    m_catalogInfo->setText(QStringList{r->name(), r->source().displayId(), r->availableLabel()}.join(QStringLiteral("  ·  ")));
    if (!r->ambiguous) {
        m_catalogAction->setText(catalogActionLabel(catalogAction(r->operation.phase, r->update.hasUpdate)));
        m_catalogAction->show();
    }

    QString html = QStringLiteral("<h3>%1</h3>").arg(r->name().toHtmlEscaped());
    QStringList meta;
    if (!r->author().isEmpty())
        meta << tr("Author: %1").arg(r->author().toHtmlEscaped());
    if (!r->catalog->gameVersion.isEmpty())
        meta << tr("for Allods %1").arg(r->catalog->gameVersion.toHtmlEscaped());
    if (r->catalog->updatedAt.isValid())
        meta << tr("updated %1").arg(QLocale().toString(r->catalog->updatedAt.date(), QLocale::ShortFormat));
    if (r->catalog->downloads > 0)
        meta << tr("%n download(s)", nullptr, r->catalog->downloads);
    if (r->catalog->downloadsMonth > 0)
        meta << tr("%n this month", nullptr, r->catalog->downloadsMonth);
    if (!r->catalog->tags.isEmpty())
        meta << tr("Tags: %1").arg(r->catalog->tags.join(QStringLiteral(", ")).toHtmlEscaped());
    if (!meta.isEmpty())
        html += QStringLiteral("<p>%1</p>").arg(meta.join(QStringLiteral(" · ")));

    QString desc = r->catalog->description.isEmpty() ? r->catalog->previewBody : r->catalog->description;
    if (desc.isEmpty()) {
        html += QStringLiteral("<p>%1</p>").arg(tr("No description."));
    } else {
        if (!Qt::mightBeRichText(desc)) // GitHub/GitLab descriptions are plain text
            desc = QStringLiteral("<p>%1</p>").arg(desc.toHtmlEscaped().replace(QLatin1Char('\n'),
                                                                                QStringLiteral("<br>")));
        html += desc;
    }
    m_browseDetail->setHtml(html);

    m_browseDetail->verticalScrollBar()->setValue(scroll);
}

void CatalogCard::showDetails(const QString &name, const QStringList &screenshotPaths, const QString &versionsHtml,
                              const AlloderNotice &notice)
{
    if (name != m_selectedBrowseName || notice.addonId != m_selectedAlloderId)
        return;
    if (!notice.title.isEmpty())
        showLicense(notice);
    if (!versionsHtml.isEmpty())
        m_history->setHtml(versionsHtml);
    m_detailTabs->setTabEnabled(2, !versionsHtml.isEmpty());

    clearShots();
    constexpr int kThumbH = 96;
    // A panorama may be wide; nothing sensible is wider than this at 96px tall.
    constexpr int kMaxThumbW = 1024;
    int added = 0;
    for (const QString &path : screenshotPaths) {
        // Decode straight to the thumbnail height — avoids holding a full-res
        // QPixmap and a separate scale pass for what's a 96px-tall preview.
        QImageReader reader(path);
        // The dimensions are whatever the downloaded file's header claims: scale
        // in 64 bits and clamp, so a header of 2^31 pixels cannot overflow.
        const QSize full = reader.size();
        if (full.isValid() && full.height() > kThumbH) {
            const qint64 scaledW = qint64{full.width()} * kThumbH / full.height();
            reader.setScaledSize(QSize(static_cast<int>(std::clamp<qint64>(scaledW, 1, kMaxThumbW)), kThumbH));
        }
        const QImage img = reader.read();
        if (img.isNull())
            continue;
        const QPixmap thumb = QPixmap::fromImage(img);
        auto *btn = new QToolButton;
        btn->setAutoRaise(true);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(tr("Open screenshot"));
        btn->setIcon(QIcon(thumb));
        btn->setIconSize(thumb.size());
        connect(btn, &QToolButton::clicked, this,
                [this, screenshotPaths, path] { showGallery(screenshotPaths, static_cast<int>(screenshotPaths.indexOf(path))); });
        m_shotsLayout->insertWidget(m_shotsLayout->count() - 1, btn); // before the stretch
        ++added;
    }
    if (added > 0)
        m_detailTabs->setTabEnabled(1, true);
}

void CatalogCard::showGallery(const QStringList &paths, int index)
{
    QDialog gallery(this);
    gallery.resize(860, 560);
    auto *layout = new QVBoxLayout(&gallery);
    auto *image = new QLabel(&gallery);
    image->setAlignment(Qt::AlignCenter);
    image->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    layout->addWidget(image, 1);
    const auto step = [&](int delta) {
        index = (index + delta + static_cast<int>(paths.size())) % static_cast<int>(paths.size());
        gallery.setWindowTitle(tr("Screenshots") + QStringLiteral("  %1 / %2").arg(index + 1).arg(paths.size()));
        image->setPixmap(QPixmap(paths.at(index)).scaled(image->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
    };
    auto *controls = new QHBoxLayout;
    for (const int delta : {-1, 1}) {
        auto *button = new QPushButton(delta < 0 ? tr("Previous") : tr("Next"), &gallery);
        button->setShortcut(QKeySequence(delta < 0 ? Qt::Key_Left : Qt::Key_Right));
        connect(button, &QPushButton::clicked, &gallery, [step, delta] { step(delta); });
        controls->addWidget(button);
    }
    layout->addLayout(controls);
    gallery.show();
    step(0);
    gallery.exec();
}

} // namespace aam

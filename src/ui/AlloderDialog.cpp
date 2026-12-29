// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/AlloderDialog.h"
#include "ui/QtChild.h"
#include "ui/DescriptionBrowser.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>

namespace aam {
QString AlloderDialog::licenseText(const AlloderNotice &notice)
{
    auto license = notice.license;
    if (notice.licenseState == LicenseState::Pending)
        license = tr("Details unavailable");
    else if (license.isEmpty())
        license = tr("Not specified. Rights belong to the author.");
    auto text = tr("%1\nAuthor: %2\nLicense: %3").arg(notice.title, notice.author, license);
    if (!notice.addonId.isEmpty() && !notice.revision.isEmpty())
        text += tr("\nID: %1 · Version: %2\nFile revision: %3").arg(notice.addonId, notice.version, notice.revision);
    return text;
}

AlloderDialog::AlloderDialog(
    const AlloderTerms &terms, const QList<AlloderNotice> &notices, bool accepted, QWidget *parent)
    : QDialog(parent)
{
    const bool viewing = notices.isEmpty();
    setWindowTitle(viewing || !accepted ? tr("Alloder.ru user agreement") : tr("Install from Alloder.ru"));
    constexpr QSize kAgreementSize{620, 580};
    constexpr QSize kReviewSize{620, 320};
    resize(viewing || !accepted ? kAgreementSize : kReviewSize);
    auto *layout = makeQtChild<QVBoxLayout>(*this);
    auto *source = makeQtChild<QLabel>(*this,
        tr("Source: <a href=\"https://alloder.ru/terms\">Alloder.ru</a> · %1").arg(terms.edition.toHtmlEscaped()));
    source->setOpenExternalLinks(true);
    layout->addWidget(source);
    if (!viewing) {
        auto *licenses = makeQtChild<DescriptionBrowser>(*this);
        licenses->setObjectName(QStringLiteral("alloderLicenses"));
        QStringList rows;
        for (const auto &notice : notices)
            rows << licenseText(notice);
        licenses->setPlainText(rows.join(QStringLiteral("\n\n")));
        layout->addWidget(licenses, 1);
    }
    if (viewing || !accepted) {
        auto *body = makeQtChild<DescriptionBrowser>(*this);
        body->setPlainText(terms.text);
        layout->addWidget(body, 3);
    }
    auto *buttons = makeQtChild<QDialogButtonBox>(*this, viewing ? QDialogButtonBox::Close : QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    if (!viewing) {
        auto *proceed
            = buttons->addButton(accepted ? tr("Download") : tr("Accept and download"), QDialogButtonBox::AcceptRole);
        if (!accepted) {
            auto *check = makeQtChild<QCheckBox>(*this, tr("I have read and accept the Alloder.ru user agreement."));
            layout->addWidget(check);
            proceed->setEnabled(false);
            connect(check, &QCheckBox::toggled, proceed, &QPushButton::setEnabled);
        }
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    }
    layout->addWidget(buttons);
}
} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/DescriptionBrowser.h"

#include <QByteArray>
#include <QDesktopServices>
#include <QImage>
#include <QTextDocument>

namespace aam {

namespace {

// What every resource request is answered with. It has to be an answer: when a
// lookup yields nothing, Qt falls back to the file system twice over —
// QTextDocument opens a local file named by the URL, and the image handler calls
// QImage::load() on the raw src text. A valid stand-in stops both.
QVariant inertResource(int type)
{
    if (type == QTextDocument::ImageResource) {
        QImage blank(1, 1, QImage::Format_ARGB32_Premultiplied);
        blank.fill(Qt::transparent);
        return blank;
    }
    return QByteArray(""); // empty, but not null
}

// A document that resolves every resource to the stand-in itself, so the
// answer does not depend on which widget (if any) owns it.
class InertDocument : public QTextDocument {
public:
    using QTextDocument::QTextDocument;

protected:
    QVariant loadResource(int type, const QUrl & /*name*/) override { return inertResource(type); }
};

} // namespace

DescriptionBrowser::DescriptionBrowser(QWidget *parent)
    : QTextBrowser(parent)
{
    setDocument(new InertDocument(this));
    setOpenLinks(false);         // never navigate inside the widget
    setOpenExternalLinks(false); // …nor let Qt open whatever the link says
    connect(this, &QTextBrowser::anchorClicked, this, [](const QUrl &url) {
        if (isWebLink(url))
            QDesktopServices::openUrl(url);
    });
}

bool DescriptionBrowser::isWebLink(const QUrl &url)
{
    const QString scheme = url.scheme();
    return url.isValid() && !url.host().isEmpty()
        && (scheme.compare(QLatin1StringView("https"), Qt::CaseInsensitive) == 0
            || scheme.compare(QLatin1StringView("http"), Qt::CaseInsensitive) == 0);
}

QVariant DescriptionBrowser::loadResource(int type, const QUrl & /*name*/)
{
    return inertResource(type);
}

} // namespace aam

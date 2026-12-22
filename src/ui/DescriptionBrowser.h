// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QTextBrowser>
#include <QUrl>
#include <QVariant>

namespace aam {

// Shows an addon's description. The HTML comes from the network (alloder.ru
// bodies, repository descriptions) and is written by whoever published the
// addon, so this browser renders it and does nothing else on its behalf:
//   - it loads no resources at all: every image is a blank pixel. Qt's rich text
//     would otherwise read any local file or UNC path named by an <img> (on
//     Windows the latter starts an authenticated SMB connection to a host of the
//     author's choosing);
//   - a clicked link is handed to the system only if it is a web address, never
//     file:, a custom scheme, or anything else the OS would launch a program for.
class DescriptionBrowser : public QTextBrowser {
    Q_OBJECT
public:
    explicit DescriptionBrowser(QWidget *parent = nullptr);

    // http or https with a host.
    [[nodiscard]] static bool isWebLink(const QUrl &url);

    QVariant loadResource(int type, const QUrl &name) override;
};

} // namespace aam

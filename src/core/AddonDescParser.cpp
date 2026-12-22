// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AddonDescParser.h"

#include <QFile>
#include <QXmlStreamReader>

namespace aam::AddonDescParser {

AddonManifest parseBytes(const QByteArray &xml)
{
    // Two manifest layouts exist in the wild and must both be handled:
    //   1) nested + lowercase: <userAddonInfo><author/><version/></userAddonInfo>
    //      (e.g. ModernUI)
    //   2) flat + capitalised: <Author/> <Version/> directly under <UIAddon>
    //      (e.g. ModernBossMod, ModernScrollingBattleText)
    // So we match tag names case-insensitively, position-independently, taking
    // the first occurrence of each. <apiVersion> doesn't collide with "version"
    // (different length), and these fields are always leaf text.
    AddonManifest m;
    QXmlStreamReader xr(xml);

    while (!xr.atEnd()) {
        if (xr.readNext() != QXmlStreamReader::StartElement)
            continue;
        const QStringView tag = xr.name();
        if (m.name.isEmpty() && tag.compare(u"Name", Qt::CaseInsensitive) == 0)
            m.name = xr.readElementText().trimmed();
        else if (m.version.isEmpty() && tag.compare(u"version", Qt::CaseInsensitive) == 0)
            m.version = xr.readElementText().trimmed();
        else if (m.revision.isEmpty() && tag.compare(u"revision", Qt::CaseInsensitive) == 0)
            m.revision = xr.readElementText().trimmed();
        else if (m.author.isEmpty() && tag.compare(u"author", Qt::CaseInsensitive) == 0)
            m.author = xr.readElementText().trimmed();
    }

    if (xr.hasError())
        m.name.clear();
    return m;
}

AddonManifest parseFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return parseBytes(f.readAll());
}

} // namespace aam::AddonDescParser

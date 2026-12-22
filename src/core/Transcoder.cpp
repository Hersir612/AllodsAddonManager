// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Transcoder.h"

#include "core/FsUtil.h"

#include <QFile>
#include <QStringView>

namespace aam {
namespace {

// Qt builds without ICU lack a Windows-1251 codec. Bytes C0..FF map to А..я.
// The remaining non-ASCII bytes are listed in order, with 98 undefined.
constexpr QStringView kExtended = u"ЂЃ‚ѓ„…†‡€‰Љ‹ЊЌЋЏ"
                                  u"ђ‘’“”•–—\uFFFD™љ›њќћџ"
                                  u"\u00A0ЎўЈ¤Ґ¦§Ё©Є«¬\u00AD®Ї"
                                  u"°±Ііґµ¶·ё№є»јЅѕї";
static_assert(kExtended.size() == 64);

QByteArray toCp1251(QStringView text)
{
    QByteArray out;
    out.reserve(text.size());
    for (const QChar c : text) {
        const auto u = c.unicode();
        if (u < 0x80) {
            out.append(static_cast<char>(u));
        } else if (u >= 0x0410 && u <= 0x044F) {
            out.append(static_cast<char>(0xC0 + (u - 0x0410)));
        }
        else {
            const auto idx = kExtended.indexOf(c);
            out.append(idx < 0 || c == QChar::ReplacementCharacter ? '?' : static_cast<char>(0x80 + idx));
        }
    }
    return out;
}

QString fromCp1251(QByteArrayView bytes)
{
    QString out;
    out.reserve(bytes.size());
    for (const char c : bytes) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x80)
            out.append(QLatin1Char(c));
        else if (byte >= 0xC0)
            out.append(QChar(static_cast<char16_t>(0x0410 + byte - 0xC0)));
        else
            out.append(kExtended.at(byte - 0x80));
    }
    return out;
}

} // namespace

Result<bool> Transcoder::transcodeRusLua(const QString &addonDir, TextEncoding encoding)
{
    const QString path = addonDir + QStringLiteral("/Scripts/Locales/rus.lua");
    QFile f(path);
    if (!f.exists())
        return false;
    if (!f.open(QIODevice::ReadOnly))
        return std::unexpected(Error::io(QStringLiteral("cannot read %1").arg(path)));
    const QByteArray raw = f.readAll();
    if (f.error() != QFileDevice::NoError)
        return std::unexpected(Error::io(QStringLiteral("cannot read %1").arg(path)));
    f.close();

    // Russian locale files ship as UTF-8 or CP1251. ASCII works in either.
    if (raw.isValidUtf8() == (encoding == TextEncoding::Utf8))
        return false;
    const auto converted = encoding == TextEncoding::Utf8
        ? fromCp1251(raw).toUtf8() : toCp1251(QString::fromUtf8(raw));
    if (converted == raw)
        return false;
    if (auto e = FsUtil::writeFileAtomic(path, converted); !e)
        return std::unexpected(e.error());
    return true;
}

} // namespace aam

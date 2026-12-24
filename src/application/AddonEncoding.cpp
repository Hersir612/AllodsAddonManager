// SPDX-License-Identifier: GPL-3.0-or-later
#include "application/AddonEncoding.h"

#include <QSettings>

namespace aam::AddonEncoding {
using namespace Qt::StringLiterals;

std::optional<TextEncoding> fromCodePage(QStringView codePage)
{
    if (codePage == u"1251")
        return TextEncoding::Cp1251;
    if (codePage == u"65001")
        return TextEncoding::Utf8;
    return {};
}

std::optional<TextEncoding> detect()
{
#ifdef Q_OS_WIN
    // AAM itself opts in to UTF-8 via activeCodePage. Read the system ACP
    // independently of the process code page, including under Wine.
    const QSettings pages(u"HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Nls\\CodePage"_s,
                          QSettings::NativeFormat);
    return fromCodePage(pages.value(u"ACP"_s).toString().trimmed());
#else
    // A native Linux locale does not tell us the game's Wine code page.
    return {};
#endif
}

TextEncoding resolve(EncodingMode mode, std::optional<TextEncoding> detected)
{
    if (mode == EncodingMode::Automatic)
        return detected.value_or(TextEncoding::Cp1251);
    return mode == EncodingMode::Utf8 ? TextEncoding::Utf8 : TextEncoding::Cp1251;
}

} // namespace aam::AddonEncoding

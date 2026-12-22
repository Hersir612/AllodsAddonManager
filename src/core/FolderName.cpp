// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/FolderName.h"

#include <QList>

#include <algorithm>
#include <array>

namespace aam {

namespace {

constexpr QStringView kForbidden = u"/\\:*?\"<>|";

constexpr std::array<QStringView, 6> kDevices = {u"CON", u"PRN", u"AUX", u"NUL", u"CONIN$", u"CONOUT$"};

// CON, PRN, AUX, NUL, COM0-9, LPT0-9 — reserved by Windows whatever follows the
// first dot ("NUL.txt" still opens the device).
bool isWindowsDeviceName(QStringView name)
{
    const qsizetype dot = name.indexOf(u'.');
    const QStringView stem = (dot < 0 ? name : name.first(dot)).trimmed();
    if (std::ranges::any_of(kDevices, [stem](QStringView d) {
            return stem.compare(d, Qt::CaseInsensitive) == 0;
        }))
        return true;
    // COM0-9 / LPT0-9, where Windows also takes the superscript digits ¹ ² ³.
    // Spelled out: QChar::isDigit() is true for every Unicode decimal digit and
    // false for the superscripts.
    constexpr QStringView kPortDigits = u"0123456789\u00B9\u00B2\u00B3";
    if (stem.size() != 4 || !kPortDigits.contains(stem.at(3)))
        return false;
    const QStringView port = stem.first(3);
    return port.compare(u"COM", Qt::CaseInsensitive) == 0
        || port.compare(u"LPT", Qt::CaseInsensitive) == 0;
}

enum class LeadingDot { Forbidden, Allowed };

bool isPortableSegment(QStringView seg, LeadingDot leadingDot)
{
    if (seg.isEmpty() || seg.size() > FolderName::kMaxLength)
        return false;
    if (seg == u"." || seg == u"..")
        return false;
    if (leadingDot == LeadingDot::Forbidden && seg.front() == u'.')
        return false;
    if (seg.back() == u'.' || seg.back() == u' ')
        return false;
    if (std::ranges::any_of(seg, [](QChar c) { return c.unicode() < 0x20 || kForbidden.contains(c); }))
        return false;
    return !isWindowsDeviceName(seg);
}

} // namespace

std::optional<FolderName> FolderName::parse(QStringView raw)
{
    if (!isPortableSegment(raw, LeadingDot::Forbidden))
        return std::nullopt;
    return FolderName(raw.toString());
}

bool isSafeRelativePath(QStringView rel)
{
    if (rel.isEmpty())
        return false;
    // KeepEmptyParts: "a//b" and a trailing '/' have an empty segment and fail.
    return std::ranges::all_of(rel.split(u'/'), [](QStringView seg) {
        return isPortableSegment(seg, LeadingDot::Allowed);
    });
}

} // namespace aam

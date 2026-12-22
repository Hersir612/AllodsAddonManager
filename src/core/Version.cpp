// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Version.h"

#include <QRegularExpression>
#include <QStringView>

#include <algorithm>
#include <limits>

namespace aam {

namespace {

constexpr bool isAsciiHexDigit(QChar c) noexcept
{
    const char16_t u = c.unicode();
    return (u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f') || (u >= u'A' && u <= u'F');
}

// A commit id rather than a number: at least 7 hex digits (git's short form)
// with a letter among them. "1a2b3c4" is one; "2024" and "beta2" are not.
bool looksLikeCommitId(QStringView word)
{
    constexpr qsizetype kShortestCommitId = 7;
    return word.size() >= kShortestCommitId && std::ranges::all_of(word, isAsciiHexDigit)
        && std::ranges::any_of(word, [](QChar c) { return c.isLetter(); });
}

// "dev", "dev 1a2b3c4", "Dev-…": a development build, named after a commit.
bool isDevBuild(QStringView raw)
{
    constexpr QStringView kDev = u"dev";
    return raw.startsWith(kDev, Qt::CaseInsensitive)
        && (raw.size() == kDev.size() || !raw.at(kDev.size()).isLetterOrNumber());
}

} // namespace

Version::Version(const QString &raw)
    : m_raw(raw.trimmed())
{
    // A development build has no place in a numeric order, whatever digits its
    // commit id happens to contain: it is unordered against everything but itself.
    if (isDevBuild(m_raw))
        return;

    static const QRegularExpression wordRe(QStringLiteral("[0-9A-Za-z]+"));
    static const QRegularExpression digitsRe(QStringLiteral("\\d+"));
    auto words = wordRe.globalMatchView(m_raw);
    while (words.hasNext()) {
        const QStringView word = words.next().capturedView();
        if (looksLikeCommitId(word))
            continue;
        auto runs = digitsRe.globalMatchView(word);
        while (runs.hasNext()) {
            // A run too long for 64 bits is still "larger than anything real";
            // dropping it would shift the following segments one place left.
            bool ok = false;
            const qulonglong v = runs.next().capturedView().toULongLong(&ok);
            m_segments.append(ok ? v : std::numeric_limits<qulonglong>::max());
        }
    }
}

std::partial_ordering Version::compare(const Version &other) const
{
    if (m_raw == other.m_raw)
        return std::partial_ordering::equivalent;
    if (m_segments.isEmpty() || other.m_segments.isEmpty())
        return std::partial_ordering::unordered;

    const qsizetype n = std::max(m_segments.size(), other.m_segments.size());
    for (qsizetype i = 0; i < n; ++i) {
        const qulonglong a = i < m_segments.size() ? m_segments.at(i) : 0;
        const qulonglong b = i < other.m_segments.size() ? other.m_segments.at(i) : 0;
        if (a != b)
            return a < b ? std::partial_ordering::less : std::partial_ordering::greater;
    }
    return std::partial_ordering::equivalent;
}

bool isNewerVersion(const QString &installed, const QString &latest)
{
    if (latest.isEmpty())
        return false;
    if (installed.isEmpty())
        return true;
    const auto order = Version(installed).compare(Version(latest));
    if (order == std::partial_ordering::unordered)
        return installed != latest;
    return order == std::partial_ordering::less;
}

QString extractVersionToken(const QString &text)
{
    // A dotted-number run, e.g. "3.4.8" or "1.2". Requiring a dot keeps bare
    // integers (years, counts, the "57" of a <revision>) from matching here.
    static const QRegularExpression number(QStringLiteral("\\d+(?:\\.\\d+)+"));
    // The same, but right after a 'v'/'ver' marker — preferred when present so a
    // string with several numbers picks the one actually labelled as a version.
    static const QRegularExpression vTagged(
        QStringLiteral("v(?:er)?\\.?\\s*(\\d+(?:\\.\\d+)+)"), QRegularExpression::CaseInsensitiveOption);

    const auto vm = vTagged.match(text);
    if (vm.hasMatch())
        return vm.captured(1);
    const auto nm = number.match(text);
    return nm.hasMatch() ? nm.captured(0) : QString();
}

} // namespace aam

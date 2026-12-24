// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AddonMatch.h"

#include <QFileInfo>

#include <algorithm>

namespace aam::AddonMatch {

namespace {

// A trailing pak token is "noise" (a version or content hash) rather than part of
// the name: a version like "123" / "r3" / "v10" (≤3 leading letters then digits),
// or a long hex content hash (alloder uses 10 chars; ≥8 avoids eating short words).
// ASCII only, on the code unit itself: <cctype> takes an unsigned char value and
// the token is text from the network.
[[nodiscard]] constexpr bool isAsciiHexDigit(QChar c) noexcept
{
    const char16_t u = c.unicode();
    return (u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f') || (u >= u'A' && u <= u'F');
}

[[nodiscard]] bool isVersionOrHash(const QString &tok)
{
    if (tok.isEmpty())
        return true;

    const auto *firstNonLetter = std::ranges::find_if_not(tok, [](QChar c) { return c.isLetter(); });
    const qsizetype letters = firstNonLetter - tok.begin();
    if (letters <= 3 && firstNonLetter != tok.end()
        && std::ranges::all_of(firstNonLetter, tok.end(), [](QChar c) { return c.isDigit(); }))
        return true; // "123", "r3", "v10", "rev2"

    return tok.size() >= 8 && std::ranges::all_of(tok, isAsciiHexDigit);
}

[[nodiscard]] bool authorMatches(const QString &author, const AddonInfo &info)
{
    const QString owner = normalizeName(info.author);
    if (author.size() >= 3 && owner == author)
        return true;
    return info.sourceRef.type == SourceType::GitHub
        && ((author == u"hersir" && owner == u"hersir612") || (author == u"nomercy" && owner == u"sbulatnikov"));
}

} // namespace

QString normalizeName(const QString &s)
{
    QString out;
    out.reserve(s.size());
    for (const QChar c : s)
        if (c.isLetterOrNumber())
            out += c.toLower();
    return out;
}

QString pakStem(const QString &fileName)
{
    const QString base = QFileInfo(fileName).completeBaseName(); // drop ".pak"
    QStringList parts = base.split(QLatin1Char('_'), Qt::SkipEmptyParts);
    while (!parts.isEmpty() && isVersionOrHash(parts.last()))
        parts.removeLast();
    return parts.join(QString());
}

std::vector<AddonInfo> candidates(const QString &name, const QString &folderName, const QString &author,
                                  const std::vector<AddonInfo> &catalog)
{
    return Index(catalog).candidates(name, folderName, author);
}

Index::Index(std::vector<AddonInfo> catalog) : m_catalog(std::move(catalog))
{
    for (std::size_t i = 0; i < m_catalog.size(); ++i) {
        const auto &info = m_catalog.at(i);
        const auto title = normalizeName(info.name);
        const auto stem = normalizeName(pakStem(info.fileName));
        if (title.size() >= 3)
            m_positions.tryEmplace(title).iterator.value().append(i);
        if (stem != title && stem.size() >= 3)
            m_positions.tryEmplace(stem).iterator.value().append(i);
    }
}

std::vector<AddonInfo> Index::candidates(const QString &name, const QString &folderName,
                                         const QString &author) const
{
    const QString fk = normalizeName(folderName);
    const QString nk = normalizeName(name);
    const QString ak = normalizeName(author);

    // Guard against trivial collisions on very short keys.
    const auto usable = [](const QString &k) { return k.size() >= 3; };

    std::vector<AddonInfo> best;
    int bestScore = 0;
    const auto folders = m_positions.value(fk);
    const auto names = m_positions.value(nk);
    QList<std::size_t> positions;
    std::ranges::set_union(folders, names, std::back_inserter(positions));
    for (const auto i : std::as_const(positions)) {
        const auto &a = m_catalog.at(i);
        const QString tk = normalizeName(a.name);            // title (may be localized)
        const QString pk = normalizeName(pakStem(a.fileName)); // technical stem

        int score = 0;
        if (usable(fk) && ((usable(pk) && fk == pk) || (usable(tk) && fk == tk)))
            score = 3; // folder name matches — strongest
        else if (usable(nk) && ((usable(pk) && nk == pk) || (usable(tk) && nk == tk)))
            score = 2; // manifest name matches
        if (score == 0)
            continue;
        if (authorMatches(ak, a))
            score += 2; // author can disambiguate a folder and manifest conflict

        if (score > bestScore) {
            bestScore = score;
            best.clear();
        }
        if (score == bestScore && !std::ranges::contains(best, a.sourceRef, &AddonInfo::sourceRef))
            best.push_back(a);
    }
    return best;
}

std::optional<AddonInfo> match(const QString &name, const QString &folderName, const QString &author,
                               const std::vector<AddonInfo> &catalog)
{
    const auto matches = candidates(name, folderName, author, catalog);
    if (matches.size() != 1)
        return std::nullopt;
    return matches.front();
}

} // namespace aam::AddonMatch

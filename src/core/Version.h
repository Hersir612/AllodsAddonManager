// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QList>
#include <QString>
#include <compare>

namespace aam {

// Tolerant comparator for heterogeneous version strings seen across the three
// sources: "v2.1.4", "9.1", "3.0.5", "r13", "dev". Every run of digits becomes
// a numeric segment; segments are compared lexicographically (missing trailing
// segments treated as 0). A string with no numbers ("dev"), a development build
// named after a commit ("dev 1a2b3c4") and a bare commit id are `unordered`
// against anything but an identical string — the caller then offers an update
// whenever the two strings differ.
class Version {
public:
    Version() = default;
    explicit Version(const QString &raw);

    [[nodiscard]] const QString &raw() const noexcept { return m_raw; }
    [[nodiscard]] bool isEmpty() const noexcept { return m_raw.isEmpty(); }
    [[nodiscard]] bool hasNumbers() const noexcept { return !m_segments.isEmpty(); }

    [[nodiscard]] std::partial_ordering compare(const Version &other) const;

private:
    QString m_raw;
    QList<qulonglong> m_segments;
};

// Whether `latest` should be offered as an update over `installed`. An unknown
// latest version never is; with nothing installed any version is. Where the two
// have no numeric order (a development build named after a commit) an update is
// offered whenever the strings differ — there is no telling which is newer, and
// hiding a changed build would be the worse mistake.
[[nodiscard]] bool isNewerVersion(const QString &installed, const QString &latest);

// Pull a version token out of free text such as an addon's display name
// ("Universe v.3.4.8" -> "3.4.8"). Prefers a `v`-prefixed token, then any
// dotted-number run; requires at least one dot so bare integers/years
// ("2024", a download count) are not mistaken for a version. Empty if none.
[[nodiscard]] QString extractVersionToken(const QString &text);

} // namespace aam

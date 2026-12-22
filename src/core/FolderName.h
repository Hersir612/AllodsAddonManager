// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringView>

#include <optional>
#include <utility>

namespace aam {

// The name of one directory directly under <Addons> (or of one file in a backup
// folder). It can only be obtained through parse(), so holding a FolderName is
// proof the text is safe to append to a directory path on Windows and Linux:
// one segment, no traversal, no drive or stream separator, no reserved device
// name. Names from archives, manifests, WebDAV listings and the database are
// untrusted and must pass through here before they reach a path.
class FolderName {
public:
    // nullopt unless `raw` is a single, portable path segment:
    //   - 1..kMaxLength characters;
    //   - none of / \ : * ? " < > | and no control characters;
    //   - not "." or "..", no leading dot (our own .staging and
    //     .aam-swap-* working dirs live there), no trailing dot or space (Windows strips them silently);
    //   - not a Windows device name (NUL, CON, COM1, … with or without extension).
    [[nodiscard]] static std::optional<FolderName> parse(QStringView raw);

    [[nodiscard]] const QString &toString() const noexcept { return m_value; }

    [[nodiscard]] friend bool operator==(const FolderName &, const FolderName &) = default;

    // NTFS limits one path segment to 255 UTF-16 units; ext4 to 255 bytes. Addon
    // names are short ASCII in practice, so the tighter of the two is not chased.
    static constexpr qsizetype kMaxLength = 255;

private:
    explicit FolderName(QString value) : m_value(std::move(value)) {}

    QString m_value;
};

// True when `rel` is a non-empty forward-slashed relative path whose every
// segment is safe to create under a directory: no empty, "." or ".." segment, no
// separator or control character, no trailing dot or space, no Windows device
// name. Unlike FolderName a segment may start with a dot (".gitignore"). For
// entry paths taken from an archive.
[[nodiscard]] bool isSafeRelativePath(QStringView rel);

} // namespace aam

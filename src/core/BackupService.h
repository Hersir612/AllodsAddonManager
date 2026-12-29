// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"
#include "core/FsUtil.h"
#include "core/Types.h"

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <optional>

#include <expected>
#include <functional>
#include <stop_token>
#include <utility>
#include <vector>

// Backup / restore of installed addons AND their settings.
//
// Allods stores an addon's files in <gameRoot>/data/Mods/Addons/<Name>/ and,
// since patch 9.0, that addon's saved settings separately in
// <gameRoot>/data/Mods/Configs/<Name>/ (user.cfg). Both are addressed by the
// same folder name and are siblings under data/Mods, so a backup of an addon is
// both directories zipped together.
//
// Backup zip layout (so a restore is a routed extraction):
//   aam-backup.json          — manifest (schema, tool version, timestamp, addons)
//   Addons/<Name>/…          — the addon's files
//   Configs/<Name>/…         — the addon's settings (may be absent)
namespace aam::BackupService {

// One addon to include in a backup.
struct Item {
    QString name;     // addon + config folder name
    QString version;  // recorded in the manifest (tracked or manifest version)
    SourceRef source; // recorded in the manifest (provenance; may be Unknown)
};

// What a backup zip contains (from its manifest, cross-checked against entries).
struct Entry {
    QString name;
    QString version;
    SourceRef source;
    bool hasFiles = false;  // an Addons/<name>/ subtree is present
    bool hasConfig = false; // a Configs/<name>/ subtree is present
};
struct Contents {
    int schema = 0;
    QString toolVersion;
    QDateTime createdAt;
    std::vector<Entry> entries;
    int fileCount = 0; // total file entries (excl. manifest) — for restore progress
};

struct Summary {
    QString path;       // the .zip that was written
    int addonCount = 0; // addons that contributed at least one file
    int fileCount = 0;  // total file entries written (excl. manifest)
};

// progress(done, total) is called per file; returning false aborts with
// Error::cancelled. `total` may be 0 for the manifest-only edge case.
using Progress = std::function<bool(qint64 done, qint64 total)>;

// --- Pure path helpers (no filesystem; unit-tested) ----------------------

// "<…>/data/Mods/Addons" → "<…>/data/Mods/Configs" (the settings sibling).
[[nodiscard]] QString configsRootFor(const QString &addonsRoot);
// "<…>/data/Mods/Addons" → "<…>/data/Mods" (the parent of both).
[[nodiscard]] QString modsRootFor(const QString &addonsRoot);

// --- Operations ----------------------------------------------------------

enum class Publish { Replace, CreateNew };

// Zip each item's Addons/<name> and Configs/<name> into destZip with a
// manifest. Items with neither directory present are skipped.
[[nodiscard]] Result<Summary> backup(
    const QString &addonsRoot, const std::vector<Item> &items, const QString &destZip,
    const QString &toolVersion, const Progress &progress = {}, Publish publish = Publish::Replace);

// Read a backup zip's manifest and list what it holds.
[[nodiscard]] Result<Contents> inspect(const QString &zipPath, const std::stop_token &token = {});

enum class Parts { Files, Settings, Both };
using Selection = QHash<QString, Parts>;

// Own the staging directories until the caller commits the swaps or cancels.
// Each entry's file/config flags are derived from the swaps added with it.
// Preparation is independent of the database and safe on a worker thread.
class PreparedRestore {
public:
    PreparedRestore(std::optional<QTemporaryDir> addons, std::optional<QTemporaryDir> configs)
        : m_addons(std::move(addons)), m_configs(std::move(configs))
    {}

    void add(Entry entry, std::optional<FsUtil::FileSwap> files, std::optional<FsUtil::FileSwap> config)
    {
        if (!files && !config)
            return;
        entry.hasFiles = files.has_value();
        entry.hasConfig = config.has_value();
        if (files)
            m_swaps.push_back(std::move(*files));
        if (config)
            m_swaps.push_back(std::move(*config));
        m_entries.append(std::move(entry));
    }

    [[nodiscard]] const QList<Entry> &entries() const noexcept { return m_entries; }
    [[nodiscard]] const std::vector<FsUtil::FileSwap> &swaps() const noexcept { return m_swaps; }

private:
    std::optional<QTemporaryDir> m_addons;
    std::optional<QTemporaryDir> m_configs;
    std::vector<FsUtil::FileSwap> m_swaps;
    QList<Entry> m_entries;
};

[[nodiscard]] Result<PreparedRestore> prepareRestore(
    const QString &zipPath, const QString &addonsRoot, const QStringList &names = {},
    const std::optional<Selection> &selection = {}, const Progress &progress = {},
    const std::stop_token &token = {});

// The selection must be nonempty and every requested component must be present.
// Both means both, even if an archive changed after preview. Returns the
// entries actually restored, sorted by folder name (the index is a QMap).
[[nodiscard]] Result<QList<Entry>> restoreSelected(
    const QString &zipPath, const QString &addonsRoot, const Selection &selection,
    const Progress &progress = {});

// Restore addons from a backup zip into addonsRoot (+ its Configs sibling).
// `names` empty → restore everything in the backup. Each addon's files and
// settings are extracted to a staging dir on the same volume, then swapped
// into place atomically (any existing target is moved aside and restored
// on failure). Returns the entries actually restored, sorted by folder name.
[[nodiscard]] Result<QList<Entry>> restore(
    const QString &zipPath, const QString &addonsRoot, const QStringList &names = {},
    const Progress &progress = {});

inline constexpr QLatin1StringView kManifestName{"aam-backup.json"};
inline constexpr QLatin1StringView kAddonsPrefix{"Addons/"};
inline constexpr QLatin1StringView kConfigsPrefix{"Configs/"};
inline constexpr int kSchema = 1;

} // namespace aam::BackupService



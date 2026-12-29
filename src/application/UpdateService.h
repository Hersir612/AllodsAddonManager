// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"
#include "core/Error.h"

#include <QCoro/QCoroTask>

#include <chrono>
#include <optional>
#include <stop_token>
#include <vector>

#include <functional>
#include <initializer_list>

namespace aam {
// One download source for an addon (an addon may be on several at once).
struct CatalogOffer {
    SourceRef ref;
    QString version; // latest version at this source (may be empty)
    bool prerelease = false;
    VersionOrigin versionOrigin = VersionOrigin::Current;
    std::optional<Revisions> revisions = std::nullopt; // dependency commit SHAs at this source
    QString revision{}; // commit SHA or Alloder file identity
    std::optional<AlloderNotice> alloder = std::nullopt;
};

// The download sources known for one addon, and which of them is in use.
//
// A class because the two belong together: the active source is always one of
// the list (or there is none), and a source appears in it once. The row used to
// keep the list, an index and a copy of the active reference as three public
// fields that four different places had to remember to update in step.
class SourceList {
public:
    SourceList() = default;
    // The given sources in order, the first one in use (duplicates collapse).
    SourceList(std::initializer_list<CatalogOffer> sources)
    {
        for (const CatalogOffer &source : sources)
            add(source);
    }

    [[nodiscard]] const QList<CatalogOffer> &all() const noexcept { return m_sources; }
    [[nodiscard]] qsizetype size() const noexcept { return m_sources.size(); }
    [[nodiscard]] bool isEmpty() const noexcept { return m_sources.isEmpty(); }
    [[nodiscard]] bool contains(const SourceRef &ref) const;

    // A nonempty list can be awaiting the user's choice between tied matches.
    [[nodiscard]] std::optional<int> activeIndex() const noexcept { return m_active; }
    void clearChoice() noexcept { m_active.reset(); }
    // The source in use, or nullptr when there is none.
    [[nodiscard]] const CatalogOffer *active() const noexcept;
    // Its reference — an invalid SourceRef when there is none.
    [[nodiscard]] const SourceRef &activeRef() const noexcept;

    // Add a source at the end. One already listed (same reference) keeps its
    // place and takes the new version when that is not empty.
    void add(CatalogOffer source);
    // Make the source at `index` / with reference `ref` the one in use. False,
    // changing nothing, when there is no such source.
    bool activate(int index);
    bool activate(const SourceRef &ref);
    // Record the latest version seen at the source in use (no-op when empty).
    void setActiveVersion(const QString &version);
    // Reorder by `rank` (lower first, ties keep their order). The source in use
    // stays the same source.
    void orderBy(std::function_ref<int(const CatalogOffer &)> rank);
    // Keep the installed binding when removing inferred GitHub alternatives.
    // Returns whether the active source remained selected.
    [[nodiscard]] bool retainAuthors(const InstalledAddon &installed, const QStringList &authors);
    void addMatches(const std::vector<AddonInfo> &matches, const std::vector<AddonInfo> &alternatives);

private:
    QList<CatalogOffer> m_sources;
    std::optional<int> m_active;
};

struct UpdateStatus {
    QString latestVersion;
    bool hasUpdate = false;

    [[nodiscard]] bool available(const InstalledAddon &installed, const CatalogOffer *entry) const;
};
class ProviderRegistry;

namespace UpdateService {
struct Target {
    QString name;
    SourceRef ref;
    QString path;
};

[[nodiscard]] CatalogOffer checkedOffer(const SourceRef &source, const ReleaseInfo &release);

using OnMatches = std::move_only_function<void(const InstalledAddon &, const std::vector<AddonInfo> &,
                                              const std::vector<AddonInfo> &)>;
[[nodiscard]] QCoro::Task<QStringList> discover(ProviderRegistry *registry, QList<InstalledAddon> pending,
                                                std::stop_token token, OnMatches matches);

using OnChecked = std::move_only_function<void(const Target &, const Result<ReleaseInfo> &)>;
QCoro::Task<void> check(ProviderRegistry *registry, std::vector<Target> items, std::stop_token token,
                         std::optional<std::chrono::steady_clock::time_point> since, OnChecked checked);
} // namespace UpdateService
} // namespace aam

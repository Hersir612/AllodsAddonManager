// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ArchiveService.h"
#include "core/FolderName.h"
#include "core/Http.h"
#include "core/Types.h"

#include <QCoro/QCoroTask>
#include <QSet>

#include <expected>
#include <functional>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>

namespace aam {

class Database;

// What an install is doing right now.
enum class InstallPhase { Downloading, Extracting, Finalizing };

// One progress report. The installer says what it is doing as data; wording
// and translation are the caller's.
struct InstallProgress {
    InstallPhase phase = InstallPhase::Downloading;
    QString subject;            // what the phase is working on (asset or addon name); may be empty
    std::optional<int> percent; // 0..100, absent while the amount of work is unknown
};

struct InstallTarget {
    QString name;                     // the addon row being installed/switched
    std::optional<FolderName> folder; // the row's actual folder when it differs from the name
};

struct InstallRequest {
    SourceRef ref;
    ReleaseInfo release;   // already-resolved (latest or specific)
    std::optional<InstallTarget> target; // one row of a bundle; nullopt = install every root
    QString addonsRoot;    // <client>/data/Mods/Addons
    TextEncoding localeEncoding = TextEncoding::Utf8;
    // Case-folded folder names blocked because the installed addon is ambiguous.
    QSet<QString> conflictingFolders;
    QHash<QString, QString> existingFolders; // manifest name to folder, including bundle members
    // Builds the authorized download request for the chosen asset. Injected by the
    // caller (which owns the provider) so the Installer needs no provider/registry
    // dependency — keeping core/ free of any dependency on providers/.
    std::function<HttpRequest(const SourceRef &, const AssetInfo &)> buildDownload;
};

struct InstallOutcome {
    std::vector<InstalledAddon> installed; // one per AddonDesc (bundles)
};

// Robust install: download to a .part, validate (zip magic + libarchive),
// extract each addon to a staging dir on the SAME volume as <Addons>, then swap
// into place atomically, with the previous folders restored on failure. Records provenance in the DB.
class Installer {
public:
    Installer(IHttpClient &http, Database &db) : m_http(http), m_db(db) {}

    // `onProgress` is called on the caller's thread as the install advances.
    // `token` cancels the download + extraction.
    using ProgressFn = std::move_only_function<void(const InstallProgress &)>;
    [[nodiscard]] QCoro::Task<Result<InstallOutcome>> install(
        InstallRequest req, ProgressFn onProgress = {},
        std::stop_token token = {});

    // Forget `name` in the provenance DB and delete its folder. `folder` is the
    // directory actually on disk, which need not match the manifest name the DB is
    // keyed by; nullopt for an addon whose folder is already gone.
    [[nodiscard]] Result<void> uninstall(const QString &name,
                                                       const std::optional<FolderName> &folder,
                                                       const QString &addonsRoot);

    // Each addon of an archive with the directory it was extracted to.
    using StagedList = std::vector<std::pair<AddonRoot, QString>>;

private:
    // Sends one progress report to the caller's callback, if there is one.
    using Reporter = std::function<void(InstallPhase, const QString &subject, std::optional<int> percent)>;

    // Fetch the asset into `partPath` and check that it is an archive.
    [[nodiscard]] QCoro::Task<Result<void>> download(HttpRequest request, QString assetName, QString partPath,
                                                     Reporter report, std::stop_token token);
    // Swap the staged addons into place and record them.
    [[nodiscard]] Result<InstallOutcome> commit(const InstallRequest &req, const StagedList &staged,
                                                const Reporter &report);

    IHttpClient &m_http;
    Database &m_db;
};

} // namespace aam

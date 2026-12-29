// SPDX-License-Identifier: GPL-3.0-or-later
#include "cli/Cli.h"
#include "core/AlloderProtocol.h"

#include "application/AlloderTerms.h"
#include "application/BackupService.h"
#include "application/InstallService.h"
#include "application/InventoryService.h"
#include "application/ProfileService.h"
#include "core/AddonMatch.h"
#include "core/AppPaths.h"
#include "core/Database.h"
#include "core/FsUtil.h"
#include "core/ISourceProvider.h"
#include "core/InstalledScanner.h"
#include "core/Installer.h"
#include "core/PathDetector.h"
#include "core/QNetworkClient.h"
#include "core/RemoteSettings.h"
#include "core/RemoteStorage.h"
#include "core/TokenStore.h"
#include "core/update/UpdatePackage.h"
#include "providers/Catalog.h"
#include "providers/GitHubProvider.h"
#include "providers/ProviderRegistry.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirListing>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QStringList>
#include <QTextStream>

#include <QCoro/QCoroTask>

#include <algorithm>
#include <array>
#include <concepts>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

// Set by CMake; the fallback only serves a build made outside it.
#ifndef AAM_VERSION
#    define AAM_VERSION "0.0.0"
#endif

namespace aam::cli {

std::expected<InstallOptions, ExitCode> parseInstallOptions(const QStringList &args)
{
    constexpr auto prefix = QLatin1StringView("--accept-alloder-terms=");
    const auto usage = std::unexpected(ExitCode::Usage);
    InstallOptions options;
    QStringList positional;
    for (const auto &arg : args) {
        if (arg == QLatin1StringView("--cp1251")) {
            options.cp1251 = true;
        } else if (arg.startsWith(prefix)) {
            if (!options.acceptedDigest.isEmpty())
                return usage;
            const auto digest = arg.sliced(prefix.size());
            if (digest.size() != alloder::kDigestHexLength || !std::ranges::all_of(digest, [](QChar c) {
                    return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f');
                }))
                return usage;
            options.acceptedDigest = digest;
        } else if (arg.startsWith(QLatin1StringView("--")) || arg.trimmed().isEmpty()) {
            return usage;
        } else {
            positional.append(arg);
        }
    }
    if (positional.size() != 2)
        return usage;
    options.input = positional.first();
    options.addonsRoot = positional.last();
    return options;
}

namespace {

// Open the application's own provenance database, reporting why if it cannot be.
bool openAppDatabase(aam::Database &db, QTextStream &out, const QString &root = {})
{
    auto opened = db.open(aam::AppPaths::databaseFile());
    if (opened && !root.isEmpty())
        opened = ProfileService::select(db, root, ProfileService::Selection::Session)
                     .and_then([&db](const auto &) { return db.recoverFiles(); });
    if (!opened)
        out << opened.error().message << "\n";
    return opened.has_value();
}

void printFileRecovery(QTextStream &out, const Error &error)
{
    if (!error.fileRecovery)
        return;
    for (const QString &path : error.fileRecovery->replacements)
        out << "Cannot remove the replacement at " << path << "\n";
    for (const auto &original : error.fileRecovery->originals)
        out << "Restore " << original.target << " from " << original.savedAt << "\n";
}

// Headless dev command: `allods-addon-manager --scan <addonsRoot>`.
// Report on-disk installations, including those without a tracked source.
ExitCode runScan(const QString &dir)
{
    QTextStream out(stdout);
    if (dir.isEmpty()) {
        out << "usage: allods-addon-manager --scan <addonsRoot>\n";
        return ExitCode::Usage;
    }

    const auto addons = aam::InstalledScanner::scan(dir);
    out << "Scanned " << dir << " — " << addons.size() << " addon(s):\n";
    for (const auto &a : addons) {
        out << "  " << a.name
            << "  v" << (a.manifestVersion.isEmpty() ? QStringLiteral("?") : a.manifestVersion)
            << "  by " << (a.author.isEmpty() ? QStringLiteral("?") : a.author)
            << "  [" << a.folderName << "]\n";
    }

    const auto candidates = aam::PathDetector::detectCandidates();
    out << "Addons-path candidates: "
        << (candidates.isEmpty() ? QStringLiteral("(none found)") : candidates.join(QStringLiteral(", ")))
        << "\n";
    return ExitCode::Ok;
}

// Headless dev command: `--backup <addonsRoot> <out.zip> [name …]`. Zips each
// addon's files (Addons/<name>) and settings (Configs/<name>) into out.zip with
// a manifest. With no names, backs up every addon found under addonsRoot.
ExitCode runBackup(const QString &addonsRoot, const QString &destZip, const QStringList &names)
{
    QTextStream out(stdout);
    if (addonsRoot.isEmpty() || destZip.isEmpty()) {
        out << "usage: --backup <addonsRoot> <out.zip> [name …]\n";
        return ExitCode::Usage;
    }
    aam::Database db;
    if (!openAppDatabase(db, out, addonsRoot))
        return ExitCode::Failed;
    if (auto locked = db.lockFiles(); !locked) {
        out << "backup failed: " << locked.error().message << "\n";
        return ExitCode::Failed;
    }
    const auto unlock = qScopeGuard([&db] { db.unlockFiles(); });
    // Profile selection canonicalizes the root (resolving symlinked Addons);
    // read files and sibling Configs from that exact same root.
    const QString root = db.setting(QStringLiteral("addonsRoot"));
    const auto items = BackupService::itemsFor(db, InstalledScanner::scan(root), names);
    if (!items) {
        out << "backup failed: " << items.error().message << "\n";
        return ExitCode::Failed;
    }
    const auto r = BackupService::backup(root, *items, destZip, QStringLiteral(AAM_VERSION));
    if (!r) {
        out << "backup failed: " << r.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "Backed up " << r->addonCount << " addon(s), " << r->fileCount << " file(s) → "
        << r->path << "\n";
    out << "Settings root: " << aam::BackupService::configsRootFor(root) << "\n";
    return ExitCode::Ok;
}

// Headless dev command: `--inspect-backup <backup.zip>`. Prints the manifest.
ExitCode runInspectBackup(const QString &zip)
{
    QTextStream out(stdout);
    if (zip.isEmpty()) {
        out << "usage: --inspect-backup <backup.zip>\n";
        return ExitCode::Usage;
    }
    const auto c = aam::BackupService::inspect(zip);
    if (!c) {
        out << "not a valid backup: " << c.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "Backup " << zip << "  (schema " << c->schema << ", tool " << c->toolVersion
        << ", created " << c->createdAt.toString(Qt::ISODate) << ")\n";
    out << c->entries.size() << " addon(s):\n";
    for (const auto &e : c->entries) {
        out << "  " << e.name << "  " << (e.version.isEmpty() ? QStringLiteral("(no version)") : e.version)
            << "  files=" << (e.hasFiles ? "yes" : "no")
            << " config=" << (e.hasConfig ? "yes" : "no");
        if (e.source.isValid())
            out << "  [" << aam::sourceTypeName(e.source.type) << "]";
        out << "\n";
    }
    return ExitCode::Ok;
}

// Headless dev command: `--restore <backup.zip> <addonsRoot> [name …]`.
ExitCode runRestore(const QString &zip, const QString &addonsRoot, const QStringList &names)
{
    QTextStream out(stdout);
    if (zip.isEmpty() || addonsRoot.isEmpty()) {
        out << "usage: --restore <backup.zip> <addonsRoot> [name …]\n";
        return ExitCode::Usage;
    }
    Database db;
    if (!openAppDatabase(db, out, addonsRoot))
        return ExitCode::Failed;
    if (auto locked = db.lockFiles(); !locked) {
        out << "restore failed: " << locked.error().message << "\n";
        return ExitCode::Failed;
    }
    const auto unlock = qScopeGuard([&db] { db.unlockFiles(); });
    const QString root = db.setting(QStringLiteral("addonsRoot"));
    const auto r = BackupService::restoreTracked(db, zip, root, names);
    if (!r) {
        out << "restore failed: " << r.error().message << "\n";
        printFileRecovery(out, r.error());
        return ExitCode::Failed;
    }
    out << "Restored " << r->size() << " addon(s) into " << root << ":\n";
    for (const auto &entry : *r)
        out << "  " << entry.name << "\n";
    return ExitCode::Ok;
}


// `--set-remote <none|yandex|nextcloud> [baseUrl] [user] [dir]`: persist cloud
// config. The app password is set separately via `--set-remote-password <pw>`.
ExitCode runSetRemote(const QStringList &a)
{
    QTextStream out(stdout);
    if (a.isEmpty()) {
        out << "usage: --set-remote <none|yandex|nextcloud> [nextcloudUrl] [user] [folder]\n";
        return ExitCode::Usage;
    }
    aam::RemoteConfig c;
    c.kind = aam::remoteKindFromKey(a.value(0));
    c.baseUrl = a.value(1);
    c.username = a.value(2);
    c.remoteDir = a.value(3);
    aam::Database db;
    if (!openAppDatabase(db, out))
        return ExitCode::Failed;
    if (const auto saved = aam::RemoteSettings::saveWithoutPassword(db, c); !saved) {
        out << "cannot save the cloud settings: " << saved.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "Cloud storage set to " << aam::remoteKindName(c.kind) << "\n";
    if (c.isCloud()) {
        const aam::TokenStore tokens;
        out << "Set the app password with:  --set-remote-password <app-password>\n";
        if (tokens.token(aam::WebDavStorage::tokenKey(c)).isEmpty())
            out << "(no password stored yet)\n";
    }
    return ExitCode::Ok;
}

// `--set-remote-password <pw>`: store the cloud app password under the composite
// key for the currently-saved remote config.
ExitCode runSetRemotePassword(const QString &pw)
{
    QTextStream out(stdout);
    if (pw.isEmpty()) {
        out << "usage: --set-remote-password <app-password>\n";
        return ExitCode::Usage;
    }
    aam::Database db;
    if (!openAppDatabase(db, out))
        return ExitCode::Failed;
    aam::TokenStore tokens;
    const aam::RemoteConfig c = aam::RemoteSettings::load(db, tokens);
    if (!c.isCloud()) {
        out << "no cloud storage configured (use --set-remote first)\n";
        return ExitCode::Usage;
    }
    if (const auto e = tokens.setToken(aam::WebDavStorage::tokenKey(c), pw); !e) {
        out << "cannot store the password: " << e.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "stored " << aam::remoteKindName(c.kind) << " app password for user '" << c.username
        << "'\n";
    return ExitCode::Ok;
}

// `--cloud-list`: list backups in the configured cloud folder.
QCoro::Task<ExitCode> cloudListTask(aam::IHttpClient *http, aam::RemoteConfig cfg)
{
    QTextStream out(stdout);
    aam::WebDavStorage store(*http, cfg);
    const auto r = co_await store.list();
    if (!r) {
        out << "list failed: " << r.error().message << "\n";
        co_return ExitCode::Failed;
    }
    out << r->size() << " backup(s) on " << aam::remoteKindName(cfg.kind) << " in /"
        << cfg.remoteDir << ":\n";
    for (const auto &f : *r)
        out << "  " << f.name << "  (" << (f.size ? QString::number(*f.size) : QStringLiteral("?"))
            << " bytes)\n";
    co_return ExitCode::Ok;
}

// `--cloud-upload <localzip>`: upload a backup to the configured cloud.
QCoro::Task<ExitCode> cloudUploadTask(aam::IHttpClient *http, aam::RemoteConfig cfg, QString file)
{
    QTextStream out(stdout);
    aam::WebDavStorage store(*http, cfg);
    const auto r = co_await store.upload(file, QFileInfo(file).fileName());
    if (!r) {
        out << "upload failed: " << r.error().message << "\n";
        co_return ExitCode::Failed;
    }
    out << "Uploaded " << QFileInfo(file).fileName() << " to " << aam::remoteKindName(cfg.kind) << "\n";
    co_return ExitCode::Ok;
}

// `--cloud-restore <name> <addonsRoot>`: download a cloud backup and restore it.
QCoro::Task<ExitCode> cloudRestoreTask(aam::IHttpClient *http, aam::RemoteConfig cfg, QString name,
                                  QString addonsRoot)
{
    QTextStream out(stdout);
    const auto archive = co_await BackupService::downloadPreview(
        WebDavStorage(*http, std::move(cfg)), std::move(name), {}, {});
    if (!archive) {
        out << "download failed: " << archive.error().message << "\n";
        co_return ExitCode::Failed;
    }
    co_return runRestore(archive->path, addonsRoot, {});
}

void printAlloder(QTextStream &out, const AlloderNotice &notice)
{
    out << "Alloder.ru: " << notice.title << " (ID " << notice.addonId << ", " << notice.version
        << ")\nFile revision: " << notice.revision << "\nAuthor: " << notice.author << "\nLicense: "
        << (notice.license.isEmpty() ? QStringLiteral("Not specified. Rights belong to the author.") : notice.license)
        << "\n";
}

void printTerms(QTextStream &out, const AlloderTerms &terms)
{
    out << AlloderTerms::source().toString() << "  " << terms.edition << "\n\n"
        << terms.text << "\n\nTo accept this edition, add --accept-alloder-terms=" << terms.digest
        << " to --install.\n";
}

ExitCode showTerms([[maybe_unused]] const QStringList &args)
{
    QNetworkClient http;
    const auto terms = QCoro::waitFor(AlloderTerms::fetch(&http));
    QTextStream out(stdout);
    if (!terms) {
        out << terms.error().message << "\n";
        return ExitCode::FetchFailed;
    }
    printTerms(out, *terms);
    return ExitCode::Ok;
}

// Headless dev command: `--latest <url-or-ref>`. Resolves the input through the
// provider registry and prints the latest release + assets. Exercises the async
// net stack end-to-end against the live source.
QCoro::Task<ExitCode> latestTask(aam::ProviderRegistry *reg, QString input)
{
    QTextStream out(stdout);
    aam::ISourceProvider *p = reg->resolve(input);
    if (!p) {
        out << "no provider matches: " << input << "\n";
        co_return ExitCode::Usage;
    }
    const auto refE = p->parseRef(input);
    if (!refE) {
        out << "parse error: " << refE.error().message << "\n";
        co_return ExitCode::NotRecognised;
    }
    out << "Provider: " << aam::sourceTypeName(p->type())
        << "   ref: " << refE->displayId() << "\n";

    const auto relE = co_await p->fetchLatest(*refE);
    if (!relE) {
        out << "fetch error (kind " << std::to_underlying(relE.error().kind) << ", http "
            << relE.error().httpStatus.value_or(0) << "): " << relE.error().message << "\n";
        co_return ExitCode::FetchFailed;
    }
    out << "Latest version: " << relE->version << (relE->prerelease ? " (pre-release)" : "") << "\n";
    if (relE->alloder)
        printAlloder(out, *relE->alloder);
    if (relE->publishedAt.isValid())
        out << "Published:      " << relE->publishedAt.toString(Qt::ISODate) << "\n";
    out << "Assets (" << relE->assets.size() << "):\n";
    for (const auto &a : relE->assets) {
        out << "  " << a.name << "  -> " << a.url.toString();
        if (a.size > 0)
            out << "  (" << a.size << " B)";
        out << "\n";
    }
    const auto picked = relE->pickArchive(refE->assetPattern);
    out << "Picked archive: " << (picked ? picked->name : QStringLiteral("(none)")) << "\n";
    co_return ExitCode::Ok;
}

QCoro::Task<ExitCode> browseTask(aam::ProviderRegistry *reg, QString query)
{
    QTextStream out(stdout);
    Database db;
    if (!openAppDatabase(db, out))
        co_return ExitCode::Failed;
    if (const auto authors = CatalogSettings::loadAuthors(db); !authors)
        out << authors.error().message << "\n";
    CatalogSettings::load(db).apply(*reg);
    const auto catalog = co_await browse(reg, query, {});
    for (const auto &warning : warningMessages(catalog.warnings))
        out << warning << "\n";
    const auto groups = groupOffers(catalog.offers, reg->github().authors());
    out << "browse: " << groups.size() << " result(s) for \"" << query << "\"\n";
    for (const auto &group : groups) {
        out << "  " << group.name;
        for (const auto &info : group.sources) {
            out << "  [" << sourceTypeName(info.sourceRef.type) << " " << info.sourceRef.displayId()
                << " " << info.latestVersion << (info.prerelease ? " (pre-release)" : "");
            if (info.versionOrigin == aam::VersionOrigin::BuiltIn)
                out << " (built-in)";
            else if (info.versionOrigin == aam::VersionOrigin::StaleCache)
                out << " (stale cache)";
            if (info.sourceRef.type == SourceType::Alloder)
                out << " author=" << info.author << " license="
                    << (info.license.isEmpty() ? QStringLiteral("unspecified") : info.license.simplified());
            out << "]";
        }
        out << "\n";
    }
    co_return ExitCode::Ok;
}

// Headless dev command: `--match-alloder <name> [folder] [author]`. Fetches the
// live alloder.ru catalog and runs the reconciliation matcher — proves an
// installed addon would be recognised so the manager can offer updates for it.
QCoro::Task<ExitCode> matchAlloderTask(aam::ProviderRegistry *reg, QString name, QString folder,
                                  QString author)
{
    QTextStream out(stdout);
    auto *alloder = reg->forType(aam::SourceType::Alloder);
    if (!alloder) {
        out << "no alloder provider\n";
        co_return ExitCode::Usage;
    }
    const auto catE = co_await alloder->search(QString());
    if (!catE) {
        out << "catalog error: " << catE.error().message << "\n";
        co_return ExitCode::NotRecognised;
    }
    out << "catalog: " << catE->size() << " addons\n";
    const auto m = aam::AddonMatch::match(name, folder.isEmpty() ? name : folder, author, *catE);
    if (!m) {
        out << "NO MATCH for name=\"" << name << "\" folder=\"" << folder << "\"\n";
        co_return ExitCode::Failed;
    }
    out << "MATCH: \"" << m->name << "\" by " << m->author << "  (alloder #" << m->sourceRef.addonId
        << ", v" << m->latestVersion << ", file " << m->fileName << ")\n";
    co_return ExitCode::Ok;
}

QCoro::Task<std::expected<AlloderApproval, ExitCode>> approveAlloder(IHttpClient *http, Database *db, QString digest)
{
    QTextStream out(stdout);
    const auto terms = co_await AlloderTerms::fetch(http);
    if (!terms) {
        out << terms.error().message << "\n";
        co_return std::unexpected(ExitCode::FetchFailed);
    }
    if (!digest.isEmpty()) {
        if (digest != terms->digest) {
            printTerms(out, *terms);
            co_return std::unexpected(ExitCode::InstallFailed);
        }
        if (const auto saved = terms->accept(*db); !saved) {
            out << saved.error().message << "\n";
            co_return std::unexpected(ExitCode::Failed);
        }
    }
    auto approval = AlloderApproval::check(*db, *terms);
    if (!approval) {
        printTerms(out, *terms);
        out << approval.error().message << "\n";
        co_return std::unexpected(ExitCode::InstallFailed);
    }
    co_return *approval;
}

// Headless dev command: `--install <input> <addonsRoot> [--cp1251]`. Resolves
// the latest release and installs it end-to-end (download -> validate ->
// extract -> atomic swap -> DB record).
QCoro::Task<ExitCode> installTask(aam::ProviderRegistry *reg, aam::IHttpClient *http, aam::Database *db,
                                 InstallOptions options, aam::TextEncoding encoding)
{
    const auto &input = options.input;
    const auto &addonsRoot = options.addonsRoot;
    QTextStream out(stdout);
    aam::ISourceProvider *p = reg->resolve(input);
    if (!p) {
        out << "no provider matches: " << input << "\n";
        co_return ExitCode::Usage;
    }
    const auto refE = p->parseRef(input);
    if (!refE) {
        out << "parse error: " << refE.error().message << "\n";
        co_return ExitCode::NotRecognised;
    }
    const auto tracked = db->readAll();
    if (!tracked) {
        out << tracked.error().message << "\n";
        co_return ExitCode::InstallFailed;
    }
    InstallRequest request;
    request.ref = *refE;
    request.addonsRoot = addonsRoot;
    request.localeEncoding = encoding;
    const auto inventory = InventoryService::merge(InstalledScanner::scan(addonsRoot), *tracked);
    if (auto result = InstallService::plan(request, inventory); !result) {
        out << result.error().message << "\n";
        co_return ExitCode::InstallFailed;
    }
    InstallService::Events events;
    std::optional<ReleaseInfo> preview;
    if (refE->type == SourceType::Alloder) {
        auto release = co_await p->fetchLatest(*refE);
        if (!release || !release->alloder) {
            out << (release ? QStringLiteral("Missing Alloder metadata") : release.error().message) << "\n";
            co_return ExitCode::FetchFailed;
        }
        printAlloder(out, *release->alloder);
        preview = std::move(*release);
        out.flush();
        auto approval = co_await approveAlloder(http, db, options.acceptedDigest);
        if (!approval)
            co_return approval.error();
        events.alloder = *approval;
    }
    events.resolved = [&](const ReleaseInfo &release) {
        out << "Installing " << sourceTypeName(p->type()) << " " << refE->displayId()
            << " " << release.version << (release.prerelease ? " (pre-release)" : "") << " -> " << addonsRoot
            << (encoding == TextEncoding::Cp1251 ? "  [cp1251]" : "") << "\n";
    };
    events.progress = [&out](const InstallProgress &progress) {
        static constexpr std::array<std::string_view, 3> kPhaseNames = {"Downloading", "Extracting", "Finalizing"};
        out << "  [" << kPhaseNames.at(static_cast<std::size_t>(std::to_underlying(progress.phase))).data();
        if (!progress.subject.isEmpty())
            out << " " << progress.subject;
        if (progress.percent)
            out << " " << *progress.percent << "%";
        out << "]\n";
    };
    const auto outE = co_await InstallService::execute(Installer(*http, *db), p, std::move(request), std::move(preview),
                                                       std::move(events));
    if (!outE) {
        const auto &[stage, error] = outE.error();
        if (stage == InstallService::Stage::Fetch) {
            out << "fetch error: " << error.message << "\n";
            co_return ExitCode::FetchFailed;
        }
        out << "install error: " << error.message << "\n";
        printFileRecovery(out, error);
        co_return ExitCode::InstallFailed;
    }
    for (const auto &a : outE->installed)
        out << "Installed: " << a.name << " " << a.trackedVersion << " (" << a.path << ")\n";
    co_return ExitCode::Ok;
}

// Dev/CI command: `--gen-update-key <priv.pem> [pub-snippet.txt]`. Generates an
// Ed25519 keypair, writes the secret PEM, and prints the C array to paste into
// src/core/update/UpdateKey.h. Run once; the private key never enters the repo.
ExitCode genUpdateKey(const QString &privPath, const QString &snippetPath)
{
    QTextStream out(stdout);
    if (privPath.isEmpty()) {
        out << "usage: --gen-update-key <private-key.pem> [pubkey-snippet.txt]\n";
        return ExitCode::Usage;
    }
    const auto pair = aam::UpdatePackage::generateKeypair();
    if (!pair) {
        out << "keygen failed: " << pair.error().message << "\n";
        return ExitCode::Failed;
    }
    const QByteArray &privPem = pair->privatePem;
    const aam::UpdatePackage::PublicKey &pubRaw = pair->publicKey;
    // Owner-only from the first byte: the signing key must never sit on disk
    // readable by others, not even for the moment between write and chmod.
    if (const auto w = aam::FsUtil::writeSecretFile(privPath, privPem); !w) {
        out << "cannot write private key: " << w.error().message << "\n";
        return ExitCode::Failed;
    }

    QString snippet = QStringLiteral("inline constexpr std::array<unsigned char, 32> kUpdatePublicKey = {\n");
    for (const auto [i, byte] : std::views::enumerate(pubRaw)) {
        if (i % 8 == 0)
            snippet += QStringLiteral("    ");
        snippet += QStringLiteral("0x%1,").arg(byte, 2, 16, QLatin1Char('0'));
        snippet += (i % 8 == 7) ? QStringLiteral("\n") : QStringLiteral(" ");
    }
    snippet += QStringLiteral("};\n");

    out << "Private key written to " << privPath << " (keep it secret!)\n";
    out << "Embed this in src/core/update/UpdateKey.h:\n\n" << snippet;
    if (!snippetPath.isEmpty()) {
        if (const auto w = aam::FsUtil::writeFileAtomic(snippetPath, snippet.toUtf8()); !w) {
            out << w.error().message << "\n";
            return ExitCode::Failed;
        }
    }
    return ExitCode::Ok;
}

// Dev/CI command: `--make-update <version> <bundleDir> <out.aamupd> <priv.pem>`.
// Packs every file under bundleDir into a signed package the manager can verify
// and apply. bundleDir is the windeploy output (exe + Qt DLLs + aam-updater.exe).
ExitCode makeUpdate(const QString &version, const QString &bundleDir, const QString &outPath,
               const QString &privPath)
{
    QTextStream out(stdout);
    if (version.isEmpty() || bundleDir.isEmpty() || outPath.isEmpty() || privPath.isEmpty()) {
        out << "usage: --make-update <version> <bundleDir> <out.aamupd> <private-key.pem>\n";
        return ExitCode::Usage;
    }
    QFile kf(privPath);
    if (!kf.open(QIODevice::ReadOnly)) {
        out << "cannot read private key: " << privPath << "\n";
        return ExitCode::Failed;
    }
    const QByteArray privPem = kf.readAll();

    // Absolute root so relativeFilePath() works regardless of a relative bundleDir.
    const QDir root(QDir(bundleDir).absolutePath());
    if (!root.exists()) {
        out << "bundle dir does not exist: " << bundleDir << "\n";
        return ExitCode::Failed;
    }
    aam::UpdateContents contents;
    contents.appVersion = version;
    // Sorted, so the same bundle always packs to the same bytes before signing.
    QStringList bundleFiles;
    using F = QDirListing::IteratorFlag;
    for (const auto &entry : QDirListing(root.absolutePath(), F::FilesOnly | F::Recursive))
        bundleFiles << entry.absoluteFilePath();
    bundleFiles.sort();
    for (const QString &abs : std::as_const(bundleFiles)) {
        QFile f(abs);
        if (!f.open(QIODevice::ReadOnly)) {
            out << "cannot read " << abs << "\n";
            return ExitCode::Failed;
        }
        aam::UpdateFile uf;
        uf.path = root.relativeFilePath(abs); // forward slashes on every platform
        uf.data = f.readAll();
        contents.files.push_back(std::move(uf));
    }
    if (contents.files.isEmpty()) {
        out << "bundle dir is empty\n";
        return ExitCode::Failed;
    }

    const auto pkg = aam::UpdatePackage::pack(contents, privPem);
    if (!pkg) {
        out << "pack failed: " << pkg.error().message << "\n";
        return ExitCode::Failed;
    }
    // The package that ships to every user: written whole and flushed, or not at all.
    if (const auto w = aam::FsUtil::writeFileAtomic(outPath, *pkg); !w) {
        out << "cannot write package: " << w.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "Wrote " << outPath << "  (" << contents.files.size() << " files, "
        << pkg->size() << " bytes, signed)\n";
    return ExitCode::Ok;
}

// Dev/CI command: `--verify-update <pkg.aamupd>`. Verifies a package against the
// embedded public key and lists its contents — proves a signed release will be
// accepted by shipped binaries (a guard against a key mismatch in release tooling).
ExitCode verifyUpdate(const QString &pkgPath)
{
    QTextStream out(stdout);
    QFile f(pkgPath);
    if (!f.open(QIODevice::ReadOnly)) {
        out << "cannot read package: " << pkgPath << "\n";
        return ExitCode::Failed;
    }
    const auto c = aam::UpdatePackage::verifyAndUnpack(f.readAll());
    if (!c) {
        out << "INVALID: " << c.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "OK — signature valid (embedded key). version " << c->appVersion << ", "
        << c->files.size() << " files:\n";
    for (const auto &uf : c->files)
        out << "  " << uf.path << "  (" << uf.data.size() << " B)\n";
    return ExitCode::Ok;
}

// --- Dispatch ------------------------------------------------------------------

// The i-th argument after the command's own option, or empty when absent.
QString arg(const QStringList &args, qsizetype i)
{
    return i < args.size() ? args.at(i) : QString();
}

// Run a cloud command against the saved configuration.
template <std::invocable<aam::IHttpClient &, const aam::RemoteConfig &> Fn>
ExitCode withCloud(Fn &&run)
{
    QTextStream out(stdout);
    aam::Database db;
    if (!openAppDatabase(db, out))
        return ExitCode::Failed;
    aam::TokenStore tokens;
    const aam::RemoteConfig cfg = aam::RemoteSettings::load(db, tokens);
    if (!cfg.isCloud()) {
        out << "no cloud storage configured (use --set-remote)\n";
        return ExitCode::Usage;
    }
    aam::QNetworkClient http;
    return std::forward<Fn>(run)(http, cfg);
}

// Run a command that talks to the addon sources.
template <std::invocable<aam::ProviderRegistry &, aam::IHttpClient &> Fn>
ExitCode withProviders(Fn &&run)
{
    aam::QNetworkClient http;
    aam::TokenStore tokens;
    aam::ProviderRegistry registry(http, tokens);
    CatalogSettings{}.apply(registry);
    return std::forward<Fn>(run)(registry, http);
}

ExitCode setToken(const QStringList &args)
{
    QTextStream out(stdout);
    aam::TokenStore tokens;
    if (const auto e = tokens.setToken(args.at(0), args.at(1)); !e) {
        out << "cannot store the token: " << e.error().message << "\n";
        return ExitCode::Failed;
    }
    out << "stored token for " << args.at(0) << " at " << aam::TokenStore::filePath() << "\n";
    return ExitCode::Ok;
}

ExitCode install(const QStringList &args)
{
    QTextStream out(stdout);
    auto options = parseInstallOptions(args);
    if (!options) {
        out << "Expected a source, an Addons directory and optional --cp1251 or --accept-alloder-terms=<hash>.\n";
        return options.error();
    }
    aam::Database db;
    if (!openAppDatabase(db, out, options->addonsRoot))
        return ExitCode::Failed;
    const auto context = ProfileService::current(db);
    if (!context) {
        out << context.error().message << "\n";
        return ExitCode::Failed;
    }
    options->addonsRoot = context->root;
    const auto encoding = options->cp1251 ? TextEncoding::Cp1251 : context->encoding;
    return withProviders([&](aam::ProviderRegistry &registry, aam::IHttpClient &http) {
        return QCoro::waitFor(installTask(&registry, &http, &db, std::move(*options), encoding));
    });
}

// The usage text of a command that needs no minimum number of arguments: it
// validates what it is given and prints its own usage.
constexpr std::string_view kChecksItsOwnArguments;

// One command: its option, how many arguments it cannot do without, what to
// print when they are missing, and the function that runs it on the arguments
// that follow the option.
struct Command {
    std::string_view option;
    qsizetype requiredArgs = 0;
    std::string_view usage = kChecksItsOwnArguments;
    ExitCode (*run)(const QStringList &args) = nullptr;
};

constexpr std::array kCommands = {
    Command{.option = "--scan", .run = [](const QStringList &a) { return runScan(arg(a, 0)); }},
    Command{.option = "--backup", .run = [](const QStringList &a) { return runBackup(arg(a, 0), arg(a, 1), a.mid(2)); }},
    Command{.option = "--restore", .run = [](const QStringList &a) { return runRestore(arg(a, 0), arg(a, 1), a.mid(2)); }},
    Command{.option = "--inspect-backup", .run = [](const QStringList &a) { return runInspectBackup(arg(a, 0)); }},
    Command{.option = "--set-remote-password", .run = [](const QStringList &a) { return runSetRemotePassword(arg(a, 0)); }},
    Command{.option = "--set-remote", .run = [](const QStringList &a) { return runSetRemote(a); }},
    Command{.option = "--cloud-list",
            .run = [](const QStringList &) {
                return withCloud([](aam::IHttpClient &http, const aam::RemoteConfig &cfg) {
                    return QCoro::waitFor(cloudListTask(&http, cfg));
                });
            },},
    Command{.option = "--cloud-upload",
            .run = [](const QStringList &a) {
                return withCloud([&a](aam::IHttpClient &http, const aam::RemoteConfig &cfg) {
                    return QCoro::waitFor(cloudUploadTask(&http, cfg, arg(a, 0)));
                });
            },},
    Command{.option = "--cloud-restore",
            .run = [](const QStringList &a) {
                return withCloud([&a](aam::IHttpClient &http, const aam::RemoteConfig &cfg) {
                    return QCoro::waitFor(cloudRestoreTask(&http, cfg, arg(a, 0), arg(a, 1)));
                });
            },},
    Command{.option = "--set-token", .requiredArgs = 2, .usage = "--set-token <host> <token>", .run = setToken},
    Command{.option = "--gen-update-key", .run = [](const QStringList &a) { return genUpdateKey(arg(a, 0), arg(a, 1)); }},
    Command{.option = "--make-update", .requiredArgs = 4, .usage = "--make-update <version> <bundleDir> <out.aamupd> <private-key.pem>",
            .run = [](const QStringList &a) { return makeUpdate(a.at(0), a.at(1), a.at(2), a.at(3)); },},
    Command{.option = "--verify-update", .run = [](const QStringList &a) { return verifyUpdate(arg(a, 0)); }},
    Command{.option = "--latest",
            .run = [](const QStringList &a) {
                return withProviders([&a](aam::ProviderRegistry &registry, aam::IHttpClient &) {
                    return QCoro::waitFor(latestTask(&registry, arg(a, 0)));
                });
            },},
    Command{.option = "--browse",
            .run = [](const QStringList &a) {
                return withProviders([&a](aam::ProviderRegistry &registry, aam::IHttpClient &) {
                    return QCoro::waitFor(browseTask(&registry, arg(a, 0)));
                });
            },},
    Command{.option = "--match-alloder",
            .run = [](const QStringList &a) {
                return withProviders([&a](aam::ProviderRegistry &registry, aam::IHttpClient &) {
                    return QCoro::waitFor(matchAlloderTask(&registry, arg(a, 0), arg(a, 1), arg(a, 2)));
                });
            },},
    Command{.option = "--alloder-terms", .run = showTerms},
    Command{.option = "--install",
            .requiredArgs = 2,
            .usage = "--install <url-or-ref> <addonsRoot> [--cp1251] [--accept-alloder-terms=<hash>]",
            .run = install,},
};

// Every option names exactly one command: a duplicate would make the second
// entry unreachable.
static_assert(std::ranges::all_of(kCommands, [](const Command &c) {
    return std::ranges::count(kCommands, c.option, &Command::option) == 1 && c.run != nullptr;
}));

} // namespace

std::optional<ExitCode> runCommand(int argc, char **argv)
{
    // Option names are ASCII, so the command can be recognised from the raw
    // arguments — before any QCoreApplication exists, which lets the GUI path
    // construct a QApplication instead.
    const std::span<char *> raw(argv, static_cast<std::size_t>(argc));
    const Command *command = nullptr;
    for (const char *a : raw.subspan(raw.empty() ? 0 : 1)) {
        const auto *const it = std::ranges::find(kCommands, std::string_view(a), &Command::option);
        if (it != kCommands.end()) {
            command = &*it;
            break;
        }
    }
    if (!command)
        return std::nullopt;

    const QCoreApplication app(argc, argv);
    aam::AppPaths::identifyApplication();
    // The arguments as Qt decoded them (the wide command line on Windows), from
    // the one after the command's option onwards.
    const QStringList all = QCoreApplication::arguments();
    const QString option = QString::fromLatin1(command->option.data(), static_cast<qsizetype>(command->option.size()));
    const auto position = all.indexOf(option);
    QStringList args = all.mid(position + 1);
    // Keep support for flags before --install without treating flags as paths.
    if (command->run == install) {
        for (const auto &prefixArg : all.mid(1, position - 1))
            if (prefixArg == QLatin1StringView("--cp1251") || prefixArg.startsWith(QLatin1StringView("--accept-alloder-terms=")))
                args.append(prefixArg);
    }
    if (args.size() < command->requiredArgs) {
        QTextStream(stdout) << "usage: "
                            << QString::fromLatin1(command->usage.data(), static_cast<qsizetype>(command->usage.size()))
                            << "\n";
        return ExitCode::Usage;
    }
    return command->run(args);
}

} // namespace aam::cli

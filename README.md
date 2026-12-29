# Allods Addon Manager

A cross-platform desktop **addon manager for Allods Online** — a WoWUp/CurseForge-App analogue. Browse,
install, update, **back up** and remove addons from **GitHub**, **GitLab** (incl. private self-hosted
instances) and **alloder.ru**, with provenance tracking so the manager always knows where each installed
addon came from and whether a newer version exists.

Built with **C++26 · Qt 6 (Widgets) · CMake + Ninja · libarchive · QCoro · OpenSSL** (Ed25519 self-update) ·
optional **QtKeychain**.

[Download for Windows x64](https://github.com/Hersir612/AllodsAddonManager/releases/latest) · [Release notes](CHANGELOG.md)

Choose the file ending in `-setup.exe`. The `.aamupd` file is for the built-in updater.
Development takes place on GitLab. GitHub mirrors the source and releases starting with v0.9.0.

![Installed tab](docs/screenshot-installed.png)

## Alloder.ru

AAM uses an [Alloder service](docs/ALLODER.md) for catalog pages, addon details, version checks and cached archives. The desktop client reads the [Alloder.ru user agreement](https://alloder.ru/terms) directly. It records the installed file identity to detect replacements even when the version label stays the same. Review the author and license before downloading. Settings → Sources lets you review the current agreement and withdraw consent.

## Features

- **Game profiles.** Use the client selector in the toolbar to switch installations. In **Settings → General**,
  choose **Add profile…**, select the Addons directory, and enter a client name. Each profile keeps its
  installed versions, sources, branches, encoding and backup location. Catalog preferences, credentials,
  language and WebDAV are shared. Removing an inactive profile leaves the game and backups on disk.
  The CLI resolves the profile from the supplied Addons path without changing the GUI selection.
- **Migration and recovery.** Before migrating an older database, AAM saves `addons.db.pre-profiles.bak`
  next to it. Check **Link an unassigned installation…** in General for records without a reliable path.
  An interrupted file operation is checked on opening its profile. When both versions exist, confirming
  rollback keeps the replacement in a hidden `.aam-recovered-*` directory beside the original.

- **Three sources, one list.** Browse merges selected GitHub authors, alloder.ru and an optional GitLab
  namespace. A search also queries GitHub globally with the term `allods`. Each addon has a source picker.
  Descriptions, screenshots and history from alloder.ru stay available when downloading from GitHub.
  GitLab browse recognises the game manifest at the repository root or under a conventional source
  directory (`src/…`, `probe/…`) and also accepts the `allods-addon` topic.
- **Installed and Updates.** Filter by name, author, source and status. Select rows to back them up
  or update just the ones with newer releases. The header checkbox applies to visible rows. Switching
  tabs or filtering keeps hidden checkmarks, but selected actions only affect the current view.
  **Update all** covers every available update, including hidden rows. Open **•••** for reinstall,
  folder access, source linking or removal. **Activity** keeps the last 500 lines of results for the
  session and shows live progress separately. The initial check waits for a busy catalog to finish.
  A full manual check satisfies the pending startup check. Cancelling a retry preserves the prior result.
- **Browse.** Search the catalog, inspect the installed and available versions, select a download
  source, and read the description, screenshots and history. The details panel moves to the right
  at 1100 logical pixels and otherwise sits below the table. Use **Details** to hide it.
  For an installed addon with an unknown version, the catalog labels the action **Reinstall**.
  Check for new versions from **Installed** or **Updates**.
- **Backup and restore.** Open **Backups** to create a ZIP, browse local or cloud copies, or open
  another ZIP. Select an archive to preview its contents. Each addon has independent **Files** and
  **Settings** checkboxes. Click a column heading to select or clear all available components.
  Cancel a preview with **Cancel** or close the dialog. Review the replacement list before confirming.
  AAM stages every selected component before replacing any folder. If a requested component is missing,
  the restore stops. A settings-only restore preserves the installed version, source and commit IDs.
  File restores update matching tracked folders together in one database transaction.
  Unchecked folders stay untouched. Failed swaps roll back together. Save the ZIP outside the
  selected addon and settings folders. Each automatic copy gets a unique name ending in
  `yyyyMMdd-HHmmss.zip`. ZIP entry names use UTF-8. File contents keep their original bytes.
  A cancelled or failed backup preserves the previous ZIP at the same path.
- **Cloud storage.** Yandex.Disk and Nextcloud use WebDAV. A cloud archive downloads once to a
  temporary folder for preview and restore. A failed upload leaves the local copy intact.
  AAM reports incomplete WebDAV XML as an error so you can retry the listing.
- **Desktop preferences.** System light and dark palettes, English and Russian translations, and
  saved window geometry, table headers, last tab and separate horizontal and vertical splitter sizes.
- **Self-update.** AAM checks GitLab first and retries on GitHub if the service or download fails.
  Both sources serve the same Ed25519-signed package. You choose when to restart. See [docs/UPDATES.md](docs/UPDATES.md).
- **Knows what's installed.** Scans `<client>/data/Mods/Addons`, parses each `AddonDesc.(UIAddon).xdb`
  (both manifest layouts in the wild), and reconciles against a provenance database — manifests don't
  record their origin, so the manager does.
- **Robust installs.** Download → validate (zip magic + libarchive) → extract to a staging dir on the same
  volume → **atomic swap with rollback**. Original folders are kept until the provenance records for
  the entire bundle commit in SQLite. Handles the differing archive layouts per source
  (`Mods/Addons/<N>/…`, `<N>/…`, `<repo>-<sha>/…/<N>/…`) and multi-addon bundles. Downloads stream to disk and
  extraction runs on a worker thread — both drive a per-row progress bar; the UI never blocks.
- **`.pak` = zip.** alloder's `.pak` files are ZIPs; one libarchive path covers every source.
- **Addon encoding** in Settings → General offers Automatic, Windows-1251 (CP1251) and UTF-8.
  Automatic shows the effective encoding and uses Windows-1251 as its fallback.
  AAM prefers the matching release archive and converts `Scripts/Locales/rus.lua` if needed.
  Reinstall an existing addon to apply the choice without waiting for an update.
- **Wine/Proton aware** path detection on Linux; native drive probing on Windows.
- **Secure tokens.** GitHub/GitLab/cloud credentials go to the OS secret store via QtKeychain when available,
  with a `0600` file fallback.

| Browse + detail pane | Russian UI |
| --- | --- |
| ![Browse with details](docs/screenshot-browse.png) | ![Russian UI](docs/screenshot-ru.png) |

| Game profiles in Settings | Selective restore in Backups |
| --- | --- |
| ![Game profiles in Settings](docs/screenshot-profiles.png) | ![Selective restore in Backups](docs/screenshot-backups.png) |

Screenshots show a sample installation with demonstration profiles, versions and archives. The **Game client**
selector sits in the main toolbar next to **Backups**; adding, removing and linking profiles is under
**Settings → General**.

## Requirements

- Qt 6.12+ (`Widgets Network Sql Concurrent`), CMake 3.28+, Ninja, libarchive, libxml2, **OpenSSL** (libcrypto).
- A C++26 compiler: GCC 16 or clang 23 (the Windows build is mingw-w64 GCC 16).
- CMake fetches QCoro and, when building tests, Catch2 3.16.1. The QCoro revision and the SHA-256 digest of the Catch2 archive are pinned.
- The [Alloder service](docs/ALLODER.md) requires Linux, Boost 1.86+ with Boost.JSON, libarchive and OpenSSL.
- *Optional:* **QtKeychain** (OS secret store for tokens); **Qt LinguistTools** for compiling the bundled
  translations — `lupdate`/`lrelease` need `libQt6Qml`, so install **qt6-declarative**; without them the build
  still succeeds and the UI stays English. **NSIS** (`makensis`) only to build the Windows installer.

Arch Linux:

```sh
sudo pacman -S cmake ninja qt6-base qt6-tools qt6-declarative qt6-svg libarchive libxml2 openssl
sudo pacman -S boost boost-libs # for the Alloder service and its tests
sudo pacman -S qtkeychain-qt6   # optional — OS secret store for tokens
sudo pacman -S nsis             # optional — only to build the Windows setup.exe
```

## Build

```sh
cmake --preset linux-debug      # configures Ninja and fetches dependencies
cmake --build build/linux-debug
```

Presets live in `CMakePresets.json` (`linux-debug` / `linux-release` / `windows-cross`).
The binary is `build/linux-debug/allods-addon-manager`.

### Windows

The Windows build is cross-compiled from Linux with mingw-w64; that is the build that ships and the
only Windows configuration that is built and tested. libarchive is opened via the wide-char
API so non-ASCII install paths (e.g. `…\Аллоды Онлайн\…`) work.

**Cross-compiling from Linux.** A `windows-cross` preset + `cmake/toolchain-mingw-w64.cmake`
cross-build a real Windows `.exe` from Linux with `mingw-w64-gcc` (GCC 16, C++26) and a cross Qt6 +
libarchive. Qt's host tools (moc/rcc/lrelease) come from native Qt via `QT_HOST_PATH`:

```sh
# toolchain + cross deps (AUR; trim the cross Qt6 deps — see cmake/toolchain notes):
#   mingw-w64-gcc (repo) + mingw-w64-qt6-base, mingw-w64-libarchive, mingw-w64-libxml2 (AUR)
cmake --preset windows-cross
cmake --build --preset windows-cross         # -> build/windows-cross/allods-addon-manager.exe (PE32+, GUI)
scripts/windeploy-cross.sh                    # -> dist/windows/  (exe + Qt/libarchive DLLs + plugins + translations)
```

The cross build produces a valid `PE32+ … (GUI)` x86-64 executable plus a runnable `dist/windows/` bundle.
Note: the AUR `mingw-w64-qt6-base` tree pulls heavy optional deps (cairo→wine/poppler via harfbuzz,
cppwinrt→wine, postgres/mariadb SQL drivers, regex) — disable those to keep the cross build to a modest,
GCC-16-clean closure.

**Running the cross build under Wine.** The `.exe` and the `tst_*.exe` suites run on this Linux
host under `wine` (+ `Xvfb`), which is what smoke-tests the cross build. Copy the test exes into a
**scratch copy** of `dist/windows` — never into `dist/windows` itself, that directory is what gets
packaged — plus `Qt6Test.dll`, which is deliberately not in the shipped bundle:

```sh
set -eu
scratch=$(mktemp -d)
cp -r dist/windows "$scratch/bundle"
cp build/windows-cross/tst_*.exe build/windows-cross/alloder_checks.exe "$scratch/bundle/"
cp /usr/x86_64-w64-mingw32/bin/Qt6Test.dll "$scratch/bundle/"
cd "$scratch/bundle"
export WINEPREFIX="$scratch/wine" WINEDEBUG=-all QT_QPA_PLATFORM=windows
export WINEDLLOVERRIDES='mscoree,mshtml,winemenubuilder.exe='
xvfb-run -a -s '-screen 0 1280x800x24 -extension GLX -nolisten tcp' sh -ec '
  wineboot -i
  for t in tst_*.exe; do
    wine "./$t" -o "$t.txt,txt"
    grep "^Totals" "$t.txt"
  done
  wine ./alloder_checks.exe -o catch.log
  cat catch.log
'
```

The packaged Qt platform plugin is `qwindows.dll`. Keep `Qt6Test.dll` next to the test executables
in the scratch copy. Each test writes a separate QtTest log because Wine may hide console output.
The shell stops on a nonzero exit code.

**Still unverified:** the app has not been run on real Windows hardware — treat the parts Wine cannot
stand in for as untested, namely applying a self-update against a live install (file locks, the
Add/Remove-Programs entry, relaunch) and the cloud backends against real Yandex.Disk / Nextcloud
accounts.

### Optimized / PGO builds

Release builds (`linux-release` / `windows-cross`) are **`-O3` with link-time optimization (LTO)** — no extra
flags; LTO is scoped to optimized configs so Debug stays fast. The shipped v0.4.0 build is **O3 + LTO**.

**Profile-guided optimization** is wired (`AAM_PGO=off|generate|use`, GCC) but **not used for the release**:

- It works natively (`linux-release`): instrument → run a workload → rebuild with `-DAAM_PGO=use`. Profiles are
  scoped to our own code; missing profiles degrade to a normal build. Build only the `allods-addon-manager`
  target (the test exes link the instrumented static libs and would also need the gcov runtime).
- It is **not available for the Windows cross-build**: Arch's `mingw-w64-gcc` ships an incomplete `libgcov.a`
  (no `__gcov_exit` / `__gcov_merge_time_profile`), so `-fprofile-generate` can't link. Cross-PGO would need a
  toolchain with a complete gcov runtime (or PGO on real Windows / MSVC).
- Measured gain on this app was **within noise** (≈1% on a 3000-addon `--scan`; binary +4%): the hot work is in
  Qt / libarchive / OpenSSL / zlib (not instrumented) and filesystem I/O, while our code is thin orchestration.
  PGO would pay off on a compute-bound path or if the vendored libraries were instrumented too.

```sh
# native PGO (demonstration / future compute-bound paths)
cmake --preset linux-release -DAAM_PGO=generate && cmake --build --preset linux-release --target allods-addon-manager
./build/linux-release/allods-addon-manager --scan <addonsRoot>   # exercise hot paths → writes .gcda
cmake --preset linux-release -DAAM_PGO=use      && cmake --build --preset linux-release --target allods-addon-manager
```

## Run

```sh
./build/linux-debug/allods-addon-manager
```

On first launch, AAM checks the Windows system ANSI code page before looking for a game folder.
It selects Automatic for 1251 (Windows-1251) or 65001 (UTF-8). This is a hint about the game.
If Cyrillic text displays incorrectly, select the other encoding manually and reinstall the affected addons.
If the code page is unknown, including on native Linux, confirm Windows-1251 or select UTF-8 to continue.
Closing the prompt exits setup. After an upgrade AAM keeps either saved encoding without prompting
and uses Windows-1251 if no valid preference exists. The headless `--install` command uses the selected
profile’s encoding with the same fallback. Pass `--cp1251` to override it for one installation.

Use **Find game** or select the game or Addons folder manually. If one client was
detected, AAM already shows its addons. Switch clients with the toolbar **Game client** selector and use
**Manage profiles…** in that selector (or **Settings → General**) to add or remove profiles.
Edit the active profile to change its name, addon encoding or backup folder. Clear the backup
folder to use the profile default. Selecting an existing client loads that client's own settings.
**Browse** works before setup. Open **Settings** to
change folders, language, sources, cloud storage or application updates.

Use **Ctrl+F** to focus search, **Esc** to clear filters, **F5** to rescan, **Ctrl+N** to add by URL
and **Ctrl+,** to open settings. The arrow keys move between cells and Space activates a row control.

### Duplicate addon names

If two folders declare the same addon name, use **Installed → Problems** to locate the conflict.
Filters can hide a copy without resolving the conflict. AAM blocks actions that need to identify a
single copy. **Back up all** still saves both folders by their on-disk names. Before resolving a conflict,
make a backup, close the game and move the redundant copy outside the Addons directory. Press **F5**
and check the remaining copy and its source.

### Catalog and existing installations

**Settings → Sources** lets you add, remove and reorder up to 100 GitHub users or organizations. Restore defaults
brings back `Hersir612`, `OLDodin`, `Alfa-ao` and `sbulatnikov`. An empty list disables author discovery.
The GUI and `--browse` use the same SQLite settings. For new installs, authors take priority in list order,
followed by your GitLab namespace, alloder.ru and global GitHub results. Leave the GitLab namespace blank
to disable browsing that server. You can re-enable a previous namespace explicitly.
GitLab links, branch archives and the manager's self-update feed still work independently.
If GitLab cannot list projects or read a project's tree or release, the catalog shows a warning
and keeps the results it could load. The CLI reports the same warnings during `--browse`.
The catalog source filter includes all offers for a project. Filtering for GitLab keeps the
selected download source. To use a GitLab branch, choose GitLab in the Source column.

Browse starts with a built-in index of 31 packages and refreshes it in the background. GitHub discovery
checks public, non-archived, non-fork Lua repositories and projects tagged `allods-addon`. A release needs
a ZIP or PAK asset. The newest packaged stable release wins, with a labelled pre-release as fallback.
A direct repository link can still install a tag when there are no releases. The installer checks the
game manifest before replacing any installed files.

Browsing, installs and automatic checks share a one-hour GitHub disk cache. **Check** in an installed
addon's row checks only that addon. Clicks on different rows run in order, even during a rescan.
A full manual check from the toolbar covers all rows and supersedes queued row checks. The first manual check
requests current releases even after a background refresh. For one minute after a successful manual
check, repeated clicks in the same session reuse the result for that GitHub repository and account.
Repeats do not extend the minute. A successful check also updates the open catalog for the matching
source. The catalog labels versions from the built-in index and
expired cache until an API response replaces them. Different sources can publish at different times.
GitHub API calls run at most four at a time. Discovery leaves six requests for direct lookups once GitHub reports its quota.
When the quota runs low, the catalog keeps the saved data and reports a local retry time.
A GitHub token is optional.

The catalog shows manually installed addons with a known version when the manifest name and
author match a repository and owner from your GitHub author list. This leaves tracking unchanged.
**Check** compares manual installations with the selected authors and alloder.ru using the
folder, technical name and manifest author. Ties require a choice in the Source column.
**Switch to GitHub…** offers to move eligible GitLab installations of ModernUI, ModernBossMod,
ModernScrollingBattleText and ModernDamageMeter together. Confirmation changes the tracked source
without reinstalling files or changing recorded versions. Branch installations, custom filters
and other servers are excluded.

### Installing from a GitLab branch

To list projects in Browse, enter a GitLab user or group such as `team` in **Settings → Sources →
GitLab browse namespace**. Enable **Allow installation from GitLab branches**. Select GitLab in
the Source column, then **Choose branch…** in the catalog details or the installed addon's
**•••** menu. **Add by URL** also offers this choice for a GitLab project, even without
a browse namespace. For private repositories configure the host token with read access to
the addon and any library it uses.

The project default branch appears first in bold. Type to filter branches. Choose **Install**
to deploy the previewed commit. AAM remembers the branch for **Check**, **Update all** and
reinstallation. Select **Latest release** to switch back. Disabling the preference hides the
picker and keeps existing subscriptions. A deleted branch produces a check error.

Branch installations use the same staging and rollback as releases. The version shown is
`dev <short SHA>`. Hover over the row to see the full revisions. A change to a tracked
library alone also triggers an update. If a branch install fails, the row's retry action
(**Reinstall** or the row button) replays the same branch choice instead of the old
release; starting a different choice discards the remembered one. The CLI accepts
`gitlab:host/group/project@branch` and an optional `:path` suffix for a specific addon
directory.

#### Repository configuration

Commit `.aam.json` in the repository root on each branch that requires assembly.
AAM reads it at the exact revision being installed. For a self-contained addon the
following example selects the directory and stamps the in-game version.

```json
{
  "schemaVersion": 1,
  "name": "ModernUI",
  "addonDir": "src/ModernUI",
  "versionStamp": {
    "manifest": true,
    "lua": [{"file": "Scripts/Core/State.lua", "assignment": "E.VERSION"}]
  }
}
```

- The required `name` matches the game descriptor. Use `"."` for an addon at the repository
  root. All further output paths are relative to the addon. A CLI path must agree with the config.
- Optional `include` lists required files or directories. By default the entire addon directory
  is copied. Optional `exclude` removes specific subtrees and accepts `**/tests` for test directories.
- `versionStamp.manifest` updates existing `Version` and `userAddonInfo/version` elements.
  A Lua rule names one double-quoted assignment per file, such as `local VERSION`.
- `dependencies` takes up to eight entries like
  `{"project":"group/lib","commit":"0123456789abcdef0123456789abcdef01234567","destination":"Scripts/Lib","files":["fw.lua"]}`.
  File names are relative to the library repository root on the same GitLab host. The full commit
  is the default. The picker can follow a library branch instead.
- `generate` accepts text resources such as
  `{"file":"Widgets/Label.txt","encoding":"utf16le-bom","content":"<body/>"}`.
  Supported encodings are `utf8` and `utf16le-bom`. A generated resource replaces any tracked
  copy in staging. No repository build scripts are executed.

Without a config AAM looks for a single addon in the archive and recognises the legacy
version fields in ModernUI, ModernBossMod and ModernScrollingBattleText. ModernDamageMeter
requires a configuration on the selected branch to assemble DetailsFramework-Allods.
Release archives use their existing installation process.

### Headless dev commands

The same binary exposes commands used during development and for scripting:

```sh
# inspect / resolve
allods-addon-manager --scan   "<addonsRoot>"                       # list installed and detect game paths
allods-addon-manager --latest OLDodin/UniverseMeter                # GitHub
allods-addon-manager --latest gitlab:gitlab.example.org/18     # GitLab (…/18@main:src/Foo for branch mode)
allods-addon-manager --alloder-terms                              # review the live edition and its digest
allods-addon-manager --install alloder:1 <addonsRoot> --accept-alloder-terms=<digest>
allods-addon-manager --latest alloder:1                            # alloder.ru
allods-addon-manager --browse                                      # configured catalog, preferred source first
allods-addon-manager --browse "target"                             # search the catalog
allods-addon-manager --match-alloder "<name>" [folder] [author]    # match an unmanaged addon to alloder.ru

# install
allods-addon-manager --install <ref> "<addonsRoot>" [--cp1251]

# backup / restore (local)
allods-addon-manager --backup  "<addonsRoot>" out.zip [name …]     # zip addons + their Configs
allods-addon-manager --inspect-backup out.zip                      # print a backup's manifest
allods-addon-manager --restore out.zip "<addonsRoot>" [name …]     # transactional restore

# cloud backups (Yandex.Disk / Nextcloud over WebDAV)
allods-addon-manager --set-remote <none|yandex|nextcloud> [url] [user] [folder]
allods-addon-manager --set-remote-password <app-password>
allods-addon-manager --cloud-list
allods-addon-manager --cloud-upload  out.zip
allods-addon-manager --cloud-restore <name> "<addonsRoot>"

# credentials / update signing
allods-addon-manager --set-token gitlab.example.org <token>    # store a credential (no echo)
allods-addon-manager --gen-update-key <priv.pem> [snippet.txt]
allods-addon-manager --make-update <version> <bundleDir> <out.aamupd> <priv.pem>
allods-addon-manager --verify-update <pkg.aamupd>
```

For `--backup`, each requested name must identify one installed folder. You can use its folder name
or the addon name from its manifest. An unknown or ambiguous name stops the command before it writes
the ZIP. Omit the names to include every detected folder.

For `--restore`, every requested folder must be present in the archive. AAM checks the whole list
before replacing any files. Move the archive outside the folders being restored first. Archives
without `aam-backup.json` remain supported. An empty, truncated or duplicate manifest stops the restore.

## Architecture

Five static libraries enforce dependency boundaries at link time.

```
aam_ui (Qt Widgets)        MainWindow · AddonPage · CatalogCard · BackupDialog · ActivityDialog
                           SettingsDialog · AddonTableModel · AddonDelegate
                           DescriptionBrowser · CheckBoxHeader · Theme
                           AddonController (facade + composition root) →
                             InstallCoordinator · CatalogService · BackupCoordinator
                           InstalledRows · CatalogRows (pure row builders)
aam_cli (no Qt GUI)        the headless commands: one table of commands, typed exit codes
        │
aam_application            ProfileService · InventoryService · InstallService · UpdateService
                           BackupService · OperationManager · SourceList · UpdateStatus
        │  (QCoro tasks, signals/slots)
aam_providers              GitHubProvider · GitLabProvider · AlloderProvider · ProviderRegistry
        │  (ISourceProvider strategy port + IHttpClient seam — both in the domain)
aam_domain (no Qt GUI)     InstalledScanner · AddonDescParser · Database (SQLite, provenance)
                           Installer · ArchiveService / ArchiveIo (libarchive) · BackupService
                           FolderName (validated names) · FsUtil (atomic swap, atomic / secret files)
                           RemoteStorage + RemoteSettings (WebDAV cloud) · Transcoder · PathDetector · Version
                           QNetworkClient · TokenStore · update/ (UpdateChecker · UpdatePackage · UpdateLauncher)
```

- **Layered & decoupled.** `aam_domain` links no Qt Widgets/Gui and no providers; `Installer`/`UpdateChecker`
  take what they need by injection (a download-builder callback / an already-resolved provider) instead of
  reaching into the registry. `AddonController` is a thin facade + composition root — the install/update,
  catalog and backup/cloud concerns each live in their own coordinator, sharing one `OperationManager`.
- `AddonRow` keeps the actual `InstalledAddon` separate from catalog metadata, source offers,
  update checks, operation progress and user selection. Changing the selected offer leaves the recorded
  installation intact. Batch updates refresh affected rows and schedule one final scan.
- Errors are values (`Result<T>` = `std::expected<T, Error>`, `[[nodiscard]]`); network methods return
  `QCoro::Task<Result<…>>`. A request that got no response is an `Error`, not a status of 0.
- **Untrusted input is validated once, at the boundary**, and carried in a type: a name that becomes a folder
  is a `FolderName`; archive entry paths, update-package paths and WebDAV listings are checked before they
  reach a path; access tokens go only to the https host they were stored for and do not follow a redirect
  off it.
- Coroutine bodies live in `.cpp` files only (moc-safe).
- The SQLite database — not the manifest — is the source of truth for "what we installed and from where".
- The rules the code is held to are in [docs/conventions.md](docs/conventions.md); every deviation is listed
  in [docs/guideline-exceptions.md](docs/guideline-exceptions.md).

## Tests

Configure with `-DAAM_HEADLESS_TESTS_ONLY=ON` to build the domain, provider and application tests
without installing Qt Widgets.

```sh
cmake --preset linux-debug && cmake --build --preset linux-debug
ctest --preset linux-debug
```

Catch2 exercises the Alloder client through its CLI, catalog and Qt installation dialogs with local
fixtures. To include server tests on Linux, configure the same preset with `-DAAM_BUILD_SERVER=ON`.
The server cases use controlled replies, clocks and DNS callbacks. Run both groups with
`ctest --test-dir build/linux-debug -R '^(alloder_checks|tst_server)$' --output-on-failure`.
No Alloder account or external HTTP service is needed to run them.

QtTest covers version comparison, both manifest layouts, folder and path validation, archive inspection,
extraction and rollback. Installer tests use a fake HTTP client to exercise bundles, cancellation and
failure handling. Networking tests cover provider responses, token scoping, WebDAV and redirects on a
loopback server. The updater tests cover package round trips, tamper rejection, asset selection and
Windows argument quoting.

Other suites exercise game detection, scanning, catalog matching, superseded searches, the screenshot
cache, the description pane and the table model under `QAbstractItemModelTester`.

The application tests cover profile isolation, migration from the v0.4.3 and v0.9.2 schemas,
installation retries, batch updates and local and WebDAV restores. Recovery tests terminate a worker
after file replacement and before SQLite commits, then reopen the database to check the original files,
versions and revisions. Each test uses temporary directories and a private database.

The regression cases cover duplicate manifest names, cancellation of a pending check, startup during
other work, narrow action cells, catalog actions with unknown versions, restoring individual components,
replacing an existing ZIP, invalid WebDAV responses and re-enabling automatic application updates.

A suite that runs no test function fails (a lost `private slots:` otherwise passes silently). The same
suites also run against the Windows cross build under Wine — see *Running the cross build under Wine*
above — and `scripts/test-updater-wine.sh` drives the update helper through its apply scenarios.

Other presets: `linux-clang` builds everything with clang; `linux-clang-asan` adds AddressSanitizer + UBSan
(`ctest --preset linux-clang-asan`).

## Static analysis

The upstream GitLab pipeline builds with warnings as errors on GCC and on clang (one warning set, `aam_warnings` in `CMakeLists.txt`),
runs the suites under ASan + UBSan, and gates every push on:

- **clang-tidy** — ten check families fully on (`bugprone`, `cert`, `clang-analyzer`, `concurrency`,
  `cppcoreguidelines`, `misc`, `modernize`, `performance`, `portability`, `readability`) over `src/` and
  `tests/`. What is off is listed with its reason in `docs/guideline-exceptions.md`.
- **cppcheck** — gates on error/warning severity; suppressions live in `cppcheck-suppressions.txt`.
- GitLab CI combines these findings into a Code Quality report for merge requests.

Run locally (needs `clang` + `cppcheck`; the clang preset must be built, the tests include moc output):

```sh
cmake --preset linux-clang -DAAM_BUILD_SERVER=ON && cmake --build --preset linux-clang
run-clang-tidy -p build/linux-clang -quiet -header-filter="$PWD/(src|tests)/" "$PWD/(src|tests)/.*\.cpp$"
cppcheck --project=build/linux-clang/compile_commands.json --file-filter="$PWD/src/*" \
  --enable=warning --library=qt --inline-suppr --suppressions-list=cppcheck-suppressions.txt
```

## Status

**v0.11.0** — Alloder downloads use the AAM service and a shared archive cache. The client
reviews the agreement, author and license and can detect a replaced file with the same version.
The release also improves profile settings, catalog refreshes, backups and Windows update rollback.

**v0.10.0** — Game client profiles isolate installed versions, sources, encodings and backup folders,
with automatic database migration and recovery of interrupted file operations. Shared application
services align GUI and CLI behavior, and selective restores preserve addon provenance.

**v0.9.2** — Catalog filters include alternative sources. Settings explain how to enable GitLab
browsing. The catalog recognizes manual installs that match a selected GitHub author and repository.

**v0.9.1** — Manual checks refresh GitHub releases in the open catalog. AAM can detect the Windows
code page on first launch and preserves the selected addon encoding across upgrades.

**v0.9.0** — Application updates can use the GitHub mirror. You can cancel a check or download in
**Settings → App updates**. AAM rejects stale mirrors and packages whose signed version differs from the tag.

**v0.8.0** — GitLab branch installations with the branch picker and `gitlab:...` refs, dependency
branches and repository assembly configs (`.aam.json`). Failed branch choices replay on retry only
while the row's active source is unchanged. Folder ownership is checked across all stored rows,
and database writes reject provenance that readers cannot parse.

**v0.7.0** — Contextual tab commands, visible selection, adaptive catalog details and an activity
log. A failed version check can be retried without invoking the installer. Local and WebDAV archives
share a cancellable preview and selective restore dialog. Duplicate names are flagged in **Problems**.
A backup is published only after the ZIP writer has closed successfully. A restore validates the full
selection before swapping folders.

**v0.6.0** — Browse combines a built-in index of 31 GitHub addons with alloder.ru and optional GitLab sources.
- Choose GitHub authors and their priority in **Settings → Sources**. Search also finds projects outside
  the list. The default GitLab namespace is now empty. Existing installation sources are preserved.
- Select a source per addon. The manager recognises manual installs, asks you to resolve ties and offers
  an optional switch to GitHub for four known GitLab mirrors.
- Packaged stable releases take priority. When only a pre-release has a ZIP or PAK, Browse marks it.
  The catalog stays available from cache when GitHub limits requests.
- Install and restore failures preserve originals for recovery. Closing the window waits for active work.

**v0.5.0** — Qt 6.12, clang 23, and a C++26 / Core Guidelines pass over the whole code base.
- *Security and data safety.* A name from a downloaded archive can no longer leave the Addons folder
  (`<Name>../x</Name>` used to); access tokens stay on the host they were stored for, also across redirects;
  addon archives are fetched over https only; hostile or damaged archives and backups are refused whole; a
  full disk is an error instead of a truncated install; a folder of your own named `Addon.bak` is no longer
  deleted when `Addon` is updated; the description pane loads nothing a description names.
- *Behaviour.* Updating one addon no longer empties the Updates tab; Settings keeps a custom GitLab host;
  cancelling during extraction or a backup is safe; the status texts of install, backup and catalog are
  translated; development builds (`dev <commit>`) and build-stamp versions compare correctly; the manager no
  longer offers its own install directory as the game folder.
- *Self-update.* The right package is picked when a release carries several platforms; an install in a path
  ending in `\` updates; the helper fails fast instead of waiting 10 s per file on a permanent error.
- *Engineering.* Minimum Qt 6.12 with Qt's strict mode; built by GCC 16 and clang 23 with one strict warning
  set; ASan/UBSan and ten clang-tidy families in CI; the command line lives in `src/cli`.
- *Changed on purpose.* An archive that contains the same addon twice is refused (the last copy used to win).
  A name with a leading dot, a trailing dot or space, or a Windows device name is not accepted as an addon
  folder.

**v0.4.3** — two latent self-update defects fixed, both ported from the sibling
[AOUIEditor-qt](https://github.com/Hersir612/AllodsAddonStudio) project, which shares this updater:

- **Assets are matched by URL, not by the link's display label.** A GitLab release asset's `name` is the
  link caption, which can be renamed in the web UI at any time; the real filename only lives in the URL.
  Keying off the caption meant one rename would strand every already-shipped client on its old version —
  a break no later release can repair, since the stranded clients are the ones that cannot see it. This
  is not hypothetical: it silently killed AOUIEditor's auto-update at 0.14.0 and 0.15.0. Addon installs
  picked their archive the same way (`ReleaseInfo::pickArchive`) and are fixed alongside.
- **A partial update-apply no longer reports success.** The Windows helper ignored copy failures: after a
  file that stayed locked past the retry window it still deleted the staging tree — the only copy of the
  verified package — and wrote the new version into Add/Remove Programs, leaving a half-updated install
  that claimed to be current with no way back. It now propagates the failure, keeps the staging tree (so
  the relaunched app re-offers *Restart to update*), leaves the recorded version alone and exits non-zero.

Also: a short write of the staging marker is now detected (a truncated marker read back as "nothing
staged", so a downloaded, verified update was silently forgotten), and a `Probe::recursive` member left
uninitialized in the GitLab browse probe now has an initializer — both static analysers flag it. Bugfix
only; no behaviour changes outside the updater.

**v0.4.2** — GitLab namespace browse now lists **only addons**. A project qualifies on its
`AddonDesc.(UIAddon).xdb` manifest (repo root or a conventional `src/…` / `probe/…` source dir) or the
`allods-addon` topic, not merely on having cut a release — so non-addon repos in the same namespace (build
tools, ports, etc.) no longer show up, while addons that ship no release but keep a manifest under `src/`
now do. Bugfix only.

**v0.4.1** — static-analysis polish pass (C++ Core Guidelines / clang-tidy): moves instead of copies on the
coordinator hot paths, a guarded `std::optional` access in restore, sign-safe `std::cmp_*` size comparisons in
the update-package parser, and lazy launcher-name construction. No functional changes.

**v0.4.0** — UI/UX polish (sortable columns, select-all, persisted layout, empty states, tabbed Settings), a
**layered architecture** (domain / providers / ui split enforced by the linker; `AddonController` decomposed
into focused coordinators), and a **CI static-analysis stage** (clang-tidy + cppcheck → GitLab Code Quality).
Builds green on Linux (clang-tidy + cppcheck clean) and works end-to-end
on Linux against live GitHub, the private GitLab, and alloder.ru. The signed `.aamupd` package and Windows
binaries for the GitLab Release are produced separately by the maintainer (the Ed25519 private key is off-repo).
Outstanding:

- **Real-Windows verification.** The Windows cross build and its test suites run under Wine on the build
  host, and the update helper's apply/failure paths are exercised there — but the NSIS installer, a
  self-update apply against a live install, and the cloud backends have not been run on real Windows
  hardware or against live Yandex.Disk / Nextcloud accounts.

## License

Licensed under the **GNU General Public License v3.0** — see [`LICENSE`](LICENSE).

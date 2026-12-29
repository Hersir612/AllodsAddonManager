# Self-update mechanism

The Allods Addon Manager updates **itself** with a mechanism ported from
[Telegram Desktop](https://github.com/telegramdesktop/tdesktop)'s auto-updater,
modernised to Ed25519. The three load-bearing pieces are the same as tdesktop's:

1. a **version feed** the app polls,
2. **cryptographically signed packages** that are verified *before* a single byte
   touches the install tree, and
3. a **helper process** that swaps the files after the app exits and relaunches it
   (you cannot overwrite a running `.exe` on Windows).

The manager is not a package-managed app, so — like tdesktop — it owns its own
updates instead of deferring to an OS store.

## Feed

AAM checks the latest GitLab release of project 31 first. Starting with v0.9.0,
it retries once against [GitHub Releases](https://github.com/Hersir612/AllodsAddonManager/releases)
if metadata is missing or invalid, a package is unavailable, or a transfer fails.
This uses the public GitHub API independently of the addon catalog and its credentials.
Both channels use stable `vX.Y.Z` tags and the exact Windows x64 package URL.
An older mirror cannot override a newer release announced by GitLab.
The signed version must match the tag and be newer than the running and staged versions.
A signature or version failure, a local disk error or cancellation ends the check.

Background checks run on tdesktop's randomized **8–16 h** cadence; the
preference and last-check time live in `QSettings`. Nothing is ever applied
automatically — a verified, staged update only surfaces a **"Restart to update"**
button and waits.

## Package format (`.aamupd`)

A single signed, compressed blob (`UpdatePackage`):

```
[0   .. 4)   magic "AAM1"
[4   .. 68)  Ed25519 signature (64 bytes) over everything from offset 68 to EOF
[68  .. 76)  uint64 LE  uncompressed payload size (decompression-bomb guard)
[76  .. EOF) qCompress(payload)            (zlib)
```

The payload (a `QDataStream` pinned to `Qt_6_5`) is `formatVersion`, the target
version string, a file count, then `{ relativePath, bytes }` per file.

The signature covers the **compressed** bytes, so verification happens before any
decompression or disk write. A forged, truncated, or tampered package — or one
signed by the wrong key — is rejected up front (`Error::Kind::Integrity`). Staged files
are additionally path-traversal-checked before they are written.

## Signing keys

* **Algorithm:** Ed25519 (OpenSSL `EVP`). The **public** key is embedded in
  `src/core/update/UpdateKey.h` (`kUpdatePublicKey`, 32 raw bytes) — it is the
  client's trust anchor and is *not* chosen by the server, so a malicious feed
  cannot substitute its own key.
* **The private key is never committed.** It lives on the signing host, by default
  `~/.config/aam-signing/aam-update-ed25519.pem` (`*.pem` is git-ignored).

Generate a fresh keypair once (then paste the printed array into `UpdateKey.h`):

```sh
allods-addon-manager --gen-update-key ~/.config/aam-signing/aam-update-ed25519.pem
```

## Release process

1. Bump `project(... VERSION x.y.z)` in `CMakeLists.txt` (this flows to
   `AAM_VERSION`, which the updater compares against).
2. Cross-build + bundle the Windows app (ships `aam-updater.exe` too):
   ```sh
   cmake --build --preset windows-cross
   scripts/windeploy-cross.sh
   ```
3. Sign the bundle into an update package (also self-verifies against the embedded key):
   ```sh
   scripts/make-update.sh x.y.z
   # → dist/allods-addon-manager-x.y.z-windows-x64.aamupd
   ```
4. Build the first-run installer (for new users; existing users self-update):
   ```sh
   scripts/make-installer.sh x.y.z          # needs `makensis` (NSIS)
   # → dist/allods-addon-manager-x.y.z-setup.exe
   ```
5. Add a `## vx.y.z` entry to CHANGELOG.md and publish the annotated tag with main.
   Upload both files to the GitLab generic package registry under `allods-addon-manager/x.y.z/`.
   Attach both links to the GitLab release and include SHA-256 checksums in its description.
6. The mirror verifies the release, exports the source snapshot and publishes the tag.
   GitHub Actions checks the hashes and Ed25519 signature before copying both files.
   Check the public release and its checksums before announcing it.

Shipped managers older than `x.y.z` will discover the `.aamupd` on their next
check, download + verify it, and offer the restart.

## Installer (NSIS)

First-run installation uses an NSIS installer (`installer/allods-addon-manager.nsi`,
built by `scripts/make-installer.sh`). `makensis` runs natively on Linux, so it
slots into the existing cross-build pipeline with no Wine (unlike Inno Setup, which
Telegram Desktop uses — same per-user design, Windows-only compiler).

It is deliberately **per-user, no admin** (`RequestExecutionLevel user`, installs to
`%LOCALAPPDATA%\Programs\AllodsAddonManager`) — the same choice as Telegram's
`{userappdata}` + `PrivilegesRequired=lowest`. This is what lets the self-updater
swap files without a UAC prompt: the install dir is user-writable.

**No conflict with the self-updater.** NSIS copies files at install time and exits —
it has no service or repair/verify pass (unlike MSI), so files the updater later
swaps are never reverted. The uninstaller does `RMDir /r $INSTDIR`, so files added by
an update are removed too. The one shared datum — the Add/Remove-Programs
`DisplayVersion` — is refreshed by the updater helper (`--version`) after it applies
an update, so it never goes stale. User data under `%APPDATA%` is left in place on
uninstall.

## Applying (Windows)

`launchUpdaterAndQuit` copies `aam-updater.exe` to a scratch dir, launches it with
this process's PID and the staged and installation paths, and quits. The Win32 helper waits
for the process to exit and saves each original under `.aam-rollback-<PID>\original` in the
installation directory. It retries temporary file locks for up to ten seconds per operation
and replaces the main executable last. Only a successful update clears the staging directory
and updates the installed version in the registry.

If a replacement fails, the helper restores the originals in reverse order and removes newly
installed files. After a successful rollback the old application can start again and offer
the staged update. Close any process holding the files before retrying. If rollback itself
fails, the helper keeps the recovery directory and skips relaunch. Reinstall the complete
Windows package before starting AAM. This rollback handles reported file errors during apply.
It cannot guarantee recovery after power loss or termination of the helper.

**Upgrading from v0.10.0.** The installed application launches its own helper. The first
upgrade still uses the previous replacement logic. If an interrupted update leaves mixed
versions of the executable and DLLs, close AAM and run the full installer for the new version.

Self-apply is **Windows-only**; on Linux the updater still checks/downloads/verifies
but surfaces the staged path instead of swapping files (the distro package owns
updates there).

## Dev / CI commands

| Command | Purpose |
| --- | --- |
| `--gen-update-key <priv.pem> [snippet.txt]` | Generate an Ed25519 keypair; print the public-key C array. |
| `--make-update <version> <bundleDir> <out.aamupd> <priv.pem>` | Pack + sign a bundle. |
| `--verify-update <pkg.aamupd>` | Verify a package against the **embedded** key and list contents (CI guard against key drift). |

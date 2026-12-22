#!/usr/bin/env bash
# Build the per-user Windows installer (setup.exe) from a deployed bundle, using
# NSIS (makensis runs natively on Linux — no Wine needed, unlike Inno Setup).
#
# Usage:
#   scripts/make-installer.sh <version> [bundleDir] [outFile]
#
# Defaults:
#   bundleDir = dist/windows                    (from scripts/windeploy-cross.sh)
#   outFile   = dist/allods-addon-manager-<version>-setup.exe
#
# Run after a cross build + windeploy:
#   cmake --build --preset windows-cross
#   scripts/windeploy-cross.sh
#   scripts/make-installer.sh <version>
set -euo pipefail

VERSION=${1:?usage: make-installer.sh <version> [bundleDir] [outFile]}
BUNDLE=${2:-dist/windows}
OUT=${3:-dist/allods-addon-manager-${VERSION}-setup.exe}

command -v makensis >/dev/null || { echo "makensis not found — install nsis"; exit 1; }
[ -d "$BUNDLE" ] || { echo "bundle dir not found: $BUNDLE (run windeploy-cross.sh)"; exit 1; }
[ -f "$BUNDLE/allods-addon-manager.exe" ] || { echo "no app exe in $BUNDLE"; exit 1; }
[ -f "$BUNDLE/aam-updater.exe" ] || echo "warning: aam-updater.exe missing from bundle (self-update apply won't work)"

mkdir -p "$(dirname "$OUT")"

# NSIS resolves relative paths (icon, File, OutFile) against the .nsi's own
# directory, not the cwd — so pass everything as absolute paths.
BUNDLE_ABS=$(realpath "$BUNDLE")
OUT_ABS=$(realpath -m "$OUT")
ICON_ABS=$(realpath resources/windows/allods-addon-manager.ico)

makensis -V2 \
  -DVERSION="$VERSION" \
  -DBUNDLE="$BUNDLE_ABS" \
  -DOUTFILE="$OUT_ABS" \
  -DICON="$ICON_ABS" \
  installer/allods-addon-manager.nsi

echo "Installer ready: $OUT"
ls -lh "$OUT"

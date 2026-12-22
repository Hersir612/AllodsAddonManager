#!/usr/bin/env bash
# Assemble a runnable Windows folder for the cross-built .exe: the exe plus all
# transitive mingw DLLs and the Qt plugins it needs at runtime. Run after a
# `cmake --build --preset windows-cross`. Produces dist/windows/.
#
# Usage: scripts/windeploy-cross.sh [exe] [outdir]
set -euo pipefail

PREFIX=/usr/x86_64-w64-mingw32
EXE=${1:-build/windows-cross/allods-addon-manager.exe}
OUT=${2:-dist/windows}
OBJDUMP=x86_64-w64-mingw32-objdump

rm -rf "$OUT"; mkdir -p "$OUT"
cp "$EXE" "$OUT/"

# The standalone update applier must ship next to the main exe — the running app
# copies it to a scratch dir and runs it to swap files after exit (self-update).
UPDATER="$(dirname "$EXE")/aam-updater.exe"
if [ -f "$UPDATER" ]; then cp "$UPDATER" "$OUT/"; else echo "warning: aam-updater.exe not found at $UPDATER"; fi

# Recursively copy every DLL dependency found in the mingw prefix (system
# api-ms-win-*/KERNEL32 DLLs ship with Windows and are skipped automatically).
gather() {
  "$OBJDUMP" -p "$1" 2>/dev/null | awk '/DLL Name:/{print $3}' | while read -r dll; do
    if [ -f "$PREFIX/bin/$dll" ] && [ ! -f "$OUT/$dll" ]; then
      cp "$PREFIX/bin/$dll" "$OUT/"
      gather "$OUT/$dll"
    fi
  done
}
gather "$OUT/$(basename "$EXE")"

# Qt plugins (+ their own DLL deps).
PLUG=$PREFIX/share/qt6/plugins
[ -d "$PLUG" ] || PLUG=$PREFIX/lib/qt6/plugins
for sub in platforms sqldrivers tls styles imageformats; do
  [ -d "$PLUG/$sub" ] || continue
  mkdir -p "$OUT/$sub"
  case $sub in
    platforms) cp "$PLUG/$sub/qwindows.dll" "$OUT/$sub/" 2>/dev/null || true ;;
    sqldrivers) cp "$PLUG/$sub/qsqlite.dll" "$OUT/$sub/" 2>/dev/null || true ;;
    *) cp "$PLUG/$sub"/*.dll "$OUT/$sub/" 2>/dev/null || true ;;
  esac
  for p in "$OUT/$sub"/*.dll; do [ -f "$p" ] && gather "$p"; done
done

# Qt's own translations (qtbase_*) for the standard dialog buttons (OK/Cancel/…)
# in the languages we ship. Our app strings are embedded in the exe (:/i18n); this
# only covers Qt's built-in widgets. .qm data is architecture-independent, so the
# mingw copy (or the host's) works on Windows either way.
QT_TR=$PREFIX/share/qt6/translations
[ -d "$QT_TR" ] || QT_TR=/usr/share/qt6/translations
mkdir -p "$OUT/translations"
for lang in ru; do
  cp "$QT_TR/qtbase_$lang.qm" "$OUT/translations/" 2>/dev/null \
    || echo "warning: qtbase_$lang.qm not found in $QT_TR"
done

# Tell Qt where the plugins and translations live (next to the exe).
printf '[Paths]\nPlugins = .\nTranslations = translations\n' > "$OUT/qt.conf"

echo "Bundle ready: $OUT"
du -sh "$OUT"

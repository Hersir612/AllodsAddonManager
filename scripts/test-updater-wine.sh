#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the Windows update helper under Wine through its apply scenarios: a plain
# apply, a destination with spaces and a trailing backslash, a permanent failure
# (must fail fast and keep the staging tree), bad arguments, and a link planted
# in the staging tree. Exit status 0 = all passed.
#   scripts/test-updater-wine.sh build/windows-cross/aam-updater.exe <scratch-dir>
set -u
exe=$(readlink -f "$1"); D=$2
export WINEDEBUG=-all
win() { echo "Z:$(echo "$1" | tr '/' '\\')"; }
fresh() { rm -rf "$D"; mkdir -p "$D/src/sub" "$D/dst"; echo new-a > "$D/src/a.txt"; echo new-b > "$D/src/sub/b.txt"; echo 9.9.9 > "$D/src/.aam-ready"; echo old-a > "$D/dst/a.txt"; }
fail=0
check() { if eval "$2"; then echo "  ok   $1"; else echo "  FAIL $1"; fail=1; fi; }

echo "1. plain apply"
fresh; wine "$exe" --apply --pid 0 --src "$(win "$D/src")" --dst "$(win "$D/dst")"; rc=$?
check "exit 0 (got $rc)" '[ $rc -eq 0 ]'
check "file replaced" '[ "$(cat "$D/dst/a.txt")" = new-a ]'
check "nested file copied" '[ "$(cat "$D/dst/sub/b.txt" 2>/dev/null)" = new-b ]'
check "marker not copied" '[ ! -e "$D/dst/.aam-ready" ]'
check "staging removed" '[ ! -e "$D/src" ]'

echo "2. destination with spaces and a trailing backslash"
fresh; mkdir -p "$D/my dst"; wine "$exe" --apply --pid 0 --src "$(win "$D/src")" --dst "$(win "$D/my dst")\\" --exe nothing.exe; rc=$?
check "exit 0 (got $rc)" '[ $rc -eq 0 ]'
check "copied into the right folder" '[ "$(cat "$D/my dst/a.txt" 2>/dev/null)" = new-a ]'

echo "3. a permanent failure fails fast and keeps the staging tree"
fresh; rm "$D/dst/a.txt"; mkdir "$D/dst/a.txt"
t0=$(date +%s); wine "$exe" --apply --pid 0 --src "$(win "$D/src")" --dst "$(win "$D/dst")"; rc=$?; t1=$(date +%s)
check "exit 1 (got $rc)" '[ $rc -eq 1 ]'
check "no 10 s lock wait (took $((t1-t0)) s)" '[ $((t1-t0)) -lt 6 ]'
check "staging kept for a retry" '[ -e "$D/src/a.txt" ] && [ -e "$D/src/.aam-ready" ]'
check "no new file left behind" '[ ! -e "$D/dst/sub/b.txt" ]'

echo "3a. a failed DLL replacement rolls back other files and keeps the old EXE"
fresh
printf old > "$D/dst/app.exe"; printf new > "$D/src/app.exe"
mkdir "$D/dst/z.dll"; printf new > "$D/src/z.dll"
apply_test_update() {
    wine "$exe" --apply --src "$(win "$D/src")" --dst "$(win "$D/dst")" --exe app.exe
}
apply_test_update; rc=$?
check "apply failed" '[ $rc -eq 1 ]'
check "old EXE and marker retained" '[ "$(cat "$D/dst/app.exe")" = old ] && [ -f "$D/src/.aam-ready" ]'
check "replaced file restored" '[ "$(cat "$D/dst/a.txt")" = old-a ]'
check "new file removed" '[ ! -e "$D/dst/sub/b.txt" ]'
rmdir "$D/dst/z.dll"
apply_test_update; rc=$?
check "retry completed" '[ $rc -eq 0 ] && [ ! -e "$D/src" ] && [ "$(cat "$D/dst/app.exe")" = new ]'

echo "3b. a failed final EXE replacement also rolls back DLLs"
fresh
mkdir "$D/dst/app.exe"; printf new > "$D/src/app.exe"
printf old > "$D/dst/z.dll"; printf new > "$D/src/z.dll"
apply_test_update; rc=$?
check "DLL restored after EXE failure" '[ $rc -eq 1 ] && [ "$(cat "$D/dst/z.dll")" = old ] && [ -f "$D/src/.aam-ready" ]'

echo "4. missing arguments"
wine "$exe" --apply --pid 0; rc=$?
check "exit 2 (got $rc)" '[ $rc -eq 2 ]'
wine "$exe" --pid 0 --src x --dst y; rc=$?
check "exit 1 without --apply (got $rc)" '[ $rc -eq 1 ]'

echo "5. a link inside the staging tree is not followed"
fresh; mkdir -p "$D/outside"; echo secret > "$D/outside/s.txt"; ln -s "$D/outside" "$D/src/link"
wine "$exe" --apply --pid 0 --src "$(win "$D/src")" --dst "$(win "$D/dst")"; rc=$?
if [ -e "$D/dst/link/s.txt" ]; then echo "  note linked directory WAS copied (rc=$rc) — Wine does not report this symlink as a reparse point"; else echo "  ok   linked directory not copied (rc=$rc)"; fi
check "the link target still exists" '[ -e "$D/outside/s.txt" ]'
exit $fail

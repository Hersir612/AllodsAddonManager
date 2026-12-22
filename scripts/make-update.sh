#!/usr/bin/env bash
# Build a signed self-update package (.aamupd) from a deployed Windows bundle.
#
# Pipeline: a previously-assembled bundle dir (see windeploy-cross.sh) is packed,
# compressed, and Ed25519-signed into a single package that the shipped manager
# can verify against its embedded public key and apply in place.
#
# Usage:
#   scripts/make-update.sh <version> [bundleDir] [outFile] [privateKey]
#
# Defaults:
#   bundleDir  = dist/windows
#   outFile    = dist/allods-addon-manager-<version>-windows-x64.aamupd
#   privateKey = ~/.config/aam-signing/aam-update-ed25519.pem
#
# The signer is the manager binary itself (`--make-update`); a Linux build is fine
# — packaging is platform-independent. Upload the resulting file as a GitLab
# release asset; the in-app updater finds it by its `.aamupd` extension.
set -euo pipefail

VERSION=${1:?usage: make-update.sh <version> [bundleDir] [outFile] [privateKey]}
BUNDLE=${2:-dist/windows}
OUT=${3:-dist/allods-addon-manager-${VERSION}-windows-x64.aamupd}
PRIV=${4:-$HOME/.config/aam-signing/aam-update-ed25519.pem}

# The signer binary: prefer a Linux build (fast); fall back to anything built.
SIGNER=${AAM_SIGNER:-build/linux-release/allods-addon-manager}
[ -x "$SIGNER" ] || SIGNER=build/linux-debug/allods-addon-manager
[ -x "$SIGNER" ] || { echo "no signer binary; build the Linux target first"; exit 1; }
[ -d "$BUNDLE" ] || { echo "bundle dir not found: $BUNDLE (run windeploy-cross.sh)"; exit 1; }
[ -f "$PRIV" ]   || { echo "private key not found: $PRIV (run --gen-update-key once)"; exit 1; }

mkdir -p "$(dirname "$OUT")"
"$SIGNER" --make-update "$VERSION" "$BUNDLE" "$OUT" "$PRIV"

# Sanity: the freshly signed package must verify against the EMBEDDED public key,
# i.e. the key shipped in the binary matches the signing key. Fails loudly on drift.
"$SIGNER" --verify-update "$OUT"
echo "Signed package ready: $OUT"

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"

#include <QByteArray>
#include <QList>
#include <QString>

#include <array>
#include <cstddef>
#include <expected>

namespace aam {

// One file inside an update package: a forward-slash relative path plus its bytes.
struct UpdateFile {
    QString path;
    QByteArray data;
};

// The decoded, signature-verified contents of an update package.
struct UpdateContents {
    QString appVersion;       // the version this package upgrades the app to
    QList<UpdateFile> files;  // every file of the new install bundle
};

// Signed, compressed self-update package (the `.aamupd` format) — the Allods
// Addon Manager analogue of Telegram Desktop's update blob, modernised to Ed25519.
//
// On-disk byte layout:
//   [0   .. 4)   magic "AAM1"
//   [4   .. 68)  Ed25519 signature (64 bytes) over everything from offset 68 to EOF
//   [68  .. 76)  uint64 LE  uncompressed payload size (bomb guard)
//   [76  .. EOF) qCompress(payload)            (zlib)
//
// The payload (a QDataStream pinned to Qt_6_5) is:
//   quint32 formatVersion (=1)
//   QString appVersion
//   quint32 fileCount
//   { QString relativePath; QByteArray data } * fileCount
//
// The signature covers the *compressed* bytes (and the size field), so the package
// is verified BEFORE a single byte is decompressed or written — a forged or
// truncated package is rejected up front.
namespace UpdatePackage {

// A raw Ed25519 public key. The length is part of the type: there is no key of
// another size to hand to the verifier.
inline constexpr std::size_t kPublicKeyLen = 32;
using PublicKey = std::array<unsigned char, kPublicKeyLen>;

inline constexpr quint32 kFormatVersion = 1;
inline constexpr qint64 kMaxUncompressed = 512LL * 1024 * 1024; // 512 MiB guard
// zlib output of incompressible input grows by a fraction of a percent, so a
// package of kMaxUncompressed bytes of payload stays well under this. The
// whole package is held in memory to be verified; nothing larger is read.
inline constexpr qint64 kMaxPackageBytes = kMaxUncompressed + (16LL * 1024 * 1024);

// Signer side (CI / `--make-update`): serialise + compress + sign with the
// Ed25519 private key (PEM). Returns the full package bytes.
[[nodiscard]] Result<QByteArray> pack(const UpdateContents &contents,
                                                          const QByteArray &privateKeyPem);

// App side: verify against the embedded public key, then decompress + parse.
[[nodiscard]] Result<UpdateContents>
verifyAndUnpack(const QByteArray &package);

// Verify against an explicit raw 32-byte public key (used by tests).
[[nodiscard]] Result<UpdateContents>
verifyAndUnpack(const QByteArray &package, const PublicKey &publicKey);

// A freshly generated Ed25519 keypair.
struct Keypair {
    QByteArray privatePem;  // PKCS#8 PEM — keep secret
    PublicKey publicKey{}; // the bytes to embed in UpdateKey.h
};
// Used by `--gen-update-key` and the tests.
[[nodiscard]] Result<Keypair> generateKeypair();

} // namespace UpdatePackage

} // namespace aam

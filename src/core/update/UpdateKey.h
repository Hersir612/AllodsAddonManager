// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>

namespace aam {

// Ed25519 public key (raw 32 bytes) used to verify the authenticity of update
// packages BEFORE they are decompressed or written to disk. This is the security
// anchor of the whole self-update mechanism (ported from Telegram Desktop's
// `UpdatesPublicKey`): a malicious or MITM'd feed cannot forge a package because
// it does not have the matching private key, and the key trusted by the client is
// baked into the binary — not chosen by the server.
//
// The matching PRIVATE key is deliberately NOT in this repository. It lives on the
// signing host (default `~/.config/aam-signing/aam-update-ed25519.pem`) and is used
// only by the `--make-update` signer in CI / release tooling. See docs/UPDATES.md.
inline constexpr std::array<unsigned char, 32> kUpdatePublicKey = {
    0x4f, 0x7d, 0x9c, 0x3b, 0x27, 0x11, 0xe0, 0x25,
    0xdc, 0x4f, 0x8b, 0xbe, 0xcd, 0xc7, 0x09, 0xd9,
    0x66, 0xb2, 0x3d, 0x9a, 0x58, 0xb5, 0x12, 0xa1,
    0x06, 0xc7, 0x70, 0x3a, 0xd0, 0x17, 0x42, 0x22,
};

} // namespace aam

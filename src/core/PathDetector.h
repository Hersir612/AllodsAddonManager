// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringList>

#include <optional>



// Locates the Allods Online client and proposes "<gameRoot>/data/Mods/Addons"
// directories. The client is identified by its launcher exe `bin/AOGame.exe`; the
// game lives under a launcher folder (AstrumPlay / VK Play / Game Center) on any
// drive, so we don't hardcode a single path.
//
// Never auto-picks silently — the UI lets the user confirm, override, or point at
// the game folder by hand (resolveAddonsRoot). Cross-platform: Windows scans real
// drives + the registry; Linux scans Wine/Proton/Lutris prefixes. All path-string
// logic compiles on both; only the filesystem/registry probing differs.
namespace aam::PathDetector {

// Addons-root candidates discovered on this machine (validated, de-duplicated).
QStringList detectCandidates();

// --- Pure helpers (no platform code; unit-tested) ------------------------

QString gameExeRelPath();  // "bin/AOGame.exe"
QString addonsRelPath();   // "data/Mods/Addons"

// True if `dir` is an Allods game root (contains bin/AOGame.exe, or already has
// the addons tree for odd installs).
bool looksLikeGameRoot(const QString &dir);

// "<gameRoot>/data/Mods/Addons" (cleaned). Does not check existence.
QString addonsRootFromGameRoot(const QString &gameRoot);

// The addons root of the game install that `dir` is, contains, or sits in
// (its bin/, data/, data/Mods or data/Mods/Addons folder) — nullopt when no
// game is recognisable there. For paths that merely claim to be a game, such
// as a registry entry: those are never taken on trust.
[[nodiscard]] std::optional<QString> findAddonsRoot(const QString &dir);

// Turn a user-picked folder into the addons root. Accepts the game root, a
// launcher folder (…/AstrumPlay), the data/Mods/Addons dir itself, or an
// intermediate (…/data, …/data/Mods). Falls back to the picked path so a
// deliberate manual choice is never discarded. Empty only for empty input.
QString resolveAddonsRoot(const QString &picked);

// Scan the given base dirs for "<base>/<launcher>/<game>" and "<base>/<game>"
// game roots; returns their addons roots. Shared by detectCandidates + tests.
QStringList scanBases(const QStringList &bases);

} // namespace aam::PathDetector



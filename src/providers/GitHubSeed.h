// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QStringView>

#include <array>

namespace aam {

// Verified release packages. Used only until the first successful API lookup.
struct SeedPackage {
    QStringView owner;
    QStringView repo;
    QStringView version;
    QStringView file;
    bool prerelease = false;
};

inline constexpr auto kGitHubSeed = std::to_array<SeedPackage>({
    {.owner = u"Hersir612", .repo = u"ModernBossMod", .version = u"v0.10.0", .file = u"ModernBossMod-0.10.0-utf8.zip", .prerelease = false},
    {.owner = u"Hersir612", .repo = u"ModernDamageMeter", .version = u"v0.17.0", .file = u"ModernDamageMeter-0.17.0-utf8.zip", .prerelease = false},
    {.owner = u"Hersir612", .repo = u"ModernScrollingBattleText", .version = u"v0.7.2", .file = u"ModernScrollingBattleText-0.7.2-utf8.zip", .prerelease = false},
    {.owner = u"Hersir612", .repo = u"ModernUI", .version = u"v3.22.1", .file = u"ModernUI-3.22.1.zip", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"AstralTargeter", .version = u"1.16", .file = u"AstralTargeter.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"BuffEncyclopedia", .version = u"1.9.4", .file = u"BuffEncyclopedia.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"EffectSwitchBG", .version = u"1.13", .file = u"EffectSwitchBG.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"EquipInBagPercents", .version = u"1.13", .file = u"EquipInBagPercents.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"FpsIncrease", .version = u"3.14", .file = u"FpsIncrease.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"InspectEquipRating2", .version = u"1.13", .file = u"InspectEquipRating2.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"InspectEquipRating3", .version = u"1.16", .file = u"InspectEquipRating3.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"MBRStatHelper", .version = u"1.19", .file = u"MBRStatHelper.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"NoPetInTarget2", .version = u"1.2", .file = u"NoPetInTarget2.zip", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"ScoutPoisonHelper", .version = u"1.6", .file = u"ScoutPoisonHelper.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"StatManager", .version = u"3.16", .file = u"StatManager.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"TargetHighlighter", .version = u"1.11", .file = u"TargetHighlighter.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"TargetShipInfo", .version = u"1.12", .file = u"TargetShipInfo.zip", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"Universe", .version = u"3.4.12", .file = u"Universe.pak", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"UniverseHighlighter", .version = u"1.8", .file = u"UniverseHighlighter.zip", .prerelease = false},
    {.owner = u"OLDodin", .repo = u"UniverseMeter", .version = u"3.1", .file = u"UniverseMeter.pak", .prerelease = false},
    {.owner = u"Alfa-ao", .repo = u"AA_AvatarDamageAlert", .version = u"v1.1.2", .file = u"AA_AvatarDamageAlert.zip", .prerelease = false},
    {.owner = u"Alfa-ao", .repo = u"Console", .version = u"v1.0.2", .file = u"Console.zip", .prerelease = false},
    {.owner = u"Alfa-ao", .repo = u"EasyMountFeed", .version = u"v1.0.0", .file = u"EasyMountFeed.zip", .prerelease = false},
    {.owner = u"Alfa-ao", .repo = u"LibreAlchemyV2", .version = u"v2.5.1", .file = u"LibreAlchemyV2.zip", .prerelease = false},
    {.owner = u"sbulatnikov", .repo = u"BestAutoAccept", .version = u"v0.10.16", .file = u"BestAutoAccept.pak", .prerelease = true},
    {.owner = u"sbulatnikov", .repo = u"MyContacts", .version = u"v0.9.12", .file = u"MyContacts.pak", .prerelease = true},
    {.owner = u"sbulatnikov", .repo = u"MyLabs", .version = u"v0.9.11", .file = u"MyLabs.pak", .prerelease = true},
    {.owner = u"sbulatnikov", .repo = u"MyrrhAlert", .version = u"v0.1.6", .file = u"MyrrhAlert.pak", .prerelease = true},
    {.owner = u"sbulatnikov", .repo = u"RaidPartyLeader", .version = u"v0.11.9", .file = u"RaidPartyLeader.pak", .prerelease = true},
    {.owner = u"sbulatnikov", .repo = u"StatsCopy", .version = u"v0.1.7", .file = u"StatsCopy.pak", .prerelease = true},
    {.owner = u"sbulatnikov", .repo = u"TrackLink", .version = u"v0.3.4", .file = u"TrackLink.pak", .prerelease = true},
});

} // namespace aam

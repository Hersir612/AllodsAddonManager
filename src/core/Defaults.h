// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QLatin1StringView>

// Where this build looks when the user has not said otherwise. Stated once: the
// GUI and the command line must not drift apart on them.
namespace aam::Defaults {

// Default host for manual GitLab configuration and the verified mirrors.
inline constexpr QLatin1StringView kGitLabBrowseHost("gitlab.timurlyashev.su");
inline constexpr QLatin1StringView kGitHubAuthors("Hersir612,OLDodin,Alfa-ao,sbulatnikov");

// The manager's own repository: the feed of its self-update.
inline constexpr QLatin1StringView kSelfUpdateRepo("https://gitlab.timurlyashev.su/ltr/allods-addon-manager");

// The host GitHub tokens are stored under.
inline constexpr QLatin1StringView kGitHubHost("github.com");

} // namespace aam::Defaults

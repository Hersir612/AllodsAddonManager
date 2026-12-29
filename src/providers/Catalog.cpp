// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/Catalog.h"

#include "core/AddonMatch.h"
#include "core/Database.h"
#include "core/Defaults.h"
#include "providers/GitHubProvider.h"
#include "providers/GitLabProvider.h"
#include "providers/ProviderRegistry.h"

#include <QCoreApplication>
#include <QStandardPaths>
#include <QSet>

#include <algorithm>
#include <ranges>
#include <utility>

namespace aam {
using namespace Qt::StringLiterals;
namespace {
constexpr QLatin1StringView kAuthors("githubAuthors");
constexpr QLatin1StringView kBranchPicker("gitlabBranchPicker");
constexpr QLatin1StringView kHost("gitlabBrowseHost");
constexpr QLatin1StringView kNamespace("gitlabBrowseNamespace");

[[nodiscard]] Error invalidAuthors()
{
    return Error::parse(QCoreApplication::translate(
        "CatalogSettings", "Invalid GitHub author list. Use up to %1 valid logins.")
        .arg(CatalogSettings::kMaxAuthors));
}

[[nodiscard]] bool validAuthors(const QStringList &authors)
{
    return authors.size() <= CatalogSettings::kMaxAuthors
        && std::ranges::all_of(authors, GitHubProvider::validAuthor);
}

[[nodiscard]] Result<QStringList> parseAuthors(const QString &stored)
{
    constexpr auto kMaxChars = (CatalogSettings::kMaxAuthors * (CatalogSettings::kMaxLogin + 1)) - 1;
    if (stored.isNull())
        return QString(Defaults::kGitHubAuthors).split(u',');
    if (stored.isEmpty())
        return QStringList{};
    if (stored.size() > kMaxChars || stored.count(u',') >= CatalogSettings::kMaxAuthors)
        return std::unexpected(invalidAuthors());
    auto authors = stored.split(u',');
    if (!validAuthors(authors))
        return std::unexpected(invalidAuthors());
    return authors;
}

[[nodiscard]] qsizetype rank(const SourceRef &ref, const QStringList &authors)
{
    if (ref.type == SourceType::GitHub) {
        const auto i = authors.indexOf(ref.owner, 0, Qt::CaseInsensitive);
        if (i >= 0)
            return i;
    }
    if (ref.type == SourceType::GitLab)
        return authors.size();
    if (ref.type == SourceType::Alloder)
        return authors.size() + 1;
    return authors.size() + 2;
}
} // namespace

Result<QStringList> CatalogSettings::loadAuthors(const Database &db)
{
    const auto stored = db.readSettings({kAuthors});
    if (!stored)
        return std::unexpected(stored.error());
    return parseAuthors(stored->value(kAuthors));
}

CatalogSettings CatalogSettings::load(const Database &db)
{
    CatalogSettings config;
    const auto stored = db.setting(kAuthors);
    // Invalid settings disable discovery until the user explicitly repairs them.
    config.authors = parseAuthors(stored).value_or(QStringList{});
    config.branchPicker = db.setting(kBranchPicker) == u"1";
    config.host = db.setting(kHost);
    if (config.host.isEmpty())
        config.host = Defaults::kGitLabBrowseHost;
    config.nameSpace = db.setting(kNamespace);
    // Previous versions wrote their implicit default whenever Settings was accepted.
    if (stored.isNull() && config.host == Defaults::kGitLabBrowseHost && config.nameSpace == u"ltr")
        config.nameSpace.clear();
    return config;
}

Result<SettingsBatch> CatalogSettings::settings(const Database &db, InvalidAuthors policy) const
{
    if (!validAuthors(authors))
        return std::unexpected(invalidAuthors());
    if (policy == InvalidAuthors::Preserve) {
        if (const auto original = loadAuthors(db); !original)
            return std::unexpected(original.error());
    }
    return SettingsBatch{{kAuthors, authors.isEmpty() ? u""_s : authors.join(u',')},
                         {kHost, host}, {kNamespace, nameSpace}, {kBranchPicker, branchPicker ? u"1"_s : u"0"_s},};
}

Result<void> CatalogSettings::save(Database &db, InvalidAuthors policy) const
{
    return settings(db, policy).and_then([&db](const SettingsBatch &values) { return db.setSettings(values); });
}

void CatalogSettings::apply(ProviderRegistry &registry) const
{
    const auto cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    registry.github().configure(authors, cache.isEmpty() ? QString() : cache + u"/github"_s);
    registry.gitlab().setBrowseSource(host.isEmpty() ? QString(Defaults::kGitLabBrowseHost) : host, nameSpace);
}

bool sameCatalogSource(const SourceRef &left, const SourceRef &right)
{
    if (left.type == SourceType::GitHub && right.type == SourceType::GitHub)
        return left.owner.compare(right.owner, Qt::CaseInsensitive) == 0
            && left.repo.compare(right.repo, Qt::CaseInsensitive) == 0;
    return left == right;
}

std::vector<CatalogGroup> groupOffers(const Offers &offers, const QStringList &authors)
{
    QSet<QString> technical;
    for (const auto &info : offers)
        if (info.sourceRef.type != SourceType::Alloder)
            technical.insert(AddonMatch::normalizeName(info.name));

    QHash<QString, size_t> indices;
    std::vector<CatalogGroup> groups;
    for (const auto &info : offers) {
        auto key = AddonMatch::normalizeName(info.name);
        if (key.isEmpty())
            key = info.name.trimmed().toLower();
        if (info.sourceRef.type == SourceType::Alloder && !technical.contains(key)) {
            const auto stem = AddonMatch::normalizeName(AddonMatch::pakStem(info.fileName));
            if (stem.size() >= 3 && technical.contains(stem))
                key = stem;
        }
        if (!indices.contains(key)) {
            indices.insert(key, groups.size());
            groups.push_back({.name = info.name.trimmed(), .sources = {}});
        }
        auto &group = groups.at(indices.value(key)).sources;
        if (std::ranges::none_of(group, [&](const AddonInfo &existing) {
                return sameCatalogSource(existing.sourceRef, info.sourceRef);
            }))
            group.push_back(info);
    }
    for (auto &group : groups)
        std::ranges::stable_sort(group.sources, {}, [&](const auto &a) { return rank(a.sourceRef, authors); });
    return groups;
}

QStringList warningMessages(const QList<Error> &warnings)
{
    QStringList messages;
    for (const auto &warning : warnings)
        messages << warning.message;
    messages.removeDuplicates();
    return messages;
}

QCoro::Task<CatalogResult> browse(ProviderRegistry *registry, QString query, std::stop_token token,
                                  CatalogPreview preview)
{
    query = query.trimmed();
    auto &gh = registry->github();
    CatalogResult result;
    auto alloder = registry->forType(SourceType::Alloder)->search(query, token);
    auto gitlab = registry->gitlab().searchCatalog(query, token);
    std::optional<QCoro::Task<CatalogResult>> global;
    if (!query.isEmpty())
        global.emplace(gh.searchCatalog(query + u" allods"_s, token));
    auto refresh = gh.refresh(token);

    const auto collect = [&](const Result<Offers> &found) {
        if (found)
            result.offers.insert(result.offers.end(), found->begin(), found->end());
        else if (!token.stop_requested())
            result.warnings << found.error();
    };
    collect(co_await alloder);
    auto projects = co_await gitlab;
    result.offers.append_range(projects.offers | std::views::as_rvalue);
    result.warnings.append(std::move(projects.warnings));
    if (preview && !token.stop_requested() && (!refresh.isReady() || (global && !global->isReady()))) {
        auto partial = result.offers;
        const auto snapshot = gh.catalog(query);
        partial.insert(partial.end(), snapshot.begin(), snapshot.end());
        preview(partial);
    }
    result.warnings.append(co_await refresh);
    if (!token.stop_requested()) {
        auto selected = gh.catalog(query);
        result.offers.insert(result.offers.end(), selected.begin(), selected.end());
    }
    if (global) {
        const auto found = co_await *global;
        result.offers.insert(result.offers.end(), found.offers.begin(), found.offers.end());
        result.warnings.append(found.warnings);
    }
    co_return result;
}

} // namespace aam

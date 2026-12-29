// SPDX-License-Identifier: GPL-3.0-or-later
#include "providers/ProviderRegistry.h"

#include "providers/AlloderProvider.h"
#include "providers/GitHubProvider.h"
#include "providers/GitLabProvider.h"

namespace aam {

ProviderRegistry::ProviderRegistry(IHttpClient &http, TokenStore &tokens)
{
    // Order matters: GitHub claims "owner/repo" shorthand; GitLab needs an
    // explicit URL or "gitlab:" prefix; alloder claims anything mentioning
    // "alloder".
    auto github = std::make_unique<GitHubProvider>(http, tokens);
    m_github = github.get();
    m_providers.push_back(std::move(github));
    auto gitlab = std::make_unique<GitLabProvider>(http, tokens);
    m_gitlab = gitlab.get();
    m_providers.push_back(std::move(gitlab));
    auto alloder = std::make_unique<AlloderProvider>(http);
    m_alloder = alloder.get();
    m_providers.push_back(std::move(alloder));
}

ISourceProvider *ProviderRegistry::resolve(const QString &input) const
{
    for (const auto &p : m_providers)
        if (p->canHandle(input))
            return p.get();
    return nullptr;
}

ISourceProvider *ProviderRegistry::forType(SourceType t) const
{
    for (const auto &p : m_providers)
        if (p->type() == t)
            return p.get();
    return nullptr;
}

} // namespace aam

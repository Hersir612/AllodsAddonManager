// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Types.h"
#include "core/ISourceProvider.h"

#include <memory>
#include <vector>

namespace aam {

class AlloderProvider;
class GitHubProvider;
class GitLabProvider;
class IHttpClient;
class TokenStore;

// Owns the set of source providers and routes user input to the right one.
class ProviderRegistry {
public:
    ProviderRegistry(IHttpClient &http, TokenStore &tokens);

    // First provider whose canHandle() accepts `input` (order = priority).
    [[nodiscard]] ISourceProvider *resolve(const QString &input) const;
    [[nodiscard]] ISourceProvider *forType(SourceType t) const;
    [[nodiscard]] AlloderProvider &alloder() noexcept { return *m_alloder; }
    [[nodiscard]] GitHubProvider &github() noexcept { return *m_github; }
    [[nodiscard]] GitLabProvider &gitlab() noexcept { return *m_gitlab; }

    [[nodiscard]] const std::vector<std::unique_ptr<ISourceProvider>> &providers() const { return m_providers; }

private:
    std::vector<std::unique_ptr<ISourceProvider>> m_providers;
    AlloderProvider *m_alloder = nullptr;
    GitHubProvider *m_github = nullptr;
    GitLabProvider *m_gitlab = nullptr; // owned by m_providers; set in the constructor
};

} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ISourceProvider.h"

#include <vector>

namespace aam {

class TokenStore;

// Resolves addons from alloder.ru via its Strapi REST API at
// gateway.alloder.ru (no auth). The full catalog (~53 addons) is fetched once
// per session and cached; search filters it client-side because the API's
// server-side title filter doesn't work. Accepts alloder.ru URLs and the
// compact "alloder:<id>" form.
class AlloderProvider : public ISourceProvider {
public:
    explicit AlloderProvider(IHttpClient &http) : m_http(http) {}

    [[nodiscard]] SourceType type() const override { return SourceType::Alloder; }
    [[nodiscard]] bool canHandle(const QString &input) const override;
    [[nodiscard]] Result<SourceRef> parseRef(const QString &input) const override;
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchLatest(SourceRef ref, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<std::vector<AddonInfo>>> search(QString query, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<CatalogDetails>> fetchDetails(SourceRef ref, std::stop_token token = {}) override;
    [[nodiscard]] HttpRequest buildDownload(const SourceRef &ref, const AssetInfo &asset) const override;

private:
    [[nodiscard]] QCoro::Task<Result<void>> ensureCatalog(std::stop_token token);

    IHttpClient &m_http;
    std::vector<AddonInfo> m_catalog;
    bool m_loaded = false;
};

} // namespace aam

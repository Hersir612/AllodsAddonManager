// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ISourceProvider.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace aam {

struct AlloderVersion {
    QString version;
    QString revision;
};

using AlloderVersions = QMap<QString, AlloderVersion>;

// Only the AAM service resolves a file identity to an upstream URL.
class AlloderProvider : public ISourceProvider {
public:
    explicit AlloderProvider(IHttpClient &http) : m_http(http) {}

    [[nodiscard]] static bool validId(const QString &id);
    [[nodiscard]] SourceType type() const override { return SourceType::Alloder; }
    [[nodiscard]] bool canHandle(const QString &input) const override;
    [[nodiscard]] Result<SourceRef> parseRef(const QString &input) const override;
    [[nodiscard]] QCoro::Task<Result<ReleaseInfo>> fetchLatest(SourceRef ref, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<std::vector<AddonInfo>>> search(QString query, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<CatalogDetails>> fetchDetails(SourceRef ref, std::stop_token token = {}) override;
    [[nodiscard]] QCoro::Task<Result<AlloderVersions>> versions(QStringList ids, std::stop_token token = {});
    [[nodiscard]] HttpRequest buildDownload(const SourceRef &ref, const AssetInfo &asset) const override;

private:
    [[nodiscard]] QCoro::Task<Result<void>> ensureCatalog(std::stop_token token);

    void reconcileCatalog(const QStringList &ids, const AlloderVersions &observed);

    IHttpClient &m_http;
    std::uint64_t m_catalogGeneration = 0;
    std::vector<AddonInfo> m_catalog;
    std::optional<std::chrono::steady_clock::time_point> m_loaded;
};

} // namespace aam

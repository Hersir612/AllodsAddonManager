// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Http.h"
#include "core/Types.h"

#include <QCoro/QCoroTask>

#include <expected>
#include <vector>

namespace aam {

// Strategy interface: one implementation per addon source. Pure/parsing methods
// return std::expected; network methods return a QCoro::Task of std::expected so
// callers co_await them. Concrete providers are constructed with an IHttpClient
// (the test seam) and a TokenStore.
class ISourceProvider {
public:
    ISourceProvider() = default;
    virtual ~ISourceProvider() = default;
    // Polymorphic base: suppress copy/move to prevent slicing (C.67).
    ISourceProvider(const ISourceProvider &) = delete("a provider is used through its interface");
    ISourceProvider &operator=(const ISourceProvider &) = delete("a provider is used through its interface");
    ISourceProvider(ISourceProvider &&) = delete("a provider is used through its interface");
    ISourceProvider &operator=(ISourceProvider &&) = delete("a provider is used through its interface");

    [[nodiscard]] virtual SourceType type() const = 0;

    // Cheap URL/host sniff used by the registry to route user input.
    [[nodiscard]] virtual bool canHandle(const QString &input) const = 0;

    // Pure: turn user input (URL / shorthand) into a SourceRef.
    [[nodiscard]] virtual Result<SourceRef> parseRef(const QString &input) const = 0;

    // Network: resolve the latest release for a known ref.
    [[nodiscard]] virtual QCoro::Task<Result<ReleaseInfo>> fetchLatest(SourceRef ref, std::stop_token token = {}) = 0;

    // Network: catalog search (may return an empty list where unsupported).
    [[nodiscard]] virtual QCoro::Task<Result<std::vector<AddonInfo>>>
    search(QString query, std::stop_token token = {}) = 0;

    // Network: on-demand extra catalog data (screenshots, version history) for a
    // selected addon. Default: none — only sources that expose it override this.
    [[nodiscard]] virtual QCoro::Task<Result<CatalogDetails>> fetchDetails(SourceRef /*ref*/, std::stop_token token = {})
    {
        if (token.stop_requested())
            co_return std::unexpected(Error::cancelled());
        co_return CatalogDetails{};
    }

    // Pure: build the authorized download request for an asset.
    [[nodiscard]] virtual HttpRequest buildDownload(const SourceRef &ref,
                                                    const AssetInfo &asset) const = 0;
};

} // namespace aam

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Database.h"
#include "core/Types.h"

#include <QCoro/QCoroTask>
#include <functional>
#include <stop_token>
#include <vector>

namespace aam {
class ProviderRegistry;

struct CatalogSettings {
    // At most 100 independent discovery jobs per scan. GitHub logins are at
    // most 39 ASCII characters, so their CSV representation fits in 3999.
    static constexpr int kMaxAuthors = 100;
    static constexpr int kMaxLogin = 39;
    enum class InvalidAuthors { Preserve, Replace };

    QStringList authors;
    QString host;
    QString nameSpace;
    bool branchPicker = false;

    [[nodiscard]] static Result<QStringList> loadAuthors(const Database &db);
    [[nodiscard]] static CatalogSettings load(const Database &db);
    [[nodiscard]] Result<SettingsBatch> settings(const Database &db, InvalidAuthors policy) const;
    [[nodiscard]] Result<void> save(Database &db, InvalidAuthors policy = InvalidAuthors::Preserve) const;
    void apply(ProviderRegistry &registry) const;
};

using Offers = std::vector<AddonInfo>;
struct CatalogResult {
    Offers offers;
    QList<Error> warnings;
};

struct CatalogGroup {
    QString name;
    Offers sources;
};

// GitHub repository names are case-insensitive. Archive preferences
// don't change the release a repository offers.
[[nodiscard]] bool sameCatalogSource(const SourceRef &left, const SourceRef &right);

// Each group is one addon, in download preference order.
[[nodiscard]] std::vector<CatalogGroup> groupOffers(const Offers &offers, const QStringList &authors);
[[nodiscard]] QStringList warningMessages(const QList<Error> &warnings);
using CatalogPreview = std::move_only_function<void(const Offers &)>;
[[nodiscard]] QCoro::Task<CatalogResult> browse(ProviderRegistry *registry, QString query, std::stop_token token,
                                               CatalogPreview preview = {});
} // namespace aam

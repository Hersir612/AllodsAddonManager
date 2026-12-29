// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Http.h"

#include <functional>

namespace aam {
class Database;

struct AlloderTerms {
    QString text;
    QString edition;
    QString digest;
    [[nodiscard]] static QUrl source();
    [[nodiscard]] static Result<AlloderTerms> parse(const QByteArray &html);
    [[nodiscard]] static QCoro::Task<Result<AlloderTerms>> fetch(IHttpClient *http, std::stop_token token = { });
    [[nodiscard]] Result<bool> accepted(const Database &db) const;
    [[nodiscard]] Result<void> accept(Database &db) const;
    [[nodiscard]] static Result<void> revoke(Database &db);
};

// The database belongs to the caller and must outlive the installation, as
// for Installer. Only the identity of the reviewed document needs to be kept.
class AlloderApproval
{
public:
    [[nodiscard]] static Result<AlloderApproval> check(const Database &db, const AlloderTerms &terms);
    [[nodiscard]] Result<void> verify() const;

private:
    AlloderApproval(const Database &db, const AlloderTerms &terms)
        : m_db(db), m_digest(terms.digest), m_edition(terms.edition)
    {
    }

    std::reference_wrapper<const Database> m_db;
    QString m_digest;
    QString m_edition;
};
} // namespace aam

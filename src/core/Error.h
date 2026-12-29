// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QList>
#include <QString>
#include <QStringList>

#include <expected>
#include <optional>
#include <utility>

namespace aam {

// Errors are values, not exceptions — fallible functions return Result<T>.
// `kind` lets a caller react (prompt for a token on Auth, back off on
// RateLimited) without string-matching messages; the message is for people.
struct Error {
    struct SavedOriginal {
        QString target;
        QString savedAt;
    };

    struct FileRecovery {
        QList<SavedOriginal> originals;
        QStringList replacements;
    };

    enum class Kind {
        Network,     // no HTTP response at all: DNS, TLS, connection, refused redirect
        Http,        // an HTTP status that is not a success and has no kind of its own
        Parse,       // input that is not what it should be (archive, JSON, package, path)
        NotFound,
        Auth,        // credentials missing or rejected — the user can fix this
        RateLimited,
        Io,          // the local file system
        BackupLocation, // the ZIP would be inside a selected backup or restore folder
        RecoveryRequired, // one or more paths need manual filesystem recovery
        Cancelled,
        Integrity,   // a signature or checksum did not verify — nobody is asked for a token
        Unknown,
    };

    Kind kind = Kind::Unknown;
    std::optional<int> httpStatus; // set only when an HTTP response produced the error
    QString message;
    std::optional<FileRecovery> fileRecovery;
    std::optional<qint64> retryAt; // earliest retry in Unix seconds, when known

    [[nodiscard]] static Error network(QString m) { return of(Kind::Network, std::move(m)); }
    [[nodiscard]] static Error http(int status, QString m) { return of(Kind::Http, std::move(m), status); }
    [[nodiscard]] static Error parse(QString m) { return of(Kind::Parse, std::move(m)); }
    [[nodiscard]] static Error notFound(QString m) { return of(Kind::NotFound, std::move(m)); }
    [[nodiscard]] static Error auth(QString m) { return of(Kind::Auth, std::move(m)); }
    [[nodiscard]] static Error rateLimited(QString m) { return of(Kind::RateLimited, std::move(m)); }
    [[nodiscard]] static Error io(QString m) { return of(Kind::Io, std::move(m)); }
    [[nodiscard]] static Error cancelled(QString m = {}) { return of(Kind::Cancelled, std::move(m)); }
    [[nodiscard]] static Error integrity(QString m) { return of(Kind::Integrity, std::move(m)); }

    // The same error, recording the HTTP status of the response that caused it.
    [[nodiscard]] Error withStatus(int status) &&
    {
        httpStatus = status;
        return std::move(*this);
    }

private:
    [[nodiscard]] static Error of(Kind kind, QString message, std::optional<int> status = std::nullopt)
    {
        Error e;
        e.kind = kind;
        e.httpStatus = status;
        e.message = std::move(message);
        return e;
    }
};

// What every fallible function returns.
template <class T>
using Result = std::expected<T, Error>;

} // namespace aam

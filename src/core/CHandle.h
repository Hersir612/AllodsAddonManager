// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <concepts>
#include <memory>

namespace aam {

// `Free` can release a `T *` — the constraint that ties a C handle type to its
// own free function, so pairing archive_read_free with an archive_entry (or
// EVP_PKEY_free with a BIO) does not compile.
template <auto Free, class T>
concept FreesHandle = std::invocable<decltype(Free), T *>;

// Stateless deleter around a C free function. Being a type rather than a
// function pointer it adds no storage: sizeof(CHandle<T, f>) == sizeof(T *).
template <auto Free>
struct CDeleter {
    template <class T>
        requires FreesHandle<Free, T>
    static void operator()(T *handle) noexcept
    {
        Free(handle);
    }
};

// Owning handle to a C library object (libarchive, OpenSSL, …) (R.1).
template <class T, auto Free>
    requires FreesHandle<Free, T>
using CHandle = std::unique_ptr<T, CDeleter<Free>>;

} // namespace aam

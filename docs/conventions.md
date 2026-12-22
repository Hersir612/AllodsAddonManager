# Code conventions

The code follows the [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/) and is
written as C++26 (GCC 16 and clang 23; the shipping Windows build is mingw-w64 GCC 16). Where a
rule here conflicts with what the surrounding code happens to do, the rule wins and the
surrounding code is brought in line. A deliberate deviation is recorded in
[guideline-exceptions.md](guideline-exceptions.md) — never left silent.

## Toolchain baseline

- Qt **6.12** or newer, public modules only (no `*Private`).
- Every feature must compile on all three compilers. That rules out contracts and reflection for
  now (clang 23 parses neither). Saturating arithmetic is spelled `std::saturating_add/sub/mul`
  and `std::saturating_cast`.

## Errors are values

- Fallible functions return `aam::Result<T>` (`std::expected<T, Error>`). No exceptions, no
  `bool` + out-parameter, no sentinel values (`-1`, empty string, `status == 0`).
- "May be absent" is `std::optional<T>`; a flag next to the data (`bool valid`) is not.
- `Error::Kind` is what callers branch on; the message is for people. Do not string-match messages.
- Everything fallible or pure is `[[nodiscard]]`.

## Untrusted input

Everything read from a file, an archive, the network, the registry or `QSettings` is untrusted,
including files this program wrote earlier.

- Validate **once, at the boundary**, and carry the result in a type that cannot hold an invalid
  value (`FolderName`, `SourceRef`). Code past the boundary never re-validates and never
  concatenates raw input into a path, a URL or a command line.
- Bound every number **before** arithmetic. Use `std::saturating_*` and `std::clamp`; narrowing
  goes through `std::saturating_cast`. A limit is a named constant with a comment saying why the
  worst case fits.
- Bound every size and count that drives an allocation or a loop (entry size, entry count, page
  count, response body).
- Check the result of every write, flush and read. A file that replaces another is written with
  `QSaveFile`; a secret gets its permissions before its contents.
- Credentials go only to the host they were stored for, and only over `https`. They are set with
  `HttpRequest::setCredential`, never `setHeader`: the client drops credentials when a redirect
  leaves the origin, while ordinary headers follow it. (The one `http` exception is a WebDAV
  endpoint the user typed with `http://` themselves.)

## Types over flags

- A `bool` parameter that reads as a bare literal at the call site is an `enum class`, carried
  end to end rather than converted at a boundary. Boolean members and `setX(bool)` are fine.
- More than three adjacent parameters of one type become a named struct.
- A string must not encode a state the code branches on.
- Enums are `enum class`; `std::to_underlying` where an integer is really needed.
- An invariant between members makes the type a class with private data, not an open struct.
  Containers that must stay the same length are one container.
- No dead members or parameters.

## Addon identity and file replacement

- A manifest name can occur in multiple folders. Refuse ambiguous row actions, even when a view filter
  shows only one match. A full backup uses the actual folder names.
- A selective restore must stage exactly the requested file and settings folders before the first
  swap. The CLI names-only operation selects available components. An explicit empty GUI selection
  cannot mean a full restore.
- Finish the ZIP writer and check its result before committing the destination file. Cancellation
  and write failures must preserve any previous archive at that path.

## Ownership

- C handles (libarchive, OpenSSL, Win32) live in `std::unique_ptr` with a `CDeleter` from
  `core/CHandle.h`; no manual `*_free` on return paths.
- `QObject`s are owned by the Qt parent tree. Other objects are values or `std::unique_ptr`
  unless independent lifetimes require shared ownership as documented in the
  [exceptions registry](guideline-exceptions.md#deliberate-code-level-deviations).
- A member that refers to another member is declared after it.

## Coroutines

- Coroutine parameters are taken **by value**. A coroutine never reads mutable members after a
  `co_await` to decide where to send a request or a credential; it copies them first.
- After each `co_await` in a `QObject` member coroutine whose owner can die mid-flight, check a
  `QPointer` to `this` before touching members.
- Cancellation is a `std::stop_token`, also into worker threads. A `QFuture` that is awaited is
  never cancelled; the worker always produces a result.
- Fire-and-forget is `QCoro::connect(task, this, [] {})`.

## Callbacks

- Invoked only during the call: `std::function_ref`. When the callback may be absent (a defaulted
  progress callback), `const std::function<…> &`, which can be empty.
- Stored: `std::move_only_function` (or `std::copyable_function` when it must be copied).

## Templates

Every template parameter is constrained by a concept that actually rejects wrong arguments.

## Style

- `namespace aam`; PascalCase types, camelCase functions, `m_` members, `k` constants.
- SPDX line, `#pragma once`; includes ordered own header, project, Qt, C libraries, std. Include
  what you use.
- `QStringLiteral` / `QLatin1StringView` for literals; user-visible text goes through `tr()` in
  the UI layer only — the core returns enums and data, not English sentences.
- Free functions in a namespace rather than a class of static members.
- Tests take paths from `QTemporaryDir` or arguments; never an absolute or source-tree path.

## Gates

Before every commit: GCC and clang builds with warnings as errors, `ctest`, and clang-tidy with
zero diagnostics over `src/` and `tests/`. A green gate is not a review: each milestone also gets
a read of its whole diff against this file.

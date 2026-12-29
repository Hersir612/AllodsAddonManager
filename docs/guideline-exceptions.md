# Guideline exceptions

Every disabled analyser check and every `NOLINT` in the tree maps to an entry here. An entry says
what is exempt, why, and what would let it be removed. Adding a suppression without an entry is a
review failure. See [conventions.md](conventions.md) for the rules these deviate from.

clang-tidy runs with the families `bugprone`, `cert`, `clang-analyzer`, `concurrency`,
`cppcoreguidelines`, `misc`, `modernize`, `performance`, `portability` and `readability` fully on
(`.clang-tidy`), warnings as errors, over `src/` and `tests/` — as built on Linux. The Windows-only
code (`src/updater/updater_win.cpp` and the `Q_OS_WIN` branches) is compiled by the mingw-w64 build
under the same warning set, but is not seen by clang-tidy.

## Disabled clang-tidy checks

| ID | Check | Why it is off | Remove when |
|---|---|---|---|
| E1 | `cppcoreguidelines-avoid-magic-numbers`, `readability-magic-numbers` | UI pixel sizes and colours; naming each is noise. Numbers with meaning (limits, timeouts, exit codes) are named constants by convention. | — |
| E2 | `cppcoreguidelines-owning-memory` | Qt owns `QObject`s through the parent tree (`new W(parent)`); `gsl::owner` does not model it. | — |
| E3 | `cppcoreguidelines-avoid-const-or-ref-data-members` | Coordinators receive injected services as reference members; they are non-copyable `QObject`s. | — |
| E4 | `cppcoreguidelines-pro-bounds-array-to-pointer-decay`, `-pointer-arithmetic`, `-constant-array-index` | libarchive / OpenSSL / Win32 byte buffers. | The C boundaries are fully wrapped in spans. |
| E5 | `cppcoreguidelines-pro-type-reinterpret-cast` | Raw byte views for OpenSSL and `QByteArray` (`char` ↔ `unsigned char`). | — |
| E6 | `cppcoreguidelines-pro-type-vararg` | Qt logging macros. | — |
| E7 | `cppcoreguidelines-prefer-member-initializer` | Widget construction is ordered inside constructors and depends on earlier setup. | — |
| E8 | `performance-enum-size` | Asks for `std::uint8_t` under every small enum. No enum here is stored in bulk, and `int` keeps `Q_ENUM`, `QVariant` and stream output plain. | — |
| E14 | `readability-redundant-access-specifiers` | Qt's `public slots:` / `private slots:` / `signals:` are access specifiers to the compiler, so after `public:` the check calls them redundant — and its fix-it deletes them. That is not cosmetic: the functions stop being slots, and a QtTest class runs no tests while still reporting success. It happened here once, in five test suites. | The check understands Qt's section macros. |
| E9 | `modernize-use-trailing-return-type` | Style choice: the code uses leading return types throughout. | — |
| E10 | `readability-identifier-length` | Short names for short scopes (`r`, `it`, `e`) are the house style. | — |
| E11 | `readability-braces-around-statements` | Style choice: single statements are not braced. | — |
| E12 | `portability-avoid-pragma-once` | Every supported compiler has `#pragma once`; the project uses it everywhere. | — |
| E13 | `misc-include-cleaner` | Qt's forwarding headers (`<QString>` → `qstring.h`) make it report nearly every Qt include. "Include what you use" is enforced for Qt by `QT_LEAN_HEADERS` in strict mode instead. | The check learns Qt's header layout. |

## Disabled for `tests/` only (`tests/.clang-tidy`)

| ID | Check | Why it is off there |
|---|---|---|
| T1 | `readability-convert-member-functions-to-static` | QtTest runs the private slots of a test object; a test function that happens not to touch `this` still has to be one. |
| T2 | `bugprone-unchecked-optional-access` | `QVERIFY(x.has_value())` returns from the test on failure, which the check cannot see through the macro. |
| T3 | `cppcoreguidelines-pro-bounds-avoid-unchecked-container-access` | Tests index fixtures they built a line earlier, after a `QCOMPARE` of the size. |
| T4 | `readability-function-cognitive-complexity` | Every `QCOMPARE`/`QVERIFY` expands to a branch; a linear test scores as deeply nested. |
| T5 | `misc-const-correctness` | `QFETCH(T, name)` declares the variable itself and it cannot be made `const`. |
| T6 | `misc-use-internal-linkage` | One test class per executable, named by `QTEST_MAIN`; its linkage is irrelevant. |

## cppcheck suppressions (`cppcheck-suppressions.txt`)

| ID | Suppression | Why |
|---|---|---|
| C1 | `*:*_deps/*` | Vendored QCoro; not our code. |
| C2 | `missingReturn:*src/ui/InstallCoordinator.cpp` | cppcheck does not model coroutines: a `QCoro::Task<void>` that ends in an implicit `co_return` reads to it as a function missing a return. The suppression is per file because cppcheck cannot be told which functions are coroutines. |
| C3 | `missingIncludeSystem` | System headers cppcheck is not given. |

## Deliberate code-level deviations

| ID | Where | What | Why |
|---|---|---|---|
| X2 | `core/Database` | Two-phase: constructed, then `open()` | It is a member of objects built before the data directory is known, and a constructor cannot report failure without exceptions. Until `open()` succeeds reads return nothing and writes return an error. |
| X3 | `src/ui/AddonTableModel.h` `Roles` (`NOLINT(cppcoreguidelines-use-enum-class)`) | plain `enum`, not `enum class` | The values extend `Qt::ItemDataRole` (`Qt::UserRole + n`), share one `switch (role)` with it and are passed to `QModelIndex::data(int)`. A scoped enum would be converted at every one of ~60 uses and add nothing. |
| X1 | `src/ui/AddonDelegate.cpp` (`NOLINT(cppcoreguidelines-pro-type-const-cast)`) | `const_cast<QWidget *>(option.widget)` | `QStyleOptionViewItem::widget` is `const`; `QMenu` needs a non-const parent. Qt API shape. |
| X5 | `src/application/BackupService` (`Archive::scratch`, filled by `downloadPreview`) | `std::shared_ptr<QTemporaryDir>` for a downloaded preview | The preview and the background restore worker can finish in either order. The worker keeps the directory alive until it has finished reading the ZIP. Releasing the preview only drops the coordinator’s reference. |
| X6 | Server request and DNS state in `Gateway::Flight` and `UpstreamResolver::Pending` | `std::shared_ptr` ownership of each asynchronous result | The last waiting coroutine can resume after the request leaves the in-flight map. The system DNS callback can finish after every caller has timed out. The resolver keeps only a weak reference to the pending lookup. |
| X7 | `Gateway::fill`, `ArchiveCache::find` and `Reply::archive` | Shared ownership of the reservation backing store and read leases | Asio can release a suspended reservation after the gateway is gone. Readers of a published path keep one shared lease until all HTTP writes are finished, so eviction cannot hide their disk usage. The cache keeps only weak references to those leases. |
| X8 | Linux service in `src/server/` | The server uses `std::expected` with local error types for cache publication and DNS, and maps transport errors to HTTP replies. | The client error type depends on Qt. The standalone service uses Boost.Asio and libarchive. Exceptions from third-party asynchronous operations are handled at the service boundary. |

## Check options

| Option | Value | Why |
|---|---|---|
| `bugprone-easily-swappable-parameters.MinimumLength` | 3 | Two adjacent parameters of one type are ordinary (`key, value`; `from, to`); the conventions ask for a named struct from three on, and that is what the check enforces. |
| `readability-implicit-bool-conversion.AllowPointerConditions` | true | `if (pointer)` is idiomatic and used throughout. |
| `misc-non-private-member-variables-in-classes.IgnoreClassesWithAllMemberVariablesBeingPublic` | true | Plain data structs are structs; the check then covers classes that mix public data with invariants. |

cmake_minimum_required(VERSION 3.28...4.4)

# The C++ standard must be set BEFORE find_package(Qt6) so that AUTOMOC's
# generated translation units (mocs_compilation.cpp) are also compiled as C++26.
# A standard mismatch between our TUs and the moc TUs is a classic ODR/ABI trap.
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

project(allods-addon-manager VERSION 0.11.0 LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Nothing here is a C++ module. Without this CMake scans every non-Qt target for
# module dependencies (extra compiler flags and a pass per file) for no benefit.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# --- Release optimization: -O3, LTO, optional PGO -----------------------------
# Release builds get -O3 + link-time optimization. PGO is opt-in (AAM_PGO) and
# GCC-only (the shipping build is the mingw-w64 cross-build); its profile is
# collected by running the INSTRUMENTED build on Windows — the actual target —
# then fed back into the optimized rebuild. See the "Optimized / PGO builds"
# section in README.md.
set(AAM_PGO "off" CACHE STRING "Profile-guided optimization: off | generate | use")
set_property(CACHE AAM_PGO PROPERTY STRINGS off generate use)

# Guarantee -O3 in Release (GCC/Clang default is already -O3, but be explicit
# so it can't silently drop to -O2 under a different toolchain default).
string(REPLACE "-O2" "-O3" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
if(NOT CMAKE_CXX_FLAGS_RELEASE MATCHES "-O3")
    string(APPEND CMAKE_CXX_FLAGS_RELEASE " -O3")
endif()

# --- Sanitizers (clang or GCC), e.g. -DAAM_SANITIZE=address,undefined ---------
# Applied to everything built here, QCoro included: a sanitizer has to see both
# sides of every call to be right about lifetimes.
set(AAM_SANITIZE "" CACHE STRING "Sanitizers to build with (comma-separated), empty for none")
if(AAM_SANITIZE)
    add_compile_options(-fsanitize=${AAM_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${AAM_SANITIZE})
    message(STATUS "Sanitizers: ${AAM_SANITIZE}")
endif()

# --- Warnings: one set for every target of ours ------------------------------
# Libraries, the executable, the tests and the Windows helper all link this.
# CI builds with CMAKE_COMPILE_WARNING_AS_ERROR=ON; locally a warning is a
# warning so that work in progress still builds.
add_library(aam_warnings INTERFACE)
target_compile_options(aam_warnings INTERFACE
    -Wall -Wextra -Wpedantic
    -Wshadow -Wconversion -Wsign-conversion
    -Wold-style-cast -Wnon-virtual-dtor -Woverloaded-virtual
    -Wnull-dereference -Wformat=2 -Wimplicit-fallthrough
    $<$<CXX_COMPILER_ID:GNU>:-Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wuseless-cast>
    $<$<CXX_COMPILER_ID:Clang>:-Wthread-safety -Wdangling -Wunused-lambda-capture
                               -Wshadow-all -Wextra-semi -Wunreachable-code -Wcomma>
)

# Link-time optimization, scoped to optimized configs (keeps Debug builds fast).
include(CheckIPOSupported)
check_ipo_supported(RESULT AAM_IPO_OK OUTPUT AAM_IPO_MSG LANGUAGES CXX)
if(AAM_IPO_OK)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
    message(STATUS "LTO enabled for Release/RelWithDebInfo")
else()
    message(STATUS "LTO/IPO unsupported, skipping: ${AAM_IPO_MSG}")
endif()

# PGO (GCC/mingw). 'generate' instruments; run the .exe on Windows to emit .gcda
# (relocate them with GCOV_PREFIX — see README), then rebuild with 'use'. A 'use'
# build with missing profiles degrades to a normal build, so it always succeeds.
if(NOT AAM_PGO STREQUAL "off" AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "AAM_PGO uses GCC's profile flags; configure with GCC or leave it off")
endif()
if(NOT AAM_PGO STREQUAL "off")
    if(AAM_PGO STREQUAL "generate")
        # Applied to OUR targets only (see the AAM_PGO_COMPILE block after the
        # executable is defined) so QCoro / tests / the win32 helper stay
        # un-instrumented. LTO is disabled for this throwaway instrumented build —
        # LTO + -fprofile-generate trips a mingw gcov-runtime link bug.
        set(AAM_PGO_COMPILE -fprofile-generate -fprofile-update=atomic)
        set(AAM_PGO_LINK -fprofile-generate)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO OFF)
        message(STATUS "PGO: instrumenting our targets (LTO off) — run on Windows, collect .gcda, then -DAAM_PGO=use")
    elseif(AAM_PGO STREQUAL "use")
        set(AAM_PGO_COMPILE -fprofile-use -fprofile-correction -fprofile-partial-training
                            -Wno-missing-profile)
        set(AAM_PGO_LINK -fprofile-use)
        message(STATUS "PGO: using collected profiles (missing profiles fall back to a normal build)")
    else()
        message(FATAL_ERROR "AAM_PGO must be off | generate | use (got '${AAM_PGO}')")
    endif()
endif()

option(AAM_BUILD_SERVER "Build the Alloder metadata service" OFF)
option(AAM_BUILD_CLIENT "Build the desktop manager and CLI" ON)
option(AAM_BUILD_TESTS "Build the test suite" ON)
option(AAM_HEADLESS_TESTS_ONLY "Build only the libraries and tests that do not use Qt Widgets" OFF)
if(AAM_BUILD_TESTS)
    enable_testing()
endif()
if(AAM_BUILD_TESTS AND (AAM_BUILD_SERVER OR (AAM_BUILD_CLIENT AND NOT AAM_HEADLESS_TESTS_ONLY)))
    # Build the same test framework for native, cross and server-only targets.
    include(FetchContent)
    FetchContent_Declare(Catch2
        URL https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.16.1
        URL_HASH SHA256=d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d
        SYSTEM
        EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(Catch2)
endif()
if(AAM_BUILD_SERVER)
    find_package(LibArchive REQUIRED)
    find_package(Boost 1.86 CONFIG REQUIRED COMPONENTS json)
    find_package(OpenSSL REQUIRED)
    find_package(Threads REQUIRED)
    add_library(aam_gateway STATIC src/server/Gateway.cpp src/server/ArchiveCache.cpp src/server/Upstream.cpp)
    target_include_directories(aam_gateway PUBLIC src)
    target_link_libraries(aam_gateway PUBLIC Boost::json Threads::Threads OpenSSL::SSL OpenSSL::Crypto LibArchive::LibArchive PRIVATE aam_warnings)
    add_executable(aam-server src/server/Server.cpp)
    target_link_libraries(aam-server PRIVATE aam_gateway aam_warnings)
    if(AAM_BUILD_TESTS)
        add_executable(tst_server tests/server/Gateway.cpp tests/server/Upstream.cpp tests/server/Downloads.cpp)
        target_link_libraries(tst_server PRIVATE aam_gateway aam_warnings Catch2::Catch2WithMain)
        add_test(NAME tst_server COMMAND tst_server)
    endif()
endif()
if(NOT AAM_BUILD_CLIENT)
    return()
endif()

# --- Qt (public modules only — we deliberately avoid *Private to stay off
#     Qt patch-version coupling) ---------------------------------------------
# 6.12 is the floor: the strict-mode tier below, QDirListing and the QSaveFile
# permission semantics the secret files rely on all date from 6.7–6.12.
# LinguistTools is optional — without it the build succeeds and the UI stays English.
if(AAM_HEADLESS_TESTS_ONLY)
    find_package(Qt6 6.12 REQUIRED COMPONENTS Core Network Sql Concurrent)
else()
    find_package(Qt6 6.12 REQUIRED COMPONENTS Widgets Network Sql Concurrent
                 OPTIONAL_COMPONENTS LinguistTools)
endif()
qt_standard_project_setup(REQUIRES 6.12)

# Qt's own strictness switches, applied to every target of ours (not to QCoro).
#   STRICT_MODE_UP_TO   — the cumulative set through 6.12: no implicit casts
#                         between QString/QByteArray/QUrl and raw strings, no
#                         connect() without a context object, [[nodiscard]]
#                         QFile::open, lean headers (include what you use), no
#                         QPair, no foreach / Java-style iterators.
#   DISABLE_DEPRECATED  — an API deprecated up to 6.12 does not compile.
#   NO_CAST_FROM_ASCII  — every literal says what encoding it is in.
add_library(aam_qt_strict INTERFACE)
target_compile_definitions(aam_qt_strict INTERFACE
    QT_ENABLE_STRICT_MODE_UP_TO=0x060C00
    QT_DISABLE_DEPRECATED_UP_TO=0x060C00
    QT_NO_CAST_FROM_ASCII
)

# Archive extraction (ZIP + alloder .pak, which is also ZIP). CMake ships
# FindLibArchive; it auto-detects the format so one path covers every source.
find_package(LibArchive REQUIRED)

# Optional OS secret store for tokens; falls back to a 0600 file if absent.
find_package(Qt6Keychain QUIET)

# OpenSSL (libcrypto) — Ed25519 verification of self-update packages. Already
# shipped in the Windows bundle (libcrypto-3-x64.dll) and present on Linux.
find_package(OpenSSL REQUIRED)

# --- QCoro: co_await over QNetworkReply / QFuture. Vendored via FetchContent:
#     the mingw-w64 cross build has no package for it, and one pinned source for
#     every build keeps host and Windows on the same code. Pinned by commit (the
#     v0.13.0 tag) — a tag can be moved, a hash cannot. SYSTEM keeps its headers
#     out of our warning set; EXCLUDE_FROM_ALL builds only what we link.
include(FetchContent)
set(QCORO_BUILD_EXAMPLES OFF)
set(QCORO_BUILD_TESTING  OFF)
set(QCORO_WITH_QTDBUS    OFF)
set(QCORO_WITH_QTWEBSOCKETS OFF)
set(QCORO_WITH_QTQUICK   OFF)
set(QCORO_WITH_QML       OFF)
FetchContent_Declare(qcoro
    GIT_REPOSITORY https://github.com/qcoro/qcoro.git
    GIT_TAG        98f23d8d8d67e9e24217d268927faec97c713fb0 # v0.13.0
    SYSTEM
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(qcoro)

# --- Layered libraries --------------------------------------------------------
# The codebase is split into static libraries so the layering is enforced
# by the linker, not just by convention:
#   aam_domain   — UI-agnostic, provider-agnostic core (the lowest layer). It does
#                  NOT link Qt Widgets/Gui, so it can't even accidentally touch UI.
#   aam_providers— concrete source providers; depends on aam_domain only.
#   aam_application — headless workflows shared by the GUI and CLI.
#   aam_ui and aam_cli — frontends, both depend on aam_application.
# A reference from a lower layer up to a higher one is now a link error.

# --- aam_domain: the core ----------------------------------------------------
qt_add_library(aam_domain STATIC
    src/core/Types.cpp
    src/core/Version.cpp
    src/core/AddonMatch.cpp
    src/core/AppPaths.cpp
    src/core/FolderName.cpp
    src/core/AddonDescParser.cpp
    src/core/InstalledScanner.cpp
    src/core/Database.cpp
    src/core/Profiles.cpp
    src/core/FileTransaction.cpp
    src/core/PathDetector.cpp
    src/core/QNetworkClient.cpp
    src/core/TokenStore.cpp
    src/core/ArchiveIo.cpp
    src/core/ArchiveService.cpp
    src/core/Deployment.cpp
    src/core/BackupService.cpp
    src/core/FsUtil.cpp
    src/core/RemoteSettings.cpp
    src/core/RemoteStorage.cpp
    src/core/Transcoder.cpp
    src/core/Installer.cpp
    src/core/update/UpdatePackage.cpp
    src/core/update/UpdateChecker.cpp
    src/core/update/UpdateLauncher.cpp
)
target_include_directories(aam_domain PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Deliberately NO Qt6::Widgets/Gui here — the domain stays headless.
target_link_libraries(aam_domain PUBLIC
    Qt6::Core Qt6::Network Qt6::Sql Qt6::Concurrent
    QCoro6::Core QCoro6::Network
    LibArchive::LibArchive
    OpenSSL::Crypto
)
if(Qt6Keychain_FOUND)
    target_link_libraries(aam_domain PUBLIC Qt6Keychain::Qt6Keychain)
    target_compile_definitions(aam_domain PUBLIC AAM_HAVE_QTKEYCHAIN=1)
    message(STATUS "QtKeychain found — tokens stored in the OS secret store")
else()
    message(STATUS "QtKeychain not found — tokens stored in a 0600 file")
endif()
target_link_libraries(aam_domain PRIVATE aam_qt_strict aam_warnings)

# --- aam_providers: concrete sources (depends on the domain only) ------------
qt_add_library(aam_providers STATIC
    src/providers/GitHubProvider.cpp
    src/providers/GitHubApi.cpp
    src/providers/Catalog.cpp
    src/providers/GitLabProvider.cpp
    src/providers/AlloderProvider.cpp
    src/providers/ProviderRegistry.cpp
)
target_link_libraries(aam_providers PUBLIC aam_domain)
target_link_libraries(aam_providers PRIVATE aam_qt_strict aam_warnings)

# Shared workflows have no dependency on either frontend.
find_package(LibXml2 REQUIRED)
qt_add_library(aam_application STATIC
    src/application/AlloderTerms.cpp
    src/application/AddonEncoding.cpp
    src/application/ProfileService.cpp
    src/application/InventoryService.cpp
    src/application/BackupService.cpp
    src/application/OperationManager.cpp
    src/application/InstallService.cpp
    src/application/UpdateService.cpp
)
target_link_libraries(aam_application PUBLIC aam_providers PRIVATE LibXml2::LibXml2 aam_qt_strict aam_warnings)

if(AAM_HEADLESS_TESTS_ONLY)
    if(AAM_BUILD_TESTS)
        add_subdirectory(tests)
    endif()
    return()
endif()

# --- aam_ui: Qt Widgets UI --------------------------------------------------
qt_add_library(aam_ui STATIC
    src/ui/AlloderDialog.cpp
    src/ui/AddonTableModel.cpp
    src/ui/AddonDelegate.cpp
    src/ui/DescriptionBrowser.cpp
    src/ui/CheckBoxHeader.cpp
    src/ui/BackupCoordinator.cpp
    src/ui/CatalogRows.cpp
    src/ui/CatalogService.cpp
    src/ui/InstallCoordinator.cpp
    src/ui/AddonController.cpp
    src/ui/AddonEncoding.cpp
    src/ui/InstalledRows.cpp
    src/ui/BranchDialog.cpp
    src/ui/SettingsDialog.cpp
    src/ui/Theme.cpp
    src/ui/ActivityDialog.cpp
    src/ui/CatalogAction.h
    src/ui/CatalogCard.cpp
    src/ui/AddonPage.cpp
    src/ui/BackupDialog.cpp
    src/ui/MainWindow.cpp
)
target_link_libraries(aam_ui PUBLIC aam_application Qt6::Widgets)
target_link_libraries(aam_ui PRIVATE aam_qt_strict aam_warnings)

# --- aam_cli: the headless commands (depends on domain + providers, no widgets) -
qt_add_library(aam_cli STATIC
    src/cli/Cli.cpp
)
target_link_libraries(aam_cli PUBLIC aam_application PRIVATE aam_qt_strict aam_warnings)
# The version a backup or update package is stamped with.
target_compile_definitions(aam_cli PRIVATE AAM_VERSION="${PROJECT_VERSION}")

# --- Executable ---------------------------------------------------------------
# app.qrc embeds the application icon so setWindowIcon() works on every platform
# (the .rc icon below only covers the Windows Explorer/taskbar exe icon).
qt_add_executable(allods-addon-manager src/main.cpp resources/app.qrc)
target_link_libraries(allods-addon-manager PRIVATE aam_ui aam_cli aam_qt_strict aam_warnings)
# Single source of truth for the version the self-updater compares against.
target_compile_definitions(allods-addon-manager PRIVATE AAM_VERSION="${PROJECT_VERSION}")

# PGO instrumentation/use, scoped to our own code (set in the AAM_PGO block above).
# Build only the `allods-addon-manager` target for a PGO build — the test exes link
# the instrumented static libs and would otherwise need the gcov runtime too.
if(AAM_PGO_COMPILE)
    foreach(t aam_domain aam_providers aam_application aam_ui aam_cli allods-addon-manager)
        target_compile_options(${t} PRIVATE ${AAM_PGO_COMPILE})
        target_link_options(${t} PRIVATE ${AAM_PGO_LINK})
    endforeach()
    if(AAM_PGO STREQUAL "generate")
        # Resolve __gcov_* pulled in from the instrumented static libs (mingw won't
        # auto-link the gcov runtime through them); placed last so the linker finds it.
        target_link_libraries(allods-addon-manager PRIVATE gcov)
    endif()
endif()

# GUI subsystem on Windows so no console window pops up behind the UI. The dev
# CLI commands (--scan/--latest/…) still print if launched from a terminal.
# The .rc embeds the application icon + manifest (windres resolves the icon and
# manifest paths via the added include dir).
if(WIN32)
    set_target_properties(allods-addon-manager PROPERTIES WIN32_EXECUTABLE ON)
    # The manifest carries the project version, so it is generated. app.rc embeds
    # it (windres finds both it and the icon through the include dirs below).
    # Listing it as a source also tells Qt (6.11+) not to generate a manifest of
    # its own for this target.
    configure_file(resources/windows/app.manifest.in
                   ${CMAKE_CURRENT_BINARY_DIR}/app.manifest @ONLY)
    target_sources(allods-addon-manager PRIVATE
        resources/windows/app.rc ${CMAKE_CURRENT_BINARY_DIR}/app.manifest)
    target_include_directories(allods-addon-manager PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/resources/windows ${CMAKE_CURRENT_BINARY_DIR})

    # Standalone update applier (no Qt) — swaps the install tree after the app
    # exits, then relaunches. Must ship alongside the main exe in the bundle.
    add_executable(aam-updater WIN32 src/updater/updater_win.cpp)
    target_link_libraries(aam-updater PRIVATE shell32 advapi32 aam_warnings)
    set_target_properties(aam-updater PROPERTIES OUTPUT_NAME "aam-updater")
    # GUI subsystem + a wide entry point (wWinMain): mingw selects it only with
    # -municode (MSVC picks it up from the wWinMain signature automatically).
    #
    # STATIC link the runtime so the helper has NO external DLL dependencies. It
    # runs from a scratch dir and overwrites the whole install tree (incl. its own
    # libgcc/libstdc++ DLLs), so it must not depend on any DLL that isn't there —
    # otherwise Windows fails to load it ("libgcc_s_seh-1.dll is required").
    if(MINGW)
        target_compile_options(aam-updater PRIVATE -municode)
        target_link_options(aam-updater PRIVATE -municode -static -static-libgcc -static-libstdc++)
    endif()
endif()

# --- Translations -------------------------------------------------------------
# Compile translations/<app>_<lang>.ts → .qm with lrelease and embed them under
# :/i18n/ so the app ships self-contained (no loose .qm to deploy). Optional: if
# the Linguist tools aren't installed the build still succeeds, UI stays English.
if(Qt6LinguistTools_FOUND)
    qt_add_translations(
        TARGETS allods-addon-manager
        TS_FILES translations/aam_ru.ts
        RESOURCE_PREFIX "/i18n")
    message(STATUS "Linguist tools found — translations (ru) compiled + embedded under :/i18n")
else()
    message(STATUS "Linguist tools not found — UI stays English (install qt6-tools/LinguistTools)")
endif()

# --- Tests (added in milestone M6) -------------------------------------------
if(AAM_BUILD_TESTS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt)
    add_subdirectory(tests)
endif()

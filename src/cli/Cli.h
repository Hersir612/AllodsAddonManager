// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QStringList>

#include <expected>
#include <optional>

// The headless commands (`--scan`, `--install`, `--make-update`, …): what
// scripts, CI and the release tooling drive. They need no display and never
// construct a QApplication.
namespace aam::cli {

// What a command's process exits with.
enum class ExitCode : int {
    Ok = 0,
    Failed = 1,        // the operation itself failed
    Usage = 2,         // wrong arguments, or nothing configured to act on
    NotRecognised = 3, // the source or reference could not be interpreted
    FetchFailed = 4,   // the release could not be fetched
    InstallFailed = 5, // fetched, but the install failed
};

struct InstallOptions {
    QString input;
    QString addonsRoot;
    QString acceptedDigest;
    bool cp1251 = false;
};

// Validate options before selecting a profile or creating a directory.
[[nodiscard]] std::expected<InstallOptions, ExitCode> parseInstallOptions(const QStringList &args);

// If the command line names a command, run it and return its exit code;
// nullopt when it does not, so the caller starts the GUI.
[[nodiscard]] std::optional<ExitCode> runCommand(int argc, char **argv);

} // namespace aam::cli

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/Error.h"

#include <QString>
#include <QStringView>

namespace aam {

// One argument of a Windows command line, quoted so that CommandLineToArgvW (and
// the C runtime) hands the receiving program exactly `arg`.
//
// Wrapping in quotes is not enough: a backslash before a quote escapes it, so
// "C:\Games\" ends with an escaped quote and swallows the arguments after it.
// Backslashes that precede a quote (including the closing one) are doubled, and
// an embedded quote is escaped. Compiled on every platform so it can be tested
// on any.
[[nodiscard]] QString quoteWindowsArgument(QStringView arg);

// What the update helper is told.
struct UpdateLaunch {
    QString stagedDir;  // UpdateChecker::stagedDir(): the verified new files
    QString installDir; // where the running application lives
    QString exeName;    // the executable to relaunch, relative to installDir
    QString version;    // staged version, for the Add/Remove-Programs entry; may be empty
};

// Apply a staged update by handing off to the external helper, then quit the app.
//
// Like Telegram Desktop's `launchUpdater`, the running process does NOT overwrite
// itself: it copies the helper to a scratch location, launches it (passing this
// process's PID and the staged/install dirs), and asks the application to quit. The helper waits for this process to exit, swaps the files, and relaunches.
//
// An error (and nothing changed) when the helper is missing or could not be
// started, or when self-apply is unsupported on the current platform — only
// Windows is wired up.
[[nodiscard]] Result<void> launchUpdaterAndQuit(const UpdateLaunch &launch);

} // namespace aam

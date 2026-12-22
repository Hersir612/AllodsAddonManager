// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/update/UpdateLauncher.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringList>

#include <algorithm>
#include <string>
#include <utility>

#ifdef Q_OS_WIN
#    include <windows.h>
#endif

namespace aam {

QString quoteWindowsArgument(QStringView arg)
{
    const auto needsQuoting = [](QChar c) { return c == u' ' || c == u'\t' || c == u'"'; };
    if (!arg.isEmpty() && std::ranges::none_of(arg, needsQuoting))
        return arg.toString();

    QString out;
    out.reserve(arg.size() + 2);
    out += u'"';
    qsizetype backslashes = 0; // length of the run of backslashes just before the cursor
    for (const QChar c : arg) {
        if (c == u'\\') {
            ++backslashes;
            out += c;
            continue;
        }
        if (c == u'"') {
            // The run before a quote is taken as escapes: double it, then escape the quote.
            out += QString(backslashes + 1, u'\\');
        }
        backslashes = 0;
        out += c;
    }
    // The closing quote must stay a quote: double a trailing run of backslashes.
    out += QString(backslashes, u'\\');
    out += u'"';
    return out;
}

#ifdef Q_OS_WIN

Result<void> launchUpdaterAndQuit(const UpdateLaunch &launch)
{
    const QString helperName = QStringLiteral("aam-updater.exe");
    const QString installedHelper = QDir(launch.installDir).filePath(helperName);
    if (!QFile::exists(installedHelper))
        return std::unexpected(Error::notFound(QStringLiteral("the update helper is missing: %1").arg(installedHelper)));

    // Run the helper from a scratch copy so it isn't itself locked / replaced
    // while it swaps the install tree. (cleanPath: drop the ".." so the native
    // path handed to ShellExecute is well-formed.)
    const QString scratchDir =
        QDir::cleanPath(QDir(launch.stagedDir).filePath(QStringLiteral("../run")));
    QDir().mkpath(scratchDir);
    const QString runHelper = QDir(scratchDir).filePath(helperName);
    QFile::remove(runHelper);
    if (!QFile::copy(installedHelper, runHelper))
        return std::unexpected(Error::io(QStringLiteral("cannot copy the update helper to %1").arg(runHelper)));

    // Every value is quoted by the Windows rules: an install at a drive root ends
    // in a backslash, and the version is text read back from a file.
    QStringList args{QStringLiteral("--apply"),
                     QStringLiteral("--pid"),
                     QString::number(QCoreApplication::applicationPid()),
                     QStringLiteral("--src"),
                     QDir::toNativeSeparators(launch.stagedDir),
                     QStringLiteral("--dst"),
                     QDir::toNativeSeparators(launch.installDir),
                     QStringLiteral("--exe"),
                     launch.exeName,
                     QStringLiteral("--relaunch")};
    if (!launch.version.isEmpty())
        args << QStringLiteral("--version") << launch.version;
    QStringList quoted;
    quoted.reserve(args.size());
    for (const QString &a : std::as_const(args))
        quoted << quoteWindowsArgument(a);

    const std::wstring wHelper = QDir::toNativeSeparators(runHelper).toStdWString();
    const std::wstring wArgs = quoted.join(u' ').toStdWString();
    const std::wstring wDir = QDir::toNativeSeparators(scratchDir).toStdWString();

    // ShellExecute reports success as a value above 32 in a handle-typed result.
    constexpr INT_PTR kShellExecuteFailureMax = 32;
    const HINSTANCE rc = ShellExecuteW(nullptr, L"open", wHelper.c_str(), wArgs.c_str(),
                                       wDir.c_str(), SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(rc) <= kShellExecuteFailureMax)
        return std::unexpected(Error::io(QStringLiteral("cannot start the update helper")));

    QCoreApplication::quit();
    return {};
}

#else

Result<void> launchUpdaterAndQuit(const UpdateLaunch & /*launch*/)
{
    // Self-apply is Windows-only for now; on Linux the package manager owns updates.
    return std::unexpected(Error::io(QStringLiteral("updates are not applied automatically on this platform")));
}

#endif

} // namespace aam

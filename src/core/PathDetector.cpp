// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/PathDetector.h"

#include <QDir>
#include <QFileInfo>

#ifdef Q_OS_WIN
#    include <QSettings>
#endif

namespace aam {

namespace {

// Launcher folders the client is typically installed under (one level above the
// "Аллоды Онлайн" game folder). VK Play is the current rebrand of Mail.ru Game
// Center; both, plus older names, are tried.
QStringList launcherNames()
{
    return {
        QStringLiteral("AstrumPlay"),
        QStringLiteral("VK Play"),
        QStringLiteral("VKPlay"),
        QStringLiteral("Game Center"),
        QStringLiteral("GameCenter"),
        QStringLiteral("Mail.Ru"),
        QStringLiteral("My.Games"),
        QStringLiteral("Games"),
    };
}

// Game-folder name across locales/publishers.
QStringList gameNames()
{
    return {
        QString::fromUtf8("Аллоды Онлайн"),
        QStringLiteral("Allods Online"),
        QStringLiteral("AllodsOnline"),
    };
}

QString clean(const QString &p) { return QDir::cleanPath(p); }

} // namespace

QString PathDetector::gameExeRelPath() { return QStringLiteral("bin/AOGame.exe"); }
QString PathDetector::addonsRelPath() { return QStringLiteral("data/Mods/Addons"); }

bool PathDetector::looksLikeGameRoot(const QString &dir)
{
    if (dir.isEmpty())
        return false;
    if (QFileInfo(dir + QLatin1Char('/') + gameExeRelPath()).isFile())
        return true;
    // Some installs may have the addons tree without us seeing the exe (case,
    // permissions). Accept it as a weaker signal.
    return QFileInfo(dir + QLatin1Char('/') + addonsRelPath()).isDir();
}

QString PathDetector::addonsRootFromGameRoot(const QString &gameRoot)
{
    return clean(gameRoot + QLatin1Char('/') + addonsRelPath());
}

std::optional<QString> PathDetector::findAddonsRoot(const QString &dir)
{
    const QString p = clean(dir);
    if (dir.isEmpty())
        return std::nullopt;

    // 1) The game root itself.
    if (looksLikeGameRoot(p))
        return addonsRootFromGameRoot(p);

    // 2) A folder inside the game: bin, data, data/Mods, data/Mods/Addons.
    for (const QString &up : {QStringLiteral(".."), QStringLiteral("../.."), QStringLiteral("../../..")}) {
        const QString root = clean(p + QLatin1Char('/') + up);
        if (looksLikeGameRoot(root) && p.startsWith(root + QLatin1Char('/')))
            return addonsRootFromGameRoot(root);
    }

    // 3) A launcher folder (or any parent) containing the game folder.
    for (const QString &g : gameNames()) {
        const QString gr = p + QLatin1Char('/') + g;
        if (looksLikeGameRoot(gr))
            return addonsRootFromGameRoot(gr);
    }
    return std::nullopt;
}

QString PathDetector::resolveAddonsRoot(const QString &picked)
{
    QString p = clean(picked);
    if (picked.isEmpty())
        return {};
    if (const auto found = findAddonsRoot(p))
        return *found;

    // No game recognisable here (e.g. the exe is missing and the addons tree not
    // created yet). The user chose this folder on purpose: accept an addons dir
    // or an intermediate of it by its shape…
    if (p.endsWith(QLatin1String("/data/Mods/Addons"), Qt::CaseInsensitive))
        return p;
    if (QFileInfo(p + QStringLiteral("/Mods/Addons")).isDir())
        return clean(p + QStringLiteral("/Mods/Addons")); // picked …/data
    if (QFileInfo(p + QStringLiteral("/Addons")).isDir())
        return clean(p + QStringLiteral("/Addons"));       // picked …/data/Mods

    // …and otherwise honour the deliberate manual choice as it is.
    return p;
}

QStringList PathDetector::scanBases(const QStringList &bases)
{
    QStringList out;
    const QStringList games = gameNames();
    const QStringList launchers = launcherNames();
    const auto tryRoot = [&out](const QString &gameRoot) {
        if (looksLikeGameRoot(gameRoot))
            out.append(addonsRootFromGameRoot(gameRoot));
    };

    for (const QString &base : bases) {
        if (base.isEmpty())
            continue;
        for (const QString &g : games) {
            tryRoot(base + QLatin1Char('/') + g);                  // <base>/<game>
            for (const QString &l : launchers)
                tryRoot(base + QLatin1Char('/') + l + QLatin1Char('/') + g); // <base>/<launcher>/<game>
        }
    }
    out.removeDuplicates();
    return out;
}

#ifdef Q_OS_WIN
namespace {

// Pull the game root out of a registry-reported path (an InstallLocation that may
// point at the game folder, a launcher folder, or the bin dir) and add its addons
// root if we can make sense of it.
void addFromInstallLocation(QStringList &out, const QString &loc)
{
    // An InstallLocation proves nothing: any program whose name mentions Allods
    // matches, this manager's own uninstall entry included.
    if (const auto r = PathDetector::findAddonsRoot(loc))
        out.append(*r);
}

QStringList scanRegistry()
{
    QStringList out;

    // Add/Remove-Programs entries whose name mentions Allods.
    const QStringList uninstallRoots = {
        QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"),
        QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"),
        QStringLiteral("HKEY_CURRENT_USER\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"),
    };
    for (const QString &root : uninstallRoots) {
        QSettings reg(root, QSettings::NativeFormat);
        const QStringList keys = reg.childGroups();
        for (const QString &k : keys) {
            reg.beginGroup(k);
            const QString name = reg.value(QStringLiteral("DisplayName")).toString();
            const QString loc = reg.value(QStringLiteral("InstallLocation")).toString();
            reg.endGroup();
            if (loc.isEmpty())
                continue;
            if (!name.contains(QString::fromUtf8("Аллоды"), Qt::CaseInsensitive)
                && !name.contains(QLatin1String("Allods"), Qt::CaseInsensitive))
                continue;
            addFromInstallLocation(out, loc);
        }
    }

    // App Paths: the launcher often registers the exe directly.
    const QStringList appPathKeys = {
        QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\AOGame.exe"),
        QStringLiteral("HKEY_CURRENT_USER\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\AOGame.exe"),
    };
    for (const QString &key : appPathKeys) {
        QSettings reg(key, QSettings::NativeFormat);
        const QString exe = reg.value(QStringLiteral("Default")).toString(); // (Default) value
        if (exe.isEmpty())
            continue;
        // exe = …/Аллоды Онлайн/bin/AOGame.exe → game root is two dirs up.
        if (const auto r = PathDetector::findAddonsRoot(QFileInfo(exe).path()))
            out.append(*r);
    }

    out.removeDuplicates();
    return out;
}

} // namespace
#endif

QStringList PathDetector::detectCandidates()
{
    QStringList bases;

#ifdef Q_OS_WIN
    // Every logical drive root (C:/, D:/, …) and the Program Files roots.
    for (const QFileInfo &d : QDir::drives())
        bases << d.absoluteFilePath();
    for (const char *var : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"}) {
        const QString pf = qEnvironmentVariable(var);
        if (!pf.isEmpty())
            bases << pf;
    }
#else
    const QString home = QDir::homePath();

    // Wine/Proton/Lutris prefixes — each exposes a Windows tree under drive_c.
    QStringList prefixes;
    prefixes << home + QStringLiteral("/.wine");

    const QStringList steamCompat = {
        home + QStringLiteral("/.local/share/Steam/steamapps/compatdata"),
        home + QStringLiteral("/.steam/steam/steamapps/compatdata"),
    };
    for (const QString &root : steamCompat) {
        const QDir d(root);
        if (!d.exists())
            continue;
        for (const QString &id : d.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            prefixes << root + QLatin1Char('/') + id + QStringLiteral("/pfx");
    }

    const QDir lutris(home + QStringLiteral("/Games"));
    if (lutris.exists())
        for (const QString &slug : lutris.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            prefixes << home + QStringLiteral("/Games/") + slug;

    for (const QString &p : prefixes) {
        const QString driveC = p + QStringLiteral("/drive_c");
        bases << driveC
              << driveC + QStringLiteral("/Program Files")
              << driveC + QStringLiteral("/Program Files (x86)");
    }
#endif

    QStringList out = scanBases(bases);
#ifdef Q_OS_WIN
    out += scanRegistry();
    out.removeDuplicates();
#endif
    return out;
}

} // namespace aam

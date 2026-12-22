// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/PathDetector.h"

#include <QTemporaryDir>
#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

// The game is located by bin/AOGame.exe under a launcher folder on any drive, and
// the user can also point at the game folder by hand (resolveAddonsRoot).
class TstPathDetector : public QObject {
    Q_OBJECT
private:
    // Create a fake game root with bin/AOGame.exe; return the game-root path.
    static QString makeGame(const QString &base, const QString &rel)
    {
        const QString root = base + u"/"_s + rel;
        QDir().mkpath(root + u"/bin"_s);
        QFile exe(root + u"/bin/AOGame.exe"_s);
        if (exe.open(QIODevice::WriteOnly)) {
            exe.write("MZ");
            exe.close();
        }
        return QDir::cleanPath(root);
    }

private slots:
    void scanFindsLauncherInstalls()
    {
        const QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString base = dir.path();
        makeGame(base, QString::fromUtf8("AstrumPlay/Аллоды Онлайн"));
        makeGame(base, u"Allods Online"_s); // directly under the base, no launcher

        const QStringList found = PathDetector::scanBases({base});
        QVERIFY(found.contains(
            QDir::cleanPath(base + QString::fromUtf8("/AstrumPlay/Аллоды Онлайн/data/Mods/Addons"))));
        QVERIFY(found.contains(QDir::cleanPath(base + u"/Allods Online/data/Mods/Addons"_s)));
    }

    void looksLikeGameRoot()
    {
        const QTemporaryDir dir;
        const QString gr = makeGame(dir.path(), u"VK Play/AllodsOnline"_s);
        QVERIFY(PathDetector::looksLikeGameRoot(gr));
        QVERIFY(!PathDetector::looksLikeGameRoot(dir.path() + u"/nope"_s));
    }

    void resolveFromGameRoot()
    {
        const QTemporaryDir dir;
        const QString gr = makeGame(dir.path(), QString::fromUtf8("Аллоды Онлайн"));
        const QString want = QDir::cleanPath(gr + u"/data/Mods/Addons"_s);
        QCOMPARE(PathDetector::resolveAddonsRoot(gr), want);
    }

    void resolveFromLauncherFolder()
    {
        const QTemporaryDir dir;
        makeGame(dir.path(), QString::fromUtf8("AstrumPlay/Аллоды Онлайн"));
        const QString launcher = dir.path() + u"/AstrumPlay"_s;
        const QString want =
            QDir::cleanPath(dir.path() + QString::fromUtf8("/AstrumPlay/Аллоды Онлайн/data/Mods/Addons"));
        QCOMPARE(PathDetector::resolveAddonsRoot(launcher), want);
    }

    void resolveFromAddonsAndIntermediateDirs()
    {
        const QTemporaryDir dir;
        const QString gr = makeGame(dir.path(), u"Allods Online"_s);
        const QString addons = gr + u"/data/Mods/Addons"_s;
        QDir().mkpath(addons);

        QCOMPARE(PathDetector::resolveAddonsRoot(addons), QDir::cleanPath(addons));
        QCOMPARE(PathDetector::resolveAddonsRoot(gr + u"/data"_s), QDir::cleanPath(addons));
        QCOMPARE(PathDetector::resolveAddonsRoot(gr + u"/data/Mods"_s), QDir::cleanPath(addons));
    }

    // A path that only CLAIMS to be a game (a registry InstallLocation, for one:
    // this program's own uninstall entry is called "Allods Addon Manager") must
    // be recognisable as one. Only a folder the user picked by hand is believed.
    void discoveredPathMustBeAGame()
    {
        const QTemporaryDir dir;
        const QString managerInstall = dir.filePath(QStringLiteral("Allods Addon Manager"));
        QVERIFY(QDir().mkpath(managerInstall));
        QVERIFY(!PathDetector::findAddonsRoot(managerInstall).has_value());
        QVERIFY(!PathDetector::findAddonsRoot(QString()).has_value());
        // …while a hand-picked folder is still honoured as before.
        QCOMPARE(PathDetector::resolveAddonsRoot(managerInstall), QDir::cleanPath(managerInstall));

        const QString gr = makeGame(dir.path(), QStringLiteral("Allods Online"));
        QCOMPARE(PathDetector::findAddonsRoot(gr).value_or(QString()),
                 QDir::cleanPath(gr + QStringLiteral("/data/Mods/Addons")));
        QCOMPARE(PathDetector::findAddonsRoot(gr + QStringLiteral("/bin")).value_or(QString()),
                 QDir::cleanPath(gr + QStringLiteral("/data/Mods/Addons")));
    }

    void resolveEmptyInputIsEmpty() { QVERIFY(PathDetector::resolveAddonsRoot(u""_s).isEmpty()); }
};

QTEST_GUILESS_MAIN(TstPathDetector)
#include "tst_pathdetector.moc"

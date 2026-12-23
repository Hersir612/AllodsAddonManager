// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/InstalledScanner.h"

#include <QTemporaryDir>
#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

// The scanner resolves an addon's version from several places authors use:
// <version>, then <revision>, then a token in name.txt (Universe's pattern,
// which ships as UTF-16LE with a BOM and an empty <version>).
class TstScanner : public QObject {
    Q_OBJECT
private:
    static void writeAddon(const QString &root, const QString &folder, const QByteArray &manifest,
                           const QByteArray *nameTxt = nullptr)
    {
        QDir().mkpath(root + u"/"_s + folder);
        QFile m(root + u"/"_s + folder + u"/AddonDesc.(UIAddon).xdb"_s);
        QVERIFY(m.open(QIODevice::WriteOnly));
        m.write(manifest);
        if (nameTxt) {
            QFile n(root + u"/"_s + folder + u"/name.txt"_s);
            QVERIFY(n.open(QIODevice::WriteOnly));
            n.write(*nameTxt);
        }
    }

private slots:
    void resolvesVersionFromAllSources()
    {
        const QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.path();

        // 1) plain <version>
        writeAddon(root, u"Plain"_s,
                   R"(<UIAddon><Name>Plain</Name><version>1.4.0</version></UIAddon>)");
        // 2) <revision> only
        writeAddon(root, u"Rev"_s,
                   R"(<UIAddon><Name>Rev</Name><version></version><revision>57</revision></UIAddon>)");
        // 3) Universe: empty <version>, version lives in UTF-16LE name.txt with a BOM
        QByteArray nameTxt;
        nameTxt.append('\xff').append('\xfe'); // UTF-16LE BOM
        for (QChar c : QStringLiteral("Universe v.3.4.11")) {
            const unsigned unit = c.unicode();
            nameTxt.append(static_cast<char>(unit & 0xffU));
            nameTxt.append(static_cast<char>(unit >> 8U));
        }
        writeAddon(root, u"Universe"_s,
                   R"(<UIAddon><Name>Universe</Name><version></version></UIAddon>)", &nameTxt);

        QMap<QString, QString> versionByName;
        for (const auto &a : InstalledScanner::scan(root))
            versionByName.insert(a.name, a.manifestVersion);

        QCOMPARE(versionByName.value(u"Plain"_s), QStringLiteral("1.4.0"));
        QCOMPARE(versionByName.value(u"Rev"_s), QStringLiteral("57"));
        QCOMPARE(versionByName.value(u"Universe"_s), QStringLiteral("3.4.11"));
    }
};

QTEST_GUILESS_MAIN(TstScanner)
#include "tst_scanner.moc"

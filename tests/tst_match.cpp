// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AddonMatch.h"

#include <QtTest>

using namespace aam;
using namespace Qt::StringLiterals;

// Matching installed addons to alloder.ru catalog entries. The reliable keys are
// the install folder name and the .pak stem; localized titles must NOT cause a
// false match, and the author disambiguates.
class TstMatch : public QObject {
    Q_OBJECT
private:
    static AddonInfo entry(int id, const QString &title, const QString &author,
                           const QString &file)
    {
        AddonInfo a;
        a.name = title;
        a.author = author;
        a.fileName = file;
        a.latestVersion = u"9"_s;
        a.sourceRef.type = SourceType::Alloder;
        a.sourceRef.addonId = QString::number(id);
        return a;
    }

private slots:
    void normalize()
    {
        QCOMPARE(AddonMatch::normalizeName(u"Universe_Meter"_s), QStringLiteral("universemeter"));
        QCOMPARE(AddonMatch::normalizeName(u"Universe Meter"_s), QStringLiteral("universemeter"));
        QCOMPARE(AddonMatch::normalizeName(u"ElvUI-Allods 2.1"_s), QStringLiteral("elvuiallods21"));
    }

    void pakStemStripsVersionAndHash()
    {
        // Real alloder names use r3/r10 revision tokens + 10-char content hashes.
        QCOMPARE(AddonMatch::pakStem(u"Universe_Meter_9_5f3a9c0011.pak"_s),
                 QStringLiteral("UniverseMeter"));
        QCOMPARE(AddonMatch::pakStem(u"Auto_Quest_Decline_r3_c56266d088.zip"_s),
                 QStringLiteral("AutoQuestDecline"));
        QCOMPARE(AddonMatch::pakStem(u"Amount_Of_Material_r10_16_0_1_42017b2592.zip"_s),
                 QStringLiteral("AmountOfMaterial"));
        QCOMPARE(AddonMatch::pakStem(u"ModernUI.pak"_s), QStringLiteral("ModernUI"));
    }

    void pakStemHandlesNonAsciiTokens()
    {
        // File names come from the network. A token of Latin-1 letters used to be
        // passed to isxdigit() as a negative char (undefined behaviour); it is
        // simply not hex, and stays part of the name.
        QCOMPARE(AddonMatch::pakStem(QString::fromUtf8("Addon_éééééééé.pak")),
                 QString::fromUtf8("Addonéééééééé"));
        QCOMPARE(AddonMatch::pakStem(QString::fromUtf8("Аддон_Имя_r2.pak")), QString::fromUtf8("АддонИмя"));
        // Fullwidth digits are digits to QChar but not hex digits of a hash.
        QCOMPARE(AddonMatch::pakStem(QString::fromUtf8("Addon_１２３４５６７８ab.pak")),
                 QString::fromUtf8("Addon１２３４５６７８ab"));
    }

    void matchesByFolderVsPakStem()
    {
        const std::vector<AddonInfo> cat = {
            entry(1, QString::fromUtf8("Карта мира"), u"Vasya"_s, u"World_Map_3_abcdef0123.pak"_s),
            entry(2, QString::fromUtf8("Счётчик урона"), u"OLDodin"_s, u"Universe_Meter_9_5f3a9c0011.pak"_s),
        };
        // Folder "UniverseMeter" matches the pak stem even though the title is localized.
        const auto m = AddonMatch::match(u"Universe Meter"_s, u"UniverseMeter"_s, u"OLDodin"_s, cat);
        QVERIFY(m.has_value());
        QCOMPARE(m->sourceRef.addonId, QStringLiteral("2"));
    }

    void matchesByTitleWhenTechnical()
    {
        const std::vector<AddonInfo> cat = {entry(7, u"ModernUI"_s, u"ExampleAuthor"_s, u""_s)};
        const auto m = AddonMatch::match(u"ModernUI"_s, u"ModernUI"_s, u"ExampleAuthor"_s, cat);
        QVERIFY(m.has_value());
        QCOMPARE(m->sourceRef.addonId, QStringLiteral("7"));
    }

    void localizedTitleDoesNotFalseMatch()
    {
        // Installed "WorldMap" with no pak/name overlap to a localized-only title.
        const std::vector<AddonInfo> cat = {
            entry(1, QString::fromUtf8("Карта мира"), u"Vasya"_s, u""_s),}; // no fileName key
        const auto m = AddonMatch::match(u"WorldMap"_s, u"WorldMap"_s, u"Someone"_s, cat);
        QVERIFY(!m.has_value());
    }

    void shortKeysDoNotCollide()
    {
        const std::vector<AddonInfo> cat = {entry(1, u"UI"_s, u"x"_s, u"UI.pak"_s)};
        QVERIFY(!AddonMatch::match(u"UI"_s, u"UI"_s, u"y"_s, cat).has_value());
    }

    void githubAuthorAliases()
    {
        std::vector<AddonInfo> catalog;
        for (const auto &author : {u"Other"_s, u"Hersir612"_s, u"sbulatnikov"_s}) {
            AddonInfo info;
            info.author = author;
            info.name = u"FooBar"_s;
            info.sourceRef.type = SourceType::GitHub;
            info.sourceRef.owner = author;
            catalog.push_back(info);
        }
        QVERIFY(!AddonMatch::match({}, u"Foo_Bar"_s, {}, catalog));
        const auto hersir = AddonMatch::match({}, u"Foo_Bar"_s, u"Hersir"_s, catalog);
        QVERIFY(hersir);
        QCOMPARE(hersir->author, u"Hersir612"_s);
        const auto mercy = AddonMatch::match(u"FooBar"_s, {}, u"NoMercy"_s, catalog);
        QVERIFY(mercy);
        QCOMPARE(mercy->author, u"sbulatnikov"_s);
    }

    void noCatalogNoMatch()
    {
        QVERIFY(!AddonMatch::match(u"Universe"_s, u"Universe"_s, u"OLDodin"_s, {}).has_value());
    }
};

QTEST_GUILESS_MAIN(TstMatch)
#include "tst_match.moc"

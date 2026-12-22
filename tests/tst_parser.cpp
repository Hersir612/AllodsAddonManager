// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AddonDescParser.h"

#include <QtTest>

using namespace aam;

class TstParser : public QObject {
    Q_OBJECT
private slots:
    void nestedLowercaseLayout();
    void flatCapitalisedLayout();
    void missingVersionStillValid();
    void noNameIsInvalid();
    void revisionTagParsed();
};

// ModernUI-style: nested <userAddonInfo> with lowercase tags.
void TstParser::nestedLowercaseLayout()
{
    const QByteArray xml = R"(<?xml version="1.0"?><UIAddon><Name>ModernUI</Name>
        <userAddonInfo><author>ExampleAuthor</author><version>3.2.29</version></userAddonInfo></UIAddon>)";
    const auto m = AddonDescParser::parseBytes(xml);
    QVERIFY(!m.name.isEmpty());
    QCOMPARE(m.name, QStringLiteral("ModernUI"));
    QCOMPARE(m.version, QStringLiteral("3.2.29"));
    QCOMPARE(m.author, QStringLiteral("ExampleAuthor"));
}

// ModernBossMod-style: flat, capitalised <Author>/<Version>.
void TstParser::flatCapitalisedLayout()
{
    const QByteArray xml = R"(<?xml version="1.0"?><UIAddon><Name>ModernBossMod</Name>
        <Author>ltr</Author><Version>0.1.0-dev</Version></UIAddon>)";
    const auto m = AddonDescParser::parseBytes(xml);
    QVERIFY(!m.name.isEmpty());
    QCOMPARE(m.name, QStringLiteral("ModernBossMod"));
    QCOMPARE(m.version, QStringLiteral("0.1.0-dev"));
    QCOMPARE(m.author, QStringLiteral("ltr"));
}

void TstParser::missingVersionStillValid()
{
    const QByteArray xml =
        R"(<UIAddon><Name>NoVer</Name><userAddonInfo><author>X</author></userAddonInfo></UIAddon>)";
    const auto m = AddonDescParser::parseBytes(xml);
    QVERIFY(!m.name.isEmpty());
    QVERIFY(m.version.isEmpty());
    QCOMPARE(m.name, QStringLiteral("NoVer"));
}

void TstParser::noNameIsInvalid()
{
    // …and a name read out of a document that then turns out to be broken is dropped.
    QVERIFY(AddonDescParser::parseBytes(R"(<UIAddon><Name>Foo</Name><Unclosed></UIAddon>)").name.isEmpty());
    const auto m = AddonDescParser::parseBytes(R"(<UIAddon><Author>X</Author></UIAddon>)");
    QVERIFY(m.name.isEmpty());
}

// Some addons version themselves via <revision> with an empty/absent <version>.
void TstParser::revisionTagParsed()
{
    const QByteArray xml =
        R"(<UIAddon><Name>Rev</Name><version></version><revision>57</revision></UIAddon>)";
    const auto m = AddonDescParser::parseBytes(xml);
    QVERIFY(!m.name.isEmpty());
    QVERIFY(m.version.isEmpty());
    QCOMPARE(m.revision, QStringLiteral("57"));
}

QTEST_GUILESS_MAIN(TstParser)
#include "tst_parser.moc"

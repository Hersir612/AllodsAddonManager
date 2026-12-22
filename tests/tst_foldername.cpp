// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/ArchiveIo.h"
#include "core/CHandle.h"
#include "core/FolderName.h"

#include <QtTest>

using namespace aam;

// The handle concept must reject a free function for a different handle type —
// otherwise it constrains nothing.
static_assert(FreesHandle<archive_entry_free, struct archive_entry>);
static_assert(!FreesHandle<archive_entry_free, struct archive>);
static_assert(!FreesHandle<archive_read_free, struct archive_entry>);
static_assert(sizeof(ArchiveIo::Reader) == sizeof(void *));

class TstFolderName : public QObject {
    Q_OBJECT
private slots:
    void parse_data();
    void parse();
    void relativePath_data();
    void relativePath();
    void budget();
};

void TstFolderName::parse_data()
{
    QTest::addColumn<QString>("raw");
    QTest::addColumn<bool>("ok");

    QTest::newRow("plain") << QStringLiteral("ModernUI") << true;
    QTest::newRow("spaces-inside") << QStringLiteral("Universe Meter") << true;
    QTest::newRow("dots-inside") << QStringLiteral("Addon.v2") << true;
    QTest::newRow("cyrillic") << QString::fromUtf8("Аддон") << true;
    QTest::newRow("parens") << QStringLiteral("Foo (1)") << true;
    QTest::newRow("looks-like-device") << QStringLiteral("COMMON") << true;
    QTest::newRow("console") << QStringLiteral("Console") << true;

    QTest::newRow("empty") << QString() << false;
    QTest::newRow("dot") << QStringLiteral(".") << false;
    QTest::newRow("dotdot") << QStringLiteral("..") << false;
    QTest::newRow("hidden") << QStringLiteral(".staging") << false;
    QTest::newRow("slash") << QStringLiteral("a/b") << false;
    QTest::newRow("backslash") << QStringLiteral("a\\b") << false;
    QTest::newRow("traversal") << QStringLiteral("../Configs") << false;
    QTest::newRow("colon") << QStringLiteral("C:") << false;
    QTest::newRow("stream") << QStringLiteral("Foo:bar") << false;
    QTest::newRow("wildcard") << QStringLiteral("Foo*") << false;
    QTest::newRow("trailing-dot") << QStringLiteral("Foo.") << false;
    QTest::newRow("trailing-space") << QStringLiteral("Foo ") << false;
    QTest::newRow("control") << QStringLiteral("Foo\nBar") << false;
    QTest::newRow("nul-char") << QString(QChar(u'\0')) << false;
    QTest::newRow("device") << QStringLiteral("nul") << false;
    QTest::newRow("device-ext") << QStringLiteral("CON.txt") << false;
    QTest::newRow("com-port") << QStringLiteral("com1") << false;
    QTest::newRow("lpt-port") << QStringLiteral("LPT9.log") << false;
    // Windows reserves the ports with superscript digits too, and the two console names.
    QTest::newRow("com-superscript") << QString::fromUtf8("COM\u00B9") << false;
    QTest::newRow("lpt-superscript") << QString::fromUtf8("lpt\u00B3.txt") << false;
    QTest::newRow("console-in") << QStringLiteral("CONIN$") << false;
    QTest::newRow("console-out") << QStringLiteral("conout$") << false;
    // …but not every digit-like character: this is a name like any other.
    QTest::newRow("com-other-digit") << QString::fromUtf8("COM\u0661") << true;
    QTest::newRow("too-long") << QString(FolderName::kMaxLength + 1, QLatin1Char('a')) << false;
}

void TstFolderName::parse()
{
    QFETCH(QString, raw);
    QFETCH(bool, ok);

    const auto name = FolderName::parse(raw);
    QCOMPARE(name.has_value(), ok);
    if (name)
        QCOMPARE(name->toString(), raw);
}

void TstFolderName::relativePath_data()
{
    QTest::addColumn<QString>("rel");
    QTest::addColumn<bool>("ok");

    QTest::newRow("file") << QStringLiteral("x.lua") << true;
    QTest::newRow("nested") << QStringLiteral("Scripts/Locales/rus.lua") << true;
    QTest::newRow("dotfile") << QStringLiteral(".gitignore") << true;
    QTest::newRow("dot-dir") << QStringLiteral(".github/ci.yml") << true;

    QTest::newRow("empty") << QString() << false;
    QTest::newRow("parent") << QStringLiteral("../x") << false;
    QTest::newRow("inner-parent") << QStringLiteral("a/../../x") << false;
    QTest::newRow("trailing-parent") << QStringLiteral("a/..") << false;
    QTest::newRow("current") << QStringLiteral("a/./b") << false;
    QTest::newRow("absolute") << QStringLiteral("/etc/passwd") << false;
    QTest::newRow("double-slash") << QStringLiteral("a//b") << false;
    QTest::newRow("trailing-slash") << QStringLiteral("a/") << false;
    QTest::newRow("drive") << QStringLiteral("C:/x") << false;
    QTest::newRow("backslash") << QStringLiteral("a\\..\\b") << false;
    QTest::newRow("device") << QStringLiteral("a/NUL") << false;
}

void TstFolderName::relativePath()
{
    QFETCH(QString, rel);
    QFETCH(bool, ok);
    QCOMPARE(isSafeRelativePath(rel), ok);
}

void TstFolderName::budget()
{
    ArchiveIo::ExtractBudget b(10);
    QVERIFY(b.take(4));
    QVERIFY(b.take(6));
    QVERIFY(!b.take(1));
    QVERIFY(!ArchiveIo::ExtractBudget(10).take(-1));
    QVERIFY(ArchiveIo::ExtractBudget(0).take(0));
}

QTEST_GUILESS_MAIN(TstFolderName)
#include "tst_foldername.moc"

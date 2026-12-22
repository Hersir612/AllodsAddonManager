// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/Version.h"

#include <QtTest>

using namespace aam;

class TstVersion : public QObject {
    Q_OBJECT
private slots:
    void compare_data();
    void compare();
    void extractToken_data();
    void extractToken();
};

void TstVersion::compare_data()
{
    QTest::addColumn<QString>("a");
    QTest::addColumn<QString>("b");
    QTest::addColumn<int>("expected"); // -1 less, 0 equivalent, 1 greater, 2 unordered

    QTest::newRow("patch") << "2.1.3" << "2.1.4" << -1;
    QTest::newRow("minor-10-gt-1") << "9.1" << "9.10" << -1;
    QTest::newRow("v-prefix-equal") << "v2.1.4" << "2.1.4" << 0;
    QTest::newRow("rev-numeric") << "r13" << "r9" << 1;
    QTest::newRow("dev-equal") << "dev" << "dev" << 0;
    QTest::newRow("dev-vs-number") << "dev" << "1.0" << 2;
    QTest::newRow("greater") << "3.0.5" << "3.0.4" << 1;
    QTest::newRow("trailing-zero") << "1.2" << "1.2.0" << 0;
    // A build stamp does not fit in 32 bits. It used to be dropped, shifting the
    // following segments left: "1.202401151230.5" compared as "1.5".
    QTest::newRow("timestamp-segment") << "1.202401151230.5" << "1.9.0" << 1;
    QTest::newRow("timestamp-order") << "202401151230" << "202401151231" << -1;
    QTest::newRow("huge-saturates") << "99999999999999999999999" << "5" << 1;
    // GitLab branch mode reports "dev <short commit id>". The digits of a commit
    // id are not a version: two different commits have no order.
    QTest::newRow("dev-commits") << "dev 1a2b3c4" << "dev 9f8e7d6" << 2;
    QTest::newRow("dev-commit-vs-number") << "dev 1a2b3c4" << "1.2" << 2;
    QTest::newRow("dev-same-commit") << "dev 1a2b3c4" << "dev 1a2b3c4" << 0;
    QTest::newRow("dev-all-digit-commit") << "dev 1234567" << "dev 7654321" << 2;
    QTest::newRow("bare-commit") << "1a2b3c4d" << "9f8e7d6c" << 2;
    QTest::newRow("word-is-not-a-commit") << "beta2" << "beta3" << -1;
}

void TstVersion::compare()
{
    QFETCH(QString, a);
    QFETCH(QString, b);
    QFETCH(int, expected);

    const auto c = Version(a).compare(Version(b));
    int got = 2; // unordered
    if (c == std::partial_ordering::less)
        got = -1;
    else if (c == std::partial_ordering::greater)
        got = 1;
    else if (c == std::partial_ordering::equivalent)
        got = 0;
    QCOMPARE(got, expected);
}

void TstVersion::extractToken_data()
{
    QTest::addColumn<QString>("text");
    QTest::addColumn<QString>("expected");

    QTest::newRow("universe-name") << "Universe v.3.4.8" << "3.4.8";
    QTest::newRow("v-no-dot-prefix") << "MyAddon v2.1" << "2.1";
    QTest::newRow("ver-word") << "ver 1.10.2 beta" << "1.10.2";
    QTest::newRow("bare-dotted") << "Cool Addon 3.0.1" << "3.0.1";
    QTest::newRow("prefer-v-tagged") << "build 2024, v1.2.3" << "1.2.3";
    QTest::newRow("bare-int-ignored") << "Edition 2024" << QString();
    QTest::newRow("no-number") << "dev build" << QString();
}

void TstVersion::extractToken()
{
    QFETCH(QString, text);
    QFETCH(QString, expected);
    QCOMPARE(extractVersionToken(text), expected);
}

QTEST_GUILESS_MAIN(TstVersion)
#include "tst_version.moc"

#include "QGCVersionCheckTest.h"

#include <QtCore/QString>

#include "QGCVersionCheck.h"

void QGCVersionCheckTest::_newerVersionDetected_data()
{
    QTest::addColumn<QString>("current");
    QTest::addColumn<QString>("latest");
    QTest::addColumn<bool>("expected");

    QTest::newRow("newer patch") << "v5.1.2" << "v5.1.3" << true;
    QTest::newRow("newer minor") << "v5.1.9" << "v5.2.0" << true;
    QTest::newRow("newer major") << "v4.9.9" << "v5.0.0" << true;
    QTest::newRow("numeric not lexical") << "v5.9.0" << "v5.10.0" << true;
    QTest::newRow("equal") << "v5.1.2" << "v5.1.2" << false;
    QTest::newRow("older") << "v5.2.0" << "v5.1.9" << false;
    QTest::newRow("suffixed current") << "v5.1.2-45-gabcdef" << "v5.1.3" << true;
    QTest::newRow("unparseable latest") << "v5.1.2" << "garbage" << false;
    QTest::newRow("unparseable current") << "garbage" << "v5.1.3" << false;
    QTest::newRow("missing v prefix") << "5.1.2" << "v5.1.3" << false;
    QTest::newRow("leading garbage") << "v5.1.2" << "xv5.1.3" << false;
    QTest::newRow("leading whitespace") << "v5.1.2" << " v5.1.3" << true;
    QTest::newRow("empty latest") << "v5.1.2" << "" << false;
    QTest::newRow("beta newer") << "v5.2.0-beta.2" << "v5.2.0-beta.3" << true;
    QTest::newRow("beta numeric not lexical") << "v5.2.0-beta.9" << "v5.2.0-beta.10" << true;
    QTest::newRow("beta equal") << "v5.2.0-beta.2" << "v5.2.0-beta.2" << false;
    QTest::newRow("beta older") << "v5.2.0-beta.3" << "v5.2.0-beta.2" << false;
    QTest::newRow("beta then next patch") << "v5.2.0-beta.3" << "v5.2.1" << true;
    QTest::newRow("beta to its release") << "v5.2.0-beta.3" << "v5.2.0" << true;
    QTest::newRow("release to its beta") << "v5.2.0" << "v5.2.0-beta.3" << false;
    QTest::newRow("next beta to older release") << "v5.2.1-beta.1" << "v5.2.0" << false;
    QTest::newRow("release to next beta") << "v5.2.0" << "v5.2.1-beta.1" << true;
    QTest::newRow("beta unreadable file") << "v5.2.0-beta.2" << "<html>404</html>" << false;
    QTest::newRow("beta empty file") << "v5.2.0-beta.2" << "" << false;
}

void QGCVersionCheckTest::_newerVersionDetected()
{
    QFETCH(QString, current);
    QFETCH(QString, latest);
    QFETCH(bool, expected);

    QCOMPARE(QGCVersionCheck::isNewerVersion(current, latest), expected);
}

void QGCVersionCheckTest::_notifyOncePerVersion_data()
{
    QTest::addColumn<QString>("latest");
    QTest::addColumn<QString>("lastNotified");
    QTest::addColumn<bool>("expected");

    QTest::newRow("never notified") << "v5.2.0" << "" << true;
    QTest::newRow("already notified") << "v5.2.0" << "v5.2.0" << false;
    QTest::newRow("newer than notified") << "v5.3.0" << "v5.2.0" << true;
    QTest::newRow("older than notified") << "v5.1.0" << "v5.2.0" << false;
    QTest::newRow("corrupt setting") << "v5.2.0" << "junk" << true;
    QTest::newRow("unparseable latest") << "junk" << "" << false;
    QTest::newRow("beta never notified") << "v5.2.0-beta.3" << "" << true;
    QTest::newRow("beta newer than notified") << "v5.2.0-beta.3" << "v5.2.0-beta.2" << true;
    QTest::newRow("beta numeric not lexical") << "v5.2.0-beta.10" << "v5.2.0-beta.9" << true;
    QTest::newRow("release after notified beta") << "v5.2.0" << "v5.2.0-beta.3" << true;
    QTest::newRow("beta after notified release") << "v5.2.0-beta.3" << "v5.2.0" << false;
    QTest::newRow("beta already notified") << "v5.2.0-beta.3" << "v5.2.0-beta.3" << false;
    QTest::newRow("beta unreadable file") << "<html>404</html>" << "v5.2.0-beta.2" << false;
}

void QGCVersionCheckTest::_notifyOncePerVersion()
{
    QFETCH(QString, latest);
    QFETCH(QString, lastNotified);
    QFETCH(bool, expected);

    QCOMPARE(QGCVersionCheck::shouldNotify(latest, lastNotified), expected);
}

UT_REGISTER_TEST(QGCVersionCheckTest, TestLabel::Unit, TestLabel::Utilities)

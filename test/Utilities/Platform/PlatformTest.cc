#include "PlatformTest.h"

#include <optional>

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QScopeGuard>
#include <QtQuick/QQuickGraphicsConfiguration>
#include <QtQuick/QQuickWindow>

#include "Fixtures/RAIIFixtures.h"
#include "GraphicsSetup.h"
#include "Platform.h"
#include "QGCCommandLineParser.h"
#include "UnitTest.h"
#include "qgc_version.h"

#if !defined(Q_OS_ANDROID) && !defined(Q_OS_IOS)
void PlatformTest::_testCheckSingleInstanceAllowMultiple()
{
    // When allowMultiple is true, should always return true (allow running)
    QVERIFY(Platform::checkSingleInstance(true));
    // Call multiple times to ensure it's consistent
    QVERIFY(Platform::checkSingleInstance(true));
    QVERIFY(Platform::checkSingleInstance(true));
}

void PlatformTest::_testCheckSingleInstanceBlocks()
{
    const QString lockKey = QStringLiteral("%1 RunGuardKey").arg(QLatin1String(QGC_APP_NAME));
    TestFixtures::SingleInstanceLockFixture heldLock(lockKey);
    if (!heldLock.isLocked()) {
        QSKIP("Single-instance lock is already held by another process.");
    }

    // With the lock already held, Platform guard should refuse startup.
    QVERIFY(!Platform::checkSingleInstance(false));
}
#endif  // !Q_OS_ANDROID && !Q_OS_IOS
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
void PlatformTest::_testIsRunningAsRootNormal()
{
    // In normal test execution, we should NOT be running as root
    // If tests are run as root, this test will fail (which is intentional -
    // running tests as root is discouraged)
    QVERIFY2(!Platform::isRunningAsRoot(), "Tests should not be run as root. Running QGC as root is dangerous.");
}
#endif  // Q_OS_LINUX && !Q_OS_ANDROID

#if defined(QGC_UNITTEST_BUILD)
void PlatformTest::_testInitializeSetsUnitTestEnvironment()
{
    TestFixtures::EnvVarFixture restoreConsole("QT_ASSUME_STDERR_HAS_CONSOLE");
    TestFixtures::EnvVarFixture restoreLogging("QT_FORCE_STDERR_LOGGING");
    TestFixtures::EnvVarFixture restoreQpa("QT_QPA_PLATFORM");

    (void) qunsetenv("QT_ASSUME_STDERR_HAS_CONSOLE");
    (void) qunsetenv("QT_FORCE_STDERR_LOGGING");
    (void) qunsetenv("QT_QPA_PLATFORM");

    QGCCommandLineParser::CommandLineParseResult args;
    args.runningUnitTests = true;
    args.allowMultiple = true;

    char appName[] = "qgc-unit-test";
    char* argv[] = {appName};
    const std::optional<int> initResult = Platform::initialize(1, argv, args);

    QVERIFY(!initResult.has_value());
#if defined(Q_OS_UNIX) && !defined(Q_OS_ANDROID)
    // Platform::initialize sets both only on Unix other than Android.
    QCOMPARE(qgetenv("QT_ASSUME_STDERR_HAS_CONSOLE"), QByteArray("1"));
    QCOMPARE(qgetenv("QT_FORCE_STDERR_LOGGING"), QByteArray("1"));
#else
    QVERIFY(!qEnvironmentVariableIsSet("QT_ASSUME_STDERR_HAS_CONSOLE"));
    QVERIFY(!qEnvironmentVariableIsSet("QT_FORCE_STDERR_LOGGING"));
#endif
    QCOMPARE(qgetenv("QT_QPA_PLATFORM"), QByteArray("offscreen"));
}

void PlatformTest::_testInitializeTurnsOffVideoToolboxDecoding()
{
    TestFixtures::EnvVarFixture restoreDecoders("QT_FFMPEG_DECODING_HW_DEVICE_TYPES");
    TestFixtures::EnvVarFixture restoreConsole("QT_ASSUME_STDERR_HAS_CONSOLE");
    TestFixtures::EnvVarFixture restoreLogging("QT_FORCE_STDERR_LOGGING");
    TestFixtures::EnvVarFixture restoreQpa("QT_QPA_PLATFORM");

    QGCCommandLineParser::CommandLineParseResult args;
    args.runningUnitTests = true;
    args.allowMultiple = true;
    char appName[] = "qgc-unit-test";
    char* argv[] = {appName};

    (void) qunsetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES");
    QVERIFY(!Platform::initialize(1, argv, args).has_value());
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS)
    QCOMPARE(qgetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES"), QByteArray(","));
#else
    QVERIFY(!qEnvironmentVariableIsSet("QT_FFMPEG_DECODING_HW_DEVICE_TYPES"));
#endif

    // A value set before launch wins
    (void) qputenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES", "videotoolbox");
    QVERIFY(!Platform::initialize(1, argv, args).has_value());
    QCOMPARE(qgetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES"), QByteArray("videotoolbox"));
}
#endif

#if defined(QGC_UNITTEST_BUILD) && defined(Q_OS_WIN)
void PlatformTest::_testInitializeSwRastRequestsSoftwareDevice()
{
    TestFixtures::EnvVarFixture restoreSoftware("QSG_RHI_PREFER_SOFTWARE_RENDERER");
    (void) qunsetenv("QSG_RHI_PREFER_SOFTWARE_RENDERER");
    const bool hadSoftwareGl = QCoreApplication::testAttribute(Qt::AA_UseSoftwareOpenGL);
    // Qt warns when GL attributes change after app creation, so only restore on a real change.
    const auto restoreSoftwareGl = qScopeGuard([hadSoftwareGl]() {
        if (QCoreApplication::testAttribute(Qt::AA_UseSoftwareOpenGL) != hadSoftwareGl) {
            QCoreApplication::setAttribute(Qt::AA_UseSoftwareOpenGL, hadSoftwareGl);
        }
    });

    QGCCommandLineParser::CommandLineParseResult args;
    args.allowMultiple = true;
    args.useSwRast = true;

    char appName[] = "qgc-unit-test";
    char* argv[] = {appName};
    const std::optional<int> initResult = Platform::initialize(1, argv, args);

    QVERIFY(!initResult.has_value());
    QCOMPARE(qgetenv("QSG_RHI_PREFER_SOFTWARE_RENDERER"), QByteArray("1"));
    // Qt 6 ships no opengl32sw.dll, so forcing software GL would silently land on the hardware GL driver.
    QVERIFY(!QCoreApplication::testAttribute(Qt::AA_UseSoftwareOpenGL));
}
#endif

void PlatformTest::_testGraphicsSetupConfiguresFirstWindowOnCreation()
{
    TestFixtures::EnvVarFixture restoreCache("QGC_RHI_PIPELINE_CACHE");
    qunsetenv("QGC_RHI_PIPELINE_CACHE");

    // Android shows the root window, initializing its scene graph, while the QML loads; the configuration must land
    // when the window's surface is created, and only on that first window.
    GraphicsSetup::configureMainWindowOnCreation();
    QQuickWindow first;
    QVERIFY(first.graphicsConfiguration().pipelineCacheSaveFile().isEmpty());
    first.create();
    QVERIFY(first.graphicsConfiguration().pipelineCacheSaveFile().endsWith(QStringLiteral("qgc_rhi_pipeline.cache")));

    QQuickWindow second;
    second.create();
    QVERIFY(second.graphicsConfiguration().pipelineCacheSaveFile().isEmpty());
}

UT_REGISTER_TEST(PlatformTest, TestLabel::Unit, TestLabel::Utilities)

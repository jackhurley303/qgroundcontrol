#include "LogViewerServiceUITest.h"

#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

#include <ulog_cpp/writer.hpp>

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopedValueRollback>
#include <QtGui/QGuiApplication>
#include <QtPositioning/QGeoCoordinate>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "HostServices/QGCLogViewerServiceImpl.h"
#include "LinkManager.h"
#include "LogReplayLink.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "QGCFileDialogController.h"
#include "SyntheticTlog.h"

UT_REGISTER_TEST(LogViewerServiceUITest, TestLabel::Integration)

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

QQuickItem* findItemWhere(QQuickItem* root, const std::function<bool(QQuickItem*)>& matches)
{
    if (matches(root)) {
        return root;
    }
    const QList<QQuickItem*> children = root->childItems();
    for (QQuickItem* const child : children) {
        if (QQuickItem* const found = findItemWhere(child, matches)) {
            return found;
        }
    }
    return nullptr;
}

template <typename T>
void appendValue(std::vector<uint8_t>& bytes, T value)
{
    const size_t offset = bytes.size();
    bytes.resize(offset + sizeof(T));
    memcpy(bytes.data() + offset, &value, sizeof(T));
}

}  // namespace

void LogViewerServiceUITest::init()
{
    QmlUITestBase::init();
    // The offscreen platform, which has no window order and no GPU
    ignoreLogMessage("default", QtWarningMsg, QRegularExpression(QStringLiteral("This plugin does not support (raise|propagateSizeHints)\\(\\)|^No MTLDevice$")));
    // The page clears its log parser while it is destroyed. The charts and the map then queue updates which run too late.
    ignoreLogMessage("default", QtWarningMsg, QRegularExpression(QStringLiteral("attempted to evaluate a function in an invalid context")));
    ignoreLogMessage(
        "default", QtWarningMsg, QRegularExpression(QStringLiteral("LogViewer(Map|Chart)\\.qml:\\d+: TypeError: .* is not a function \\(exception occurred during delayed")));
    // The replayed vehicle has no component information
    ignoreLogMessage("ComponentInformation.RequestMetaDataTypeStateMachine", QtWarningMsg, QRegularExpression(QStringLiteral("failed to load metadata")));

    QVERIFY(_logDir.isValid());
    // The middle of the first log is 15 s, of the second one 45 s
    QVERIFY(_writeULog(QStringLiteral("first.ulg"), 10, 20));
    QVERIFY(_writeULog(QStringLiteral("second.ulg"), 40, 50));
    QFile broken(_path(QStringLiteral("broken.ulg")));
    QVERIFY(broken.open(QIODevice::WriteOnly) && (broken.write("not a log") > 0));
    QFile telemetry(_path(QStringLiteral("flight.tlog")));
    QVERIFY(telemetry.open(QIODevice::WriteOnly) && (telemetry.write(SyntheticTlog::canonicalFlight()) > 0));
}

void LogViewerServiceUITest::cleanup()
{
    _disconnectLinks();
    QmlUITestBase::cleanup();
}

QString LogViewerServiceUITest::_path(const QString& fileName) const
{
    return QDir(_logDir.path()).filePath(fileName);
}

bool LogViewerServiceUITest::_writeULog(const QString& fileName, int fromSecs, int toSecs) const
{
    QByteArray bytes;
    ulog_cpp::Writer writer([&bytes](const uint8_t* data, int length) { bytes.append(reinterpret_cast<const char*>(data), length); });
    writer.fileHeader(ulog_cpp::FileHeader{0});
    writer.messageFormat(ulog_cpp::MessageFormat{
        "vehicle_global_position",
        {ulog_cpp::Field{"uint64_t", "timestamp"}, ulog_cpp::Field{"double", "lat"}, ulog_cpp::Field{"double", "lon"}, ulog_cpp::Field{"float", "alt"}}});
    writer.headerComplete();
    writer.addLoggedMessage(ulog_cpp::AddLoggedMessage{0, 1, "vehicle_global_position"});
    for (int secs = fromSecs; secs <= toSecs; secs++) {
        std::vector<uint8_t> sample;
        appendValue(sample, static_cast<uint64_t>(secs) * 1000000ULL);
        appendValue(sample, 64.13 + (secs * 0.001));
        appendValue(sample, -21.9);
        appendValue(sample, 50.0f + static_cast<float>(secs));
        writer.data(ulog_cpp::Data{1, std::move(sample)});
    }

    QFile file(_path(fileName));
    return file.open(QIODevice::WriteOnly) && (file.write(bytes) == bytes.size());
}

QQuickWindow* LogViewerServiceUITest::_openAndWait(QGCLogViewerService& service, const QString& fileName)
{
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    if (!service.openLog(_path(fileName))) {
        QTest::qFail("openLog refused the log", __FILE__, __LINE__);
        return nullptr;
    }
    if (!QTest::qWaitFor([&openedSpy] { return !openedSpy.isEmpty(); }, TestTimeout::mediumMs())) {
        QTest::qFail("logOpened not emitted", __FILE__, __LINE__);
        return nullptr;
    }
    const QList<QQuickWindow*> windows = _logWindows();
    if (windows.isEmpty()) {
        QTest::qFail("No Log Viewer window", __FILE__, __LINE__);
        return nullptr;
    }
    return windows.last();
}

QPointer<LogReplayLink> LogViewerServiceUITest::_openTelemetryAndWait(QGCLogViewerService& service)
{
    if (!_openAndWait(service, QStringLiteral("flight.tlog"))) {
        return nullptr;
    }
    if (!_waitForVehicle(true)) {
        QTest::qFail("The replay created no vehicle", __FILE__, __LINE__);
        return nullptr;
    }
    return _onlyReplay();
}

LogReplayLink* LogViewerServiceUITest::_onlyReplay()
{
    const QList<SharedLinkInterfacePtr> links = LinkManager::instance()->links();
    return (links.count() == 1) ? qobject_cast<LogReplayLink*>(links.first().get()) : nullptr;
}

bool LogViewerServiceUITest::_waitForVehicle(bool present)
{
    return QTest::qWaitFor([present] { return (MultiVehicleManager::instance()->activeVehicle() != nullptr) == present; }, TestTimeout::mediumMs());
}

QList<QQuickWindow*> LogViewerServiceUITest::_logWindows() const
{
    QList<QQuickWindow*> windows;
    const QWindowList allWindows = QGuiApplication::allWindows();
    for (QWindow* const window : allWindows) {
        QQuickWindow* const quickWindow = qobject_cast<QQuickWindow*>(window);
        if (quickWindow && (quickWindow != _window) && quickWindow->isVisible() && _chart(quickWindow)) {
            windows.append(quickWindow);
        }
    }
    return windows;
}

QQuickItem* LogViewerServiceUITest::_chart(QQuickWindow* window, bool altitudeChart)
{
    return findItemWhere(window->contentItem(), [altitudeChart](QQuickItem* item) {
        if (item->metaObject()->indexOfProperty("markerXValue") < 0) {
            return false;
        }
        bool inAltitudeChart = false;
        for (const QQuickItem* parent = item; parent; parent = parent->parentItem()) {
            inAltitudeChart |= (parent->metaObject()->indexOfProperty("altFieldName") >= 0);
        }
        return inAltitudeChart == altitudeChart;
    });
}

double LogViewerServiceUITest::_cursorTime(QQuickItem* chart)
{
    return (chart && chart->property("markerVisible").toBool()) ? chart->property("markerXValue").toDouble() : kNaN;
}

bool LogViewerServiceUITest::_clickText(QQuickWindow* window, const QString& text)
{
    // Not a mouse click: the window of a log that still loads has no layout yet
    QQuickItem* const button = findItemWhere(window->contentItem(), [&text](QQuickItem* item) {
        return item->isVisible() && item->isEnabled() && item->inherits("QQuickAbstractButton") && (item->property("text").toString() == text);
    });
    return button && QMetaObject::invokeMethod(button, "click");
}

bool LogViewerServiceUITest::_clickItem(QQuickWindow* window, QQuickItem* item, qreal fractionX, qreal fractionY)
{
    if (!item) {
        return false;
    }
    const QScopedValueRollback<QQuickWindow*> clickedWindow(_window, window);
    return _clickItemAt(item, fractionX, fractionY, item->objectName());
}

bool LogViewerServiceUITest::_dialogVisible(QQuickWindow* window)
{
    return findItemWhere(window->contentItem(), [](QQuickItem* item) { return item->isVisible() && (item->objectName() == QStringLiteral("popupDialog_title")); });
}

void LogViewerServiceUITest::_drainEvents()
{
    for (int i = 0; i < 20; i++) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}

void LogViewerServiceUITest::_disconnectLinks()
{
    LinkManager::instance()->disconnectAll();
    QTRY_VERIFY_WITH_TIMEOUT(LinkManager::instance()->links().isEmpty() && !MultiVehicleManager::instance()->activeVehicle(), TestTimeout::mediumMs());
}

void LogViewerServiceUITest::_cursorFollowsHost()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy failedSpy(&service, &QGCLogViewerService::openFailed);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);

    QVERIFY(service.openLog(_path(QStringLiteral("first.ulg"))));
    QVERIFY(service.isOpen());
    service.setCursorTime(12.5);
    QVERIFY(openedSpy.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(openedSpy.count(), 1, TestTimeout::mediumMs());
    QCOMPARE(openedSpy.first().first().toString(), _path(QStringLiteral("first.ulg")));

    QCOMPARE(_logWindows().count(), 1);
    QQuickItem* const chart = _chart(_logWindows().first());
    QVERIFY(chart);
    QCOMPARE(_cursorTime(chart), 12.5);
    _drainEvents();
    QCOMPARE(_cursorTime(chart), 12.5);

    // Both ends of the log are in it
    for (const double secs : {10.0, 17.25, 20.0}) {
        service.setCursorTime(secs);
        QCOMPARE(_cursorTime(chart), secs);
    }
    for (const double secs : {kNaN, 9.9, 20.1, std::numeric_limits<double>::infinity()}) {
        service.setCursorTime(secs);
        QVERIFY2(std::isnan(_cursorTime(chart)), qPrintable(QString::number(secs)));
        _drainEvents();
        QVERIFY(std::isnan(_cursorTime(chart)));
        service.setCursorTime(13.0);
        QCOMPARE(_cursorTime(chart), 13.0);
    }

    // The next log forgets the time and starts in its middle
    QVERIFY(_openAndWait(service, QStringLiteral("second.ulg")));
    _drainEvents();
    QCOMPARE(_logWindows().count(), 1);
    QCOMPARE(_cursorTime(chart), 45.0);

    QCOMPARE(openedSpy.count(), 2);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(closedSpy.count(), 0);
}

void LogViewerServiceUITest::_reopenFromClosedDuringLoad()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy failedSpy(&service, &QGCLogViewerService::openFailed);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);
    const QString path = _path(QStringLiteral("first.ulg"));
    bool openInSlot = true;
    bool reopened = false;
    (void) connect(&service, &QGCLogViewerService::closed, &service, [&] {
        openInSlot = service.isOpen();
        reopened = service.openLog(path);
        service.setCursorTime(18.0);
    });

    QVERIFY(service.openLog(path));
    QPointer<QQuickWindow> firstWindow = _logWindows().value(0);
    QVERIFY(firstWindow);
    QVERIFY(firstWindow->close());

    QCOMPARE(closedSpy.count(), 1);
    QVERIFY(!openInSlot);
    QVERIFY(reopened);
    QVERIFY(service.isOpen());
    QTRY_COMPARE_WITH_TIMEOUT(openedSpy.count(), 1, TestTimeout::mediumMs());
    QTRY_VERIFY(!firstWindow);
    _drainEvents();
    QCOMPARE(openedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(closedSpy.count(), 1);
    QCOMPARE(_logWindows().count(), 1);
    QCOMPARE(_cursorTime(_chart(_logWindows().first())), 18.0);
}

void LogViewerServiceUITest::_secondOpenDuringLoadWins_data()
{
    QTest::addColumn<QString>("first");
    QTest::addColumn<QString>("second");
    QTest::addColumn<double>("middle");

    QTest::newRow("another log") << QStringLiteral("first.ulg") << QStringLiteral("second.ulg") << 45.0;
    QTest::newRow("same log") << QStringLiteral("first.ulg") << QStringLiteral("first.ulg") << 15.0;
    QTest::newRow("after a broken log") << QStringLiteral("broken.ulg") << QStringLiteral("second.ulg") << 45.0;
}

void LogViewerServiceUITest::_secondOpenDuringLoadWins()
{
    QFETCH(QString, first);
    QFETCH(QString, second);
    QFETCH(double, middle);

    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy failedSpy(&service, &QGCLogViewerService::openFailed);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);

    QVERIFY(service.openLog(_path(first)));
    service.setCursorTime(11.0);
    QQuickWindow* const window = _logWindows().value(0);
    QVERIFY(window);
    QVERIFY(service.openLog(_path(second)));

    QTRY_COMPARE_WITH_TIMEOUT(openedSpy.count(), 1, TestTimeout::mediumMs());
    _drainEvents();
    QCOMPARE(openedSpy.count(), 1);
    QCOMPARE(openedSpy.first().first().toString(), _path(second));
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(closedSpy.count(), 0);
    QCOMPARE(_logWindows(), QList<QQuickWindow*>{window});
    QCOMPARE(_cursorTime(_chart(window)), middle);
    QVERIFY(!_dialogVisible(window));
}

void LogViewerServiceUITest::_brokenLogFailsOnce()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy failedSpy(&service, &QGCLogViewerService::openFailed);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);

    QVERIFY(service.openLog(_path(QStringLiteral("broken.ulg"))));
    QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, TestTimeout::mediumMs());
    _drainEvents();
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(failedSpy.first().at(0).toString(), _path(QStringLiteral("broken.ulg")));
    QVERIFY(!failedSpy.first().at(1).toString().isEmpty());
    QCOMPARE(openedSpy.count(), 0);
    QVERIFY(service.isOpen());
    QQuickWindow* const window = _logWindows().value(0);
    QVERIFY(window);
    QTRY_VERIFY(_dialogVisible(window));
    service.setCursorTime(12.0);
    QVERIFY(std::isnan(_cursorTime(_chart(window))));

    // The message of the broken log does not cover the next one
    QCOMPARE(_openAndWait(service, QStringLiteral("first.ulg")), window);
    QTRY_VERIFY(!_dialogVisible(window));
    service.setCursorTime(12.0);
    QCOMPARE(_cursorTime(_chart(window)), 12.0);
    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(closedSpy.count(), 0);
}

void LogViewerServiceUITest::_userTakesWindow_data()
{
    QTest::addColumn<bool>("clears");
    QTest::addColumn<bool>("duringLoad");
    QTest::addColumn<double>("userCursor");

    QTest::newRow("clears the log") << true << false << kNaN;
    QTest::newRow("opens another log") << false << false << 45.0;
    QTest::newRow("opens another log during the load") << false << true << 45.0;
}

void LogViewerServiceUITest::_userTakesWindow()
{
    QFETCH(bool, clears);
    QFETCH(bool, duringLoad);
    QFETCH(double, userCursor);

    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy failedSpy(&service, &QGCLogViewerService::openFailed);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);

    QVERIFY(service.openLog(_path(QStringLiteral("first.ulg"))));
    QQuickWindow* const userWindow = _logWindows().value(0);
    QVERIFY(userWindow);
    if (!duringLoad) {
        QTRY_COMPARE_WITH_TIMEOUT(openedSpy.count(), 1, TestTimeout::mediumMs());
    }
    if (clears) {
        QVERIFY(_clickText(userWindow, QStringLiteral("Clear")));
    } else {
        QGCFileDialogController::setTestNextFileForAccept(_path(QStringLiteral("second.ulg")));
        QVERIFY(_clickText(userWindow, QStringLiteral("Open .ulg")));
    }

    QTRY_COMPARE(closedSpy.count(), 1);
    QVERIFY(!service.isOpen());
    QQuickItem* const userChart = _chart(userWindow);
    if (!clears) {
        QTRY_COMPARE_WITH_TIMEOUT(_cursorTime(userChart), userCursor, TestTimeout::mediumMs());
    }
    service.setCursorTime(42.0);
    _drainEvents();
    QCOMPARE(_cursorTime(userChart), userCursor);
    QCOMPARE(openedSpy.count(), duringLoad ? 0 : 1);
    QCOMPARE(failedSpy.count(), 0);

    openedSpy.clear();
    QVERIFY(service.openLog(_path(QStringLiteral("first.ulg"))));
    QTRY_COMPARE_WITH_TIMEOUT(openedSpy.count(), 1, TestTimeout::mediumMs());
    QList<QQuickWindow*> windows = _logWindows();
    QCOMPARE(windows.count(), 2);
    QVERIFY(windows.removeOne(userWindow));
    service.setCursorTime(12.0);
    QCOMPARE(_cursorTime(_chart(windows.first())), 12.0);
    QCOMPARE(_cursorTime(userChart), userCursor);

    // The user's window no longer ends a session
    QVERIFY(userWindow->close());
    _drainEvents();
    QCOMPARE(closedSpy.count(), 1);
    QVERIFY(service.isOpen());
}

void LogViewerServiceUITest::_analyzePageStays()
{
    startUI();
    QVERIFY(clickToolSelectDropdownButton(QStringLiteral("toolbar_viewAnalyze")));
    QVERIFY(clickButton(QStringLiteral("analyzeButton_Log Viewer")));
    QTRY_VERIFY(_chart(_window));
    QGCFileDialogController::setTestNextFileForAccept(_path(QStringLiteral("first.ulg")));
    QTRY_VERIFY(_clickText(_window, QStringLiteral("Open .ulg")));
    QQuickItem* const userChart = _chart(_window);
    QTRY_COMPARE_WITH_TIMEOUT(_cursorTime(userChart), 15.0, TestTimeout::mediumMs());

    QGCLogViewerServiceImpl service;
    QVERIFY(!service.isOpen());
    service.setCursorTime(12.0);
    QCOMPARE(_cursorTime(userChart), 15.0);

    QQuickWindow* const window = _openAndWait(service, QStringLiteral("first.ulg"));
    QVERIFY(window);
    service.setCursorTime(12.0);
    _drainEvents();
    QCOMPARE(_cursorTime(_chart(window)), 12.0);
    QCOMPARE(_cursorTime(userChart), 15.0);
    service.closeLog();
    _drainEvents();
    QCOMPARE(_cursorTime(userChart), 15.0);
}

void LogViewerServiceUITest::_mapTabKeepsHostCursor()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QQuickWindow* const window = _openAndWait(service, QStringLiteral("first.ulg"));
    QVERIFY(window);
    service.setCursorTime(12.0);

    QVERIFY(_clickItem(window, findItem(window->contentItem(), QStringLiteral("logViewer_mapTabButton"))));
    QQuickItem* const map = findVisibleItem(window->contentItem(), QStringLiteral("logViewer_map"), TestTimeout::mediumMs());
    QVERIFY(map);
    QQuickItem* const altitudeChart = _chart(window, true);
    QVERIFY(altitudeChart);
    QTRY_VERIFY(altitudeChart->isVisible());
    QTRY_COMPARE(_cursorTime(altitudeChart), 12.0);
    _drainEvents();
    QCOMPARE(_cursorTime(altitudeChart), 12.0);
    QCOMPARE(_cursorTime(_chart(window)), 12.0);
    QVERIFY(map->property("markerVisible").toBool());
    QVERIFY(qAbs(map->property("markerCoordinate").value<QGeoCoordinate>().latitude() - 64.142) < 1e-6);

    service.setCursorTime(18.0);
    QCOMPARE(_cursorTime(altitudeChart), 18.0);
    QVERIFY(qAbs(map->property("markerCoordinate").value<QGeoCoordinate>().latitude() - 64.148) < 1e-6);

    service.setCursorTime(kNaN);
    _drainEvents();
    QVERIFY(std::isnan(_cursorTime(altitudeChart)));
    QVERIFY(!map->property("markerVisible").toBool());

    // A log that loads while the map is shown
    QVERIFY(service.openLog(_path(QStringLiteral("second.ulg"))));
    service.setCursorTime(41.0);
    QTRY_COMPARE_WITH_TIMEOUT(_cursorTime(altitudeChart), 41.0, TestTimeout::mediumMs());
    _drainEvents();
    QCOMPARE(_cursorTime(altitudeChart), 41.0);
    QCOMPARE(_cursorTime(_chart(window)), 41.0);
}

void LogViewerServiceUITest::_mapTabKeepsHiddenCursor()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QQuickWindow* const window = _openAndWait(service, QStringLiteral("first.ulg"));
    QVERIFY(window);
    service.setCursorTime(kNaN);

    // The altitude chart centers a hidden cursor each time that it is shown
    for (int i = 0; i < 2; i++) {
        QVERIFY(_clickItem(window, findItem(window->contentItem(), QStringLiteral("logViewer_mapTabButton"))));
        QQuickItem* const map = findVisibleItem(window->contentItem(), QStringLiteral("logViewer_map"), TestTimeout::mediumMs());
        QVERIFY(map);
        QQuickItem* const altitudeChart = _chart(window, true);
        QVERIFY(altitudeChart);
        QTRY_VERIFY(altitudeChart->isVisible());
        _drainEvents();
        QVERIFY(std::isnan(_cursorTime(altitudeChart)));
        QVERIFY(!map->property("markerVisible").toBool());
        QVERIFY(std::isnan(_cursorTime(_chart(window))));
        QVERIFY(_clickItem(window, findItem(window->contentItem(), QStringLiteral("logViewer_chartingTabButton"))));
        QTRY_VERIFY(!altitudeChart->isVisible());
    }
}

void LogViewerServiceUITest::_userCursorStays_data()
{
    QTest::addColumn<double>("hostTime");

    QTest::newRow("after a time") << 12.0;
    QTest::newRow("after a hidden cursor") << kNaN;
}

void LogViewerServiceUITest::_userCursorStays()
{
    QFETCH(double, hostTime);

    startUI();
    QGCLogViewerServiceImpl service;
    QQuickWindow* const window = _openAndWait(service, QStringLiteral("first.ulg"));
    QVERIFY(window);
    QQuickItem* const chart = _chart(window);
    QQuickItem* const altitudeChart = _chart(window, true);
    QVERIFY(chart && altitudeChart);
    const auto clickCollapseButton = [this, window](const QString& icon) {
        return _clickItem(window, findItemWhere(window->contentItem(), [&icon](QQuickItem* item) {
                              return item->isVisible() && item->inherits("QQuickAbstractButton") && item->property("iconSource").toString().endsWith(icon);
                          }));
    };

    // The user moves the cursor in the main chart, then opens the Map tab
    service.setCursorTime(hostTime);
    QVERIFY(_clickItem(window, chart, 0.75));
    const double mainTime = _cursorTime(chart);
    QVERIFY2((mainTime > 15.5) && (mainTime < 20.0), qPrintable(QString::number(mainTime)));
    QVERIFY(_clickItem(window, findItem(window->contentItem(), QStringLiteral("logViewer_mapTabButton"))));
    QTRY_VERIFY(altitudeChart->isVisible());
    _drainEvents();
    QCOMPARE(_cursorTime(chart), mainTime);
    QCOMPARE(_cursorTime(altitudeChart), mainTime);
    QQuickItem* const map = findVisibleItem(window->contentItem(), QStringLiteral("logViewer_map"), TestTimeout::mediumMs());
    QVERIFY(map);
    QVERIFY(map->property("markerVisible").toBool());

    // The user moves the cursor in the altitude chart, then collapses and expands it. The end of the axis is later than the log.
    service.setCursorTime(hostTime);
    QVERIFY(_clickItem(window, altitudeChart, 0.99));
    const double altitudeTime = _cursorTime(altitudeChart);
    QVERIFY2(altitudeTime > 20.0, qPrintable(QString::number(altitudeTime)));
    QVERIFY(clickCollapseButton(QStringLiteral("chevron-double-down.svg")));
    QTRY_VERIFY(!altitudeChart->isVisible());
    QVERIFY(clickCollapseButton(QStringLiteral("chevron-double-up.svg")));
    QTRY_VERIFY(altitudeChart->isVisible());
    _drainEvents();
    QCOMPARE(_cursorTime(chart), altitudeTime);
    QCOMPARE(_cursorTime(altitudeChart), altitudeTime);
    QVERIFY(map->property("markerVisible").toBool());

    service.setCursorTime(13.0);
    _drainEvents();
    QCOMPARE(_cursorTime(chart), 13.0);
    QCOMPARE(_cursorTime(altitudeChart), 13.0);
}

void LogViewerServiceUITest::_raiseKeepsTheLog()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QVERIFY(_openAndWait(service, QStringLiteral("first.ulg")));
    QQuickWindow* const window = _openAndWait(service, QStringLiteral("second.ulg"));
    QVERIFY(window);
    QObject* controller = nullptr;
    for (QQuickItem* item = _chart(window); item && !controller; item = item->parentItem()) {
        controller = item->property("logViewerController").value<QObject*>();
    }
    QVERIFY(controller);
    const QString field = QStringLiteral("vehicle_global_position.alt");
    QVERIFY(QMetaObject::invokeMethod(controller, "setFieldSelected", Q_ARG(QString, field), Q_ARG(bool, true)));
    service.setCursorTime(42.0);
    _drainEvents();
    QCOMPARE(controller->property("selectedFields").toStringList(), QStringList{field});

    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    window->showMinimized();
    QCOMPARE(window->visibility(), QWindow::Minimized);
    service.raiseWindow();
    QCOMPARE(window->visibility(), QWindow::Windowed);
    service.raiseWindow();
    _drainEvents();
    QCOMPARE(_logWindows(), QList<QQuickWindow*>{window});
    QCOMPARE(controller->property("selectedFields").toStringList(), QStringList{field});
    QCOMPARE(controller->property("currentLogPath").toString(), _path(QStringLiteral("second.ulg")));
    QCOMPARE(_cursorTime(_chart(window)), 42.0);
    QCOMPARE(openedSpy.count(), 0);
}

void LogViewerServiceUITest::_raiseWithoutSession()
{
    startUI();
    QGCLogViewerServiceImpl service;
    service.raiseWindow();
    QVERIFY(_logWindows().isEmpty());
    QVERIFY(_openAndWait(service, QStringLiteral("first.ulg")));
    service.closeLog();
    service.raiseWindow();
    _drainEvents();
    QVERIFY(!service.isOpen());
    QVERIFY(_logWindows().isEmpty());
}

void LogViewerServiceUITest::_closeLogEndsSession()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);

    QVERIFY(service.openLog(_path(QStringLiteral("first.ulg"))));
    service.closeLog();
    QCOMPARE(closedSpy.count(), 1);
    QVERIFY(!service.isOpen());
    QVERIFY(_logWindows().isEmpty());
    service.closeLog();
    service.setCursorTime(12.0);
    _drainEvents();
    QCOMPARE(closedSpy.count(), 1);
    QCOMPARE(openedSpy.count(), 0);
}

void LogViewerServiceUITest::_mainWindowDestroyed()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);
    const QString path = _path(QStringLiteral("first.ulg"));
    bool openInSlot = true;
    bool reopened = true;
    (void) connect(&service, &QGCLogViewerService::closed, &service, [&] {
        openInSlot = service.isOpen();
        reopened = service.openLog(path);
        service.setCursorTime(12.0);
        service.closeLog();
    });
    QVERIFY(_openAndWait(service, QStringLiteral("first.ulg")));

    destroyUIEngine();
    QCOMPARE(closedSpy.count(), 1);
    QVERIFY(!openInSlot);
    QVERIFY(!reopened);
    QVERIFY(!service.isOpen());
    QVERIFY(!service.openLog(path));
    QCOMPARE(closedSpy.count(), 1);
}

void LogViewerServiceUITest::_refusedPaths()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QVERIFY(QFile::copy(_path(QStringLiteral("first.ulg")), _path(QStringLiteral("UPPER.ULG"))));
    QVERIFY(QFile::copy(_path(QStringLiteral("first.ulg")), _path(QStringLiteral("notes.txt"))));
    QVERIFY(QDir(_logDir.path()).mkpath(QStringLiteral("folder.ulg")));
    const QStringList refused{QString(), _path(QStringLiteral("missing.ulg")), _path(QStringLiteral("notes.txt")), _path(QStringLiteral("folder.ulg"))};

    for (const QString& path : refused) {
        QVERIFY2(!service.openLog(path), qPrintable(path));
        QVERIFY(!service.isOpen());
    }
    QVERIFY(_logWindows().isEmpty());

    QQuickWindow* const window = _openAndWait(service, QStringLiteral("UPPER.ULG"));
    QVERIFY(window);
    service.setCursorTime(12.0);
    for (const QString& path : refused) {
        QVERIFY2(!service.openLog(path), qPrintable(path));
    }
    _drainEvents();
    QVERIFY(service.isOpen());
    QCOMPARE(openedSpy.count(), 1);
    QCOMPARE(_cursorTime(_chart(window)), 12.0);
}

void LogViewerServiceUITest::_replayLink()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QPointer<LogReplayLink> link = LinkManager::instance()->startLogReplay(_path(QStringLiteral("flight.tlog")));
    QVERIFY(link);
    QVERIFY(!MultiVehicleManager::instance()->activeVehicle());

    QVERIFY(!service.openLog(_path(QStringLiteral("flight.tlog"))));
    QVERIFY(!service.isOpen());
    QVERIFY(_waitForVehicle(true));
    QVERIFY(_openAndWait(service, QStringLiteral("first.ulg")));
    service.closeLog();
    _drainEvents();
    QVERIFY(link);
    QVERIFY(link->isConnected());
}

void LogViewerServiceUITest::_telemetryLog()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy openedSpy(&service, &QGCLogViewerService::logOpened);
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);
    const QString path = _path(QStringLiteral("flight.tlog"));

    QVERIFY(service.openLog(path));
    QCOMPARE(openedSpy.count(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(openedSpy.count(), 1, TestTimeout::mediumMs());
    QCOMPARE(openedSpy.first().first().toString(), path);
    QCOMPARE(LinkManager::instance()->links().count(), 1);
    const SharedLinkInterfacePtr link = LinkManager::instance()->links().first();
    QVERIFY(link->isLogReplay());
    service.setCursorTime(1.0);
    QVERIFY(!service.openLog(path));
    QVERIFY(service.isOpen());

    service.closeLog();
    QCOMPARE(closedSpy.count(), 1);
}

void LogViewerServiceUITest::_replayEndsWithSession_data()
{
    QTest::addColumn<QString>("end");
    QTest::addColumn<int>("closedCount");

    QTest::newRow("window closes") << QStringLiteral("window") << 1;
    QTest::newRow("closeLog") << QStringLiteral("closeLog") << 1;
    QTest::newRow("openLog replaces it") << QStringLiteral("openLog") << 0;
    QTest::newRow("user clears it") << QStringLiteral("clear") << 1;
    QTest::newRow("user opens another log") << QStringLiteral("userOpens") << 1;
    QTest::newRow("user interface is destroyed") << QStringLiteral("engine") << 1;
    QTest::newRow("service is destroyed") << QStringLiteral("service") << 0;
}

void LogViewerServiceUITest::_replayEndsWithSession()
{
    QFETCH(QString, end);
    QFETCH(int, closedCount);

    startUI();
    auto service = std::make_unique<QGCLogViewerServiceImpl>();
    QSignalSpy closedSpy(service.get(), &QGCLogViewerService::closed);
    const QPointer<LogReplayLink> link = _openTelemetryAndWait(*service);
    QVERIFY(link);
    QQuickWindow* const window = _logWindows().value(0);
    QVERIFY(window);

    if (end == QStringLiteral("window")) {
        QVERIFY(window->close());
    } else if (end == QStringLiteral("closeLog")) {
        service->closeLog();
    } else if (end == QStringLiteral("openLog")) {
        QVERIFY(_openAndWait(*service, QStringLiteral("first.ulg")));
    } else if (end == QStringLiteral("clear")) {
        QVERIFY(_clickText(window, QStringLiteral("Clear")));
    } else if (end == QStringLiteral("userOpens")) {
        QGCFileDialogController::setTestNextFileForAccept(_path(QStringLiteral("second.ulg")));
        QVERIFY(_clickText(window, QStringLiteral("Open .ulg")));
    } else if (end == QStringLiteral("engine")) {
        destroyUIEngine();
    } else {
        service.reset();
    }

    QTRY_VERIFY_WITH_TIMEOUT(!link, TestTimeout::mediumMs());
    QVERIFY(_waitForVehicle(false));
    QVERIFY(LinkManager::instance()->links().isEmpty());
    QCOMPARE(closedSpy.count(), closedCount);
    if (service && (end != QStringLiteral("engine"))) {
        QVERIFY(_openTelemetryAndWait(*service));
    }
}

void LogViewerServiceUITest::_replayEndsBeforeSession()
{
    startUI();
    QGCLogViewerServiceImpl service;
    const QPointer<LogReplayLink> link = _openTelemetryAndWait(service);
    QVERIFY(link);

    // As the Comm Links page and the replay bar do it
    link->disconnect();
    QTRY_VERIFY_WITH_TIMEOUT(!link, TestTimeout::mediumMs());
    QVERIFY(_waitForVehicle(false));
    QVERIFY(service.isOpen());

    const QPointer<LogReplayLink> otherLink = LinkManager::instance()->startLogReplay(_path(QStringLiteral("flight.tlog")));
    QVERIFY(_waitForVehicle(true));
    service.closeLog();
    _drainEvents();
    QVERIFY(otherLink);
    QVERIFY(otherLink->isConnected());
}

void LogViewerServiceUITest::_userReplayStays_data()
{
    QTest::addColumn<bool>("inServiceWindow");

    QTest::newRow("in the Analyze view") << false;
    QTest::newRow("in a window that became the user's") << true;
}

void LogViewerServiceUITest::_userReplayStays()
{
    QFETCH(bool, inServiceWindow);

    startUI();
    QGCLogViewerServiceImpl service;
    QQuickWindow* userWindow = _window;
    if (inServiceWindow) {
        QVERIFY(_openTelemetryAndWait(service));
        userWindow = _logWindows().value(0);
        QVERIFY(userWindow);
        QVERIFY(_clickText(userWindow, QStringLiteral("Clear")));
        QVERIFY(_waitForVehicle(false));
    } else {
        QVERIFY(clickToolSelectDropdownButton(QStringLiteral("toolbar_viewAnalyze")));
        QVERIFY(clickButton(QStringLiteral("analyzeButton_Log Viewer")));
        QTRY_VERIFY(_chart(_window));
    }
    QGCFileDialogController::setTestNextFileForAccept(_path(QStringLiteral("flight.tlog")));
    QVERIFY(_clickText(userWindow, QStringLiteral("Open .tlog")));
    QVERIFY(_waitForVehicle(true));
    const QPointer<LogReplayLink> link = _onlyReplay();
    QVERIFY(link);

    QVERIFY(!service.openLog(_path(QStringLiteral("flight.tlog"))));
    QVERIFY(_openAndWait(service, QStringLiteral("first.ulg")));
    QVERIFY(_openAndWait(service, QStringLiteral("second.ulg")));
    service.closeLog();
    if (inServiceWindow) {
        QVERIFY(userWindow->close());
    }
    _drainEvents();
    QVERIFY(link);
    QVERIFY(link->isConnected());
}

void LogViewerServiceUITest::_userOpensTelemetryDuringReplay()
{
    startUI();
    QGCLogViewerServiceImpl service;
    QSignalSpy closedSpy(&service, &QGCLogViewerService::closed);
    const QPointer<LogReplayLink> link = _openTelemetryAndWait(service);
    QVERIFY(link);
    QQuickWindow* const window = _logWindows().value(0);
    QVERIFY(window);

    // The page shows a message and opens no file dialog, so the session goes on
    QVERIFY(_clickText(window, QStringLiteral("Open .tlog")));
    QTRY_VERIFY(_dialogVisible(window));
    _drainEvents();
    QCOMPARE(closedSpy.count(), 0);
    QVERIFY(service.isOpen());
    QCOMPARE(_onlyReplay(), link.data());
    QVERIFY(link->isConnected());
}

void LogViewerServiceUITest::_vehicleConnected()
{
    runWithMockLink([] { return MockLink::startPX4MockLink(); },
                    [this](QPointer<MockLink> /*mockLink*/, Vehicle* /*vehicle*/) {
                        QGCLogViewerServiceImpl service;
                        QVERIFY(!service.openLog(_path(QStringLiteral("flight.tlog"))));
                        QVERIFY(!service.isOpen());
                        QVERIFY(_openAndWait(service, QStringLiteral("first.ulg")));
                        service.closeLog();
                    });
}

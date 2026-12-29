#pragma once

#include <QtCore/QTemporaryDir>

#include "QmlUITestBase.h"

class QGCLogViewerService;
class QQuickItem;
class QQuickWindow;

/// UI tests for the Log Viewer host service: the real page in its own window, driven through QGCLogViewerService.
class LogViewerServiceUITest : public QmlUITestBase
{
    Q_OBJECT

protected slots:
    void init() override;
    void cleanup() override;

private slots:
    void _cursorFollowsHost();
    void _reopenFromClosedDuringLoad();
    void _secondOpenDuringLoadWins_data();
    void _secondOpenDuringLoadWins();
    void _brokenLogFailsOnce();
    void _userTakesWindow_data();
    void _userTakesWindow();
    void _analyzePageStays();
    void _mapTabKeepsHostCursor();
    void _mapTabKeepsHiddenCursor();
    void _userCursorStays_data();
    void _userCursorStays();
    void _closeLogEndsSession();
    void _mainWindowDestroyed();
    void _refusedPaths();
    void _replayLink();
    void _telemetryLog();
    void _vehicleConnected();

private:
    QString _path(const QString& fileName) const;
    /// Writes a ULog with a GPS track and one sample per second in [fromSecs, toSecs]
    bool _writeULog(const QString& fileName, int fromSecs, int toSecs) const;
    /// Opens a log and waits until the window shows it. Returns the window, null (test failed) on error.
    QQuickWindow* _openAndWait(QGCLogViewerService& service, const QString& fileName);

    /// Visible windows other than the main window which show a Log Viewer page
    QList<QQuickWindow*> _logWindows() const;
    static QQuickItem* _chart(QQuickWindow* window, bool altitudeChart = false);
    /// The time under the cursor of the chart, NaN when the chart shows no cursor
    static double _cursorTime(QQuickItem* chart);
    static bool _clickText(QQuickWindow* window, const QString& text);
    bool _clickItem(QQuickWindow* window, QQuickItem* item, qreal fractionX = 0.5, qreal fractionY = 0.5);
    static bool _dialogVisible(QQuickWindow* window);
    /// Runs the calls which are queued now and the ones which they queue
    static void _drainEvents();
    static void _disconnectLinks();

    QTemporaryDir _logDir;
};

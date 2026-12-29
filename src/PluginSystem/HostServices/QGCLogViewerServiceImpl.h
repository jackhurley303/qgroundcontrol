/****************************************************************************
 *
 * (c) 2009-2026 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QPointer>
#include <QtQuick/QQuickWindow>

#include "QGCLogViewerService.h"

class LogReplayLink;

/**
 * @class QGCLogViewerServiceImpl
 * @brief Host implementation of "qgc.logViewer/1" over a window of the Log
 *        Viewer page.
 *
 * MainWindow.qml creates the window, as it does for a page that the user pops
 * out. LogViewerPage.qml holds a control object, which only this class calls.
 * The control object owns the state of the load and of the cursor. The replay link
 * of a .tlog belongs to LinkManager. This class only ends the one that it started.
 */
class QGCLogViewerServiceImpl : public QGCLogViewerService
{
    Q_OBJECT

public:
    explicit QGCLogViewerServiceImpl(QObject* parent = nullptr);
    ~QGCLogViewerServiceImpl() override;

    bool openLog(const QString& path) override;
    void setCursorTime(double secs) override;
    void raiseWindow() override;
    void closeLog() override;
    bool isOpen() const override;

private slots:
    void _pageOpened();
    void _pageFailed(const QString& reason);
    void _endSession();
    void _windowDestroyed();

private:
    bool _createWindow();
    void _detachWindow();
    void _endReplay();

    QPointer<QQuickWindow> _window;
    QPointer<QObject> _pageControl;       ///< The page's control object, a descendant of _window
    QPointer<LogReplayLink> _replayLink;  ///< The replay that openLog() started, null for every other one
    QString _path;                        ///< Not empty while the session is open
    bool _windowDying = false;            ///< The QML objects are being destroyed, so no new window can be made
};

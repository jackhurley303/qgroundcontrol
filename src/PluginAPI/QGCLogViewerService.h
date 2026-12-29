/****************************************************************************
 *
 * (c) 2009-2026 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QObject>
#include <QtCore/QString>

#include "qgc_plugin_api_global.h"

/// Versioned service id for QGCLogViewerService. Breaking changes ship as
/// "qgc.logViewer/2", never as changes to this interface.
inline constexpr const char* QGCLogViewerServiceId = "qgc.logViewer/1";

/**
 * @class QGCLogViewerService
 * @ingroup PluginAPI
 * @brief Host service that shows a log in a Log Viewer window and moves the
 *        cursor of its charts.
 *
 * Acquired via QGCHostServices::service(QGCLogViewerServiceId) and cast with
 * qobject_cast. A host without a Log Viewer, such as a mobile build, does not
 * provide the service.
 *
 * The service has one window, which every caller shares. Log Viewer pages that
 * the user opened never obey the service.
 *
 * Each openLog() that returns true is answered by one logOpened() or one
 * openFailed(), unless another openLog() or the end of the session comes first.
 * A session starts with the first openLog() that returns true, and isOpen()
 * stays true until closed(). The session ends when:
 * - the user closes the window, or closeLog() closes it;
 * - the user clears the log or opens another log in the window. The window
 *   then belongs to the user, and the next openLog() shows a new one;
 * - the host destroys the window with its user interface.
 *
 * After openFailed() the session goes on with an empty window, which shows a
 * message about the failure to the user.
 *
 * The host can still hold a file after closed(), or after another log replaced
 * it. A load that was cancelled holds its file for a moment, and the replay of
 * a .tlog reads its file until the replay link ends. On some systems a file
 * that is held cannot be deleted, so a caller that deletes it must expect a
 * failure and try again later.
 *
 * ABI: this vtable is frozen once the SDK ships — additions go to a
 * "qgc.logViewer/2" interface, never here.
 */
class QGCPLUGINAPI_EXPORT QGCLogViewerService : public QObject
{
    Q_OBJECT

public:
    explicit QGCLogViewerService(QObject* parent = nullptr);
    ~QGCLogViewerService() override;

    /// Show the log in the service's window and bring the window to the front.
    /// It replaces the log that the window shows or still loads. The load is
    /// asynchronous: no logOpened() or openFailed() comes before this returns.
    /// The file must stay in place until closed(), or until another log
    /// replaces it. A .tlog must stay in place until its replay link ends. The
    /// host can hold a file for longer (see the class description).
    ///
    /// Accepts .ulg, .bin, .log (DataFlash) and .tlog, in any letter case. The
    /// host replays a .tlog over a link, as if the user had opened it. That
    /// replay goes on after the window closes.
    /// @return false, with no change to an open window, if the path is empty or
    /// not a readable file, the extension is unknown, the file is a .tlog while
    /// a vehicle is connected or a replay link exists, or the host has no main
    /// window.
    virtual bool openLog(const QString& path) = 0;

    /// Move the cursor of the charts and of the map.
    /// @param secs Seconds on the X axis of the charts, which is the time since
    /// boot. NaN, or a time outside the log, hides the cursor. A time inside the
    /// log but outside the zoomed range puts the line at the edge of the chart.
    ///
    /// A time that is set while the log loads applies when the load ends. Each
    /// openLog() forgets the time, and then the cursor starts in the middle of
    /// the log. The user can still move the cursor, until the next call. Does
    /// nothing while isOpen() is false, and for a .tlog, which has its own
    /// playback.
    virtual void setCursorTime(double secs) = 0;

    /// Close the window. closed() is emitted before this returns. No-op while
    /// isOpen() is false.
    virtual void closeLog() = 0;

    /// Returns true from an openLog() that returned true until closed(), also
    /// while the log loads and after openFailed().
    virtual bool isOpen() const = 0;

signals:
    /// The window shows the log. For a .tlog it means only that the replay link
    /// was created. The host shows a later failure to the user and does not
    /// report it here, such as a corrupt or empty log, or a vehicle that
    /// connects in between.
    void logOpened(const QString& path);
    /// The host could not load the log.
    /// @param reason Text for the user. The window already shows a message with
    /// this text, or for a .tlog with a text of its own.
    void openFailed(const QString& path, const QString& reason);
    /// The session ended. isOpen() is already false when this is emitted, and
    /// openLog() may be called from a slot.
    void closed();
};

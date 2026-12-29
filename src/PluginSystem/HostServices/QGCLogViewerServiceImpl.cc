/****************************************************************************
 *
 * (c) 2009-2026 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#include "QGCLogViewerServiceImpl.h"

#include <QtCore/QFileInfo>
#include <QtCore/QScopedValueRollback>

#include "LinkInterface.h"
#include "LinkManager.h"
#include "LogReplayLink.h"
#include "MultiVehicleManager.h"
#include "QGCApplication.h"
#include "QGCCorePlugin.h"
#include "QGCLoggingCategory.h"
#include "QmlComponentInfo.h"

QGC_LOGGING_CATEGORY(QGCLogViewerServiceLog, "PluginSystem.QGCLogViewerService")

QGCLogViewerServiceImpl::QGCLogViewerServiceImpl(QObject* parent)
    : QGCLogViewerService(parent)
{}

QGCLogViewerServiceImpl::~QGCLogViewerServiceImpl()
{
    _endReplay();
}

bool QGCLogViewerServiceImpl::openLog(const QString& path)
{
    const QFileInfo info(path);
    if (path.isEmpty() || !info.isFile() || !info.isReadable()) {
        return false;
    }

    const QString suffix = info.suffix().toLower();
    const bool isTelemetry = (suffix == QStringLiteral("tlog"));
    if (isTelemetry) {
        // The page replays it over a link, which the replay worker refuses next to a vehicle
        if (MultiVehicleManager::instance()->activeVehicle()) {
            return false;
        }
        const QList<SharedLinkInterfacePtr> links = LinkManager::instance()->links();
        for (const SharedLinkInterfacePtr& link : links) {
            if (link->isLogReplay()) {
                return false;
            }
        }
    } else if ((suffix != QStringLiteral("ulg")) && (suffix != QStringLiteral("bin")) && (suffix != QStringLiteral("log"))) {
        return false;
    }

    if (!isOpen() && !_createWindow()) {
        return false;
    }

    _endReplay();
    _path = path;
    raiseWindow();
    (void) QMetaObject::invokeMethod(_pageControl, "openLog", Q_ARG(QVariant, path));
    if (isTelemetry) {
        // The page created the link during the call. No other replay existed before it.
        _replayLink = LinkManager::instance()->activeLogReplayLink();
    }
    return true;
}

void QGCLogViewerServiceImpl::setCursorTime(double secs)
{
    if (isOpen()) {
        (void) QMetaObject::invokeMethod(_pageControl, "setCursorTime", Q_ARG(QVariant, secs));
    }
}

void QGCLogViewerServiceImpl::raiseWindow()
{
    if (!isOpen()) {
        return;
    }

    if (_window->visibility() == QWindow::Minimized) {
        _window->showNormal();
    }
    _window->raise();
    _window->requestActivate();
}

void QGCLogViewerServiceImpl::closeLog()
{
    if (!isOpen()) {
        return;
    }

    QQuickWindow* const window = _window;
    _detachWindow();
    window->close();
    emit closed();
}

bool QGCLogViewerServiceImpl::isOpen() const
{
    return !_path.isEmpty();
}

bool QGCLogViewerServiceImpl::_createWindow()
{
    QQuickWindow* const mainWindow = _windowDying ? nullptr : qgcApp()->mainRootWindow();
    if (!mainWindow) {
        return false;
    }

    // A custom build can leave the page out
    const QUrl pageUrl(QStringLiteral("qrc:/qml/QGroundControl/AnalyzeView/LogViewer/LogViewerPage.qml"));
    QString title;
    for (const QVariant& page : QGCCorePlugin::instance()->analyzePages()) {
        const QmlComponentInfo* const pageInfo = page.value<QmlComponentInfo*>();
        if (pageInfo && (pageInfo->url() == pageUrl)) {
            title = pageInfo->title();
            break;
        }
    }
    if (title.isEmpty()) {
        return false;
    }

    QVariant created;
    (void) QMetaObject::invokeMethod(mainWindow, "createWindowedAnalyzePage", Q_RETURN_ARG(QVariant, created), Q_ARG(QVariant, title), Q_ARG(QVariant, pageUrl),
                                     Q_ARG(QVariant, false), Q_ARG(QVariant, QVariant()));
    QQuickWindow* const window = qobject_cast<QQuickWindow*>(created.value<QObject*>());
    QObject* const pageControl = window ? window->findChild<QObject*>(QStringLiteral("logViewer_hostControl")) : nullptr;
    if (!pageControl) {
        qCWarning(QGCLogViewerServiceLog) << "The Log Viewer page could not be created";
        if (window) {
            window->close();
        }
        return false;
    }

    _window = window;
    _pageControl = pageControl;
    // String-based: these signals are declared in QML, and QQuickCloseEvent is a private type
    (void) connect(pageControl, SIGNAL(opened()), this, SLOT(_pageOpened()));
    (void) connect(pageControl, SIGNAL(failed(QString)), this, SLOT(_pageFailed(QString)));
    (void) connect(pageControl, SIGNAL(released()), this, SLOT(_endSession()));
    (void) connect(window, SIGNAL(closing(QQuickCloseEvent*)), this, SLOT(_endSession()));
    (void) connect(window, &QObject::destroyed, this, &QGCLogViewerServiceImpl::_windowDestroyed);
    return true;
}

void QGCLogViewerServiceImpl::_detachWindow()
{
    _endReplay();
    if (_pageControl) {
        (void) QObject::disconnect(_pageControl, nullptr, this, nullptr);
    }
    if (_window) {
        (void) QObject::disconnect(_window, nullptr, this, nullptr);
    }
    _pageControl.clear();
    _window.clear();
    _path.clear();
}

void QGCLogViewerServiceImpl::_endReplay()
{
    if (!_replayLink) {
        return;
    }
    LogReplayLink* const link = _replayLink;
    _replayLink.clear();
    link->pause();
    link->disconnect();
}

void QGCLogViewerServiceImpl::_pageOpened()
{
    emit logOpened(QString(_path));
}

void QGCLogViewerServiceImpl::_pageFailed(const QString& reason)
{
    emit openFailed(QString(_path), reason);
}

void QGCLogViewerServiceImpl::_endSession()
{
    _detachWindow();
    emit closed();
}

void QGCLogViewerServiceImpl::_windowDestroyed()
{
    const QScopedValueRollback<bool> dying(_windowDying, true);
    _endSession();
}

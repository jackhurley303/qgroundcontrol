/****************************************************************************
 *
 * (c) 2009-2026 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <functional>
#include <memory>

#include <QtCore/QHash>
#include <QtCore/QThreadPool>

#include "QGCGeoTagService.h"

/**
 * @class QGCGeoTagServiceImpl
 * @brief Host implementation of "qgc.geotag/1" over the GeoTag tool's log
 *        parsers and EXIF code.
 *
 * One worker thread does the requests in turn. Its answers are queued to the
 * main thread and dropped there when the request has been cancelled.
 */
class QGCGeoTagServiceImpl : public QGCGeoTagService
{
    Q_OBJECT

public:
    explicit QGCGeoTagServiceImpl(QObject* parent = nullptr);
    /// Cancels every request, then waits for the running one. A log parse cannot stop early.
    ~QGCGeoTagServiceImpl() override;

    int requestCaptures(const QString& logPath) override;
    int requestPhotoInfo(const QStringList& photoPaths) override;
    int requestTaggedCopy(const QString& sourcePath, const QString& targetPath, const QVariantMap& position, const QDateTime& time) override;
    void cancel(int requestId) override;

    /// State which the worker thread shares with cancel()
    struct Request;

private:
    int _start(std::function<void(int requestId, Request& request)> work);
    /// Runs send on the main thread, unless the request is cancelled by then
    void _answer(int requestId, bool lastAnswer, std::function<void()> send);

    QThreadPool _workerPool;
    QHash<int, std::shared_ptr<Request>> _requests;
    int _lastRequestId = 0;
};

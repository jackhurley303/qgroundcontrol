/****************************************************************************
 *
 * (c) 2009-2026 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVariantList>
#include <QtCore/QVariantMap>

#include "qgc_plugin_api_global.h"

/// Versioned service id for QGCGeoTagService. Breaking changes ship as
/// "qgc.geotag/2", never as changes to this interface.
inline constexpr const char* QGCGeoTagServiceId = "qgc.geotag/1";

/// Keys of a position. Captures and photo info carry them, and
/// QGCGeoTagService::requestTaggedCopy() reads them, so a capture map can be
/// passed on as it is.
namespace QGCGeoTagPosition {

inline constexpr const char* latitude = "latitude";    ///< double, degrees
inline constexpr const char* longitude = "longitude";  ///< double, degrees
inline constexpr const char* altitude = "altitude";    ///< double, metres above sea level; absent when unknown

// Latitude 0 with longitude 0 is passed on as written, for captures and photos.
// A camera without a position fix can write it, so check for it.

}  // namespace QGCGeoTagPosition

/// Keys of one entry of QGCGeoTagService::capturesReady(), beside the position.
namespace QGCGeoTagCapture {

inline constexpr const char* sequence = "sequence";                ///< qint64, the camera's image number; can occur twice in one log
inline constexpr const char* componentId = "componentId";          ///< int, MAVLink component which reported the capture; 1 in .ulg and .bin logs
inline constexpr const char* timeSinceBootMs = "timeSinceBootMs";  ///< qint64, absent when unknown
inline constexpr const char* utcTimeUSecs = "utcTimeUSecs";        ///< qint64, capture time since epoch; absent when unknown
inline constexpr const char* recordTimeUSecs = "recordTimeUSecs";  ///< qint64, when the ground station recorded the message, since epoch; .tlog only

}  // namespace QGCGeoTagCapture

/// Keys of the map in QGCGeoTagService::photoInfoReady(), beside the position.
/// The position is absent when the photo holds none.
namespace QGCGeoTagPhoto {

inline constexpr const char* time = "time";    ///< QString "yyyy:MM:dd HH:mm:ss" in the camera's own time zone; absent when the photo holds none
inline constexpr const char* error = "error";  ///< QString, present only when the file cannot be read

}  // namespace QGCGeoTagPhoto

/**
 * @class QGCGeoTagService
 * @ingroup PluginAPI
 * @brief Host service which reads camera captures from flight logs, and reads
 *        and writes the position and time of photos.
 *
 * Acquired via QGCHostServices::service(QGCGeoTagServiceId) and cast with
 * qobject_cast. Call it on the main thread.
 *
 * Every request returns at once with an id above 0, and a worker thread does
 * the work. The answer is a signal on the main thread, never sent before the
 * request call returns. A bad argument is answered by the signal too. All
 * callers share the service, so a slot must compare the id. The order of
 * answers to different requests is not promised.
 *
 * A plugin must cancel() its open requests in QGCPlugin::cleanup(): the service
 * cannot see that a caller is gone.
 *
 * ABI: this vtable is frozen once the SDK ships — a new *virtual* goes to a
 * "qgc.geotag/2" interface, never here. A new key in a namespace above is fine
 * in place, so ignore the keys you do not know.
 */
class QGCPLUGINAPI_EXPORT QGCGeoTagService : public QObject
{
    Q_OBJECT

public:
    explicit QGCGeoTagService(QObject* parent = nullptr);
    ~QGCGeoTagService() override;

    /// Read the successful camera captures of a .ulg, .bin or .tlog flight log.
    /// Answered by capturesReady().
    ///
    /// What the times mean depends on the log:
    /// - .ulg: time since boot, and UTC time when the vehicle knew it.
    /// - .bin: time since boot only.
    /// - .tlog with CAMERA_IMAGE_CAPTURED: each time when the camera sent it.
    ///   A camera which sends a message again may stamp it with a new time
    ///   since boot, so that can be later than the capture.
    /// - .tlog with only CAMERA_FEEDBACK: record time only, because that
    ///   message carries the time of the camera's own clock.
    virtual int requestCaptures(const QString& logPath) = 0;

    /// Read the position and time of photos. Answered by one photoInfoReady()
    /// for each list entry, in list order, then requestFinished().
    /// Only JPEG photos are read. Another file type gives an empty map.
    virtual int requestPhotoInfo(const QStringList& photoPaths) = 0;

    /// Copy a photo to targetPath and write a position, a time or both into
    /// the copy. The source is never changed. An existing target is an error
    /// and stays as it is. The target appears only when it is complete.
    /// Answered by taggedCopyReady().
    ///
    /// A copy with a position or a time needs a JPEG source. The rest of its
    /// EXIF data is kept, except tags which the host does not know. With
    /// neither, the copy is identical to the source, whatever its file type.
    /// @param position Map keyed by QGCGeoTagPosition. Without a valid latitude
    /// and longitude, the photo's own position stays. Without an altitude, the
    /// photo's own altitude is removed, because it belongs to its old position.
    /// @param time Date and time of the capture, written as they are with no
    /// time zone conversion and no fraction of a second. When it is invalid, or
    /// its year is outside 0 to 9999, the photo's own time stays. The photo's
    /// own time zone and sub-second tags stay too, so pass a time in the
    /// photo's own zone.
    virtual int requestTaggedCopy(const QString& sourcePath, const QString& targetPath, const QVariantMap& position, const QDateTime& time) = 0;

    /// Stop a request. No signal for it follows, and after this returns no new
    /// target file appears. The request may have finished its target just before,
    /// and then the complete file stays. A file which was there before the
    /// request is never changed, so do not delete a target only because it
    /// exists. An unknown or finished id is ignored.
    virtual void cancel(int requestId) = 0;

signals:
    /// Entries are keyed by QGCGeoTagCapture and QGCGeoTagPosition. A .tlog's
    /// are in time order to the second only. On failure, a log without
    /// captures included, error carries the reason and the list is empty.
    void capturesReady(int requestId, const QVariantList& captures, const QString& error);

    /// info is keyed by QGCGeoTagPhoto and QGCGeoTagPosition.
    void photoInfoReady(int requestId, const QString& photoPath, const QVariantMap& info);

    /// Every photo of a requestPhotoInfo() is answered. No other request sends it.
    void requestFinished(int requestId);

    /// error is empty on success. On failure there is no new target file.
    void taggedCopyReady(int requestId, const QString& targetPath, const QString& error);
};

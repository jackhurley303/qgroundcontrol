/****************************************************************************
 *
 * (c) 2009-2026 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

#include "QGCGeoTagServiceImpl.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QTemporaryFile>
#include <QtCore/QtEndian>
#include <QtPositioning/QGeoCoordinate>

#include "DataFlashParser.h"
#include "ExifParser.h"
#include "ExifUtility.h"
#include "GeoTagData.h"
#include "TLogParser.h"
#include "ULogParser.h"

struct QGCGeoTagServiceImpl::Request
{
    QMutex mutex;
    bool cancelled = false;

    bool isCancelled()
    {
        const QMutexLocker locker(&mutex);
        return cancelled;
    }
};

namespace {

constexpr qint64 kCopyBlockSize = 1024 * 1024;
constexpr qsizetype kMaxSegmentLength = 0xFFFF;  // A JPEG segment holds its length in 16 bits
constexpr int kMaxHeaderSteps = 10000;           // Far above a real photo's segments and fill bytes; stops a damaged one early
constexpr double kMaxAltitude = 1e6;             // Far above any aircraft, and it fits the EXIF field
constexpr double kPositionTolerance = 0.1;       // Metres

const QByteArray kJpegStart = QByteArrayLiteral("\xFF\xD8");
const QByteArray kJpegEnd = QByteArrayLiteral("\xFF\xD9");

/// The EXIF segment of a JPEG file, marker and length included
struct ExifSegment
{
    bool isComplete = false;              ///< The walk reached the image data, so the file is a usable JPEG
    qint64 position = kJpegStart.size();  ///< Where the segment is, or where a new one belongs
    QByteArray bytes;                     ///< Empty when the file has none
};

/// Reads only the segment headers and the EXIF segment, never the image data
ExifSegment readExifSegment(QFile& file)
{
    ExifSegment segment;
    if (!file.seek(0) || (file.read(kJpegStart.size()) != kJpegStart)) {
        return segment;
    }

    qint64 position = kJpegStart.size();
    for (int step = 0; (step < kMaxHeaderSteps) && file.seek(position); ++step) {
        const QByteArray header = file.read(4);
        if ((header.size() < 4) || (static_cast<uchar>(header[0]) != 0xFF)) {
            break;
        }

        const uchar marker = static_cast<uchar>(header[1]);
        if (marker == 0xFF) {  // Fill byte
            ++position;
            continue;
        }
        if (marker == 0xDA) {  // Start of the image data
            segment.isComplete = true;
            break;
        }

        const qint64 length = qFromBigEndian<quint16>(header.constData() + 2);
        if (length < 2) {
            break;
        }
        if ((marker == 0xE1) && segment.bytes.isEmpty()) {
            const QByteArray payload = file.read(length - 2);
            if (payload.startsWith(QByteArrayLiteral("Exif\0\0"))) {
                segment.position = position;
                segment.bytes = header + payload;
            }
        }
        position += 2 + length;
    }

    return segment;
}

/// A JPEG of the EXIF segment alone, so that the EXIF code never has to hold a whole photo
QByteArray jpegOfSegment(const QByteArray& segment)
{
    return kJpegStart + segment + kJpegEnd;
}

QByteArray segmentOfJpeg(const QByteArray& jpeg)
{
    return jpeg.sliced(kJpegStart.size(), jpeg.size() - kJpegStart.size() - kJpegEnd.size());
}

QString readExifTime(const QByteArray& jpeg, ExifTag tag)
{
    ExifData* const data = ExifUtility::loadFromBuffer(jpeg);
    if (!data) {
        return QString();
    }
    const QString text = ExifUtility::readString(data, tag, EXIF_IFD_EXIF);
    exif_data_unref(data);

    // Checked in two parts: together they are a local time, and a daylight saving change makes some of those invalid
    const bool isValid = (text.size() == 19) && QDate::fromString(text.first(10), QStringLiteral("yyyy:MM:dd")).isValid() &&
        QTime::fromString(text.sliced(10), QStringLiteral(" HH:mm:ss")).isValid();
    return isValid ? text : QString();
}

QVariantMap positionToMap(const QGeoCoordinate& coordinate)
{
    QVariantMap map{
        {QGCGeoTagPosition::latitude, coordinate.latitude()},
        {QGCGeoTagPosition::longitude, coordinate.longitude()},
    };
    if (std::isfinite(coordinate.altitude())) {
        map.insert(QGCGeoTagPosition::altitude, coordinate.altitude());
    }
    return map;
}

/// @return Invalid when the map holds no valid position
QGeoCoordinate positionFromMap(const QVariantMap& map)
{
    bool hasLatitude = false;
    bool hasLongitude = false;
    bool hasAltitude = false;
    const double latitude = map.value(QGCGeoTagPosition::latitude).toDouble(&hasLatitude);
    const double longitude = map.value(QGCGeoTagPosition::longitude).toDouble(&hasLongitude);
    const double altitude = map.value(QGCGeoTagPosition::altitude).toDouble(&hasAltitude);
    if (!hasLatitude || !hasLongitude) {
        return QGeoCoordinate();
    }

    QGeoCoordinate coordinate(latitude, longitude);
    if (hasAltitude && std::isfinite(altitude) && (std::abs(altitude) <= kMaxAltitude)) {
        coordinate.setAltitude(altitude);
    }
    return coordinate;
}

QVariantMap captureToMap(const GeoTagData& capture)
{
    QVariantMap map = positionToMap(capture.coordinate);
    map.insert(QGCGeoTagCapture::sequence, static_cast<qint64>(capture.imageSequence));
    map.insert(QGCGeoTagCapture::componentId, capture.componentId);
    if (capture.timeSinceBootMs) {
        map.insert(QGCGeoTagCapture::timeSinceBootMs, *capture.timeSinceBootMs);
    }
    if (capture.utcTimeUSecs) {
        map.insert(QGCGeoTagCapture::utcTimeUSecs, *capture.utcTimeUSecs);
    }
    if (capture.recordTimeUSecs) {
        map.insert(QGCGeoTagCapture::recordTimeUSecs, *capture.recordTimeUSecs);
    }
    return map;
}

/// @return Empty with error set on failure
QVariantList readCaptures(const QString& logPath, QString& error)
{
    const QString suffix = QFileInfo(logPath).suffix().toLower();
    const bool isULog = (suffix == QStringLiteral("ulg"));
    const bool isDataFlash = (suffix == QStringLiteral("bin"));
    if (!isULog && !isDataFlash && (suffix != QStringLiteral("tlog"))) {
        error = QGCGeoTagServiceImpl::tr("Not a flight log: %1").arg(logPath);
        return {};
    }

    QFile file(logPath);
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return {};
    }

    QByteArray buffer;
    qint64 size = file.size();
    const char* data = reinterpret_cast<const char*>(file.map(0, size));
    if (!data) {
        buffer = file.readAll();
        data = buffer.constData();
        size = buffer.size();
    }

    QList<GeoTagData> captures;
    QString parserError;
    if (isULog) {
        (void) ULogParser::getTagsFromLog(data, size, captures, parserError);
    } else if (isDataFlash) {
        (void) DataFlashParser::getTagsFromLog(data, size, captures, parserError);
    } else {
        (void) TLogParser::getTagsFromLog(data, size, captures, parserError);
    }

    QVariantList result;
    for (const GeoTagData& capture : std::as_const(captures)) {
        if (capture.isValid()) {
            result.append(captureToMap(capture));
        }
    }
    if (result.isEmpty()) {
        error = parserError.isEmpty() ? QGCGeoTagServiceImpl::tr("No camera captures found in %1").arg(logPath) : parserError;
    }
    return result;
}

QVariantMap readPhotoInfo(const QString& photoPath)
{
    QFile file(photoPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return {{QGCGeoTagPhoto::error, file.errorString()}};
    }

    const ExifSegment segment = readExifSegment(file);
    if (segment.bytes.isEmpty()) {
        return {};
    }

    const QByteArray jpeg = jpegOfSegment(segment.bytes);
    const QGeoCoordinate coordinate = ExifParser::readCoordinate(jpeg);
    QVariantMap info = coordinate.isValid() ? positionToMap(coordinate) : QVariantMap();

    QString time = readExifTime(jpeg, EXIF_TAG_DATE_TIME_ORIGINAL);
    if (time.isEmpty()) {
        time = readExifTime(jpeg, EXIF_TAG_DATE_TIME_DIGITIZED);
    }
    if (!time.isEmpty()) {
        info.insert(QGCGeoTagPhoto::time, time);
    }
    return info;
}

/// The EXIF code leaves out what a damaged entry has no room for and reports no error, so the result is read back
bool holdsPosition(const QByteArray& jpeg, const QGeoCoordinate& wanted)
{
    const QGeoCoordinate written = ExifParser::readCoordinate(jpeg);
    if (!written.isValid() || (written.distanceTo(wanted) > kPositionTolerance) || (std::isnan(written.altitude()) != std::isnan(wanted.altitude()))) {
        return false;
    }
    return std::isnan(wanted.altitude()) || (std::abs(written.altitude() - wanted.altitude()) <= kPositionTolerance);
}

/// Writes a position and a time into an EXIF segment. Either may be invalid, then the segment keeps its own.
/// @return Empty when they cannot be written
QByteArray tagExifSegment(const QByteArray& segment, const QGeoCoordinate& coordinate, const QDateTime& time)
{
    // A segment over its limit gets a wrong length, so check before the next step reads it
    const auto fitsSegment = [](const QByteArray& jpeg) { return (segmentOfJpeg(jpeg).size() - 2) <= kMaxSegmentLength; };

    QByteArray jpeg = jpegOfSegment(segment);
    QString original = readExifTime(jpeg, EXIF_TAG_DATE_TIME_ORIGINAL);
    QString digitized = readExifTime(jpeg, EXIF_TAG_DATE_TIME_DIGITIZED);

    if (time.isValid()) {
        ExifData* const data = ExifUtility::loadFromBuffer(jpeg);
        const bool written = data && ExifUtility::writeDateTimeOriginal(data, time) && ExifUtility::saveToBuffer(data, jpeg);
        if (data) {
            exif_data_unref(data);
        }
        if (!written || !fitsSegment(jpeg)) {
            return QByteArray();
        }
        original = time.toString(QStringLiteral("yyyy:MM:dd HH:mm:ss"));
        digitized = original;
    }

    if (coordinate.isValid()) {
        GeoTagData geotag;
        geotag.coordinate = coordinate;
        if (!ExifParser::write(jpeg, geotag) || !fitsSegment(jpeg) || !holdsPosition(jpeg, coordinate)) {
            return QByteArray();
        }
    }

    if ((readExifTime(jpeg, EXIF_TAG_DATE_TIME_ORIGINAL) != original) || (readExifTime(jpeg, EXIF_TAG_DATE_TIME_DIGITIZED) != digitized)) {
        return QByteArray();
    }
    return segmentOfJpeg(jpeg);
}

/// Copies the bytes from begin up to end
/// @return false on an error or when the request is cancelled
bool copyBytes(QFile& source, QFile& target, qint64 begin, qint64 end, QGCGeoTagServiceImpl::Request& request)
{
    if (!source.seek(begin)) {
        return false;
    }
    for (qint64 position = begin; position < end;) {
        if (request.isCancelled()) {
            return false;
        }
        const QByteArray block = source.read(std::min(kCopyBlockSize, end - position));
        if (block.isEmpty() || (target.write(block) != block.size())) {
            return false;
        }
        position += block.size();
    }
    return true;
}

/// @return Error text, empty on success. Without meaning when the request is cancelled.
QString writeTaggedCopy(const QString& sourcePath, const QString& targetPath, const QGeoCoordinate& coordinate, const QDateTime& time, QGCGeoTagServiceImpl::Request& request)
{
    QFile source(sourcePath);
    if (!source.open(QIODevice::ReadOnly)) {
        return source.errorString();
    }
    if (QFileInfo::exists(targetPath)) {
        return QGCGeoTagServiceImpl::tr("File already exists: %1").arg(targetPath);
    }

    const qint64 sourceSize = source.size();
    qint64 headEnd = 0;
    qint64 tailBegin = 0;
    QByteArray newSegment;
    if (coordinate.isValid() || time.isValid()) {
        const ExifSegment oldSegment = readExifSegment(source);
        if (!oldSegment.isComplete) {
            return QGCGeoTagServiceImpl::tr("Not a JPEG photo: %1").arg(sourcePath);
        }
        newSegment = tagExifSegment(oldSegment.bytes, coordinate, time);
        if (newSegment.isEmpty()) {
            return QGCGeoTagServiceImpl::tr("Could not write the position and time into the EXIF data of %1").arg(sourcePath);
        }
        headEnd = oldSegment.position;
        tailBegin = headEnd + oldSegment.bytes.size();
    }

    QTemporaryFile target(QFileInfo(targetPath).absolutePath() + QStringLiteral("/.geotag-XXXXXX"));
    if (!target.open()) {
        return target.errorString();
    }
    const bool copied = copyBytes(source, target, 0, headEnd, request) && (target.write(newSegment) == newSegment.size()) &&
        copyBytes(source, target, tailBegin, sourceSize, request) && target.flush();
    if (!copied) {
        const QString reason = (target.error() != QFileDevice::NoError) ? target.errorString() : source.errorString();
        return QGCGeoTagServiceImpl::tr("Could not copy %1 to %2: %3").arg(sourcePath, targetPath, reason);
    }
    // A temporary file is private to its owner. Best effort: some file systems have no permissions.
    (void) target.setPermissions(source.permissions() | QFileDevice::ReadOwner | QFileDevice::WriteOwner);

    // Under the lock, so that no target appears once cancel() has returned
    const QMutexLocker locker(&request.mutex);
    if (request.cancelled) {
        return QString();
    }
    // A file may have appeared since the first check, and Qt's rename may not refuse it on every file system
    if (QFileInfo::exists(targetPath)) {
        return QGCGeoTagServiceImpl::tr("File already exists: %1").arg(targetPath);
    }
    if (!target.rename(targetPath)) {
        return target.errorString();
    }
    target.setAutoRemove(false);
    return QString();
}

}  // namespace

QGCGeoTagServiceImpl::QGCGeoTagServiceImpl(QObject* parent)
    : QGCGeoTagService(parent)
{
    _workerPool.setMaxThreadCount(1);
}

QGCGeoTagServiceImpl::~QGCGeoTagServiceImpl()
{
    const QList<int> requestIds = _requests.keys();
    for (const int requestId : requestIds) {
        cancel(requestId);
    }
    _workerPool.waitForDone();
}

int QGCGeoTagServiceImpl::requestCaptures(const QString& logPath)
{
    return _start([this, logPath](int requestId, Request&) {
        QString error;
        QVariantList captures;
        try {
            captures = readCaptures(logPath, error);
        } catch (const std::exception& exception) {
            // The ULog library throws on some damaged logs
            error = tr("Could not read %1: %2").arg(logPath, QString::fromUtf8(exception.what()));
        }
        _answer(requestId, true, [this, requestId, captures, error]() { emit capturesReady(requestId, captures, error); });
    });
}

int QGCGeoTagServiceImpl::requestPhotoInfo(const QStringList& photoPaths)
{
    return _start([this, photoPaths](int requestId, Request& request) {
        for (const QString& photoPath : photoPaths) {
            if (request.isCancelled()) {
                return;
            }
            const QVariantMap info = readPhotoInfo(photoPath);
            _answer(requestId, false, [this, requestId, photoPath, info]() { emit photoInfoReady(requestId, photoPath, info); });
        }
        _answer(requestId, true, [this, requestId]() { emit requestFinished(requestId); });
    });
}

int QGCGeoTagServiceImpl::requestTaggedCopy(const QString& sourcePath, const QString& targetPath, const QVariantMap& position, const QDateTime& time)
{
    const QGeoCoordinate coordinate = positionFromMap(position);
    // EXIF has four digits for the year
    const QDateTime exifTime = ((time.date().year() >= 0) && (time.date().year() <= 9999)) ? time : QDateTime();
    return _start([this, sourcePath, targetPath, coordinate, exifTime](int requestId, Request& request) {
        const QString error = writeTaggedCopy(sourcePath, targetPath, coordinate, exifTime, request);
        _answer(requestId, true, [this, requestId, targetPath, error]() { emit taggedCopyReady(requestId, targetPath, error); });
    });
}

void QGCGeoTagServiceImpl::cancel(int requestId)
{
    const std::shared_ptr<Request> request = _requests.take(requestId);
    if (request) {
        const QMutexLocker locker(&request->mutex);
        request->cancelled = true;
    }
}

int QGCGeoTagServiceImpl::_start(std::function<void(int requestId, Request& request)> work)
{
    const int requestId = ++_lastRequestId;
    const auto request = std::make_shared<Request>();
    _requests.insert(requestId, request);
    _workerPool.start([requestId, request, work = std::move(work)]() {
        if (!request->isCancelled()) {
            work(requestId, *request);
        }
    });
    return requestId;
}

void QGCGeoTagServiceImpl::_answer(int requestId, bool lastAnswer, std::function<void()> send)
{
    (void) QMetaObject::invokeMethod(
        this,
        [this, requestId, lastAnswer, send = std::move(send)]() {
            if (lastAnswer ? _requests.remove(requestId) : _requests.contains(requestId)) {
                send();
            }
        },
        Qt::QueuedConnection);
}

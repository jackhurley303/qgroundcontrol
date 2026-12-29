#include "HostGeoTagServiceTest.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimeZone>
#include <QtCore/QtEndian>
#include <QtPositioning/QGeoCoordinate>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "DataFlashTestGenerator.h"
#include "ExifUtility.h"
#include "HostServices/QGCGeoTagServiceImpl.h"
#include "MAVLinkLib.h"
#include "ULogTestGenerator.h"

namespace {

constexpr quint64 kRecordTimeUSecs = 1700000000654321ULL;
constexpr quint64 kUtcTimeUSecs = 1600000000123456ULL;
constexpr int kPhotoCount = 100;
constexpr qint64 kLargePhotoSize = 10 * 1024 * 1024;
const QString kPhoto = QStringLiteral(":/unittest/DSCN0010.jpg");
const QString kPhotoTime = QStringLiteral("2008:10:22 16:28:39");
const QByteArray kEmptyJpeg = QByteArrayLiteral("\xFF\xD8\xFF\xDA\x00\x02\x11\x22\xFF\xD9");

bool writeFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && (file.write(bytes) == bytes.size());
}

QByteArray readFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QByteArray hashOf(const QString& path)
{
    return QCryptographicHash::hash(readFile(path), QCryptographicHash::Sha256);
}

/// A real photo, made large behind its image data
bool writeLargePhoto(const QString& path)
{
    return writeFile(path, readFile(kPhoto)) && QFile::resize(path, kLargePhotoSize);
}

void appendMessage(QByteArray& tlog, const mavlink_message_t& message)
{
    uint8_t frame[MAVLINK_MAX_PACKET_LEN]{};
    const int length = mavlink_msg_to_send_buffer(frame, &message);
    const quint64 recordTime = qToBigEndian(kRecordTimeUSecs);
    (void) tlog.append(reinterpret_cast<const char*>(&recordTime), sizeof(recordTime));
    (void) tlog.append(reinterpret_cast<const char*>(frame), length);
}

void appendImageCaptured(QByteArray& tlog, int index, uint32_t timeBootMs, quint64 utcTimeUSecs)
{
    const float q[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const char fileUrl[MAVLINK_MSG_CAMERA_IMAGE_CAPTURED_FIELD_FILE_URL_LEN]{};
    mavlink_message_t message{};
    (void) mavlink_msg_camera_image_captured_pack(1, MAV_COMP_ID_CAMERA2, &message, timeBootMs, utcTimeUSecs, 0, -338688197, 1512092955, 58500, 0, q, index, 1, fileUrl);
    appendMessage(tlog, message);
}

struct CapturesAnswer
{
    QVariantList captures;
    QString error;
};

CapturesAnswer readCaptures(QGCGeoTagService& service, const QString& path)
{
    QSignalSpy spy(&service, &QGCGeoTagService::capturesReady);
    const int id = service.requestCaptures(path);
    if ((id <= 0) || !spy.isEmpty() || !spy.wait(TestTimeout::longMs()) || (spy.first().at(0).toInt() != id)) {
        return {{}, QStringLiteral("No answer")};
    }
    return {spy.first().at(1).toList(), spy.first().at(2).toString()};
}

QVariantMap readInfo(QGCGeoTagService& service, const QString& path)
{
    QSignalSpy spy(&service, &QGCGeoTagService::photoInfoReady);
    const int id = service.requestPhotoInfo({path});
    if ((id <= 0) || !spy.isEmpty() || !spy.wait(TestTimeout::longMs()) || (spy.first().at(0).toInt() != id)) {
        return {{QGCGeoTagPhoto::error, QStringLiteral("No answer")}};
    }
    return spy.first().at(2).toMap();
}

/// @return Error of the answer
QString tagCopy(QGCGeoTagService& service, const QString& source, const QString& target, const QVariantMap& position, const QDateTime& time = QDateTime())
{
    QSignalSpy spy(&service, &QGCGeoTagService::taggedCopyReady);
    const int id = service.requestTaggedCopy(source, target, position, time);
    if ((id <= 0) || !spy.isEmpty() || !spy.wait(TestTimeout::longMs()) || (spy.first().at(0).toInt() != id) || (spy.first().at(1).toString() != target)) {
        return QStringLiteral("No answer");
    }
    return spy.first().at(2).toString();
}

/// The service works in turn, so every earlier answer has been delivered when this returns
bool waitForEarlierRequests(QGCGeoTagService& service)
{
    QSignalSpy spy(&service, &QGCGeoTagService::requestFinished);
    const int id = service.requestPhotoInfo({});
    return QTest::qWaitFor([&]() { return std::ranges::any_of(spy, [id](const QVariantList& arguments) { return arguments.first().toInt() == id; }); }, TestTimeout::longMs());
}

/// Adds up the time that the service's own code takes on the main thread. It runs there only in the calls to it
/// and in the answers queued to it. The gaps between event loop turns would also hold the work of the test.
class TimedGeoTagService : public QGCGeoTagServiceImpl
{
public:
    void addTimeOf(const std::function<void()>& work)
    {
        QElapsedTimer timer;
        timer.start();
        work();
        _mainThreadTime += timer.durationElapsed();
    }

    std::chrono::nanoseconds mainThreadTime() const { return _mainThreadTime; }

    bool event(QEvent* event) override
    {
        bool handled = false;
        addTimeOf([&]() { handled = QGCGeoTagServiceImpl::event(event); });
        return handled;
    }

private:
    std::chrono::nanoseconds _mainThreadTime{};
};

QVariantMap positionMap(double latitude, double longitude)
{
    return {{QGCGeoTagPosition::latitude, latitude}, {QGCGeoTagPosition::longitude, longitude}};
}

QStringList filesIn(const QString& path)
{
    return QDir(path).entryList(QDir::Files | QDir::Hidden | QDir::System, QDir::Name);
}

/// EXIF segment and image data of a JPEG whose EXIF data holds one more entry
QByteArray jpegWithEntry(ExifIfd ifd, int tag, ExifFormat format, unsigned long components)
{
    ExifData* const data = ExifUtility::createNew();
    ExifEntry* const entry = ExifUtility::createTag(data, ifd, static_cast<ExifTag>(tag), format, components);
    if (entry) {
        memset(entry->data, 1, entry->size);
    }
    QByteArray jpeg = kEmptyJpeg;
    const bool saved = ExifUtility::saveToBuffer(data, jpeg);
    exif_data_unref(data);
    return saved ? jpeg : QByteArray();
}

}  // namespace

void HostGeoTagServiceTest::_ulogCaptures_test()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("log.ULG"));
    auto events = ULogTestGenerator::generateSampleEvents(3, 12345678);
    events[0].timestamp_utc_us = kUtcTimeUSecs;
    events[1].timestamp_utc_us = 0;
    events[2].result = 0;  // A failed capture is left out
    QVERIFY(ULogTestGenerator::generateULog(path, events));

    QGCGeoTagServiceImpl service;
    const CapturesAnswer answer = readCaptures(service, path);
    QCOMPARE(answer.error, QString());
    QCOMPARE(answer.captures.size(), 2);

    const QVariantMap capture = answer.captures.at(0).toMap();
    QCOMPARE(capture.value(QGCGeoTagCapture::sequence).toLongLong(), 0);
    QCOMPARE(capture.value(QGCGeoTagCapture::componentId).toInt(), 1);
    QCOMPARE(capture.value(QGCGeoTagCapture::timeSinceBootMs).toLongLong(), 12345);
    QCOMPARE(capture.value(QGCGeoTagCapture::utcTimeUSecs).toULongLong(), kUtcTimeUSecs);
    QVERIFY(!capture.contains(QGCGeoTagCapture::recordTimeUSecs));
    QCOMPARE(capture.value(QGCGeoTagPosition::latitude).toDouble(), events[0].coordinate.latitude());
    QCOMPARE(capture.value(QGCGeoTagPosition::longitude).toDouble(), events[0].coordinate.longitude());
    QCOMPARE(capture.value(QGCGeoTagPosition::altitude).toDouble(), 100.0);
    QVERIFY(!answer.captures.at(1).toMap().contains(QGCGeoTagCapture::utcTimeUSecs));
}

void HostGeoTagServiceTest::_dataFlashCaptures_test()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("log.bin"));
    QVERIFY(DataFlashTestGenerator::generateDataFlashLog(path, DataFlashTestGenerator::generateSampleEvents(2, 12345678)));

    QGCGeoTagServiceImpl service;
    const CapturesAnswer answer = readCaptures(service, path);
    QCOMPARE(answer.error, QString());
    QCOMPARE(answer.captures.size(), 2);

    const QVariantMap capture = answer.captures.at(0).toMap();
    QCOMPARE(capture.value(QGCGeoTagCapture::timeSinceBootMs).toLongLong(), 12345);
    QCOMPARE(capture.value(QGCGeoTagCapture::componentId).toInt(), 1);
    QVERIFY(!capture.contains(QGCGeoTagCapture::utcTimeUSecs));
    QVERIFY(!capture.contains(QGCGeoTagCapture::recordTimeUSecs));
}

void HostGeoTagServiceTest::_tlogCaptures_test()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("log.tlog"));
    QByteArray tlog;
    appendImageCaptured(tlog, 7, 12345, kUtcTimeUSecs);
    appendImageCaptured(tlog, 8, 0, 0);
    QVERIFY(writeFile(path, tlog));

    QGCGeoTagServiceImpl service;
    const CapturesAnswer answer = readCaptures(service, path);
    QCOMPARE(answer.error, QString());
    QCOMPARE(answer.captures.size(), 2);

    const QVariantMap capture = answer.captures.at(0).toMap();
    QCOMPARE(capture.value(QGCGeoTagCapture::sequence).toLongLong(), 7);
    QCOMPARE(capture.value(QGCGeoTagCapture::componentId).toInt(), static_cast<int>(MAV_COMP_ID_CAMERA2));
    QCOMPARE(capture.value(QGCGeoTagCapture::timeSinceBootMs).toLongLong(), 12345);
    QCOMPARE(capture.value(QGCGeoTagCapture::utcTimeUSecs).toULongLong(), kUtcTimeUSecs);
    QCOMPARE(capture.value(QGCGeoTagCapture::recordTimeUSecs).toULongLong(), kRecordTimeUSecs);
    QCOMPARE(capture.value(QGCGeoTagPosition::latitude).toDouble(), -33.8688197);

    const QVariantMap withoutTimes = answer.captures.at(1).toMap();
    QVERIFY(!withoutTimes.contains(QGCGeoTagCapture::timeSinceBootMs));
    QVERIFY(!withoutTimes.contains(QGCGeoTagCapture::utcTimeUSecs));
    QCOMPARE(withoutTimes.value(QGCGeoTagCapture::recordTimeUSecs).toULongLong(), kRecordTimeUSecs);
}

void HostGeoTagServiceTest::_tlogCameraFeedback_test()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("log.tlog"));
    mavlink_message_t message{};
    (void) mavlink_msg_camera_feedback_pack(1, MAV_COMP_ID_AUTOPILOT1, &message, kUtcTimeUSecs, 1, 0, 3, 475000000, 85000000, 123.0f, 50.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0);
    QByteArray tlog;
    appendMessage(tlog, message);
    QVERIFY(writeFile(path, tlog));

    QGCGeoTagServiceImpl service;
    const CapturesAnswer answer = readCaptures(service, path);
    QCOMPARE(answer.captures.size(), 1);
    const QVariantMap capture = answer.captures.at(0).toMap();
    QVERIFY(!capture.contains(QGCGeoTagCapture::timeSinceBootMs));
    QVERIFY(!capture.contains(QGCGeoTagCapture::utcTimeUSecs));
    QCOMPARE(capture.value(QGCGeoTagCapture::recordTimeUSecs).toULongLong(), kRecordTimeUSecs);
}

void HostGeoTagServiceTest::_capturesErrors_test()
{
    QTemporaryDir dir;
    QGCGeoTagServiceImpl service;
    const QStringList names{QStringLiteral("empty.ulg"), QStringLiteral("empty.bin"), QStringLiteral("empty.tlog"), QStringLiteral("notes.txt")};
    for (const QString& name : names) {
        QVERIFY(writeFile(dir.filePath(name), QByteArray()));
        const CapturesAnswer answer = readCaptures(service, dir.filePath(name));
        QVERIFY2(!answer.error.isEmpty() && (answer.error != QStringLiteral("No answer")), qPrintable(name));
        QVERIFY(answer.captures.isEmpty());
    }

    const CapturesAnswer missing = readCaptures(service, dir.filePath(QStringLiteral("missing.ulg")));
    QVERIFY(!missing.error.isEmpty());
    QVERIFY(missing.error != QStringLiteral("No answer"));
}

void HostGeoTagServiceTest::_photoInfo_test()
{
    QTemporaryDir dir;
    const QString noExif = dir.filePath(QStringLiteral("no_exif.jpg"));
    const QString png = dir.filePath(QStringLiteral("image.png"));
    const QString missing = dir.filePath(QStringLiteral("missing.jpg"));
    QVERIFY(writeFile(noExif, kEmptyJpeg));
    QVERIFY(writeFile(png, QByteArrayLiteral("\x89PNG\r\n")));

    QGCGeoTagServiceImpl service;
    QSignalSpy infoSpy(&service, &QGCGeoTagService::photoInfoReady);
    QSignalSpy finishedSpy(&service, &QGCGeoTagService::requestFinished);
    const QStringList paths{kPhoto, missing, noExif, png, kPhoto};
    const int id = service.requestPhotoInfo(paths);
    QVERIFY(finishedSpy.wait(TestTimeout::longMs()));
    QCOMPARE(finishedSpy.first().first().toInt(), id);
    QCOMPARE(infoSpy.size(), paths.size());
    for (int i = 0; i < paths.size(); ++i) {
        QCOMPARE(infoSpy.at(i).at(0).toInt(), id);
        QCOMPARE(infoSpy.at(i).at(1).toString(), paths.at(i));
    }

    const QVariantMap info = infoSpy.at(0).at(2).toMap();
    QCOMPARE(info.value(QGCGeoTagPhoto::time).toString(), kPhotoTime);
    QCOMPARE_LT(QGeoCoordinate(43.46744833, 11.88512663)
                    .distanceTo(QGeoCoordinate(info.value(QGCGeoTagPosition::latitude).toDouble(), info.value(QGCGeoTagPosition::longitude).toDouble())),
                1.0);
    QVERIFY(!info.contains(QGCGeoTagPhoto::error));
    QCOMPARE(infoSpy.at(1).at(2).toMap().keys(), QStringList{QGCGeoTagPhoto::error});
    QVERIFY(infoSpy.at(2).at(2).toMap().isEmpty());
    QVERIFY(infoSpy.at(3).at(2).toMap().isEmpty());
}

void HostGeoTagServiceTest::_taggedCopyHemispheres_test_data()
{
    QTest::addColumn<QGeoCoordinate>("coordinate");

    QTest::newRow("north east") << QGeoCoordinate(47.3977421, 8.5455938, 488.25);
    QTest::newRow("north west") << QGeoCoordinate(40.7127537, -74.0059728, 10.5);
    QTest::newRow("south east, below sea level") << QGeoCoordinate(-33.8688197, 151.2092955, -12.5);
    QTest::newRow("south west, no altitude") << QGeoCoordinate(-22.9068467, -43.1728965);
}

void HostGeoTagServiceTest::_taggedCopyHemispheres_test()
{
    QFETCH(const QGeoCoordinate, coordinate);

    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QVERIFY(writeFile(source, readFile(kPhoto)));
    const QByteArray sourceHash = hashOf(source);

    QVariantMap position = positionMap(coordinate.latitude(), coordinate.longitude());
    const bool hasAltitude = !qIsNaN(coordinate.altitude());
    if (hasAltitude) {
        position.insert(QGCGeoTagPosition::altitude, coordinate.altitude());
    }

    QGCGeoTagServiceImpl service;
    QCOMPARE(tagCopy(service, source, target, position), QString());
    QCOMPARE(hashOf(source), sourceHash);
    QCOMPARE(filesIn(dir.path()), QStringList({QStringLiteral("source.jpg"), QStringLiteral("target.jpg")}));
    QCOMPARE(QFile::permissions(target), QFile::permissions(source));

    const QVariantMap info = readInfo(service, target);
    const QGeoCoordinate written(info.value(QGCGeoTagPosition::latitude).toDouble(), info.value(QGCGeoTagPosition::longitude).toDouble());
    QCOMPARE_LT(written.distanceTo(coordinate), 0.1);
    QCOMPARE(info.contains(QGCGeoTagPosition::altitude), hasAltitude);
    if (hasAltitude) {
        QCOMPARE_LT(qAbs(info.value(QGCGeoTagPosition::altitude).toDouble() - coordinate.altitude()), 0.1);
    }
    QCOMPARE(info.value(QGCGeoTagPhoto::time).toString(), kPhotoTime);

    // The image itself is untouched
    const QByteArray image = readFile(source).last(100000);
    QVERIFY(readFile(target).endsWith(image));
}

void HostGeoTagServiceTest::_taggedCopyTime_test()
{
    QTemporaryDir dir;
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QGCGeoTagServiceImpl service;

    // Written as it is, whatever its time zone
    const QDateTime time(QDate(2026, 3, 4), QTime(5, 6, 7, 890), QTimeZone::fromSecondsAheadOfUtc(5 * 3600));
    QCOMPARE(tagCopy(service, kPhoto, target, QVariantMap(), time), QString());

    const QVariantMap before = readInfo(service, kPhoto);
    const QVariantMap after = readInfo(service, target);
    QCOMPARE(after.value(QGCGeoTagPhoto::time).toString(), QStringLiteral("2026:03:04 05:06:07"));
    QCOMPARE(after.value(QGCGeoTagPosition::latitude), before.value(QGCGeoTagPosition::latitude));
    QCOMPARE(after.value(QGCGeoTagPosition::longitude), before.value(QGCGeoTagPosition::longitude));
}

void HostGeoTagServiceTest::_taggedCopyPhotoWithoutExif_test()
{
    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    const QString first = dir.filePath(QStringLiteral("first.jpg"));
    const QString second = dir.filePath(QStringLiteral("second.jpg"));
    QVERIFY(writeFile(source, kEmptyJpeg));

    QGCGeoTagServiceImpl service;
    QCOMPARE(tagCopy(service, source, first, positionMap(-33.8688197, 151.2092955)), QString());
    QCOMPARE(tagCopy(service, first, second, positionMap(47.5, 8.5)), QString());

    // A position alone adds no time: the photo has none, and the EXIF library must not write the current one
    const QByteArray currentYear = QDate::currentDate().toString(QStringLiteral("yyyy:")).toLatin1();
    for (const QString& path : {first, second}) {
        const QVariantMap info = readInfo(service, path);
        QVERIFY(info.contains(QGCGeoTagPosition::latitude));
        QVERIFY(!info.contains(QGCGeoTagPhoto::time));
        QVERIFY(!readFile(path).contains(currentYear));
        QVERIFY(readFile(path).endsWith(kEmptyJpeg.sliced(2)));
    }
}

void HostGeoTagServiceTest::_taggedCopyKeepsOtherSegments_test()
{
    // XMP uses the marker of the EXIF segment, and can come first
    const QByteArray xmpData = QByteArrayLiteral("http://ns.adobe.com/xap/1.0/\0<x:xmpmeta/>");
    QByteArray xmpSegment = QByteArrayLiteral("\xFF\xE1");
    const quint16 xmpLength = qToBigEndian<quint16>(static_cast<quint16>(xmpData.size() + 2));
    xmpSegment.append(reinterpret_cast<const char*>(&xmpLength), sizeof(xmpLength));
    xmpSegment.append(xmpData);

    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QVERIFY(writeFile(source, readFile(kPhoto).insert(2, xmpSegment)));

    QGCGeoTagServiceImpl service;
    QCOMPARE(tagCopy(service, source, target, positionMap(47.5, 8.5)), QString());
    QCOMPARE(readFile(target).indexOf(xmpSegment), 2);
    QCOMPARE(readFile(target).count(QByteArrayLiteral("Exif\0\0")), 1);
    const QVariantMap info = readInfo(service, target);
    QCOMPARE_LT(qAbs(info.value(QGCGeoTagPosition::latitude).toDouble() - 47.5), 1e-6);
    QCOMPARE(info.value(QGCGeoTagPhoto::time).toString(), kPhotoTime);
}

void HostGeoTagServiceTest::_fillBytesBeforeSegment_test()
{
    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QVERIFY(writeFile(source, readFile(kPhoto).insert(2, QByteArray(5, '\xFF'))));

    QGCGeoTagServiceImpl service;
    QCOMPARE(readInfo(service, source).value(QGCGeoTagPhoto::time).toString(), kPhotoTime);
    QCOMPARE(tagCopy(service, source, target, positionMap(10.0, 20.0)), QString());
    QCOMPARE(readInfo(service, target).value(QGCGeoTagPosition::latitude).toDouble(), 10.0);
}

void HostGeoTagServiceTest::_damagedPhotoAnswersFast_test_data()
{
    QTest::addColumn<QByteArray>("repeated");

    QTest::newRow("fill bytes") << QByteArrayLiteral("\xFF");
    QTest::newRow("empty segments") << QByteArrayLiteral("\xFF\xE0\x00\x02");
}

void HostGeoTagServiceTest::_damagedPhotoAnswersFast_test()
{
    QFETCH(QByteArray, repeated);

    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    QVERIFY(writeFile(source, QByteArrayLiteral("\xFF\xD8") + repeated.repeated(kLargePhotoSize / repeated.size())));

    QGCGeoTagServiceImpl service;
    QElapsedTimer timer;
    timer.start();
    QCOMPARE(readInfo(service, source), QVariantMap());
    QVERIFY(tagCopy(service, source, dir.filePath(QStringLiteral("target.jpg")), positionMap(10.0, 20.0)).startsWith(QStringLiteral("Not a JPEG photo")));
    // A walk to the end of the file takes seconds, so this bound has a wide margin on both sides
    QCOMPARE_LT(timer.elapsed(), 1000);
}

void HostGeoTagServiceTest::_damagedJpegHeader_test_data()
{
    QTest::addColumn<QByteArray>("photo");

    QTest::newRow("cut off in the EXIF segment") << readFile(kPhoto).first(1000);
    QTest::newRow("segment length under 2") << readFile(kPhoto).insert(2, QByteArrayLiteral("\xFF\xE0\x00\x01"));
}

void HostGeoTagServiceTest::_damagedJpegHeader_test()
{
    QFETCH(QByteArray, photo);

    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    QVERIFY(writeFile(source, photo));

    QGCGeoTagServiceImpl service;
    QVERIFY(!readInfo(service, source).contains(QGCGeoTagPhoto::error));
    QVERIFY(tagCopy(service, source, dir.filePath(QStringLiteral("target.jpg")), positionMap(10.0, 20.0)).startsWith(QStringLiteral("Not a JPEG photo")));
    QCOMPARE(filesIn(dir.path()), QStringList({QStringLiteral("source.jpg")}));
}

void HostGeoTagServiceTest::_secondExifSegment_test()
{
    // A second EXIF segment with another time, behind the one of the real photo
    QByteArray other = kEmptyJpeg;
    ExifData* const data = ExifUtility::createNew();
    const bool saved = ExifUtility::writeDateTimeOriginal(data, QDateTime(QDate(2001, 2, 3), QTime(4, 5, 6))) && ExifUtility::saveToBuffer(data, other);
    exif_data_unref(data);
    QVERIFY(saved);
    const QByteArray secondSegment = other.sliced(2, other.size() - kEmptyJpeg.size());

    QByteArray photo = readFile(kPhoto);
    QCOMPARE(photo.sliced(2, 2), QByteArrayLiteral("\xFF\xE1"));
    const qsizetype firstEnd = 4 + qFromBigEndian<quint16>(photo.constData() + 4);
    photo.insert(firstEnd, secondSegment);

    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QVERIFY(writeFile(source, photo));

    QGCGeoTagServiceImpl service;
    QCOMPARE(readInfo(service, source).value(QGCGeoTagPhoto::time).toString(), kPhotoTime);
    QCOMPARE(tagCopy(service, source, target, positionMap(10.0, 20.0)), QString());
    // The second segment and everything behind it are copied as they are
    QVERIFY(readFile(target).endsWith(photo.sliced(firstEnd)));
    const QVariantMap info = readInfo(service, target);
    QCOMPARE(info.value(QGCGeoTagPosition::latitude).toDouble(), 10.0);
    QCOMPARE(info.value(QGCGeoTagPhoto::time).toString(), kPhotoTime);
}

void HostGeoTagServiceTest::_taggedCopyNothingToWrite_test()
{
    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("image.png"));
    QVERIFY(writeFile(source, QByteArrayLiteral("\x89PNG\r\n some bytes")));

    QGCGeoTagServiceImpl service;
    const QList<QVariantMap> positions{QVariantMap(), {{QGCGeoTagPosition::latitude, 47.5}}, positionMap(91.0, 8.5), positionMap(qQNaN(), 8.5)};
    for (int i = 0; i < positions.size(); ++i) {
        const QString target = dir.filePath(QStringLiteral("copy%1.png").arg(i));
        QCOMPARE(tagCopy(service, source, target, positions.at(i)), QString());
        QCOMPARE(hashOf(target), hashOf(source));
    }
}

void HostGeoTagServiceTest::_taggedCopyErrors_test()
{
    QTemporaryDir dir;
    const QString existing = dir.filePath(QStringLiteral("existing.jpg"));
    const QString png = dir.filePath(QStringLiteral("image.png"));
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QVERIFY(writeFile(existing, QByteArrayLiteral("keep")));
    QVERIFY(writeFile(png, QByteArrayLiteral("\x89PNG\r\n")));
    const QStringList filesBefore = filesIn(dir.path());

    QGCGeoTagServiceImpl service;
    const QVariantMap position = positionMap(47.5, 8.5);
    const QList<std::pair<QString, QString>> requests{
        {kPhoto, existing},
        {existing, existing},
        {dir.filePath(QStringLiteral("missing.jpg")), target},
        {png, target},
        {kPhoto, dir.filePath(QStringLiteral("missing/target.jpg"))},
    };
    for (const auto& [source, requestTarget] : requests) {
        const QString error = tagCopy(service, source, requestTarget, position);
        QVERIFY(!error.isEmpty());
        QVERIFY(error != QStringLiteral("No answer"));
    }
    QCOMPARE(filesIn(dir.path()), filesBefore);
    QCOMPARE(readFile(existing), QByteArrayLiteral("keep"));
}

void HostGeoTagServiceTest::_taggedCopyExifErrors_test()
{
    QTemporaryDir dir;
    const QString source = dir.filePath(QStringLiteral("source.jpg"));
    const QString target = dir.filePath(QStringLiteral("target.jpg"));
    QGCGeoTagServiceImpl service;

    // The latitude entry has no room for three parts
    QVERIFY(writeFile(source, jpegWithEntry(EXIF_IFD_GPS, EXIF_TAG_GPS_LATITUDE, EXIF_FORMAT_RATIONAL, 1)));
    QVERIFY(!tagCopy(service, source, target, positionMap(47.5, 8.5)).isEmpty());
    QVERIFY(!QFile::exists(target));

    // The segment has no room for a position
    const qsizetype overhead = jpegWithEntry(EXIF_IFD_EXIF, EXIF_TAG_USER_COMMENT, EXIF_FORMAT_UNDEFINED, 100).size() - kEmptyJpeg.size() - 100;
    const QByteArray full = jpegWithEntry(EXIF_IFD_EXIF, EXIF_TAG_USER_COMMENT, EXIF_FORMAT_UNDEFINED, 65500 - overhead);
    QCOMPARE_GT(full.size(), 65000);
    QVERIFY(writeFile(source, full));
    QVERIFY(!tagCopy(service, source, target, positionMap(47.5, 8.5)).isEmpty());
    QVERIFY(!QFile::exists(target));
}

void HostGeoTagServiceTest::_cancelPhotoInfo_test()
{
    QTemporaryDir dir;
    const QString photo = dir.filePath(QStringLiteral("photo.jpg"));
    QVERIFY(writeLargePhoto(photo));

    QGCGeoTagServiceImpl service;
    QSignalSpy infoSpy(&service, &QGCGeoTagService::photoInfoReady);
    QSignalSpy finishedSpy(&service, &QGCGeoTagService::requestFinished);
    const int id = service.requestPhotoInfo(QStringList(kPhotoCount, photo));
    (void) connect(&service, &QGCGeoTagService::photoInfoReady, &service, [&](int requestId) {
        if (infoSpy.size() == kPhotoCount / 2) {
            service.cancel(requestId);
        }
    });

    QVERIFY(waitForEarlierRequests(service));
    QCOMPARE(infoSpy.size(), kPhotoCount / 2);
    QCOMPARE(finishedSpy.size(), 1);
    QVERIFY(finishedSpy.first().first().toInt() != id);
    service.cancel(id);
    service.cancel(-1);
}

void HostGeoTagServiceTest::_cancelTaggedCopies_test()
{
    QTemporaryDir dir;
    QTemporaryDir targets;
    const QString photo = dir.filePath(QStringLiteral("photo.jpg"));
    QVERIFY(writeLargePhoto(photo));

    QGCGeoTagServiceImpl service;
    QSignalSpy spy(&service, &QGCGeoTagService::taggedCopyReady);
    QList<int> ids;
    QStringList filesAtCancel;
    (void) connect(&service, &QGCGeoTagService::taggedCopyReady, &service, [&]() {
        if (spy.size() == 3) {
            for (const int id : std::as_const(ids)) {
                service.cancel(id);
            }
            filesAtCancel = filesIn(targets.path()).filter(QStringLiteral("target"));
        }
    });
    for (int i = 0; i < kPhotoCount; ++i) {
        ids.append(service.requestTaggedCopy(photo, targets.filePath(QStringLiteral("target%1.jpg").arg(i)), positionMap(47.5, 8.5), QDateTime()));
    }

    QVERIFY(waitForEarlierRequests(service));
    QCOMPARE(spy.size(), 3);
    QCOMPARE_LT(filesAtCancel.size(), kPhotoCount);
    // No target appeared after the cancel, no temporary file is left, and every target is whole
    QCOMPARE(filesIn(targets.path()), filesAtCancel);
    for (const QString& name : std::as_const(filesAtCancel)) {
        QCOMPARE_GE(QFileInfo(targets.filePath(name)).size(), kLargePhotoSize - 1024);
    }
}

void HostGeoTagServiceTest::_destroyWhileRunning_test()
{
    QTemporaryDir dir;
    QTemporaryDir targets;
    const QString photo = dir.filePath(QStringLiteral("photo.jpg"));
    QVERIFY(writeLargePhoto(photo));

    auto service = std::make_unique<QGCGeoTagServiceImpl>();
    QSignalSpy spy(service.get(), &QGCGeoTagService::taggedCopyReady);
    for (int i = 0; i < kPhotoCount; ++i) {
        (void) service->requestTaggedCopy(photo, targets.filePath(QStringLiteral("target%1.jpg").arg(i)), positionMap(47.5, 8.5), QDateTime());
    }
    QVERIFY(spy.wait(TestTimeout::longMs()));

    service.reset();
    const QStringList files = filesIn(targets.path());
    QCOMPARE_LT(files.size(), kPhotoCount);
    QCOMPARE(files.filter(QStringLiteral("target")), files);
    QCoreApplication::processEvents();
    QCOMPARE(filesIn(targets.path()), files);
}

void HostGeoTagServiceTest::_mainThreadStaysFree_test()
{
    QTemporaryDir dir;
    QStringList photos;
    for (int i = 0; i < kPhotoCount; ++i) {
        photos.append(dir.filePath(QStringLiteral("photo%1.jpg").arg(i)));
        QVERIFY(writeLargePhoto(photos.last()));
    }

    TimedGeoTagService service;
    QSignalSpy infoSpy(&service, &QGCGeoTagService::photoInfoReady);
    QSignalSpy copySpy(&service, &QGCGeoTagService::taggedCopyReady);
    // Queued to another object, because a delete can take 40 ms and is not the service's work
    QObject remover;
    (void) connect(&service, &QGCGeoTagService::taggedCopyReady, &remover, [](int, const QString& target) { (void) QFile::remove(target); }, Qt::QueuedConnection);

    service.addTimeOf([&]() {
        (void) service.requestPhotoInfo(photos);
        for (const QString& photo : std::as_const(photos)) {
            (void) service.requestTaggedCopy(photo, photo + QStringLiteral(".copy.jpg"), positionMap(47.5, 8.5), QDateTime());
        }
    });
    QVERIFY(waitForEarlierRequests(service));

    QCOMPARE(infoSpy.size(), kPhotoCount);
    QCOMPARE(copySpy.size(), kPhotoCount);
    QVERIFY(std::ranges::all_of(copySpy, [](const QVariantList& arguments) { return arguments.last().toString().isEmpty(); }));
    // The sum of all blocks is under the limit for one
    QCOMPARE_LE(service.mainThreadTime(), std::chrono::milliseconds(50));
}

UT_REGISTER_TEST(HostGeoTagServiceTest, TestLabel::Integration)

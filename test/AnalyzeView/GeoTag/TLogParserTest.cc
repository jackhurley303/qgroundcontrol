#include "TLogParserTest.h"

#include <vector>

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QScopedPointer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QtEndian>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "ExifUtility.h"
#include "GeoTagController.h"
#include "GeoTagData.h"
#include "MAVLinkLib.h"
#include "TLogParser.h"

namespace {

constexpr quint64 kRecordTimeSecs = 1700000000ULL;
constexpr quint64 kCaptureTimeSecs = 1600000000ULL;
// Parts of a second, so that a time which is cut to seconds does not pass
constexpr quint64 kRecordFractionUSecs = 654321ULL;
constexpr quint64 kCaptureFractionUSecs = 123456ULL;
constexpr int32_t kLat = 475000000;
constexpr int32_t kLon = 85000000;

void appendRecord(QByteArray& tlog, quint64 recordTimeSecs, const mavlink_message_t& message)
{
    uint8_t buffer[MAVLINK_MAX_PACKET_LEN]{};
    const int length = mavlink_msg_to_send_buffer(buffer, &message);

    const quint64 timestamp = qToBigEndian<quint64>((recordTimeSecs * 1000000) + kRecordFractionUSecs);
    (void) tlog.append(reinterpret_cast<const char*>(&timestamp), sizeof(timestamp));
    (void) tlog.append(reinterpret_cast<const char*>(buffer), length);
}

void appendHeartbeat(QByteArray& tlog, quint64 recordTimeSecs)
{
    mavlink_message_t message{};
    (void) mavlink_msg_heartbeat_pack(1, MAV_COMP_ID_AUTOPILOT1, &message, MAV_TYPE_QUADROTOR, MAV_AUTOPILOT_PX4, 0, 0, MAV_STATE_ACTIVE);
    appendRecord(tlog, recordTimeSecs, message);
}

struct ImageCaptured
{
    int32_t index = 0;
    quint64 timeUtcSecs = kCaptureTimeSecs;
    uint32_t timeBootMs = 12345;
    int8_t result = 1;
    uint8_t compId = MAV_COMP_ID_CAMERA;
    uint8_t cameraId = 0;
};

void appendImageCaptured(QByteArray& tlog, quint64 recordTimeSecs, const ImageCaptured& capture)
{
    const float q[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const char fileUrl[MAVLINK_MSG_CAMERA_IMAGE_CAPTURED_FIELD_FILE_URL_LEN]{};
    const quint64 timeUtcUSecs = (capture.timeUtcSecs == 0) ? 0 : ((capture.timeUtcSecs * 1000000) + kCaptureFractionUSecs);

    mavlink_message_t message{};
    (void) mavlink_msg_camera_image_captured_pack(
        1, capture.compId, &message, capture.timeBootMs, timeUtcUSecs, capture.cameraId, kLat, kLon, 123000, 50000, q, capture.index, capture.result, fileUrl);
    appendRecord(tlog, recordTimeSecs, message);
}

void appendCameraFeedback(QByteArray& tlog, quint64 recordTimeSecs, uint16_t index, quint64 captureTimeSecs = kCaptureTimeSecs)
{
    mavlink_message_t message{};
    (void) mavlink_msg_camera_feedback_pack(1, MAV_COMP_ID_AUTOPILOT1, &message, captureTimeSecs * 1000000, 1, 0, index, kLat, kLon, 123.0f, 50.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0, 0);
    appendRecord(tlog, recordTimeSecs, message);
}

QList<GeoTagData> parse(const QByteArray& tlog)
{
    QList<GeoTagData> cameraFeedback;
    QString errorMessage;
    (void) TLogParser::getTagsFromLog(tlog, cameraFeedback, errorMessage);
    return cameraFeedback;
}

QList<uint32_t> sequences(const QList<GeoTagData>& cameraFeedback)
{
    QList<uint32_t> result;
    for (const GeoTagData& feedback : cameraFeedback) {
        result.append(feedback.imageSequence);
    }
    return result;
}

}  // namespace

void TLogParserTest::_imageCapturedTest()
{
    QByteArray tlog;
    appendHeartbeat(tlog, kRecordTimeSecs);
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 7});

    const QList<GeoTagData> cameraFeedback = parse(tlog);
    QCOMPARE(cameraFeedback.size(), 1);

    const GeoTagData feedback = cameraFeedback.constFirst();
    QVERIFY(feedback.isValid());
    QCOMPARE(feedback.imageSequence, 7u);
    QCOMPARE(feedback.timestamp, static_cast<qint64>(kCaptureTimeSecs));
    QCOMPARE(feedback.timestampUTC, static_cast<qint64>(kCaptureTimeSecs));
    QCOMPARE(feedback.coordinate.latitude(), 47.5);
    QCOMPARE(feedback.coordinate.longitude(), 8.5);
    QCOMPARE(feedback.coordinate.altitude(), 123.0);
    QVERIFY(feedback.timeSinceBootMs.has_value());
    QCOMPARE(*feedback.timeSinceBootMs, 12345);
    QCOMPARE(feedback.componentId, static_cast<int>(MAV_COMP_ID_CAMERA));
    QCOMPARE(feedback.utcTimeUSecs.value_or(0), static_cast<qint64>((kCaptureTimeSecs * 1000000) + kCaptureFractionUSecs));
    QCOMPARE(feedback.recordTimeUSecs.value_or(0), static_cast<qint64>(((kRecordTimeSecs + 1) * 1000000) + kRecordFractionUSecs));

    QByteArray noBootTime;
    appendImageCaptured(noBootTime, kRecordTimeSecs, {.timeBootMs = 0});
    QCOMPARE(parse(noBootTime).size(), 1);
    QVERIFY(!parse(noBootTime).constFirst().timeSinceBootMs.has_value());
}

void TLogParserTest::_cameraFeedbackTest()
{
    QByteArray tlog;
    appendCameraFeedback(tlog, kRecordTimeSecs, 3);
    appendCameraFeedback(tlog, kRecordTimeSecs + 1, 3);
    appendCameraFeedback(tlog, kRecordTimeSecs + 2, 4);

    const QList<GeoTagData> cameraFeedback = parse(tlog);
    QCOMPARE(sequences(cameraFeedback), QList<uint32_t>({3, 4}));
    QCOMPARE(cameraFeedback.constFirst().timestamp, static_cast<qint64>(kRecordTimeSecs));
    QCOMPARE(cameraFeedback.constFirst().coordinate.latitude(), 47.5);
    QCOMPARE(cameraFeedback.constFirst().coordinate.altitude(), 123.0);
    QVERIFY(!cameraFeedback.constFirst().timeSinceBootMs.has_value());
    QVERIFY(!cameraFeedback.constFirst().utcTimeUSecs.has_value());
    QCOMPARE(cameraFeedback.constFirst().componentId, static_cast<int>(MAV_COMP_ID_AUTOPILOT1));
    QCOMPARE(cameraFeedback.constFirst().recordTimeUSecs.value_or(0), static_cast<qint64>((kRecordTimeSecs * 1000000) + kRecordFractionUSecs));
}

void TLogParserTest::_bothMessagesTest()
{
    QByteArray tlog;
    // CAMERA_FEEDBACK comes first, it must still be dropped
    appendCameraFeedback(tlog, kRecordTimeSecs, 100);
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 1});
    appendCameraFeedback(tlog, kRecordTimeSecs + 2, 101);

    QCOMPARE(sequences(parse(tlog)), QList<uint32_t>({1}));
}

void TLogParserTest::_repeatedIndexTest()
{
    QByteArray tlog;
    appendImageCaptured(tlog, kRecordTimeSecs, {.index = 1});
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 1});
    appendImageCaptured(tlog, kRecordTimeSecs + 2, {.index = 2});
    // Each camera counts its own images, whether it has its own component or only its own camera id
    appendImageCaptured(tlog, kRecordTimeSecs + 3, {.index = 1, .compId = MAV_COMP_ID_CAMERA2});
    appendImageCaptured(tlog, kRecordTimeSecs + 4, {.index = 1, .cameraId = 1});

    QCOMPARE(sequences(parse(tlog)), QList<uint32_t>({1, 2, 1, 1}));

    // A camera may stamp time_boot_ms anew when it sends a lost capture again
    QByteArray resent;
    appendImageCaptured(resent, kRecordTimeSecs, {.index = 1});
    appendImageCaptured(resent, kRecordTimeSecs + 1, {.index = 1, .timeBootMs = 99999});
    QCOMPARE(sequences(parse(resent)), QList<uint32_t>({1}));
}

void TLogParserTest::_reusedIndexTest()
{
    // A reboot starts the index again, the message's own times tell the captures apart
    QByteArray utcTime;
    appendImageCaptured(utcTime, kRecordTimeSecs, {.index = 1});
    appendImageCaptured(utcTime, kRecordTimeSecs + 1, {.index = 1, .timeUtcSecs = kCaptureTimeSecs + 60});
    QCOMPARE(sequences(parse(utcTime)), QList<uint32_t>({1, 1}));

    QByteArray bootTime;
    appendImageCaptured(bootTime, kRecordTimeSecs, {.index = 1, .timeUtcSecs = 0});
    appendImageCaptured(bootTime, kRecordTimeSecs + 1, {.index = 1, .timeUtcSecs = 0, .timeBootMs = 500});
    QCOMPARE(sequences(parse(bootTime)), QList<uint32_t>({1, 1}));

    QByteArray feedback;
    appendCameraFeedback(feedback, kRecordTimeSecs, 1);
    appendCameraFeedback(feedback, kRecordTimeSecs + 1, 1, kCaptureTimeSecs + 60);
    QCOMPARE(sequences(parse(feedback)), QList<uint32_t>({1, 1}));
}

void TLogParserTest::_failedCaptureTest()
{
    QByteArray tlog;
    appendImageCaptured(tlog, kRecordTimeSecs, {.index = 1, .result = 0});
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 2});
    // A later success for the failed index counts
    appendImageCaptured(tlog, kRecordTimeSecs + 2, {.index = 1});

    QCOMPARE(sequences(parse(tlog)), QList<uint32_t>({2, 1}));

    // A log of only failed captures still counts as holding CAMERA_IMAGE_CAPTURED
    QByteArray failedOnly;
    appendImageCaptured(failedOnly, kRecordTimeSecs, {.result = 0});
    appendCameraFeedback(failedOnly, kRecordTimeSecs + 1, 1);
    QVERIFY(parse(failedOnly).isEmpty());
}

void TLogParserTest::_unknownUtcTimeTest()
{
    QByteArray tlog;
    appendImageCaptured(tlog, kRecordTimeSecs, {.timeUtcSecs = 0});

    const QList<GeoTagData> cameraFeedback = parse(tlog);
    QCOMPARE(cameraFeedback.size(), 1);
    QCOMPARE(cameraFeedback.constFirst().timestamp, static_cast<qint64>(kRecordTimeSecs));
    QCOMPARE(cameraFeedback.constFirst().timestampUTC, static_cast<qint64>(kRecordTimeSecs));
    QVERIFY(!cameraFeedback.constFirst().utcTimeUSecs.has_value());
}

void TLogParserTest::_recordTimeOutOfRangeTest()
{
    // In microseconds this is above the qint64 range
    constexpr quint64 kDamagedRecordTimeSecs = 10000000000000ULL;
    QByteArray tlog;
    appendImageCaptured(tlog, kDamagedRecordTimeSecs, {.index = 1});

    const QList<GeoTagData> cameraFeedback = parse(tlog);
    QCOMPARE(cameraFeedback.size(), 1);
    QVERIFY(!cameraFeedback.constFirst().recordTimeUSecs.has_value());
    QVERIFY(cameraFeedback.constFirst().utcTimeUSecs.has_value());
}

void TLogParserTest::_captureOrderTest()
{
    QByteArray tlog;
    appendImageCaptured(tlog, kRecordTimeSecs, {.index = 2, .timeUtcSecs = kCaptureTimeSecs + 2});
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 1, .timeUtcSecs = kCaptureTimeSecs + 1});

    QCOMPARE(sequences(parse(tlog)), QList<uint32_t>({1, 2}));
}

void TLogParserTest::_noCaptureTest()
{
    QByteArray tlog;
    appendHeartbeat(tlog, kRecordTimeSecs);

    for (const QByteArray& log : {tlog, QByteArray(), QByteArray("This is not a telemetry log")}) {
        QList<GeoTagData> cameraFeedback;
        QString errorMessage;
        QVERIFY(!TLogParser::getTagsFromLog(log, cameraFeedback, errorMessage));
        QVERIFY(cameraFeedback.isEmpty());
        QCOMPARE(errorMessage, QStringLiteral("No camera capture messages found in telemetry log"));
    }
}

void TLogParserTest::_truncatedLogTest()
{
    QByteArray tlog;
    appendImageCaptured(tlog, kRecordTimeSecs, {.index = 1});
    const qsizetype firstRecordSize = tlog.size();
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 2});

    for (qsizetype length = 0; length < tlog.size(); ++length) {
        // An exact size heap copy, so that a sanitizer build catches any read past the end
        const std::vector<char> log(tlog.constData(), tlog.constData() + length);
        QList<GeoTagData> cameraFeedback;
        QString errorMessage;
        const bool success = TLogParser::getTagsFromLog(log.data(), static_cast<qint64>(log.size()), cameraFeedback, errorMessage);
        QCOMPARE(success, length >= firstRecordSize);
        QCOMPARE(cameraFeedback.size(), success ? 1 : 0);
    }
}

void TLogParserTest::_damagedLogTest()
{
    QByteArray tlog;
    appendImageCaptured(tlog, kRecordTimeSecs, {.index = 1});
    const qsizetype damagedStart = tlog.size();
    appendImageCaptured(tlog, kRecordTimeSecs + 1, {.index = 2});
    const qsizetype damagedEnd = tlog.size();
    appendImageCaptured(tlog, kRecordTimeSecs + 2, {.index = 3});

    // Corrupt the checksum of the middle frame
    tlog[damagedEnd - 1] = static_cast<char>(tlog[damagedEnd - 1] ^ 0xFF);
    QCOMPARE(sequences(parse(tlog)), QList<uint32_t>({1, 3}));

    // Cut the middle record short, so that its frame header claims bytes of the next record
    tlog.remove(damagedStart + 20, 10);
    QCOMPARE(sequences(parse(tlog)), QList<uint32_t>({1, 3}));
}

void TLogParserTest::_controllerTagsImagesTest()
{
    constexpr int numImages = 3;
    constexpr int intervalSecs = 5;

    QTemporaryDir tempDir;
    const QString imageDirPath = tempDir.filePath(QStringLiteral("images"));
    const QString taggedDirPath = tempDir.filePath(QStringLiteral("tagged"));
    QVERIFY(QDir().mkpath(imageDirPath));
    QVERIFY(QDir().mkpath(taggedDirPath));

    QFile templateFile(QStringLiteral(":/unittest/DSCN0010.jpg"));
    QVERIFY(templateFile.open(QIODevice::ReadOnly));
    const QByteArray templateBuffer = templateFile.readAll();

    QByteArray tlog;
    for (int i = 0; i < numImages; ++i) {
        appendImageCaptured(tlog, kRecordTimeSecs + (i * intervalSecs), {.index = i, .timeUtcSecs = 0, .timeBootMs = 0});

        QByteArray imageBuffer = templateBuffer;
        ExifData* exifData = ExifUtility::loadFromBuffer(imageBuffer);
        QVERIFY(exifData != nullptr);
        QVERIFY(ExifUtility::writeDateTimeOriginal(exifData, QDateTime::fromSecsSinceEpoch(kCaptureTimeSecs + (i * intervalSecs))));
        QVERIFY(ExifUtility::saveToBuffer(exifData, imageBuffer));
        exif_data_unref(exifData);

        QFile imageFile(imageDirPath + QStringLiteral("/image_%1.jpg").arg(i));
        QVERIFY(imageFile.open(QIODevice::WriteOnly));
        QCOMPARE(imageFile.write(imageBuffer), imageBuffer.size());
    }

    const QString tlogPath = tempDir.filePath(QStringLiteral("test.tlog"));
    QFile tlogFile(tlogPath);
    QVERIFY(tlogFile.open(QIODevice::WriteOnly));
    QCOMPARE(tlogFile.write(tlog), tlog.size());
    tlogFile.close();

    QScopedPointer<GeoTagController> controller(new GeoTagController(nullptr));
    controller->setLogFile(tlogPath);
    controller->setImageDirectory(imageDirPath + "/");
    controller->setSaveDirectory(taggedDirPath);

    QSignalSpy inProgressSpy(controller.get(), &GeoTagController::inProgressChanged);
    controller->startTagging();
    QTRY_VERIFY_WITH_TIMEOUT(inProgressSpy.count() >= 2, TestTimeout::longMs());

    QVERIFY2(controller->errorMessage().isEmpty(), qPrintable(controller->errorMessage()));
    QCOMPARE(controller->taggedCount(), numImages);
    QCOMPARE(QDir(taggedDirPath).entryList({QStringLiteral("*.jpg")}, QDir::Files).size(), numImages);
}

UT_REGISTER_TEST(TLogParserTest, TestLabel::Unit, TestLabel::AnalyzeView)

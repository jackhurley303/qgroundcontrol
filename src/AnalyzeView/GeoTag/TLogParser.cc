#include "TLogParser.h"

#include <algorithm>
#include <compare>
#include <set>
#include <utility>

#include <QtCore/QCoreApplication>
#include <QtCore/QtEndian>

#include "GeoTagData.h"
#include "MAVLinkLib.h"
#include "QGCLoggingCategory.h"

QGC_LOGGING_CATEGORY(TLogParserLog, "AnalyzeView.TLogParser")

namespace TLogParser {

namespace {

// Each tlog record is a big-endian timestamp (microseconds since epoch) followed by one MAVLink frame
constexpr qint64 kRecordTimestampSize = sizeof(quint64);

/// Decodes the MAVLink frame which starts at data. Uses no channel state, so it is safe on any thread.
/// @return Size of the frame in bytes, 0 if no complete and valid frame starts at data
qint64 decodeFrame(const char* data, qint64 size, mavlink_message_t& message)
{
    const uint8_t stx = static_cast<uint8_t>(data[0]);
    if ((stx != MAVLINK_STX) && (stx != MAVLINK_STX_MAVLINK1)) {
        return 0;
    }

    mavlink_message_t buffer{};
    mavlink_status_t status{};
    mavlink_status_t resultStatus{};
    for (qint64 i = 0; i < size; ++i) {
        const uint8_t framing = mavlink_frame_char_buffer(&buffer, &status, static_cast<uint8_t>(data[i]), &message, &resultStatus);
        if (framing != MAVLINK_FRAMING_INCOMPLETE) {
            return (framing == MAVLINK_FRAMING_OK) ? (i + 1) : 0;
        }
        if (status.parse_state == MAVLINK_PARSE_STATE_IDLE) {
            break;
        }
    }

    return 0;
}

/// Repeats of one capture match in every field. A reboot reuses image indexes, with other message times.
struct CaptureKey
{
    uint32_t systemId;
    uint8_t componentId;
    uint8_t cameraId;
    uint32_t imageIndex;
    uint32_t timeBootMs;
    uint64_t timeUSecs;

    auto operator<=>(const CaptureKey&) const = default;
};

GeoTagData makeGeoTagData(uint8_t componentId, quint64 recordTimeUSecs, quint64 captureTimeUSecs, uint32_t imageSequence, const QGeoCoordinate& coordinate)
{
    GeoTagData feedback;
    feedback.componentId = componentId;
    if (std::in_range<qint64>(recordTimeUSecs)) {
        feedback.recordTimeUSecs = static_cast<qint64>(recordTimeUSecs);
    }
    feedback.timestamp = static_cast<qint64>(captureTimeUSecs / 1000000);
    feedback.timestampUTC = feedback.timestamp;
    feedback.imageSequence = imageSequence;
    feedback.coordinate = coordinate;
    feedback.captureResult = GeoTagData::CaptureResult::Success;

    return feedback;
}

}  // namespace

bool getTagsFromLog(const char* data, qint64 size, QList<GeoTagData>& cameraFeedback, QString& errorMessage)
{
    cameraFeedback.clear();

    QList<GeoTagData> imageCaptures;
    QList<GeoTagData> feedbackCaptures;
    std::set<CaptureKey> imageKeys;
    std::set<CaptureKey> feedbackKeys;
    bool hasImageCaptured = false;

    qint64 pos = 0;
    while ((pos + kRecordTimestampSize) < size) {
        const qint64 frameStart = pos + kRecordTimestampSize;
        mavlink_message_t message{};
        const qint64 frameSize = decodeFrame(data + frameStart, size - frameStart, message);
        if (frameSize == 0) {
            // Damaged or unknown data: resynchronize on the next byte
            ++pos;
            continue;
        }

        const quint64 recordTimeUSecs = qFromBigEndian<quint64>(data + pos);
        pos = frameStart + frameSize;

        if (message.msgid == MAVLINK_MSG_ID_CAMERA_IMAGE_CAPTURED) {
            hasImageCaptured = true;

            mavlink_camera_image_captured_t captured{};
            mavlink_msg_camera_image_captured_decode(&message, &captured);

            const uint32_t imageIndex = static_cast<uint32_t>(captured.image_index);
            // A camera may stamp time_boot_ms anew on a resend, so it only counts when time_utc is unknown
            const uint32_t keyBootMs = (captured.time_utc == 0) ? captured.time_boot_ms : 0;
            const CaptureKey key{message.sysid, message.compid, captured.camera_id, imageIndex, keyBootMs, captured.time_utc};
            const QGeoCoordinate coordinate(captured.lat / 1e7, captured.lon / 1e7, captured.alt / 1e3);
            if ((captured.capture_result == 0) || !coordinate.isValid() || imageKeys.contains(key)) {
                continue;
            }
            imageKeys.insert(key);

            const quint64 captureTimeUSecs = (captured.time_utc != 0) ? captured.time_utc : recordTimeUSecs;
            GeoTagData feedback = makeGeoTagData(message.compid, recordTimeUSecs, captureTimeUSecs, imageIndex, coordinate);
            if (captured.time_boot_ms != 0) {
                feedback.timeSinceBootMs = captured.time_boot_ms;
            }
            if ((captured.time_utc != 0) && std::in_range<qint64>(captured.time_utc)) {
                feedback.utcTimeUSecs = static_cast<qint64>(captured.time_utc);
            }
            imageCaptures.append(feedback);
        } else if (message.msgid == MAVLINK_MSG_ID_CAMERA_FEEDBACK) {
            mavlink_camera_feedback_t camera{};
            mavlink_msg_camera_feedback_decode(&message, &camera);

            const CaptureKey key{message.sysid, message.compid, camera.cam_idx, camera.img_idx, 0, camera.time_usec};
            const QGeoCoordinate coordinate(camera.lat / 1e7, camera.lng / 1e7, camera.alt_msl);
            if (!coordinate.isValid() || feedbackKeys.contains(key)) {
                continue;
            }
            feedbackKeys.insert(key);

            feedbackCaptures.append(makeGeoTagData(message.compid, recordTimeUSecs, recordTimeUSecs, camera.img_idx, coordinate));
        }
    }

    // CAMERA_FEEDBACK reports the same captures as CAMERA_IMAGE_CAPTURED, so it only counts on its own
    cameraFeedback = hasImageCaptured ? imageCaptures : feedbackCaptures;

    if (cameraFeedback.isEmpty()) {
        errorMessage = QCoreApplication::translate("TLogParser", "No camera capture messages found in telemetry log");
        return false;
    }

    // Messages can arrive out of capture order, matching against images requires oldest first
    std::stable_sort(cameraFeedback.begin(), cameraFeedback.end(), [](const GeoTagData& a, const GeoTagData& b) { return a.timestamp < b.timestamp; });

    qCDebug(TLogParserLog) << "Parsed" << cameraFeedback.size() << "camera capture events";

    return true;
}

}  // namespace TLogParser

#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

struct GeoTagData;

/// Parser for MAVLink telemetry logs (.tlog files)
/// Extracts camera captures from CAMERA_IMAGE_CAPTURED messages, or from CAMERA_FEEDBACK messages
/// when the log holds no CAMERA_IMAGE_CAPTURED
namespace TLogParser {

/// Parse a telemetry log from raw memory and extract camera capture events
/// @param data Pointer to the log data (can be memory-mapped)
/// @param size Size of the data in bytes
/// @param cameraFeedback Output list of camera capture events, oldest first
/// @param errorMessage Output error message if parsing fails
/// @return true if parsing succeeded
bool getTagsFromLog(const char* data, qint64 size, QList<GeoTagData>& cameraFeedback, QString& errorMessage);

/// Parse a telemetry log and extract camera capture events
/// @return true if parsing succeeded
inline bool getTagsFromLog(const QByteArray& log, QList<GeoTagData>& cameraFeedback, QString& errorMessage)
{
    return getTagsFromLog(log.constData(), log.size(), cameraFeedback, errorMessage);
}

}  // namespace TLogParser

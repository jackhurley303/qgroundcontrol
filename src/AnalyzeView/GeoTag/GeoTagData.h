#pragma once

#include <cstdint>
#include <optional>

#include <QtGui/QQuaternion>
#include <QtPositioning/QGeoCoordinate>

struct GeoTagData
{
    enum class CaptureResult : int8_t
    {
        NoFeedback = -1,
        Failure = 0,
        Success = 1
    };

    qint64 timestamp = 0;                   ///< Seconds since epoch
    qint64 timestampUTC = 0;                ///< Seconds since epoch (UTC)
    std::optional<qint64> timeSinceBootMs;  ///< Empty when the log holds none
    uint32_t imageSequence = 0;
    QGeoCoordinate coordinate;
    float groundDistance = 0.f;
    QQuaternion attitude;
    CaptureResult captureResult = CaptureResult::NoFeedback;

    bool isValid() const { return coordinate.isValid() && captureResult == CaptureResult::Success; }
};

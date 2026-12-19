#include "SyntheticTlog.h"

#include <algorithm>

#include <QtCore/QtEndian>

SyntheticTlog::SyntheticTlog(quint64 baseTimeUSecs)
    : _baseTimeUSecs(baseTimeUSecs)
{}

void SyntheticTlog::_append(double atSecs, const mavlink_message_t& msg)
{
    uint8_t buffer[MAVLINK_MAX_PACKET_LEN]{};
    const int cBuffer = mavlink_msg_to_send_buffer(buffer, &msg);

    const quint64 timeUSecs = _baseTimeUSecs + static_cast<quint64>(atSecs * 1e6);
    _events.append({timeUSecs, QByteArray(reinterpret_cast<const char*>(buffer), cBuffer)});
}

SyntheticTlog& SyntheticTlog::flight(int fromSecs, int toSecs)
{
    return _track(fromSecs, toSecs, true /* armed */);
}

SyntheticTlog& SyntheticTlog::ground(int fromSecs, int toSecs)
{
    return _track(fromSecs, toSecs, false /* armed */);
}

SyntheticTlog& SyntheticTlog::_track(int fromSecs, int toSecs, bool armed)
{
    for (int secs = fromSecs; secs < toSecs; secs++) {
        mavlink_message_t heartbeat{};
        (void) mavlink_msg_heartbeat_pack(
            kSysId, MAV_COMP_ID_AUTOPILOT1, &heartbeat, MAV_TYPE_QUADROTOR, MAV_AUTOPILOT_PX4, armed ? MAV_MODE_FLAG_SAFETY_ARMED : 0, 0, MAV_STATE_ACTIVE);
        _append(secs, heartbeat);

        // A track heading steadily north, so a seek has a non-degenerate trajectory to rebuild.
        (void) position(secs, kTrackStartLat + (secs * kTrackLatStepPerSec), kTrackLon);
    }

    return *this;
}

SyntheticTlog& SyntheticTlog::highLatency2(int fromSecs, int toSecs)
{
    for (int secs = fromSecs; secs < toSecs; secs++) {
        mavlink_message_t msg{};
        (void) mavlink_msg_high_latency2_pack(kSysId, MAV_COMP_ID_AUTOPILOT1, &msg, static_cast<uint32_t>(secs * 1000), MAV_TYPE_QUADROTOR, MAV_AUTOPILOT_PX4, 0, kTrackStartLat,
                                              kTrackLon, 100, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        _append(secs, msg);
    }

    return *this;
}

SyntheticTlog& SyntheticTlog::heartbeat(double atSecs, uint8_t sysId, uint8_t mavType)
{
    mavlink_message_t msg{};
    (void) mavlink_msg_heartbeat_pack(sysId, MAV_COMP_ID_AUTOPILOT1, &msg, mavType, MAV_AUTOPILOT_GENERIC, 0, 0, MAV_STATE_ACTIVE);
    _append(atSecs, msg);

    return *this;
}

SyntheticTlog& SyntheticTlog::position(double atSecs, int32_t lat, int32_t lon, uint8_t sysId)
{
    mavlink_message_t position{};
    (void) mavlink_msg_global_position_int_pack(sysId, MAV_COMP_ID_AUTOPILOT1, &position, static_cast<uint32_t>(atSecs * 1000), lat, lon, 100000, 50000, 0, 0, 0, 0);
    _append(atSecs, position);

    return *this;
}

SyntheticTlog& SyntheticTlog::heartbeatBurst(double atSecs, int cMessages)
{
    for (int i = 0; i < cMessages; i++) {
        mavlink_message_t heartbeat{};
        (void) mavlink_msg_heartbeat_pack(kSysId, MAV_COMP_ID_AUTOPILOT1, &heartbeat, MAV_TYPE_QUADROTOR, MAV_AUTOPILOT_PX4, MAV_MODE_FLAG_SAFETY_ARMED, 0, MAV_STATE_ACTIVE);
        _append(atSecs, heartbeat);
    }

    return *this;
}

SyntheticTlog& SyntheticTlog::paramValue(double atSecs, const QString& paramId, float value, uint8_t paramType)
{
    // The pack call copies all 16 bytes of param_id, so a shorter name needs a zero-padded buffer.
    char paramIdBuffer[16]{};
    const QByteArray paramIdBytes = paramId.toLatin1();
    (void) std::copy_n(paramIdBytes.constData(), std::min<qsizetype>(paramIdBytes.size(), sizeof(paramIdBuffer)), paramIdBuffer);

    mavlink_message_t msg{};
    (void) mavlink_msg_param_value_pack(kSysId, MAV_COMP_ID_AUTOPILOT1, &msg, paramIdBuffer, value, paramType, 1, 0);
    _append(atSecs, msg);

    return *this;
}

SyntheticTlog& SyntheticTlog::missionUpload(double atSecs, int itemCount, uint8_t missionType, int repeatSeq, uint8_t targetSysId)
{
    mavlink_message_t count{};
    (void) mavlink_msg_mission_count_pack(kSysId, kGcsCompId, &count, targetSysId, MAV_COMP_ID_AUTOPILOT1, static_cast<uint16_t>(itemCount), missionType, 0);
    _append(atSecs, count);

    int cSent = 0;
    for (int i = 0; i < itemCount; i++) {
        mavlink_message_t item{};
        (void) mavlink_msg_mission_item_int_pack(kSysId, kGcsCompId, &item, targetSysId, MAV_COMP_ID_AUTOPILOT1, static_cast<uint16_t>(i), MAV_FRAME_GLOBAL_RELATIVE_ALT_INT,
                                                 MAV_CMD_NAV_WAYPOINT, 0, 1, 0, 0, 0, 0, 475000000 + (i * 1000), 85000000, 50, missionType);
        // Spread within the same second so the items follow their count in stream order.
        _append(atSecs + (++cSent * 0.001), item);
        if (i == repeatSeq) {
            _append(atSecs + (++cSent * 0.001), item);
        }
    }

    return *this;
}

SyntheticTlog& SyntheticTlog::missionClearAll(double atSecs, uint8_t missionType, uint8_t targetSysId)
{
    mavlink_message_t clear{};
    (void) mavlink_msg_mission_clear_all_pack(kSysId, kGcsCompId, &clear, targetSysId, MAV_COMP_ID_AUTOPILOT1, missionType);
    _append(atSecs, clear);

    return *this;
}

QByteArray SyntheticTlog::bytes() const
{
    QList<QPair<quint64, QByteArray>> ordered = _events;
    std::stable_sort(ordered.begin(), ordered.end(), [](const QPair<quint64, QByteArray>& a, const QPair<quint64, QByteArray>& b) { return a.first < b.first; });

    QByteArray tlog;
    for (const QPair<quint64, QByteArray>& event : ordered) {
        const quint64 timestampUSecs = qToBigEndian<quint64>(event.first);
        (void) tlog.append(reinterpret_cast<const char*>(&timestampUSecs), sizeof(timestampUSecs));
        (void) tlog.append(event.second);
    }

    return tlog;
}

QByteArray SyntheticTlog::canonicalFlight()
{
    SyntheticTlog tlog;

    (void) tlog.flight(0, kFlightDurationSecs);

    (void) tlog.paramValue(kParamFloodSecs, QStringLiteral("PARAM_A"), 1.0f);
    (void) tlog.paramValue(kParamFloodSecs, QStringLiteral("PARAM_B"), 100.0f);
    // Unchanged repeat of the flood value: must not become a timeline entry of its own.
    (void) tlog.paramValue(0.2, QStringLiteral("PARAM_A"), 1.0f);

    (void) tlog.missionUpload(kMissionUpload1Secs, 2);
    (void) tlog.paramValue(kParamAChange1Secs, QStringLiteral("PARAM_A"), 5.0f);
    (void) tlog.missionUpload(kMissionUpload2Secs, 3);
    (void) tlog.paramValue(kParamAChange2Secs, QStringLiteral("PARAM_A"), 9.0f);
    (void) tlog.paramValue(kParamAChange2Secs, QStringLiteral("PARAM_C"), 7.0f);

    return tlog.bytes();
}

#include "LogReplayLink.h"

#include <algorithm>

#include <QtCore/QFileInfo>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QtEndian>

#include "LinkManager.h"
#include "MAVLinkLib.h"
#include "MAVLinkProtocol.h"
#include "MultiVehicleManager.h"
#include "QGCLoggingCategory.h"

QGC_LOGGING_CATEGORY(LogReplayLinkLog, "Comms.LogReplayLink")

static const bool _missionItemListRegistered = []{
    qRegisterMetaType<QList<mavlink_mission_item_int_t>>();
    qRegisterMetaType<QMap<int, QList<mavlink_mission_item_int_t>>>();
    qRegisterMetaType<QList<ParamSeekValue>>();
    return true;
}();

/*===========================================================================*/

LogReplayConfiguration::LogReplayConfiguration(const QString& name, QObject* parent)
    : LinkConfiguration(name, parent)
{
    qCDebug(LogReplayLinkLog) << this;
}

LogReplayConfiguration::LogReplayConfiguration(const LogReplayConfiguration* copy, QObject* parent)
    : LinkConfiguration(copy, parent)
    , _logFilename(copy->logFilename())
{
    qCDebug(LogReplayLinkLog) << this;
}

LogReplayConfiguration::~LogReplayConfiguration()
{
    qCDebug(LogReplayLinkLog) << this;
}

void LogReplayConfiguration::copyFrom(const LinkConfiguration* source)
{
    const LogReplayConfiguration* logReplaySource = qobject_cast<const LogReplayConfiguration*>(source);
    if (!logReplaySource) {
        qCWarning(LogReplayLinkLog) << "Invalid source configuration type";
        return;
    }

    LinkConfiguration::copyFrom(source);

    setLogFilename(logReplaySource->logFilename());
}

void LogReplayConfiguration::loadSettings(QSettings& settings, const QString& root)
{
    settings.beginGroup(root);

    setLogFilename(settings.value("logFilename", "").toString());

    settings.endGroup();
}

void LogReplayConfiguration::saveSettings(QSettings& settings, const QString& root) const
{
    settings.beginGroup(root);

    settings.setValue("logFilename", _logFilename);

    settings.endGroup();
}

QString LogReplayConfiguration::logFilenameShort() const
{
    return QFileInfo(_logFilename).fileName();
}

void LogReplayConfiguration::setLogFilename(const QString& logFilename)
{
    if (logFilename != _logFilename) {
        _logFilename = logFilename;
        emit filenameChanged();
    }
}

/*===========================================================================*/

LogReplayWorker::LogReplayWorker(const LogReplayConfiguration* config, QObject* parent)
    : QObject(parent)
    , _logReplayConfig(config)
{
    qCDebug(LogReplayLinkLog) << this;
}

LogReplayWorker::~LogReplayWorker()
{
    disconnectFromLog();

    qCDebug(LogReplayLinkLog) << this;
}

void LogReplayWorker::setup()
{
    if (!_readTickTimer) {
        _readTickTimer = new QTimer(this);
    }

    (void) connect(_readTickTimer, &QTimer::timeout, this, &LogReplayWorker::_readNextLogEntry);
}

void LogReplayWorker::connectToLog()
{
    if (isConnected()) {
        qCWarning(LogReplayLinkLog) << "Already connected";
        return;
    }

    if (MultiVehicleManager::instance()->activeVehicle()) {
        emit errorOccurred(tr("You must close all connections prior to replaying a log."));
        return;
    }

    if (!_loadLogFile()) {
        disconnectFromLog();
        return;
    }

    _isConnected = true;
    emit connected();

    // Suspend live logging and new connections for the whole session, bootstrap
    // included - the reads below emit real MAVLink traffic which would otherwise
    // be recorded to the telemetry log as if it were a live flight.
    _setHostReplaySuspended(true);

    // Read messages until the first HEARTBEAT is emitted. This bootstraps
    // vehicle creation on the main thread (params + plan init) without
    // starting the full tlog stream.
    if (!_readUntilHeartbeat()) {
        // Empty or truncated log: release the hold so the app is not left
        // refusing new connections for a session which never starts.
        _setHostReplaySuspended(false);
        return;
    }

    // Unless the caller drives the session itself, start streaming now. Leaving
    // the stream stopped would strand the vehicle on its single bootstrap
    // heartbeat until it dies to the comm-loss timeout.
    if (!_logReplayConfig->deferStreamStart()) {
        beginStream();
    }
}

void LogReplayWorker::disconnectFromLog()
{
    if (!isConnected()) {
        qCDebug(LogReplayLinkLog) << "Already disconnected";
        return;
    }

    qCDebug(LogReplayLinkLog) << "Disconnecting from log";

    if (_readTickTimer) {
        _readTickTimer->stop();
    }

    if (_logFile.isOpen()) {
        _logFile.close();
    }

    // Release the session hold: a replay torn down while streaming never passes
    // through pause(), which would otherwise leave connections suspended and
    // telemetry logging disabled for the rest of the app's lifetime.
    _setHostReplaySuspended(false);

    _isConnected = false;
    emit disconnected();
}

bool LogReplayWorker::isPlaying() const
{
    return (_readTickTimer && _readTickTimer->isActive());
}

void LogReplayWorker::play()
{
    _setHostReplaySuspended(true);

    if (_logFile.atEnd()) {
        _resetPlaybackToBeginning();
        _pendingUploadItems.clear();
        _pendingUploadCount.clear();
        emit replaySeekMissionResolved({});
        _emitParamSeekReset();
    }

    _playbackStartTimeMSecs = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
    _playbackStartLogTimeUSecs = _logCurrentTimeUSecs;
    _readTickTimer->start(1);

    emit playbackStarted();
}

void LogReplayWorker::pause()
{
    _setHostReplaySuspended(false);

    _readTickTimer->stop();

    emit playbackPaused();
}

void LogReplayWorker::_setHostReplaySuspended(bool suspended)
{
    if (suspended) {
        LinkManager::instance()->setConnectionsSuspended(tr("Connect not allowed during Flight Data replay."));
    } else {
        LinkManager::instance()->setConnectionsAllowed();
    }

    MAVLinkProtocol::instance()->suspendLogForReplay(suspended);
}

void LogReplayWorker::beginStream()
{
    _setHostReplaySuspended(true);

    _playbackStartTimeMSecs = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
    _playbackStartLogTimeUSecs = _logCurrentTimeUSecs;
    _readTickTimer->start(1);

    emit playbackStarted();
}

bool LogReplayWorker::_readUntilHeartbeat()
{
    while (!_logFile.atEnd()) {
        QByteArray bytes;
        mavlink_message_t msg{};
        const qint64 nextTimeUSecs = _readNextMavlinkMessage(bytes, msg);
        _recordTimelineEvent(msg, _logCurrentTimeUSecs);
        emit dataReceived(bytes);
        emit playbackPercentCompleteChanged(0.0f);

        if (_logFile.atEnd()) {
            pause();
            emit playbackAtEnd();
            return false;
        }

        _logCurrentTimeUSecs = nextTimeUSecs;

        if (msg.msgid == MAVLINK_MSG_ID_HEARTBEAT && msg.compid == MAV_COMP_ID_AUTOPILOT1) {
            _vehicleSysId = msg.sysid;
            return true;
        }
    }

    return false;
}

bool LogReplayWorker::_isFromReplayVehicle(const mavlink_message_t& msg) const
{
    return (msg.sysid == _vehicleSysId) && (msg.compid == MAV_COMP_ID_AUTOPILOT1);
}

void LogReplayWorker::setPlaybackSpeed(qreal playbackSpeed)
{
    _playbackSpeed = playbackSpeed;
    _playbackStartTimeMSecs = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
    _playbackStartLogTimeUSecs = _logCurrentTimeUSecs;
    if (_readTickTimer->isActive())
        _readTickTimer->start(1);
    emit playbackSpeedChanged(playbackSpeed);
}

void LogReplayWorker::movePlayhead(qreal percentComplete)
{
    if (isPlaying()) {
        pause();
        if (_readTickTimer->isActive()) {
            return;
        }
    }

    _pendingUploadItems.clear();
    _pendingUploadCount.clear();

    // A failed seek must leave the playhead where it was: playback resuming from a position
    // this function abandoned mid-way would read past log content the timelines have not
    // recorded yet, and the scan high water mark would then skip it for good.
    const qint64 entryFilePos = _logFile.pos();
    const auto restorePlayheadAndFail = [this, entryFilePos]() {
        (void) _logFile.seek(entryFilePos);
        emit errorOccurred(tr("Unable to seek to new position"));
    };

    percentComplete = qBound(0., percentComplete, 100.);
    const qreal percentCompleteMult = percentComplete / 100.0;
    const qint64 newFilePos = static_cast<qint64>(percentCompleteMult * static_cast<qreal>(_logFile.size()));
    if (!_logFile.seek(newFilePos)) {
        restorePlayheadAndFail();
        return;
    }

    mavlink_message_t dummy{};
    // Seeking at or past the last message leaves nothing to read. The end of the log is the
    // honest answer there; the zero a failed read returns would instead resolve state as if
    // the seek had landed before the log began.
    const auto seekToNextMessageTime = [this, &dummy]() {
        const quint64 timeUSecs = _seekToNextMavlinkMessage(dummy);
        if (timeUSecs != 0) {
            return timeUSecs;
        }

        qCDebug(LogReplayLinkLog) << "No readable message at seek position, resolving at end of log";
        return _logEndTimeUSecs;
    };

    _logCurrentTimeUSecs = seekToNextMessageTime();

    qreal newRelativeTimeUSecs = static_cast<qreal>(_logCurrentTimeUSecs - _logStartTimeUSecs);
    const qreal baudRate = _logFile.size() / static_cast<qreal>(_logDurationUSecs) / 1e6;
    const qreal desiredTimeUSecs = percentCompleteMult * _logDurationUSecs;
    const qint64 offset = (newRelativeTimeUSecs - desiredTimeUSecs) * baudRate;
    if (!_logFile.seek(_logFile.pos() + offset)) {
        restorePlayheadAndFail();
        return;
    }

    _logCurrentTimeUSecs = seekToNextMessageTime();
    _signalCurrentLogTimeSecs();

    newRelativeTimeUSecs = static_cast<qreal>(_logCurrentTimeUSecs - _logStartTimeUSecs);
    percentComplete = ((newRelativeTimeUSecs / _logDurationUSecs) * 100);
    emit playbackPercentCompleteChanged(percentComplete);

    const quint64 targetTimeUSecs = _logCurrentTimeUSecs;
    const qint64 targetFilePos = _logFile.pos();

    emit seekStarted();

    if (!_logFile.reset()) {
        qCWarning(LogReplayLinkLog) << "Failed to reset log file for seek replay";
        return;
    }
    mavlink_reset_channel_status(_mavlinkChannel);

    QByteArray lastHeartbeatBytes;
    QByteArray lastPositionBytes;
    QByteArray lastAttitudeBytes;
    QByteArray lastMissionCurrentBytes;
    QByteArray lastVfrHudBytes;
    QByteArray lastHomePositionBytes;

    // The flight path and flight time follow Vehicle's live rules: both restart when the
    // vehicle arms and stop growing when it disarms, so after landing they describe the
    // last flight.
    QList<QGeoCoordinate> flightPath;
    quint64 currentMsgTimeUSecs = _logStartTimeUSecs;
    bool armed = false;
    quint64 armedSinceUSecs = 0;
    quint64 lastFlightUSecs = 0;

    while (!_logFile.atEnd()) {
        QByteArray bytes;
        mavlink_message_t msg{};
        const quint64 nextTimeUSecs = _readNextMavlinkMessage(bytes, msg);
        _recordTimelineEvent(msg, currentMsgTimeUSecs);
        if (_isFromReplayVehicle(msg)) {
            switch (msg.msgid) {
            case MAVLINK_MSG_ID_HEARTBEAT: {
                mavlink_heartbeat_t heartbeat{};
                mavlink_msg_heartbeat_decode(&msg, &heartbeat);
                const bool nowArmed = (heartbeat.base_mode & MAV_MODE_FLAG_SAFETY_ARMED) != 0;
                if (nowArmed && !armed) {
                    armedSinceUSecs = currentMsgTimeUSecs;
                    lastFlightUSecs = 0;
                    flightPath.clear();
                } else if (!nowArmed && armed) {
                    lastFlightUSecs = currentMsgTimeUSecs - armedSinceUSecs;
                }
                armed = nowArmed;
                lastHeartbeatBytes = bytes;
                break;
            }
            case MAVLINK_MSG_ID_GLOBAL_POSITION_INT: {
                mavlink_global_position_int_t position{};
                mavlink_msg_global_position_int_decode(&msg, &position);
                // ArduPilot sends 0/0 when it has no position, as Vehicle::_handleGlobalPositionInt notes
                if (armed && ((position.lat != 0) || (position.lon != 0))) {
                    flightPath.append(QGeoCoordinate(position.lat / 1e7, position.lon / 1e7, position.alt / 1000.0));
                }
                lastPositionBytes = bytes;
                break;
            }
            case MAVLINK_MSG_ID_ATTITUDE:
                lastAttitudeBytes = bytes;
                break;
            case MAVLINK_MSG_ID_MISSION_CURRENT:
                lastMissionCurrentBytes = bytes;
                break;
            case MAVLINK_MSG_ID_VFR_HUD:
                lastVfrHudBytes = bytes;
                break;
            case MAVLINK_MSG_ID_HOME_POSITION:
                lastHomePositionBytes = bytes;
                break;
            default:
                break;
            }
        }
        currentMsgTimeUSecs = nextTimeUSecs;
        // Stop on position rather than on timestamp. Every frame decoded from one link read
        // carries the same millisecond-resolution timestamp, so a run of messages can share
        // the target's time; stopping at the first of them would leave the rest of the run
        // unread while the file position moves past it, permanently hiding those messages
        // from the timelines.
        if ((nextTimeUSecs == 0) || (_logFile.pos() >= targetFilePos)) {
            break;
        }
    }

    const quint64 flightUSecs = armed ? (targetTimeUSecs - armedSinceUSecs) : lastFlightUSecs;

    if (!lastHeartbeatBytes.isEmpty()) {
        emit dataReceived(lastHeartbeatBytes);
    }
    if (!lastAttitudeBytes.isEmpty()) {
        emit dataReceived(lastAttitudeBytes);
    }
    if (!lastHomePositionBytes.isEmpty()) {
        emit dataReceived(lastHomePositionBytes);
    }
    if (!lastVfrHudBytes.isEmpty()) {
        emit dataReceived(lastVfrHudBytes);
    }
    if (!lastPositionBytes.isEmpty()) {
        emit dataReceived(lastPositionBytes);
    }

    QMap<int, QList<mavlink_mission_item_int_t>> resolved;
    for (auto it = _missionTimeline.constBegin(); it != _missionTimeline.constEnd(); ++it) {
        const auto& snapshots = it.value();
        auto ub = std::upper_bound(snapshots.begin(), snapshots.end(), targetTimeUSecs,
            [](quint64 t, const MissionSnapshot& s) { return t < s.timeUSecs; });
        if (ub != snapshots.begin()) {
            --ub;
            resolved[static_cast<int>(it.key())] = ub->items;
        }
    }
    emit replaySeekMissionResolved(resolved);

    for (auto sysIt = _paramTimelineByKey.constBegin(); sysIt != _paramTimelineByKey.constEnd(); ++sysIt) {
        const quint32 sysId = static_cast<quint32>(sysIt.key());
        QList<ParamSeekValue> paramResolved;
        paramResolved.reserve(sysIt.value().size());
        for (auto keyIt = sysIt.value().constBegin(); keyIt != sysIt.value().constEnd(); ++keyIt) {
            const auto& entries = keyIt.value();
            ParamSeekValue sv;
            sv.compId  = keyIt.key().first;
            sv.paramId = keyIt.key().second;
            auto ub = std::upper_bound(entries.begin(), entries.end(), targetTimeUSecs,
                [](quint64 t, const ParamTimelineEntry& e) { return t < e.timeUSecs; });
            if (ub != entries.begin()) {
                --ub;
                sv.rawValue       = ub->rawValue;
                sv.paramType      = ub->paramType;
                sv.resetToInitial = false;
            } else {
                // Nothing recorded yet at the target, so the first value the log holds is
                // the best stock initial available - carried along for a receiver which has
                // no params file to revert to.
                sv.rawValue       = entries.first().rawValue;
                sv.paramType      = entries.first().paramType;
                sv.resetToInitial = true;
            }
            paramResolved.append(sv);
        }
        if (!paramResolved.isEmpty()) {
            emit replaySeekParamResolved(sysId, paramResolved);
        }
    }

    if (!lastMissionCurrentBytes.isEmpty()) {
        emit dataReceived(lastMissionCurrentBytes);
    }

    // Last, because the vehicle clears its flight path when it arms and when its mission
    // items are replaced, and the messages and mission state above can do both.
    emit seekReplayComplete(flightPath, static_cast<double>(flightUSecs) / 1e6);

    mavlink_reset_channel_status(_mavlinkChannel);
    if (!_logFile.seek(targetFilePos)) {
        qCWarning(LogReplayLinkLog) << "Failed to restore file position after seek replay";
    }
    _logCurrentTimeUSecs = targetTimeUSecs;
}

void LogReplayWorker::_resetPlaybackToBeginning()
{
    if (_logFile.isOpen()) {
        if (!_logFile.reset()) {
            qCWarning(LogReplayLinkLog) << "failed to reset log file:" << _logFile.error() << _logFile.errorString();
        }
    }

    _playbackStartTimeMSecs = 0;
    _playbackStartLogTimeUSecs = 0;
    _logCurrentTimeUSecs = _logStartTimeUSecs;
}

void LogReplayWorker::_recordTimelineEvent(const mavlink_message_t &msg, quint64 timeUSecs)
{
    const qint64 pos = _logFile.pos();
    if (pos <= _timelineScannedThroughPos) {
        return;
    }
    _timelineScannedThroughPos = pos;
    _timelineCoverageUSecs = timeUSecs;

    // Parameters come from the autopilot, so this must precede the component filter below.
    if (msg.msgid == MAVLINK_MSG_ID_PARAM_VALUE) {
        mavlink_param_value_t pv{};
        mavlink_msg_param_value_decode(&msg, &pv);
        const QString paramId = QString::fromLatin1(pv.param_id,
            static_cast<qsizetype>(qstrnlen(pv.param_id, sizeof(pv.param_id))));
        if (paramId.isEmpty()) {
            return;
        }

        const QPair<int,QString> key{static_cast<int>(msg.compid), paramId};
        auto &sysLastValue = _timelineLastParamValue[msg.sysid];
        const auto it = sysLastValue.find(key);
        if ((it != sysLastValue.end()) && (it.value() == pv.param_value)) {
            return;  // unchanged — skip (filters out initial download flood duplicates)
        }
        sysLastValue[key] = pv.param_value;

        _paramTimelineByKey[msg.sysid][key].append(ParamTimelineEntry{timeUSecs, pv.param_value, pv.param_type});
        return;
    }

    // Only GCS uploads change the vehicle's mission; the autopilot's own copies of these
    // messages are the readback of a mission which is already recorded.
    if (msg.compid == MAV_COMP_ID_AUTOPILOT1) {
        return;
    }

    switch (msg.msgid) {
    case MAVLINK_MSG_ID_MISSION_COUNT: {
        mavlink_mission_count_t mc{};
        mavlink_msg_mission_count_decode(&msg, &mc);
        const uint8_t type = mc.mission_type;
        _timelinePendingItems.remove(type);
        _timelinePendingCount.remove(type);
        if (mc.count == 0) {
            _missionTimeline[type].append(MissionSnapshot{timeUSecs, {}});
        } else {
            _timelinePendingCount[type] = mc.count;
        }
        break;
    }
    case MAVLINK_MSG_ID_MISSION_ITEM_INT: {
        mavlink_mission_item_int_t item{};
        mavlink_msg_mission_item_int_decode(&msg, &item);
        const uint8_t type = item.mission_type;
        if (_timelinePendingCount.contains(type)) {
            _timelinePendingItems[type].append(item);
            if (_timelinePendingItems[type].count() == static_cast<int>(_timelinePendingCount[type])) {
                _missionTimeline[type].append(MissionSnapshot{timeUSecs, _timelinePendingItems.take(type)});
                _timelinePendingCount.remove(type);
            }
        }
        break;
    }
    case MAVLINK_MSG_ID_MISSION_CLEAR_ALL: {
        mavlink_mission_clear_all_t clear{};
        mavlink_msg_mission_clear_all_decode(&msg, &clear);
        if (clear.mission_type == MAV_MISSION_TYPE_ALL) {
            _missionTimeline[MAV_MISSION_TYPE_MISSION].append(MissionSnapshot{timeUSecs, {}});
            _missionTimeline[MAV_MISSION_TYPE_FENCE].append(MissionSnapshot{timeUSecs, {}});
            _missionTimeline[MAV_MISSION_TYPE_RALLY].append(MissionSnapshot{timeUSecs, {}});
        } else {
            _missionTimeline[clear.mission_type].append(MissionSnapshot{timeUSecs, {}});
        }
        _timelinePendingItems.remove(clear.mission_type);
        _timelinePendingCount.remove(clear.mission_type);
        break;
    }
    default:
        break;
    }
}

void LogReplayWorker::_emitParamSeekReset()
{
    for (auto sysIt = _paramTimelineByKey.constBegin(); sysIt != _paramTimelineByKey.constEnd(); ++sysIt) {
        const quint32 sysId = static_cast<quint32>(sysIt.key());
        QList<ParamSeekValue> resetList;
        resetList.reserve(sysIt.value().size());
        for (auto keyIt = sysIt.value().constBegin(); keyIt != sysIt.value().constEnd(); ++keyIt) {
            const ParamTimelineEntry &first = keyIt.value().first();
            resetList.append(ParamSeekValue{keyIt.key().first, keyIt.key().second,
                                            first.rawValue, first.paramType, true});
        }
        if (!resetList.isEmpty()) {
            emit replaySeekParamResolved(sysId, resetList);
        }
    }
}

void LogReplayWorker::_detectReplayMissionUpload(const mavlink_message_t& msg)
{
    switch (msg.msgid) {
    case MAVLINK_MSG_ID_MISSION_COUNT: {
        mavlink_mission_count_t mc{};
        mavlink_msg_mission_count_decode(&msg, &mc);
        qCDebug(LogReplayLinkLog) << "MISSION_COUNT sysid=" << msg.sysid << "compid=" << msg.compid
                                  << "mission_type=" << mc.mission_type << "count=" << mc.count;
        const uint8_t type = mc.mission_type;
        if (msg.compid != MAV_COMP_ID_AUTOPILOT1 && mc.count > 0) {
            _pendingUploadItems[type].clear();
            _pendingUploadCount[type] = mc.count;
        } else if (msg.compid != MAV_COMP_ID_AUTOPILOT1 && mc.count == 0) {
            emit replayMissionUploaded(type, {});
        }
        break;
    }
    case MAVLINK_MSG_ID_MISSION_ITEM_INT: {
        mavlink_mission_item_int_t item{};
        mavlink_msg_mission_item_int_decode(&msg, &item);
        qCDebug(LogReplayLinkLog) << "MISSION_ITEM_INT sysid=" << msg.sysid << "compid=" << msg.compid
                                  << "mission_type=" << item.mission_type << "seq=" << item.seq;
        const uint8_t type = item.mission_type;
        if (msg.compid != MAV_COMP_ID_AUTOPILOT1 && _pendingUploadCount.contains(type)) {
            _pendingUploadItems[type].append(item);
            const int buffered = _pendingUploadItems[type].count();
            const int expected = static_cast<int>(_pendingUploadCount[type]);
            if (buffered == expected) {
                qCDebug(LogReplayLinkLog) << "replayMissionUploaded type=" << type << "count=" << buffered;
                emit replayMissionUploaded(type, _pendingUploadItems[type]);
                _pendingUploadItems.remove(type);
                _pendingUploadCount.remove(type);
            }
        }
        break;
    }
    case MAVLINK_MSG_ID_MISSION_CLEAR_ALL: {
        mavlink_mission_clear_all_t clear{};
        mavlink_msg_mission_clear_all_decode(&msg, &clear);
        if (msg.compid == MAV_COMP_ID_AUTOPILOT1) break;
        qCDebug(LogReplayLinkLog) << "MISSION_CLEAR_ALL sysid=" << msg.sysid
                                  << "compid=" << msg.compid
                                  << "mission_type=" << clear.mission_type;
        const auto emitClear = [this](uint8_t type) {
            _pendingUploadItems.remove(type);
            _pendingUploadCount.remove(type);
            emit replayMissionUploaded(static_cast<int>(type), {});
        };
        if (clear.mission_type == MAV_MISSION_TYPE_ALL) {
            emitClear(MAV_MISSION_TYPE_MISSION);
            emitClear(MAV_MISSION_TYPE_FENCE);
            emitClear(MAV_MISSION_TYPE_RALLY);
        } else {
            emitClear(clear.mission_type);
        }
        break;
    }
    case MAVLINK_MSG_ID_MISSION_ACK: {
        mavlink_mission_ack_t ack{};
        mavlink_msg_mission_ack_decode(&msg, &ack);
        qCDebug(LogReplayLinkLog) << "MISSION_ACK sysid=" << msg.sysid << "compid=" << msg.compid
                                  << "mission_type=" << ack.mission_type << "result=" << ack.type;
        break;
    }
    case MAVLINK_MSG_ID_MISSION_REQUEST_INT: {
        mavlink_mission_request_int_t req{};
        mavlink_msg_mission_request_int_decode(&msg, &req);
        qCDebug(LogReplayLinkLog) << "MISSION_REQUEST_INT sysid=" << msg.sysid << "compid=" << msg.compid
                                  << "mission_type=" << req.mission_type << "seq=" << req.seq;
        break;
    }
    default:
        break;
    }
}

void LogReplayWorker::_readNextLogEntry()
{
    int timeToNextExecutionMSecs = 0;
    while (timeToNextExecutionMSecs < 3) {
        QByteArray bytes;
        bytes.reserve(_logFile.bytesAvailable());
        mavlink_message_t msg{};
        const qint64 nextTimeUSecs = _readNextMavlinkMessage(bytes, msg);
        // Deliberately not folded into _recordTimelineEvent: the live upload detection must
        // fire every time playback crosses an upload, while the timeline records it only
        // once. Seeking back before an upload and playing forward needs the former, not the
        // latter.
        _detectReplayMissionUpload(msg);
        _recordTimelineEvent(msg, _logCurrentTimeUSecs);
        emit dataReceived(bytes);
        emit playbackPercentCompleteChanged((static_cast<float>(_logCurrentTimeUSecs - _logStartTimeUSecs) / static_cast<float>(_logDurationUSecs)) * 100);

        if (_logFile.atEnd()) {
            pause();
            emit playbackAtEnd();
            return;
        }

        _logCurrentTimeUSecs = nextTimeUSecs;

        const quint64 currentTimeMSecs = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
        const quint64 desiredPlayheadMovementTimeMSecs = ((_logCurrentTimeUSecs - _playbackStartLogTimeUSecs) / 1000) / _playbackSpeed;
        const quint64 desiredCurrentTimeMSecs = _playbackStartTimeMSecs + desiredPlayheadMovementTimeMSecs;
        timeToNextExecutionMSecs = desiredCurrentTimeMSecs - currentTimeMSecs;
    }

    _signalCurrentLogTimeSecs();

    _readTickTimer->start(timeToNextExecutionMSecs);
}

void LogReplayWorker::_signalCurrentLogTimeSecs()
{
    emit currentLogTimeSecs((_logCurrentTimeUSecs - _logStartTimeUSecs) / 1000000);
}

bool LogReplayWorker::_loadLogFile()
{
    if (_logFile.isOpen()) {
        _logFile.close();
        emit errorOccurred(tr("Attempt to load new log while log being played"));
        return false;
    }

    const QString logFilename = _logReplayConfig->logFilename();
    _logFile.setFileName(logFilename);
    if (!_logFile.open(QFile::ReadOnly)) {
        emit errorOccurred(tr("Unable to open log file: '%1', error: %2").arg(logFilename, _logFile.errorString()));
        return false;
    }

    QFileInfo logFileInfo;
    logFileInfo.setFile(logFilename);
    _logFileSize = logFileInfo.size();

    const quint64 startTimeUSecs = _parseTimestamp(_logFile.read(kTimestamp));
    const quint64 endTimeUSecs = _findLastTimestamp();
    if (endTimeUSecs <= startTimeUSecs) {
        _logFile.close();
        emit errorOccurred(tr("The log file '%1' is corrupt or empty.").arg(logFilename));
        return false;
    }

    _logEndTimeUSecs = endTimeUSecs;
    _logStartTimeUSecs = startTimeUSecs;
    _logDurationUSecs = endTimeUSecs - startTimeUSecs;
    _logCurrentTimeUSecs = startTimeUSecs;

    if (!_logFile.reset()) {
        qCWarning(LogReplayLinkLog) << "failed to reset log file:" << _logFile.error() << _logFile.errorString();
    }

    const quint64 logDurationSecondsTotal = _logDurationUSecs / 1000000;
    emit logFileStats(logDurationSecondsTotal);

    // The timelines are built incrementally as the log is read rather than by scanning
    // the whole file up front, so opening a log costs a single pass (_findLastTimestamp)
    // no matter how large it is.
    _missionTimeline.clear();
    _paramTimelineByKey.clear();
    _pendingUploadItems.clear();
    _pendingUploadCount.clear();
    _timelinePendingItems.clear();
    _timelinePendingCount.clear();
    _timelineLastParamValue.clear();
    _timelineScannedThroughPos = 0;
    _timelineCoverageUSecs = 0;

    return true;
}

quint64 LogReplayWorker::_parseTimestamp(const QByteArray& bytes)
{
    // Truncated log files can produce a short read; never read past the buffer.
    if (bytes.size() < static_cast<qsizetype>(sizeof(quint64))) {
        return 0;
    }

    const quint64 currentTimestamp = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch()) * 1000;
    // qFromBigEndian(const void *src) handles unaligned reads; dereferencing a
    // cast pointer here would be a misaligned load (UB).
    quint64 timestamp = qFromBigEndian<quint64>(bytes.constData());
    if (timestamp > currentTimestamp) {
        timestamp = qbswap(timestamp);
    }

    return timestamp;
}

quint64 LogReplayWorker::_readNextMavlinkMessage(QByteArray& bytes)
{
    mavlink_message_t dummy{};
    return _readNextMavlinkMessage(bytes, dummy);
}

quint64 LogReplayWorker::_readNextMavlinkMessage(QByteArray &bytes, mavlink_message_t &outMsg)
{
    bytes.clear();

    char nextByte;
    while (_logFile.getChar(&nextByte)) {
        mavlink_message_t message{};
        mavlink_status_t status{};
        const bool messageFound = mavlink_parse_char(_mavlinkChannel, nextByte, &message, &status);

        if (status.parse_state == MAVLINK_PARSE_STATE_GOT_STX) {
            bytes.clear();
        }
        (void) bytes.append(nextByte);

        if (messageFound) {
            outMsg = message;
            const QByteArray rawTime = _logFile.read(kTimestamp);
            return _parseTimestamp(rawTime);
        }
    }

    return 0;
}

quint64 LogReplayWorker::_seekToNextMavlinkMessage(mavlink_message_t& nextMsg)
{
    mavlink_reset_channel_status(_mavlinkChannel);

    qint64 messageStartPos = -1;
    char nextByte;
    while (_logFile.getChar(&nextByte)) {
        mavlink_status_t status{};
        const bool messageFound = mavlink_parse_char(_mavlinkChannel, nextByte, &nextMsg, &status);

        if (status.parse_state == MAVLINK_PARSE_STATE_GOT_STX) {
            messageStartPos = _logFile.pos() - 1;
        }

        if (messageFound && (messageStartPos != -1)) {
            if (!_logFile.seek(messageStartPos - kTimestamp)) {
                qCWarning(LogReplayLinkLog) << "Failed to seek next message:" << _logFile.error() << _logFile.errorString();
                break;
            }

            const QByteArray rawTime = _logFile.read(kTimestamp);
            return _parseTimestamp(rawTime);
        }
    }

    return 0;
}

quint64 LogReplayWorker::_findLastTimestamp()
{
    if (!_logFile.reset()) {
        qCWarning(LogReplayLinkLog) << "failed to reset log file:" << _logFile.error() << _logFile.errorString();
    }

    mavlink_reset_channel_status(_mavlinkChannel);

    quint64 lastTimestamp = 0;

    while (_logFile.bytesAvailable() >= static_cast<qint64>(kTimestamp)) {
        const quint64 candidateTimestamp = _parseTimestamp(_logFile.read(kTimestamp));

        bool endOfMessage = false;
        char nextByte;
        while (!endOfMessage && _logFile.getChar(&nextByte)) {
            mavlink_message_t msg{};
            mavlink_status_t status{};
            endOfMessage = mavlink_parse_char(_mavlinkChannel, nextByte, &msg, &status);
        }

        if (!endOfMessage) {
            if (lastTimestamp != 0) {
                // Trailing bytes which don't form a complete MAVLink message (e.g. the log was not
                // closed cleanly due to a crash or power loss). Ignore them and keep the timestamp
                // of the last complete message.
                qCWarning(LogReplayLinkLog) << "Ignoring trailing bytes at end of log file which do not form a complete MAVLink message";
            } else {
                qCWarning(LogReplayLinkLog) << "No complete MAVLink message found in log file";
            }
            break;
        }

        lastTimestamp = candidateTimestamp;
    }

    return lastTimestamp;
}

/*===========================================================================*/

LogReplayLink::LogReplayLink(SharedLinkConfigurationPtr& config, QObject* parent)
    : LinkInterface(config, parent)
    , _logReplayConfig(qobject_cast<LogReplayConfiguration*>(config.get()))
    , _worker(new LogReplayWorker(_logReplayConfig))
    , _workerThread(new QThread(this))
{
    qCDebug(LogReplayLinkLog) << this;

    _workerThread->setObjectName(QStringLiteral("LogReplay_%1").arg(_logReplayConfig->name()));

    _worker->moveToThread(_workerThread);

    (void) connect(_workerThread, &QThread::started, _worker, &LogReplayWorker::setup);
    (void) connect(_workerThread, &QThread::finished, _worker, &QObject::deleteLater);

    (void) connect(_worker, &LogReplayWorker::connected, this, &LogReplayLink::_onConnected, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::disconnected, this, &LogReplayLink::_onDisconnected, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::errorOccurred, this, &LogReplayLink::_onErrorOccurred, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::dataReceived, this, &LogReplayLink::_onDataReceived, Qt::QueuedConnection);

    (void) connect(_worker, &LogReplayWorker::logFileStats, this, &LogReplayLink::logFileStats, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::playbackStarted, this, &LogReplayLink::playbackStarted, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::playbackPaused, this, &LogReplayLink::playbackPaused, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::playbackPercentCompleteChanged, this, &LogReplayLink::playbackPercentCompleteChanged, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::currentLogTimeSecs, this, &LogReplayLink::currentLogTimeSecs, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::seekStarted, this, &LogReplayLink::seekStarted, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::seekReplayComplete, this, &LogReplayLink::seekReplayComplete, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::playbackSpeedChanged, this, &LogReplayLink::playbackSpeedChanged, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::disconnected, this, &LogReplayLink::disconnected, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::replayMissionUploaded, this, &LogReplayLink::replayMissionUploaded, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::replaySeekMissionResolved, this, &LogReplayLink::replaySeekMissionResolved, Qt::QueuedConnection);
    (void) connect(_worker, &LogReplayWorker::replaySeekParamResolved, this, &LogReplayLink::replaySeekParamResolved, Qt::QueuedConnection);

    _workerThread->start();
}

LogReplayLink::~LogReplayLink()
{
    if (isConnected()) {
        // Queued, not blocking: keeps a wedged worker from hanging the destructor before
        // _shutdownWorkerThread can bound the wait. If quit() beats the queued call,
        // ~LogReplayWorker still disconnects on thread finish.
        (void) QMetaObject::invokeMethod(_worker, "disconnectFromLog", Qt::QueuedConnection);
        _onDisconnected();
    }

    _shutdownWorkerThread(_workerThread, LogReplayLinkLog());

    qCDebug(LogReplayLinkLog) << this;
}

bool LogReplayLink::isConnected() const
{
    return _worker && _worker->isConnected();
}

bool LogReplayLink::_connect()
{
    return QMetaObject::invokeMethod(_worker, "connectToLog", Qt::QueuedConnection);
}

void LogReplayLink::disconnect()
{
    if (isConnected()) {
        (void) QMetaObject::invokeMethod(_worker, "disconnectFromLog", Qt::QueuedConnection);
    }
}

void LogReplayLink::_onConnected()
{
    _disconnectedEmitted = false;
    emit connected();
}

void LogReplayLink::_onDisconnected()
{
    if (!_disconnectedEmitted.exchange(true)) {
        emit disconnected();
    }
}

void LogReplayLink::_onErrorOccurred(const QString& errorString)
{
    qCWarning(LogReplayLinkLog) << "Error:" << errorString;
    emit communicationError(tr("Log Replay Link Error"), tr("Link: %1, %2.").arg(_logReplayConfig->name(), errorString));
}

void LogReplayLink::_onDataReceived(const QByteArray& data)
{
    emit bytesReceived(this, data);
}

bool LogReplayLink::isPlaying() const
{
    return _worker && _worker->isPlaying();
}

void LogReplayLink::play()
{
    (void) QMetaObject::invokeMethod(_worker, "play", Qt::QueuedConnection);
}

void LogReplayLink::pause()
{
    (void) QMetaObject::invokeMethod(_worker, "pause", Qt::QueuedConnection);
}

void LogReplayLink::beginStream()
{
    (void) QMetaObject::invokeMethod(_worker, "beginStream", Qt::QueuedConnection);
}

void LogReplayLink::setPlaybackSpeed(qreal playbackSpeed)
{
    (void) QMetaObject::invokeMethod(_worker, "setPlaybackSpeed", Qt::QueuedConnection, playbackSpeed);
}

void LogReplayLink::movePlayhead(qreal percentComplete)
{
    (void) QMetaObject::invokeMethod(_worker, "movePlayhead", Qt::QueuedConnection, percentComplete);
}

void LogReplayLink::requestPlanReload()
{
    emit replayPlanReloadRequested();
}

#include "LogReplayLinkTest.h"

#include <QtCore/QFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QThread>
#include <QtCore/QtEndian>
#include <QtPositioning/QGeoCoordinate>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "LinkManager.h"
#include "LogReplayLink.h"
#include "LogReplayLinkController.h"
#include "MAVLinkLib.h"
#include "SyntheticTlog.h"

namespace {

/// Returns a valid tlog stream: cMessages HEARTBEATs, each preceded by a big-endian
/// microsecond timestamp, spaced one second apart starting at baseTimeUSecs. Deliberately
/// minimal - the log-format cases below assert against exact byte layout, where the richer
/// SyntheticTlog schedule used by the timeline cases would only obscure things.
QByteArray buildTlogBytes(int cMessages, quint64 baseTimeUSecs)
{
    QByteArray tlog;

    for (int i = 0; i < cMessages; i++) {
        const quint64 timestampUSecs = qToBigEndian<quint64>(baseTimeUSecs + (i * 1000000ULL));
        (void) tlog.append(reinterpret_cast<const char*>(&timestampUSecs), sizeof(timestampUSecs));

        mavlink_message_t msg{};
        (void) mavlink_msg_heartbeat_pack(1, MAV_COMP_ID_AUTOPILOT1, &msg, MAV_TYPE_QUADROTOR, MAV_AUTOPILOT_PX4, 0, 0, MAV_STATE_ACTIVE);

        uint8_t buffer[MAVLINK_MAX_PACKET_LEN]{};
        const int cBuffer = mavlink_msg_to_send_buffer(buffer, &msg);
        (void) tlog.append(reinterpret_cast<const char*>(buffer), cBuffer);
    }

    return tlog;
}

const ParamSeekValue* findResolvedParam(const QList<ParamSeekValue>& resolved, const QString& paramId)
{
    for (const ParamSeekValue& seekValue : resolved) {
        if (seekValue.paramId == paramId) {
            return &seekValue;
        }
    }

    return nullptr;
}

/// The message ids a dataReceived spy captured, in order
QList<uint32_t> receivedMsgIds(const QSignalSpy& dataSpy)
{
    QList<uint32_t> msgIds;
    for (const QList<QVariant>& data : dataSpy) {
        const QByteArray bytes = data.first().toByteArray();
        mavlink_message_t frame{};
        mavlink_status_t frameStatus{};
        mavlink_message_t msg{};
        mavlink_status_t status{};
        for (const char c : bytes) {
            if (mavlink_frame_char_buffer(&frame, &frameStatus, static_cast<uint8_t>(c), &msg, &status) == MAVLINK_FRAMING_OK) {
                msgIds.append(msg.msgid);
            }
        }
    }
    return msgIds;
}

}  // namespace

QString LogReplayLinkTest::_writeLogFile(const QByteArray& contents)
{
    if (!_tempDir.isValid()) {
        qCritical() << "Temp dir invalid:" << _tempDir.errorString();
        return QString();
    }

    const QString filename = _tempDir.filePath(QStringLiteral("%1.tlog").arg(QTest::currentTestFunction()));

    QFile file(filename);
    if (!file.open(QFile::WriteOnly)) {
        qCritical() << "Failed to open" << filename << ":" << file.errorString();
        return QString();
    }
    if (file.write(contents) != contents.size()) {
        qCritical() << "Short write to" << filename << ":" << file.errorString();
        return QString();
    }

    return filename;
}

void LogReplayLinkTest::_testCleanLogLoads()
{
    const quint64 baseTimeUSecs = 1700000000000000ULL;
    const QString filename = _writeLogFile(buildTlogBytes(3, baseTimeUSecs));
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy connectedSpy(&worker, &LogReplayWorker::connected);
    QSignalSpy errorSpy(&worker, &LogReplayWorker::errorOccurred);
    QSignalSpy statsSpy(&worker, &LogReplayWorker::logFileStats);

    worker.connectToLog();

    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(connectedSpy.count(), 1);
    QCOMPARE(statsSpy.count(), 1);
    QCOMPARE(statsSpy.first().first().toUInt(), 2u);  // 3 messages, 1 second apart

    worker.pause();
    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testTrailingBytesIgnored_data()
{
    QTest::addColumn<int>("cTrailingBytes");
    QTest::addColumn<bool>("expectWarning");

    // Trailing junk smaller than the 8 byte timestamp is never read (loop condition), so no warning.
    // Anything at least timestamp-sized is read as a candidate timestamp, detected as incomplete
    // and warned about.
    QTest::newRow("1 byte") << 1 << false;
    QTest::newRow("7 bytes") << 7 << false;
    QTest::newRow("8 bytes (timestamp size)") << 8 << true;
    QTest::newRow("9 bytes") << 9 << true;
    QTest::newRow("100 bytes") << 100 << true;
}

void LogReplayLinkTest::_testTrailingBytesIgnored()
{
    QFETCH(int, cTrailingBytes);
    QFETCH(bool, expectWarning);

    // Issue #14210: a log which was not closed cleanly (crash/power loss) can end with
    // trailing bytes which are not part of any MAVLink message. Those bytes must be
    // ignored rather than failing the load with a corrupt file error.
    const quint64 baseTimeUSecs = 1700000000000000ULL;
    QByteArray tlog = buildTlogBytes(3, baseTimeUSecs);
    (void) tlog.append(QByteArray(cTrailingBytes, '\0'));

    const QString filename = _writeLogFile(tlog);
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy connectedSpy(&worker, &LogReplayWorker::connected);
    QSignalSpy errorSpy(&worker, &LogReplayWorker::errorOccurred);
    QSignalSpy statsSpy(&worker, &LogReplayWorker::logFileStats);

    if (expectWarning) {
        expectLogMessage("Comms.LogReplayLink", QtWarningMsg, QRegularExpression(QStringLiteral("Ignoring trailing bytes")));
    }
    worker.connectToLog();
    if (expectWarning) {
        verifyExpectedLogMessage();
    }

    QCOMPARE(errorSpy.count(), 0);
    QCOMPARE(connectedSpy.count(), 1);
    QCOMPARE(statsSpy.count(), 1);
    QCOMPARE(statsSpy.first().first().toUInt(), 2u);  // trailing bytes must not affect duration

    worker.pause();
    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testGarbageOnlyLogFails()
{
    // A log without any complete MAVLink message must still be rejected as corrupt.
    const QString filename = _writeLogFile(QByteArray(100, '\0'));
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy connectedSpy(&worker, &LogReplayWorker::connected);
    QSignalSpy errorSpy(&worker, &LogReplayWorker::errorOccurred);

    expectLogMessage("Comms.LogReplayLink", QtWarningMsg, QRegularExpression(QStringLiteral("No complete MAVLink message found")));
    worker.connectToLog();
    verifyExpectedLogMessage();

    QCOMPARE(connectedSpy.count(), 0);
    QCOMPARE(errorSpy.count(), 1);
    QVERIFY(errorSpy.first().first().toString().contains(QStringLiteral("corrupt or empty")));
}

void LogReplayLinkTest::_testStreamStartsWhenNotDeferred()
{
    // Default behaviour: connectToLog bootstraps the vehicle and streams straight on.
    const quint64 baseTimeUSecs = 1700000000000000ULL;
    const QString filename = _writeLogFile(buildTlogBytes(5, baseTimeUSecs));
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    QVERIFY(!config.deferStreamStart());

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy startedSpy(&worker, &LogReplayWorker::playbackStarted);

    worker.connectToLog();

    QCOMPARE(startedSpy.count(), 1);
    QVERIFY(worker.isPlaying());

    worker.pause();
    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testDeferredStreamLifecycle()
{
    // deferStreamStart lets a caller initialize against the bootstrapped vehicle before
    // playback runs.
    const quint64 baseTimeUSecs = 1700000000000000ULL;
    const QString filename = _writeLogFile(buildTlogBytes(5, baseTimeUSecs));
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy connectedSpy(&worker, &LogReplayWorker::connected);
    QSignalSpy startedSpy(&worker, &LogReplayWorker::playbackStarted);
    QSignalSpy pausedSpy(&worker, &LogReplayWorker::playbackPaused);
    QSignalSpy atEndSpy(&worker, &LogReplayWorker::playbackAtEnd);
    QSignalSpy dataSpy(&worker, &LogReplayWorker::dataReceived);

    // Bootstrap only: the vehicle-creating heartbeat is emitted, the stream is not started.
    worker.connectToLog();
    QCOMPARE(connectedSpy.count(), 1);
    QCOMPARE(startedSpy.count(), 0);
    QVERIFY(!worker.isPlaying());
    QCOMPARE(dataSpy.count(), 1);

    worker.beginStream();
    QCOMPARE(startedSpy.count(), 1);
    QVERIFY(worker.isPlaying());

    worker.pause();
    QCOMPARE(pausedSpy.count(), 1);
    QVERIFY(!worker.isPlaying());

    // A speed change must never resume a paused session, or it would defeat the
    // deferred start it is allowed to precede.
    worker.setPlaybackSpeed(10);
    QVERIFY(!worker.isPlaying());

    worker.play();
    QVERIFY(worker.isPlaying());
    QTRY_VERIFY_WITH_TIMEOUT(atEndSpy.count() == 1, 5000);
    QVERIFY(!worker.isPlaying());

    // Restarting from the end rewinds and streams again rather than sitting at EOF.
    const int dataAtEnd = dataSpy.count();
    worker.play();
    QVERIFY(worker.isPlaying());
    QTRY_VERIFY_WITH_TIMEOUT(dataSpy.count() > dataAtEnd, 5000);

    worker.pause();
    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testHeldStreamIgnoresPlayAndSeek()
{
    // The replay bar is live as soon as the link exists, so Play and the slider must not start
    // a stream which its caller still holds.
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy startedSpy(&worker, &LogReplayWorker::playbackStarted);
    QSignalSpy dataSpy(&worker, &LogReplayWorker::dataReceived);
    QSignalSpy seekSpy(&worker, &LogReplayWorker::seekStarted);
    QSignalSpy percentSpy(&worker, &LogReplayWorker::playbackPercentCompleteChanged);
    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);

    worker.connectToLog();
    QCOMPARE(dataSpy.count(), 1);
    percentSpy.clear();

    worker.play();
    worker.movePlayhead(50.0);
    QCOMPARE(startedSpy.count(), 0);
    QVERIFY(!worker.isPlaying());
    QCOMPARE(dataSpy.count(), 1);
    QCOMPARE(seekSpy.count(), 0);
    QCOMPARE(timeSpy.count(), 0);
    // The slider hears that the playhead is still at the start
    QCOMPARE(percentSpy.count(), 1);
    QCOMPARE(percentSpy.first().first().toReal(), 0.0);

    worker.beginStream();
    QCOMPARE(startedSpy.count(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!timeSpy.isEmpty(), TestTimeout::mediumMs());
    QCOMPARE(timeSpy.first().first().toUInt(), 0u);

    worker.pause();
    QVERIFY(!worker.isPlaying());
    worker.play();
    QVERIFY(worker.isPlaying());
    uint32_t landed = 0;
    _seekTo(worker, 50.0, timeSpy, landed);
    QVERIFY(landed > 10);

    // Each connect with a deferred stream holds it again
    worker.disconnectFromLog();
    startedSpy.clear();
    worker.connectToLog();
    worker.play();
    QCOMPARE(startedSpy.count(), 0);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testDisconnectEndsHold()
{
    // A log without a vehicle has no stream to hold. A hold left over from the session before
    // it would block Play for good, because nothing calls beginStream() for such a log.
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();
    worker.connectToLog();
    worker.disconnectFromLog();

    SyntheticTlog builder;
    (void) builder.heartbeat(0, SyntheticTlog::kSysId, MAV_TYPE_GCS).heartbeat(1, SyntheticTlog::kSysId, MAV_TYPE_GCS);
    QCOMPARE(_writeLogFile(builder.bytes()), filename);
    worker.connectToLog();
    worker.play();
    QVERIFY(worker.isPlaying());

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testIgnoredSeekReachesSlider()
{
    // An ignored seek reports the position the controller already has
    SharedLinkConfigurationPtr config = std::make_shared<LogReplayConfiguration>(QStringLiteral("LogReplayLinkTest"));
    LogReplayLink link(config);
    LogReplayLinkController controller;
    controller.setLink(&link);

    QSignalSpy percentSpy(&controller, &LogReplayLinkController::percentCompleteChanged);
    emit link.playbackPercentCompleteChanged(0.0);
    QCOMPARE(percentSpy.count(), 1);

    controller.setLink(nullptr);
}

void LogReplayLinkTest::_seekTo(LogReplayWorker& worker, qreal percentComplete, QSignalSpy& timeSpy, uint32_t& landedSecs)
{
    timeSpy.clear();
    worker.movePlayhead(percentComplete);

    QVERIFY(!timeSpy.isEmpty());
    landedSecs = timeSpy.last().first().toUInt();
}

void LogReplayLinkTest::_testTimelineBuiltIncrementally()
{
    // Opening a log must not scan it: the mission and parameter timelines are built from
    // the reads playback and seek already perform, so open cost does not grow with the
    // length of the log. Coverage tracks how far the session has read.
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);

    worker.connectToLog();
    worker.beginStream();

    // Bootstrap stops at the first heartbeat, which is the log's very first message.
    QCOMPARE(worker.timelineCoverageUSecs(), SyntheticTlog::kBaseTimeUSecs);

    uint32_t landedForward = 0;
    _seekTo(worker, 40.0, timeSpy, landedForward);
    QVERIFY(landedForward > 10);
    const quint64 coverageAfterForward = worker.timelineCoverageUSecs();
    // Coverage reaches the last message before the seek target - and, crucially, stops
    // there rather than running on to the end of the log. The landing time is truncated to
    // whole seconds, so the bounds allow the second it landed within.
    const quint64 landedForwardUSecs = SyntheticTlog::kBaseTimeUSecs + (landedForward * 1000000ULL);
    QVERIFY(coverageAfterForward > landedForwardUSecs - 1000000ULL);
    QVERIFY(coverageAfterForward < landedForwardUSecs + 1000000ULL);

    // Seeking backward resolves from the timeline already built - it must not rescan.
    uint32_t landedBackward = 0;
    _seekTo(worker, 10.0, timeSpy, landedBackward);
    QVERIFY(landedBackward < landedForward);
    QCOMPARE(worker.timelineCoverageUSecs(), coverageAfterForward);

    // Seeking beyond what has been read extends coverage again.
    uint32_t landedFurther = 0;
    _seekTo(worker, 90.0, timeSpy, landedFurther);
    QVERIFY(landedFurther > landedForward);
    QVERIFY(worker.timelineCoverageUSecs() > coverageAfterForward);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekResolvesMissionState()
{
    // Mission state at a seek target is whatever the last GCS upload before it left.
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy missionSpy(&worker, &LogReplayWorker::replaySeekMissionResolved);

    worker.connectToLog();
    worker.beginStream();

    const auto resolvedMission = [&missionSpy]() { return missionSpy.last().first().value<MissionItemsByType>(); };

    // Before the first upload: no mission events yet, so no type resolves.
    uint32_t landed = 0;
    _seekTo(worker, 10.0, timeSpy, landed);
    QVERIFY(landed > 1 && landed < SyntheticTlog::kMissionUpload1Secs);
    QCOMPARE(missionSpy.count(), 1);
    QVERIFY(resolvedMission().isEmpty());

    // Between the two uploads: the first upload's 2 items.
    _seekTo(worker, 40.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kMissionUpload1Secs && landed < SyntheticTlog::kMissionUpload2Secs);
    QCOMPARE(resolvedMission().value(MAV_MISSION_TYPE_MISSION).count(), 2);

    // After the second upload: its 3 items.
    _seekTo(worker, 90.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kMissionUpload2Secs);
    QCOMPARE(resolvedMission().value(MAV_MISSION_TYPE_MISSION).count(), 3);

    // Seeking backward must resolve the earlier state again, not leave the later one.
    _seekTo(worker, 40.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kMissionUpload1Secs && landed < SyntheticTlog::kMissionUpload2Secs);
    QCOMPARE(resolvedMission().value(MAV_MISSION_TYPE_MISSION).count(), 2);

    _seekTo(worker, 3.0, timeSpy, landed);
    QVERIFY(landed < SyntheticTlog::kMissionUpload1Secs);
    QVERIFY(resolvedMission().isEmpty());

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekResolvesParamState()
{
    // Every parameter the log has changed resolves to its value at the seek target, or to
    // resetToInitial when the target precedes its first recorded value.
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy paramSpy(&worker, &LogReplayWorker::replaySeekParamResolved);

    worker.connectToLog();
    worker.beginStream();

    const auto resolvedParams = [&paramSpy]() { return paramSpy.last().at(1).value<QList<ParamSeekValue>>(); };

    // Between the two PARAM_A changes, and before PARAM_C is ever seen.
    uint32_t landed = 0;
    _seekTo(worker, 40.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kParamAChange1Secs && landed < SyntheticTlog::kParamAChange2Secs);
    QCOMPARE(paramSpy.count(), 1);
    QCOMPARE(paramSpy.last().first().toInt(), static_cast<int>(SyntheticTlog::kSysId));

    QList<ParamSeekValue> resolved = resolvedParams();
    const ParamSeekValue* paramA = findResolvedParam(resolved, QStringLiteral("PARAM_A"));
    QVERIFY(paramA);
    QVERIFY(!paramA->resetToInitial);
    QCOMPARE(paramA->rawValue, 5.0f);
    QCOMPARE(paramA->compId, static_cast<int>(MAV_COMP_ID_AUTOPILOT1));

    const ParamSeekValue* paramB = findResolvedParam(resolved, QStringLiteral("PARAM_B"));
    QVERIFY(paramB);
    QCOMPARE(paramB->rawValue, 100.0f);

    // PARAM_C is first seen at t=20.5, which this seek has not read yet, so it is absent
    // rather than resolved. Nothing has applied it either, so there is nothing to revert.
    const ParamSeekValue* paramC = findResolvedParam(resolved, QStringLiteral("PARAM_C"));
    QVERIFY(!paramC);

    // After both later changes: PARAM_C now has a value of its own.
    _seekTo(worker, 90.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kParamAChange2Secs);
    resolved = resolvedParams();
    paramA = findResolvedParam(resolved, QStringLiteral("PARAM_A"));
    QVERIFY(paramA);
    QCOMPARE(paramA->rawValue, 9.0f);
    paramC = findResolvedParam(resolved, QStringLiteral("PARAM_C"));
    QVERIFY(paramC);
    QVERIFY(!paramC->resetToInitial);
    QCOMPARE(paramC->rawValue, 7.0f);

    // Seeking back before the first change reverts PARAM_A to its flood value, and puts
    // PARAM_C back to resetToInitial - a stale value here is what a blind seek leaves.
    // Landing time is whole seconds, so this target must sit clear of the t=0.1 flood for
    // the expectation to be unambiguous.
    _seekTo(worker, 20.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kParamFloodSecs && landed < SyntheticTlog::kParamAChange1Secs);
    resolved = resolvedParams();
    paramA = findResolvedParam(resolved, QStringLiteral("PARAM_A"));
    QVERIFY(paramA);
    QVERIFY(!paramA->resetToInitial);
    QCOMPARE(paramA->rawValue, 1.0f);
    paramC = findResolvedParam(resolved, QStringLiteral("PARAM_C"));
    QVERIFY(paramC);
    QVERIFY(paramC->resetToInitial);
    // A reset still carries the first value the log holds. A receiver with no separate
    // params file has nothing else to revert to, so leaving this at zero would make the
    // reset either a no-op or plain wrong.
    QCOMPARE(paramC->rawValue, 7.0f);
    QCOMPARE(paramC->paramType, static_cast<uint8_t>(MAV_PARAM_TYPE_REAL32));

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testRestartFromEndResolvesInitialValues()
{
    // Playing on from the end rewinds to the start, which must revert every parameter the
    // session changed - and carry the same stock initial value a seek to the start does.
    SyntheticTlog tlog;
    (void) tlog.flight(0, 3).paramValue(0.1, QStringLiteral("PARAM_A"), 1.0f).paramValue(1.5, QStringLiteral("PARAM_A"), 5.0f);
    const QString filename = _writeLogFile(tlog.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy atEndSpy(&worker, &LogReplayWorker::playbackAtEnd);
    QSignalSpy paramSpy(&worker, &LogReplayWorker::replaySeekParamResolved);

    worker.connectToLog();
    worker.setPlaybackSpeed(10);
    worker.beginStream();
    QTRY_VERIFY_WITH_TIMEOUT(atEndSpy.count() == 1, 5000);

    paramSpy.clear();
    worker.play();
    QCOMPARE(paramSpy.count(), 1);

    const QList<ParamSeekValue> resolved = paramSpy.last().at(1).value<QList<ParamSeekValue>>();
    const ParamSeekValue* paramA = findResolvedParam(resolved, QStringLiteral("PARAM_A"));
    QVERIFY(paramA);
    QVERIFY(paramA->resetToInitial);
    QCOMPARE(paramA->rawValue, 1.0f);
    QCOMPARE(paramA->paramType, static_cast<uint8_t>(MAV_PARAM_TYPE_REAL32));

    worker.pause();
    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekToStartAndPastEnd()
{
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy missionSpy(&worker, &LogReplayWorker::replaySeekMissionResolved);
    QSignalSpy paramSpy(&worker, &LogReplayWorker::replaySeekParamResolved);

    worker.connectToLog();
    worker.beginStream();

    // Read most of the log first, so seeking back to the start has state to undo.
    uint32_t landed = 0;
    _seekTo(worker, 90.0, timeSpy, landed);
    QVERIFY(landed > SyntheticTlog::kParamAChange2Secs);

    _seekTo(worker, 0.0, timeSpy, landed);
    QCOMPARE(landed, 0u);
    QVERIFY(missionSpy.last().first().value<MissionItemsByType>().isEmpty());

    const QList<ParamSeekValue> atStart = paramSpy.last().at(1).value<QList<ParamSeekValue>>();
    QVERIFY(!atStart.isEmpty());
    for (const ParamSeekValue& seekValue : atStart) {
        QVERIFY2(seekValue.resetToInitial, qPrintable(seekValue.paramId));
    }

    // Past the end clamps to the end rather than erroring or resolving a partial state.
    QSignalSpy errorSpy(&worker, &LogReplayWorker::errorOccurred);
    _seekTo(worker, 150.0, timeSpy, landed);
    QCOMPARE(errorSpy.count(), 0);
    QVERIFY(landed > SyntheticTlog::kParamAChange2Secs);
    QCOMPARE(missionSpy.last().first().value<MissionItemsByType>().value(MAV_MISSION_TYPE_MISSION).count(), 3);
    const ParamSeekValue* atEnd = findResolvedParam(paramSpy.last().at(1).value<QList<ParamSeekValue>>(), QStringLiteral("PARAM_A"));
    QVERIFY(atEnd);
    QCOMPARE(atEnd->rawValue, 9.0f);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekOntoRepeatedTimestamp()
{
    // Frames decoded from a single link read all carry the same millisecond-resolution
    // timestamp, so a seek routinely lands partway through a run of messages sharing one
    // time. Everything in that run before the landing point has been played, so it must
    // still reach the timelines - and must not be skipped for good once the playhead moves
    // past it.
    SyntheticTlog builder;
    (void) builder.flight(0, 1);
    (void) builder.paramValue(5.0, QStringLiteral("BURST_PARAM"), 42.0f);
    (void) builder.heartbeatBurst(5.0, 300);
    (void) builder.flight(10, 11);

    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy paramSpy(&worker, &LogReplayWorker::replaySeekParamResolved);

    worker.connectToLog();
    worker.beginStream();

    // The burst dominates the file, so this lands well inside it - on a message carrying
    // the same timestamp as the parameter which opens the run.
    uint32_t landed = 0;
    _seekTo(worker, 50.0, timeSpy, landed);
    QCOMPARE(landed, 5u);

    QCOMPARE(paramSpy.count(), 1);
    const ParamSeekValue* burstParam = findResolvedParam(paramSpy.last().at(1).value<QList<ParamSeekValue>>(), QStringLiteral("BURST_PARAM"));
    QVERIFY(burstParam);
    QVERIFY(!burstParam->resetToInitial);
    QCOMPARE(burstParam->rawValue, 42.0f);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekRebuildsLastFlight()
{
    // A seek rebuilds the flight path and flight time the way live playback builds them:
    // from the replayed vehicle's own positions, only while it is armed, and kept after it
    // lands. A 0/0 position means no GPS, and another system's position is not this path.
    SyntheticTlog builder;
    (void) builder.ground(0, 5).flight(5, 15).ground(15, 25);
    (void) builder.position(8.5, 0, 0);
    (void) builder.position(9.5, 10000000, 10000000, SyntheticTlog::kSysId + 1);

    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy completeSpy(&worker, &LogReplayWorker::seekReplayComplete);

    worker.connectToLog();
    worker.beginStream();

    // No mission upload in this log, so the path is one segment
    const auto flightPath = [&completeSpy]() {
        const FlightPathSegments segments = completeSpy.last().at(0).value<FlightPathSegments>();
        return (segments.count() == 1) ? segments.first() : QList<QGeoCoordinate>{QGeoCoordinate()};
    };
    const auto flightTimeSecs = [&completeSpy]() { return completeSpy.last().at(1).toDouble(); };
    const auto flightInProgress = [&completeSpy]() { return completeSpy.last().at(2).toBool(); };
    const double trackStartLat = SyntheticTlog::kTrackStartLat / 1e7;
    const double armedLat = (SyntheticTlog::kTrackStartLat + (5 * SyntheticTlog::kTrackLatStepPerSec)) / 1e7;

    uint32_t landed = 0;
    _seekTo(worker, 10.0, timeSpy, landed);
    QVERIFY(landed < 5);
    QVERIFY(flightPath().isEmpty());
    QCOMPARE(flightTimeSecs(), 0.0);
    QVERIFY(!flightInProgress());

    _seekTo(worker, 40.0, timeSpy, landed);
    QVERIFY(landed > 5 && landed < 15);
    QList<QGeoCoordinate> path = flightPath();
    QVERIFY(!path.isEmpty());
    QCOMPARE(path.first().latitude(), armedLat);
    for (const QGeoCoordinate& coordinate : path) {
        QVERIFY2(coordinate.latitude() > trackStartLat, qPrintable(coordinate.toString()));
    }
    QVERIFY(qAbs(flightTimeSecs() - (landed - 5)) <= 1.0);
    QVERIFY(flightInProgress());

    // After landing, the path and time are those of the whole flight from t=5 to t=15.
    _seekTo(worker, 95.0, timeSpy, landed);
    QVERIFY(landed > 15);
    path = flightPath();
    QCOMPARE(path.count(), 10);
    QCOMPARE(path.first().latitude(), armedLat);
    QCOMPARE(flightTimeSecs(), 10.0);
    QVERIFY(!flightInProgress());

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekSplitsPathAtMissionUpload()
{
    // A mission upload clears the live flight path but keeps the flight distance, so a seek
    // splits the path there. A fence upload leaves the path alone.
    SyntheticTlog builder;
    (void) builder.flight(0, 20).missionUpload(10.5, 2).missionUpload(5.5, 2, MAV_MISSION_TYPE_FENCE);
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy completeSpy(&worker, &LogReplayWorker::seekReplayComplete);

    worker.connectToLog();
    worker.beginStream();

    uint32_t landed = 0;
    _seekTo(worker, 95.0, timeSpy, landed);
    QVERIFY(landed > 11);

    const FlightPathSegments segments = completeSpy.last().at(0).value<FlightPathSegments>();
    QCOMPARE(segments.count(), 2);
    const double latAtUpload = (SyntheticTlog::kTrackStartLat + (10 * SyntheticTlog::kTrackLatStepPerSec)) / 1e7;
    QCOMPARE(segments.first().first().latitude(), SyntheticTlog::kTrackStartLat / 1e7);
    QCOMPARE(segments.first().last().latitude(), latAtUpload);
    QVERIFY(segments.last().first().latitude() > latAtUpload);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testMissionUploadAssembly_data()
{
    QTest::addColumn<int>("missionType");
    QTest::addColumn<int>("repeatSeq");
    QTest::addColumn<int>("targetSysId");
    QTest::addColumn<bool>("expectUpload");

    const int sysId = SyntheticTlog::kSysId;
    QTest::newRow("mission") << static_cast<int>(MAV_MISSION_TYPE_MISSION) << -1 << sysId << true;
    QTest::newRow("fence") << static_cast<int>(MAV_MISSION_TYPE_FENCE) << -1 << sysId << true;
    QTest::newRow("rally") << static_cast<int>(MAV_MISSION_TYPE_RALLY) << -1 << sysId << true;
    QTest::newRow("item sent twice") << static_cast<int>(MAV_MISSION_TYPE_MISSION) << 1 << sysId << true;
    QTest::newRow("another vehicle") << static_cast<int>(MAV_MISSION_TYPE_MISSION) << -1 << (sysId + 1) << false;
}

void LogReplayLinkTest::_testMissionUploadAssembly()
{
    // Playback and the seek timeline assemble a GCS upload the same way: one item per seq
    // for any mission type, and only for an upload to the replayed vehicle. An item sent
    // again after a lost packet must replace itself rather than end the upload early.
    QFETCH(int, missionType);
    QFETCH(int, repeatSeq);
    QFETCH(int, targetSysId);
    QFETCH(bool, expectUpload);

    SyntheticTlog builder;
    (void) builder.flight(0, 3).missionUpload(1.5, 3, static_cast<uint8_t>(missionType), repeatSeq, static_cast<uint8_t>(targetSysId));
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy atEndSpy(&worker, &LogReplayWorker::playbackAtEnd);
    QSignalSpy uploadSpy(&worker, &LogReplayWorker::replayMissionUploaded);
    QSignalSpy missionSpy(&worker, &LogReplayWorker::replaySeekMissionResolved);

    worker.connectToLog();
    worker.setPlaybackSpeed(10);
    worker.beginStream();
    QTRY_VERIFY_WITH_TIMEOUT(atEndSpy.count() == 1, TestTimeout::mediumMs());

    uint32_t landed = 0;
    _seekTo(worker, 100.0, timeSpy, landed);
    const MissionItemsByType resolved = missionSpy.last().first().value<MissionItemsByType>();

    if (!expectUpload) {
        QCOMPARE(uploadSpy.count(), 0);
        QVERIFY(resolved.isEmpty());
        worker.disconnectFromLog();
        return;
    }

    const auto seqs = [](const QList<mavlink_mission_item_int_t>& items) {
        QList<int> result;
        for (const mavlink_mission_item_int_t& item : items) {
            result.append(item.seq);
        }
        return result;
    };
    const QList<int> expectedSeqs{0, 1, 2};

    QCOMPARE(uploadSpy.count(), 1);
    QCOMPARE(uploadSpy.first().at(0).toInt(), missionType);
    QCOMPARE(seqs(uploadSpy.first().at(1).value<QList<mavlink_mission_item_int_t>>()), expectedSeqs);
    QCOMPARE(seqs(resolved.value(missionType)), expectedSeqs);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testMissionClearAssembly_data()
{
    QTest::addColumn<bool>("clearAll");
    QTest::addColumn<int>("missionType");
    QTest::addColumn<int>("targetSysId");
    QTest::addColumn<QList<int>>("expectedTypes");

    const int sysId = SyntheticTlog::kSysId;
    const int mission = MAV_MISSION_TYPE_MISSION;
    const int fence = MAV_MISSION_TYPE_FENCE;
    const int rally = MAV_MISSION_TYPE_RALLY;
    QTest::newRow("count 0") << false << mission << sysId << QList<int>{mission};
    QTest::newRow("clear all mission") << true << mission << sysId << QList<int>{mission};
    QTest::newRow("clear all fence") << true << fence << sysId << QList<int>{fence};
    QTest::newRow("clear all types") << true << static_cast<int>(MAV_MISSION_TYPE_ALL) << sysId << QList<int>{mission, fence, rally};
    QTest::newRow("clear all another vehicle") << true << mission << (sysId + 1) << QList<int>{};
}

void LogReplayLinkTest::_testMissionClearAssembly()
{
    // An upload of no items and a MISSION_CLEAR_ALL both leave the vehicle with no items of
    // that type, and a clear of MAV_MISSION_TYPE_ALL does so for every type.
    QFETCH(bool, clearAll);
    QFETCH(int, missionType);
    QFETCH(int, targetSysId);
    QFETCH(QList<int>, expectedTypes);

    SyntheticTlog builder;
    (void) builder.flight(0, 3);
    if (clearAll) {
        (void) builder.missionClearAll(1.5, static_cast<uint8_t>(missionType), static_cast<uint8_t>(targetSysId));
    } else {
        (void) builder.missionUpload(1.5, 0, static_cast<uint8_t>(missionType), -1, static_cast<uint8_t>(targetSysId));
    }
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy atEndSpy(&worker, &LogReplayWorker::playbackAtEnd);
    QSignalSpy uploadSpy(&worker, &LogReplayWorker::replayMissionUploaded);
    QSignalSpy missionSpy(&worker, &LogReplayWorker::replaySeekMissionResolved);

    worker.connectToLog();
    worker.setPlaybackSpeed(10);
    worker.beginStream();
    QTRY_VERIFY_WITH_TIMEOUT(atEndSpy.count() == 1, TestTimeout::mediumMs());

    QList<int> uploadedTypes;
    for (const QList<QVariant>& upload : uploadSpy) {
        uploadedTypes.append(upload.at(0).toInt());
        QVERIFY(upload.at(1).value<QList<mavlink_mission_item_int_t>>().isEmpty());
    }
    QCOMPARE(uploadedTypes, expectedTypes);

    uint32_t landed = 0;
    _seekTo(worker, 100.0, timeSpy, landed);
    const MissionItemsByType resolved = missionSpy.last().first().value<MissionItemsByType>();
    QCOMPARE(resolved.keys(), expectedTypes);
    for (const QList<mavlink_mission_item_int_t>& items : resolved) {
        QVERIFY(items.isEmpty());
    }

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testHostHoldLastsWholeSession()
{
    // New connections and live telemetry logging stay held off from connect to disconnect.
    // A pause must keep the hold, because a seek emits messages while paused.
    const QString filename = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    LinkManager* const linkManager = LinkManager::instance();
    QVERIFY(!linkManager->connectionsSuspended());

    worker.connectToLog();
    QVERIFY(linkManager->connectionsSuspended());

    worker.beginStream();
    worker.pause();
    QVERIFY(linkManager->connectionsSuspended());

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    uint32_t landed = 0;
    _seekTo(worker, 50.0, timeSpy, landed);
    QVERIFY(linkManager->connectionsSuspended());

    worker.disconnectFromLog();
    QVERIFY(!linkManager->connectionsSuspended());
}

void LogReplayLinkTest::_testHighLatencyLogBootstraps()
{
    // A log recorded over a high latency link carries no HEARTBEAT. Its HIGH_LATENCY2 creates
    // the vehicle, so the bootstrap must stop there rather than play the whole log at once.
    SyntheticTlog builder;
    (void) builder.highLatency2(0, 10);
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy dataSpy(&worker, &LogReplayWorker::dataReceived);
    QSignalSpy atEndSpy(&worker, &LogReplayWorker::playbackAtEnd);

    worker.connectToLog();

    QCOMPARE(dataSpy.count(), 1);
    QCOMPARE(atEndSpy.count(), 0);
    QVERIFY(LinkManager::instance()->connectionsSuspended());

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testHighLatencySeekRestoresState()
{
    // A seek in a high latency log sends its last HIGH_LATENCY2 again, which carries the
    // position and armed state. Live playback starts no flight path or flight timer from
    // these messages, so the seek rebuilds neither.
    SyntheticTlog builder;
    (void) builder.highLatency2(0, 10);
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy completeSpy(&worker, &LogReplayWorker::seekReplayComplete);

    worker.connectToLog();
    worker.beginStream();

    QSignalSpy dataSpy(&worker, &LogReplayWorker::dataReceived);
    uint32_t landed = 0;
    _seekTo(worker, 50.0, timeSpy, landed);
    QVERIFY(landed > 0);

    QCOMPARE(receivedMsgIds(dataSpy), QList<uint32_t>{MAVLINK_MSG_ID_HIGH_LATENCY2});

    const FlightPathSegments segments = completeSpy.last().at(0).value<FlightPathSegments>();
    QCOMPARE(segments.count(), 1);
    QVERIFY(segments.first().isEmpty());
    QCOMPARE(completeSpy.last().at(1).toDouble(), 0.0);
    QVERIFY(!completeSpy.last().at(2).toBool());

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekSendsStateInLogOrder_data()
{
    QTest::addColumn<bool>("highLatencyLast");
    QTest::addColumn<QList<uint32_t>>("expectedMsgIds");

    QTest::newRow("heartbeat last") << false << QList<uint32_t>{MAVLINK_MSG_ID_HEARTBEAT, MAVLINK_MSG_ID_GLOBAL_POSITION_INT};
    QTest::newRow("high latency last") << true << QList<uint32_t>{MAVLINK_MSG_ID_HEARTBEAT, MAVLINK_MSG_ID_GLOBAL_POSITION_INT, MAVLINK_MSG_ID_HIGH_LATENCY2};
}

void LogReplayLinkTest::_testSeekSendsStateInLogOrder()
{
    // HEARTBEAT and HIGH_LATENCY2 both set the armed state. A vehicle which landed after it
    // changed links shows as armed if the older of the two arrives last, so a HIGH_LATENCY2 from
    // before the last heartbeat is not sent at all.
    QFETCH(bool, highLatencyLast);
    QFETCH(QList<uint32_t>, expectedMsgIds);

    SyntheticTlog builder;
    if (highLatencyLast) {
        (void) builder.ground(0, 5).highLatency2(5, 10);
    } else {
        (void) builder.highLatency2(0, 5).ground(5, 10);
    }
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();
    worker.connectToLog();
    worker.beginStream();

    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy dataSpy(&worker, &LogReplayWorker::dataReceived);
    uint32_t landed = 0;
    _seekTo(worker, 85.0, timeSpy, landed);
    QVERIFY(landed > 5);
    QCOMPARE(receivedMsgIds(dataSpy), expectedMsgIds);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testSeekIntoUploadKeepsIt()
{
    // A seek which lands between the items of an upload must not lose the items before it:
    // playback goes on to the rest, and only then is the mission complete.
    SyntheticTlog builder;
    (void) builder.flight(0, 3).missionUpload(1.5, 400);
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy atEndSpy(&worker, &LogReplayWorker::playbackAtEnd);
    QSignalSpy uploadSpy(&worker, &LogReplayWorker::replayMissionUploaded);
    QSignalSpy missionSpy(&worker, &LogReplayWorker::replaySeekMissionResolved);

    worker.connectToLog();
    worker.beginStream();
    worker.movePlayhead(85.0);  // t=1.7, and the items run from t=1.501 to t=1.9
    QCOMPARE(missionSpy.count(), 1);
    QVERIFY(missionSpy.first().first().value<MissionItemsByType>().isEmpty());

    worker.setPlaybackSpeed(10);
    worker.play();
    QTRY_VERIFY_WITH_TIMEOUT(atEndSpy.count() == 1, TestTimeout::mediumMs());
    QCOMPARE(uploadSpy.count(), 1);
    QCOMPARE(uploadSpy.first().at(1).value<QList<mavlink_mission_item_int_t>>().count(), 400);

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testHostHoldOutlastsQueuedData()
{
    // The worker runs on its own thread in the app, and its messages wait in the main thread's
    // queue. The hold must cover all of them, or the last ones count as live telemetry.
    SyntheticTlog builder;
    for (int i = 0; i < 5; i++) {
        (void) builder.heartbeat(i, SyntheticTlog::kSysId, MAV_TYPE_GCS);
    }
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);

    QThread workerThread;
    LogReplayWorker* const worker = new LogReplayWorker(&config);
    (void) worker->moveToThread(&workerThread);
    (void) connect(&workerThread, &QThread::finished, worker, &QObject::deleteLater);
    const auto stopThread = qScopeGuard([&workerThread] {
        workerThread.quit();
        (void) workerThread.wait();
    });

    LinkManager* const linkManager = LinkManager::instance();
    QList<bool> heldAtDelivery;
    (void) connect(worker, &LogReplayWorker::dataReceived, linkManager, [&heldAtDelivery, linkManager] { heldAtDelivery.append(linkManager->connectionsSuspended()); });
    const auto disconnectData = qScopeGuard([worker] { (void) QObject::disconnect(worker, &LogReplayWorker::dataReceived, nullptr, nullptr); });

    workerThread.start();
    QVERIFY(QMetaObject::invokeMethod(worker, &LogReplayWorker::setup, Qt::BlockingQueuedConnection));
    // Returns once the whole log is read without finding a vehicle, before any of it is delivered
    QVERIFY(QMetaObject::invokeMethod(worker, &LogReplayWorker::connectToLog, Qt::BlockingQueuedConnection));
    QVERIFY(heldAtDelivery.isEmpty());

    QTRY_COMPARE_WITH_TIMEOUT(heldAtDelivery.count(), 5, TestTimeout::mediumMs());
    QVERIFY(!heldAtDelivery.contains(false));
    QTRY_VERIFY_WITH_TIMEOUT(!linkManager->connectionsSuspended(), TestTimeout::mediumMs());
}

void LogReplayLinkTest::_testBootstrapSkipsNonVehicle()
{
    // MultiVehicleManager creates no vehicle for a ground station or another non-vehicle
    // type, so the bootstrap must read on to the heartbeat which does create one.
    SyntheticTlog builder;
    (void) builder.heartbeat(0, SyntheticTlog::kSysId + 1, MAV_TYPE_GCS).flight(1, 5);
    const QString filename = _writeLogFile(builder.bytes());
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);
    config.setDeferStreamStart(true);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy dataSpy(&worker, &LogReplayWorker::dataReceived);
    QSignalSpy timeSpy(&worker, &LogReplayWorker::currentLogTimeSecs);
    QSignalSpy completeSpy(&worker, &LogReplayWorker::seekReplayComplete);

    worker.connectToLog();
    QCOMPARE(dataSpy.count(), 2);

    // The path belongs to the system the bootstrap chose
    worker.beginStream();
    uint32_t landed = 0;
    _seekTo(worker, 95.0, timeSpy, landed);
    QVERIFY(!completeSpy.last().at(0).value<FlightPathSegments>().first().isEmpty());

    worker.disconnectFromLog();
}

void LogReplayLinkTest::_testTruncatedLogFails_data()
{
    QTest::addColumn<int>("cBytes");

    QTest::newRow("empty file") << 0;
    QTest::newRow("5 bytes") << 5;
    QTest::newRow("7 bytes (one short of timestamp)") << 7;
}

void LogReplayLinkTest::_testTruncatedLogFails()
{
    QFETCH(int, cBytes);

    // A log smaller than the leading 8 byte timestamp must be rejected as corrupt.
    // _parseTimestamp must not read past the end of the short buffer (ASan-visible).
    const QString filename = _writeLogFile(QByteArray(cBytes, 'x'));
    QVERIFY(!filename.isEmpty());

    LogReplayConfiguration config(QStringLiteral("LogReplayLinkTest"));
    config.setLogFilename(filename);

    LogReplayWorker worker(&config);
    worker.setup();

    QSignalSpy connectedSpy(&worker, &LogReplayWorker::connected);
    QSignalSpy errorSpy(&worker, &LogReplayWorker::errorOccurred);

    worker.connectToLog();

    QCOMPARE(connectedSpy.count(), 0);
    QCOMPARE(errorSpy.count(), 1);
    QVERIFY(errorSpy.first().first().toString().contains(QStringLiteral("corrupt or empty")));
}

UT_REGISTER_TEST(LogReplayLinkTest, TestLabel::Unit, TestLabel::Comms)

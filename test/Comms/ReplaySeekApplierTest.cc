#include "ReplaySeekApplierTest.h"

#include <cmath>
#include <limits>

#include <QtCore/QFile>
#include <QtCore/QRegularExpression>
#include <QtPositioning/QGeoCoordinate>
#include <QtTest/QSignalSpy>

#include "FactSystem/Fact.h"
#include "FactSystem/ParameterManager.h"
#include "LinkManager.h"
#include "LogReplayLink.h"
#include "MAVLinkLib.h"
#include "MAVLinkProtocol.h"
#include "MissionManager/MissionItem.h"
#include "MissionManager/MissionManager.h"
#include "MockLink.h"
#include "MultiVehicleManager.h"
#include "QmlObjectListModel.h"
#include "ReplaySeekApplier.h"
#include "SyntheticTlog.h"
#include "Vehicle/TrajectoryPoints.h"
#include "Vehicle/Vehicle.h"

namespace {

mavlink_mission_item_int_t _makeWaypoint(int seq)
{
    mavlink_mission_item_int_t item{};
    item.seq = static_cast<uint16_t>(seq);
    item.command = MAV_CMD_NAV_WAYPOINT;
    item.frame = MAV_FRAME_GLOBAL_RELATIVE_ALT_INT;
    item.autocontinue = 1;
    return item;
}

}  // namespace

void ReplaySeekApplierTest::cleanup()
{
    Vehicle::registerReplayPlanFile(SyntheticTlog::kSysId, QString());

    if (_replayLink) {
        _replayLink->disconnect();
        QTRY_VERIFY_WITH_TIMEOUT(!_replayVehicle, TestTimeout::mediumMs());
    }

    VehicleTestManualConnect::cleanup();
}

QString ReplaySeekApplierTest::_writeLogFile(const QByteArray& tlog)
{
    const QString logFile = _tempDir.filePath(QStringLiteral("%1.tlog").arg(QTest::currentTestFunction()));
    QFile file(logFile);
    if (!_tempDir.isValid() || !file.open(QFile::WriteOnly) || (file.write(tlog) != tlog.size())) {
        return QString();
    }
    return logFile;
}

void ReplaySeekApplierTest::_startReplay(const QByteArray& tlog)
{
    const QString logFile = _writeLogFile(tlog);
    QVERIFY(!logFile.isEmpty());

    MultiVehicleManager* const vehicleMgr = MultiVehicleManager::instance();
    QSignalSpy spyVehicle(vehicleMgr, &MultiVehicleManager::activeVehicleAvailableChanged);
    // A replayed vehicle answers no component-information request, so the metadata fetch
    // its creation kicks off always gives up. Incidental to these tests.
    ignoreLogMessage("ComponentInformation.RequestMetaDataTypeStateMachine", QtWarningMsg, QRegularExpression(QStringLiteral("failed to load metadata")));
    // Nothing answers a request for the replayed vehicle's modes either
    ignoreLogMessage("Vehicle.MavCommandQueue", QtWarningMsg, QRegularExpression(QStringLiteral("Giving up sending command after max retries: .*AVAILABLE_MODES")));
    ignoreLogMessage("Vehicle.StandardModes", QtWarningMsg, QRegularExpression(QStringLiteral("Failed to retrieve available modes")));
    _replayLink = LinkManager::instance()->startLogReplay(logFile, true /* deferStreamStart */);
    QVERIFY(_replayLink);
    QVERIFY_SIGNAL_WAIT(spyVehicle, TestTimeout::mediumMs());
    _replayVehicle = vehicleMgr->activeVehicle();
    QVERIFY(_replayVehicle);
}

void ReplaySeekApplierTest::_resolveParam(quint32 sysId, const QString& paramId, int32_t value, uint8_t paramType, bool resetToInitial)
{
    mavlink_param_union_t paramUnion{};
    paramUnion.param_int32 = value;

    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = paramId;
    seekValue.rawValue = paramUnion.param_float;
    seekValue.paramType = paramType;
    seekValue.resetToInitial = resetToInitial;

    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekParamResolved", Q_ARG(quint32, sysId), Q_ARG(QList<ParamSeekValue>, {seekValue})));
}

void ReplaySeekApplierTest::_missionUploadAppliesItems_test()
{
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);

    const QList<mavlink_mission_item_int_t> items{_makeWaypoint(0), _makeWaypoint(1)};
    QSignalSpy availableSpy(_replayVehicle->missionManager(), &MissionManager::newMissionItemsAvailable);

    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replayMissionUploaded", Q_ARG(int, MAV_MISSION_TYPE_MISSION), Q_ARG(QList<mavlink_mission_item_int_t>, items)));

    QCOMPARE(availableSpy.count(), 1);
    QCOMPARE(_replayVehicle->missionManager()->missionItems().count(), items.count());
}

void ReplaySeekApplierTest::_missionUploadMarksSameIndexAgain_test()
{
    // An upload replaces the items, so the current one must be marked again even when the
    // vehicle reports the same index after it
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);

    mavlink_message_t missionCurrent{};
    (void) mavlink_msg_mission_current_pack(SyntheticTlog::kSysId, MAV_COMP_ID_AUTOPILOT1, &missionCurrent, 1, 2, MISSION_STATE_ACTIVE, 1, 0, 0, 0);
    QSignalSpy indexSpy(_replayVehicle->missionManager(), &MissionManager::currentIndexChanged);
    emit _replayVehicle->mavlinkMessageReceived(missionCurrent);
    QCOMPARE(indexSpy.count(), 1);

    const QList<mavlink_mission_item_int_t> items{_makeWaypoint(0), _makeWaypoint(1)};
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replayMissionUploaded", Q_ARG(int, MAV_MISSION_TYPE_MISSION), Q_ARG(QList<mavlink_mission_item_int_t>, items)));

    indexSpy.clear();
    emit _replayVehicle->mavlinkMessageReceived(missionCurrent);
    QCOMPARE(indexSpy.count(), 1);
    QCOMPARE(indexSpy.first().first().toInt(), 1);
}

void ReplaySeekApplierTest::_unreadableLogReleasesLink_test()
{
    const QString logFile = _writeLogFile(QByteArray(100, '\0'));
    QVERIFY(!logFile.isEmpty());

    LinkManager* const linkManager = LinkManager::instance();
    ignoreLogMessage("Comms.LogReplayLink", QtWarningMsg, QRegularExpression(QStringLiteral("No complete MAVLink message found")));
    expectLogMessage("Comms.LogReplayLink", QtWarningMsg, QRegularExpression(QStringLiteral("corrupt or empty")));
    expectAppMessage(QRegularExpression(QStringLiteral("corrupt or empty")));
    const QPointer<LogReplayLink> link = linkManager->startLogReplay(logFile, true /* deferStreamStart */);
    QVERIFY(link);
    QCOMPARE(linkManager->activeLogReplayLink(), link.data());

    // Connected after LinkManager, which drops the last reference to the link in its own slot
    QSignalSpy disconnectedSpy(link.data(), &LogReplayLink::disconnected);
    QSignalSpy activeSpy(linkManager, &LinkManager::activeLogReplayLinkChanged);
    QTRY_VERIFY_WITH_TIMEOUT(!link, TestTimeout::mediumMs());
    verifyExpectedLogMessage();
    verifyExpectedLogMessage();
    QVERIFY(disconnectedSpy.count() > 0);
    QCOMPARE(activeSpy.count(), 1);
    QVERIFY(!linkManager->activeLogReplayLink());
    QVERIFY(!linkManager->connectionsSuspended());
}

void ReplaySeekApplierTest::_stopBeforeConnectReleasesLink_test()
{
    const QString logFile = _writeLogFile(SyntheticTlog::canonicalFlight());
    QVERIFY(!logFile.isEmpty());

    LinkManager* const linkManager = LinkManager::instance();
    QSignalSpy vehicleSpy(MultiVehicleManager::instance(), &MultiVehicleManager::vehicleAdded);
    const QPointer<LogReplayLink> link = linkManager->startLogReplay(logFile, true /* deferStreamStart */);
    QVERIFY(link);
    link->disconnect();

    QTRY_VERIFY_WITH_TIMEOUT(!link, TestTimeout::mediumMs());
    QVERIFY(!linkManager->activeLogReplayLink());
    QCOMPARE(vehicleSpy.count(), 0);
}

void ReplaySeekApplierTest::_laterConnectStreamsAtOnce_test()
{
    // The deferral is for the session which asked for it. A later connect of the listed
    // configuration has no caller of beginStream().
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    const SharedLinkConfigurationPtr config = _replayLink->linkConfiguration();
    _replayLink->disconnect();
    QTRY_VERIFY_WITH_TIMEOUT(!_replayLink && !_replayVehicle, TestTimeout::mediumMs());

    LinkManager* const linkManager = LinkManager::instance();
    linkManager->createConnectedLink(config.get());
    _replayLink = linkManager->activeLogReplayLink();
    QVERIFY(_replayLink);
    QSignalSpy startedSpy(_replayLink.data(), &LogReplayLink::playbackStarted);
    QVERIFY_SIGNAL_WAIT(startedSpy, TestTimeout::mediumMs());
    QTRY_VERIFY_WITH_TIMEOUT(MultiVehicleManager::instance()->activeVehicle(), TestTimeout::mediumMs());
    _replayVehicle = MultiVehicleManager::instance()->activeVehicle();
}

void ReplaySeekApplierTest::_seekMissionResolvedRestoresWithoutPlanFile_test()
{
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);

    // Seed a tlog-snapshot mission so the "restore to empty" branch has something to undo.
    const QList<mavlink_mission_item_int_t> items{_makeWaypoint(0)};
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replayMissionUploaded", Q_ARG(int, MAV_MISSION_TYPE_MISSION), Q_ARG(QList<mavlink_mission_item_int_t>, items)));
    QCOMPARE(_replayVehicle->missionManager()->missionItems().count(), 1);

    // No plan file registered for this vehicle, so a seek with no resolved mission-type
    // entries restores to empty.
    const MissionItemsByType resolvedByType;
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, resolvedByType)));

    QCOMPARE(_replayVehicle->missionManager()->missionItems().count(), 0);
}

void ReplaySeekApplierTest::_seekMissionResolvedReloadsPlanFile_test()
{
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);

    // The plan file holds the mission at the start of the log. Only its path matters here:
    // the reload request goes to the Plan View, which reads the file itself.
    Vehicle::registerReplayPlanFile(_replayVehicle->id(), _tempDir.filePath(QStringLiteral("replay.plan")));
    QSignalSpy reloadSpy(_replayLink.data(), &LogReplayLink::replayPlanReloadRequested);

    // The plan file is still what the vehicle shows, so a seek before any upload asks for nothing.
    const MissionItemsByType noUploads;
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, noUploads)));
    QCOMPARE(reloadSpy.count(), 0);

    MissionItemsByType uploaded;
    uploaded[MAV_MISSION_TYPE_MISSION] = {_makeWaypoint(0), _makeWaypoint(1)};
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, uploaded)));
    QCOMPARE(_replayVehicle->missionManager()->missionItems().count(), 2);
    QCOMPARE(reloadSpy.count(), 0);

    // Seeking back before the upload restores the plan file, once.
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, noUploads)));
    QCOMPARE(reloadSpy.count(), 1);
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, noUploads)));
    QCOMPARE(reloadSpy.count(), 1);
}

void ReplaySeekApplierTest::_seekParamResolvedSetsAndResets_test()
{
    // An integer parameter travels as the raw bytes of the float field, so the value must be
    // decoded through the union rather than converted.
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    ParameterManager* const paramMgr = _replayVehicle->parameterManager();
    const QString paramId = QStringLiteral("REPLAY_INT_PARAM");

    _resolveParam(_replayVehicle->id(), paramId, 42, MAV_PARAM_TYPE_INT32, false /* resetToInitial */);
    QVERIFY(paramMgr->parameterExists(MAV_COMP_ID_AUTOPILOT1, paramId));
    Fact* const fact = paramMgr->getParameter(MAV_COMP_ID_AUTOPILOT1, paramId);
    QCOMPARE(fact->rawValue().toInt(), 42);

    // No params file is registered here, so the initial value can only come from the log
    // itself: the first value it was seen to hold, carried on the reset.
    _resolveParam(_replayVehicle->id(), paramId, 7, MAV_PARAM_TYPE_INT32, true /* resetToInitial */);
    QCOMPARE(fact->rawValue().toInt(), 7);
}

void ReplaySeekApplierTest::_seekParamResolvedSkipsUnsupportedType_test()
{
    // The timeline records param_type verbatim, so a 64 bit type can reach here. The live
    // PARAM_VALUE path refuses those, and this path must agree - decoding one would read
    // the wrong half of the union and apply a garbage value.
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    const QString paramId = QStringLiteral("REPLAY_REAL64_PARAM");

    ignoreLogMessage("Comms.ReplaySeekApplier", QtWarningMsg, QRegularExpression(QStringLiteral("unsupported MAV_PARAM_TYPE")));
    _resolveParam(_replayVehicle->id(), paramId, 1, MAV_PARAM_TYPE_REAL64, false /* resetToInitial */);

    QVERIFY(!_replayVehicle->parameterManager()->parameterExists(MAV_COMP_ID_AUTOPILOT1, paramId));
}

void ReplaySeekApplierTest::_seekParamResolvedIgnoresOtherVehicle_test()
{
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    const QString paramId = QStringLiteral("REPLAY_OTHER_PARAM");

    _resolveParam(_replayVehicle->id() + 1, paramId, 1, MAV_PARAM_TYPE_INT32, false /* resetToInitial */);

    QVERIFY(!_replayVehicle->parameterManager()->parameterExists(MAV_COMP_ID_AUTOPILOT1, paramId));
}

void ReplaySeekApplierTest::_seekIgnoresLiveVehicle_test()
{
    // A live vehicle can be the active one while a replay runs. It shares nothing with the
    // log, so neither mission items nor parameters may land on it.
    _connectMockLink();
    QVERIFY(waitForParametersReady());

    SharedLinkConfigurationPtr config = std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here - reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    const qsizetype itemCountBefore = vehicle()->missionManager()->missionItems().count();
    const QList<mavlink_mission_item_int_t> items{_makeWaypoint(0), _makeWaypoint(1)};
    QVERIFY(QMetaObject::invokeMethod(&link, "replayMissionUploaded", Q_ARG(int, MAV_MISSION_TYPE_MISSION), Q_ARG(QList<mavlink_mission_item_int_t>, items)));
    QCOMPARE(vehicle()->missionManager()->missionItems().count(), itemCountBefore);

    Fact* const fact = vehicle()->parameterManager()->getParameter(MAV_COMP_ID_AUTOPILOT1, QStringLiteral("BAT1_V_CHARGED"));
    QVERIFY(fact);
    const QVariant before = fact->rawValue();

    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = QStringLiteral("BAT1_V_CHARGED");
    seekValue.rawValue = 12.5f;
    seekValue.paramType = MAV_PARAM_TYPE_REAL32;
    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id()), Q_ARG(QList<ParamSeekValue>, {seekValue})));

    QCOMPARE(fact->rawValue(), before);
}

void ReplaySeekApplierTest::_liveVehicleIgnoresReplaySeek_test()
{
    // A live vehicle which connects while a replay runs is a second vehicle. It must not take
    // the replay's seek results, such as the rebuilt flight path, as its own.
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);

    MultiVehicleManager* const vehicleMgr = MultiVehicleManager::instance();
    expectAppMessage(QRegularExpression(QStringLiteral("Connected to Vehicle")));
    _mockLink = MockLink::startPX4MockLink();
    QVERIFY(_mockLink);
    QTRY_VERIFY_WITH_TIMEOUT(vehicleMgr->vehicles()->count() == 2, TestTimeout::mediumMs());
    verifyExpectedLogMessage();
    Vehicle* liveVehicle = vehicleMgr->vehicles()->value<Vehicle*>(0);
    if (liveVehicle == _replayVehicle) {
        liveVehicle = vehicleMgr->vehicles()->value<Vehicle*>(1);
    }
    QVERIFY(liveVehicle && (liveVehicle != _replayVehicle));

    QSignalSpy completeSpy(_replayLink, &LogReplayLink::seekReplayComplete);
    _replayLink->beginStream();
    _replayLink->movePlayhead(40.0);
    QVERIFY_SIGNAL_WAIT(completeSpy, TestTimeout::mediumMs());

    const auto trajectoryOf = [](const Vehicle* vehicle) { return vehicle->property("trajectoryPoints").value<TrajectoryPoints*>()->list(); };
    QVERIFY(!trajectoryOf(_replayVehicle).isEmpty());
    QVERIFY(trajectoryOf(liveVehicle).isEmpty());
}

void ReplaySeekApplierTest::_seekKeepsRebuiltFlightPath_test()
{
    // A seek replaces the mission, which clears the vehicle's flight path. The rebuilt path
    // and its flight time and distance must arrive after that, or the seek shows no path.
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    QCOMPARE(LinkManager::instance()->activeLogReplayLink(), _replayLink.data());

    QSignalSpy completeSpy(_replayLink, &LogReplayLink::seekReplayComplete);
    _replayLink->beginStream();
    _replayLink->movePlayhead(40.0);
    QVERIFY_SIGNAL_WAIT(completeSpy, TestTimeout::mediumMs());

    QCOMPARE(_replayVehicle->missionManager()->missionItems().count(), 2);
    const TrajectoryPoints* const trajectory = _replayVehicle->property("trajectoryPoints").value<TrajectoryPoints*>();
    QVERIFY(trajectory);
    const QVariantList points = trajectory->list();
    QVERIFY(points.count() > 0);

    // The map shows the path since the mission upload at t=5.5, and the flight distance
    // also counts the path flown before it.
    const double uploadLat = (SyntheticTlog::kTrackStartLat + (5 * SyntheticTlog::kTrackLatStepPerSec)) / 1e7;
    QVERIFY(points.first().value<QGeoCoordinate>().latitude() > uploadLat);
    double shownDistance = 0.0;
    for (int i = 1; i < points.count(); i++) {
        shownDistance += points[i - 1].value<QGeoCoordinate>().distanceTo(points[i].value<QGeoCoordinate>());
    }
    QVERIFY(_replayVehicle->flightDistance()->rawValue().toDouble() > (shownDistance + 1.0));
    const double flightTimeSecs = completeSpy.last().at(1).toDouble();
    QVERIFY(flightTimeSecs > 0.0);
    QCOMPARE(_replayVehicle->getFact(QStringLiteral("flightTime"))->rawValue().toDouble(), flightTimeSecs);
}

void ReplaySeekApplierTest::_highLatencyReplayRunsNoFlightTime_test()
{
    // HIGH_LATENCY2 marks the vehicle as armed, but live it starts no flight timer. Starting
    // or resuming playback must not start one either.
    SyntheticTlog builder;
    (void) builder.highLatency2(0, 60);
    _startReplay(builder.bytes());
    QVERIFY(_replayVehicle);
    QTRY_VERIFY_WITH_TIMEOUT(_replayVehicle->armed(), TestTimeout::mediumMs());

    QSignalSpy timeSpy(_replayLink, &LogReplayLink::currentLogTimeSecs);
    _replayLink->setPlaybackSpeed(10);
    _replayLink->beginStream();
    // The flight time updates once per second of real time, so 20 log seconds cover one update
    QTRY_VERIFY_WITH_TIMEOUT(!timeSpy.isEmpty() && (timeSpy.last().first().toUInt() >= 20), TestTimeout::mediumMs());
    QCOMPARE(_replayVehicle->getFact(QStringLiteral("flightTime"))->rawValue().toDouble(), 0.0);
}

void ReplaySeekApplierTest::_flightTimeGrowsAfterSeekPastHighLatency_test()
{
    // The vehicle takes off during a high latency stretch. The seek must leave the armed state to
    // the heartbeat, which starts the flight timer, or the time stands still from there on.
    SyntheticTlog builder;
    (void) builder.ground(0, 5).highLatency2(5, 10).flight(10, 60);
    _startReplay(builder.bytes());
    QVERIFY(_replayVehicle);
    QTRY_VERIFY_WITH_TIMEOUT(_replayVehicle->isInitialConnectComplete(), TestTimeout::longMs());
    QVERIFY(!_replayVehicle->armed());

    QSignalSpy seekSpy(_replayLink, &LogReplayLink::seekReplayComplete);
    _replayLink->beginStream();
    _replayLink->movePlayhead(40);
    QTRY_COMPARE_WITH_TIMEOUT(seekSpy.count(), 1, TestTimeout::mediumMs());
    QVERIFY(_replayVehicle->armed());
    const Fact* const flightTime = _replayVehicle->getFact(QStringLiteral("flightTime"));
    const double timeAtSeek = flightTime->rawValue().toDouble();
    QVERIFY(timeAtSeek > 0.0);

    _replayLink->setPlaybackSpeed(5);
    _replayLink->play();
    QTRY_VERIFY_WITH_TIMEOUT(flightTime->rawValue().toDouble() > timeAtSeek + 1.0, TestTimeout::mediumMs());
}

void ReplaySeekApplierTest::_flightTimeGrowsAfterSeekFromHighLatencyStart_test()
{
    // The log starts with HIGH_LATENCY2, which marks the vehicle as armed before any heartbeat.
    // The armed heartbeat at the seek point is then no change, but the flight must still go on.
    SyntheticTlog builder;
    (void) builder.highLatency2(0, 10).flight(10, 60);
    _startReplay(builder.bytes());
    QVERIFY(_replayVehicle);
    QTRY_VERIFY_WITH_TIMEOUT(_replayVehicle->armed(), TestTimeout::mediumMs());

    QSignalSpy seekSpy(_replayLink, &LogReplayLink::seekReplayComplete);
    _replayLink->beginStream();
    _replayLink->movePlayhead(40);
    QTRY_COMPARE_WITH_TIMEOUT(seekSpy.count(), 1, TestTimeout::mediumMs());
    const Fact* const flightTime = _replayVehicle->getFact(QStringLiteral("flightTime"));
    const double timeAtSeek = flightTime->rawValue().toDouble();
    QVERIFY(timeAtSeek > 0.0);
    const double distanceAtSeek = _replayVehicle->flightDistance()->rawValue().toDouble();

    _replayLink->setPlaybackSpeed(5);
    _replayLink->play();
    QTRY_VERIFY_WITH_TIMEOUT(flightTime->rawValue().toDouble() > timeAtSeek + 1.0, TestTimeout::mediumMs());
    QTRY_VERIFY_WITH_TIMEOUT(_replayVehicle->flightDistance()->rawValue().toDouble() > distanceAtSeek, TestTimeout::mediumMs());
}

void ReplaySeekApplierTest::_missionLoadRefusedIsRetried_test()
{
    // A mission transfer in progress keeps its items, so a seek result which arrives meanwhile
    // is not shown. The next seek must then apply it rather than take it as already shown.
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    MissionManager* const missionManager = _replayVehicle->missionManager();

    MissionItemsByType uploaded;
    uploaded[MAV_MISSION_TYPE_MISSION] = {_makeWaypoint(0), _makeWaypoint(1)};

    missionManager->loadFromVehicle();
    QVERIFY(missionManager->inProgress());
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, uploaded)));
    QCOMPARE(missionManager->missionItems().count(), 0);

    // The vehicle reports an empty mission, which ends the transfer
    mavlink_message_t msg{};
    (void) mavlink_msg_mission_count_pack(SyntheticTlog::kSysId, MAV_COMP_ID_AUTOPILOT1, &msg, static_cast<uint8_t>(MAVLinkProtocol::instance()->getSystemId()),
                                          static_cast<uint8_t>(MAVLinkProtocol::getComponentId()), 0, MAV_MISSION_TYPE_MISSION, 0);
    uint8_t buffer[MAVLINK_MAX_PACKET_LEN]{};
    const int length = mavlink_msg_to_send_buffer(buffer, &msg);
    const QByteArray bytes(reinterpret_cast<const char*>(buffer), length);
    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "bytesReceived", Q_ARG(LinkInterface*, _replayLink.data()), Q_ARG(QByteArray, bytes)));
    QTRY_VERIFY_WITH_TIMEOUT(!missionManager->inProgress(), TestTimeout::mediumMs());

    QVERIFY(QMetaObject::invokeMethod(_replayLink.data(), "replaySeekMissionResolved", Q_ARG(MissionItemsByType, uploaded)));
    QCOMPARE(missionManager->missionItems().count(), 2);
}

void ReplaySeekApplierTest::_replayItemsConvertAsDownload_test()
{
    // Replayed upload items must become the same MissionItems a download from the vehicle
    // gives: a terrain frame becomes the editable frame, and an unset actuator is NaN.
    _connectMockLink();

    mavlink_mission_item_int_t terrain = _makeWaypoint(0);
    terrain.frame = MAV_FRAME_GLOBAL_TERRAIN_ALT_INT;
    terrain.x = 475000000;
    terrain.y = 85000000;
    terrain.z = 30;

    mavlink_mission_item_int_t actuator{};
    actuator.seq = 1;
    actuator.command = MAV_CMD_DO_SET_ACTUATOR;
    actuator.frame = MAV_FRAME_MISSION;
    actuator.x = std::numeric_limits<int32_t>::max();
    actuator.y = 5000000;

    QVERIFY(vehicle()->missionManager()->loadItemsFromReplay({terrain, actuator}));

    const QList<MissionItem*>& items = vehicle()->missionManager()->missionItems();
    QCOMPARE(items.count(), 2);
    QCOMPARE(items[0]->frame(), MAV_FRAME_GLOBAL_TERRAIN_ALT);
    QCOMPARE(items[0]->param5(), 47.5);
    QVERIFY(std::isnan(items[1]->param5()));
    QCOMPARE(items[1]->param6(), 0.5);
}

UT_REGISTER_TEST(ReplaySeekApplierTest, TestLabel::Integration, TestLabel::Vehicle)

#include "ReplaySeekApplierTest.h"

#include <QtCore/QFile>
#include <QtCore/QRegularExpression>
#include <QtTest/QSignalSpy>

#include "FactSystem/Fact.h"
#include "FactSystem/ParameterManager.h"
#include "LinkManager.h"
#include "LogReplayLink.h"
#include "MAVLinkLib.h"
#include "MissionManager/MissionManager.h"
#include "MultiVehicleManager.h"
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
    if (_replayLink) {
        _replayLink->disconnect();
        QTRY_VERIFY_WITH_TIMEOUT(!_replayVehicle, TestTimeout::mediumMs());
    }

    VehicleTestManualConnect::cleanup();
}

void ReplaySeekApplierTest::_startReplay(const QByteArray& tlog)
{
    QVERIFY(_tempDir.isValid());
    const QString logFile = _tempDir.filePath(QStringLiteral("%1.tlog").arg(QTest::currentTestFunction()));
    QFile file(logFile);
    QVERIFY(file.open(QFile::WriteOnly));
    QCOMPARE(file.write(tlog), static_cast<qint64>(tlog.size()));
    file.close();

    MultiVehicleManager* const vehicleMgr = MultiVehicleManager::instance();
    QSignalSpy spyVehicle(vehicleMgr, &MultiVehicleManager::activeVehicleAvailableChanged);
    // A replayed vehicle answers no component-information request, so the metadata fetch
    // its creation kicks off always gives up. Incidental to these tests.
    ignoreLogMessage("ComponentInformation.RequestMetaDataTypeStateMachine", QtWarningMsg, QRegularExpression(QStringLiteral("failed to load metadata")));
    _replayLink = LinkManager::instance()->startLogReplay(logFile, true /* deferStreamStart */);
    QVERIFY(_replayLink);
    QVERIFY_SIGNAL_WAIT(spyVehicle, TestTimeout::mediumMs());
    _replayVehicle = vehicleMgr->activeVehicle();
    QVERIFY(_replayVehicle);
}

void ReplaySeekApplierTest::_missionUploadAppliesItems_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    const QList<mavlink_mission_item_int_t> items{_makeWaypoint(0), _makeWaypoint(1)};
    QSignalSpy availableSpy(vehicle()->missionManager(), &MissionManager::newMissionItemsAvailable);

    QVERIFY(QMetaObject::invokeMethod(&link, "replayMissionUploaded", Q_ARG(int, MAV_MISSION_TYPE_MISSION),
                                      Q_ARG(QList<mavlink_mission_item_int_t>, items)));

    QCOMPARE(availableSpy.count(), 1);
    QCOMPARE(vehicle()->missionManager()->missionItems().count(), items.count());
}

void ReplaySeekApplierTest::_seekMissionResolvedRestoresWithoutPlanFile_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    // Seed a tlog-snapshot mission so the "restore to empty" branch has something to undo.
    const QList<mavlink_mission_item_int_t> items{_makeWaypoint(0)};
    QVERIFY(QMetaObject::invokeMethod(&link, "replayMissionUploaded", Q_ARG(int, MAV_MISSION_TYPE_MISSION),
                                      Q_ARG(QList<mavlink_mission_item_int_t>, items)));
    QCOMPARE(vehicle()->missionManager()->missionItems().count(), 1);

    // No plan file registered for this vehicle (Vehicle::peekReplayPlanFile is empty by
    // default), so a seek with no resolved mission-type entries restores to empty.
    const MissionItemsByType resolvedByType;
    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekMissionResolved", Q_ARG(MissionItemsByType, resolvedByType)));

    QCOMPARE(vehicle()->missionManager()->missionItems().count(), 0);
}

void ReplaySeekApplierTest::_seekParamResolvedSetsValue_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    QVERIFY(waitForParametersReady());
    Fact* const fact =
        vehicle()->parameterManager()->getParameter(MAV_COMP_ID_AUTOPILOT1, QStringLiteral("BAT1_V_CHARGED"));
    QVERIFY(fact);

    mavlink_param_union_t pu;
    pu.param_float = 12.5f;

    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = QStringLiteral("BAT1_V_CHARGED");
    seekValue.rawValue = pu.param_float;
    seekValue.paramType = MAV_PARAM_TYPE_REAL32;
    seekValue.resetToInitial = false;

    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id()),
                                      Q_ARG(QList<ParamSeekValue>, {seekValue})));

    QCOMPARE(fact->rawValue().toFloat(), 12.5f);
}

void ReplaySeekApplierTest::_seekParamResetUsesTlogInitialWithoutParamsFile_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    QVERIFY(waitForParametersReady());
    Fact* const fact =
        vehicle()->parameterManager()->getParameter(MAV_COMP_ID_AUTOPILOT1, QStringLiteral("BAT1_V_CHARGED"));
    QVERIFY(fact);

    mavlink_param_union_t drifted;
    drifted.param_float = 12.5f;
    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = QStringLiteral("BAT1_V_CHARGED");
    seekValue.rawValue = drifted.param_float;
    seekValue.paramType = MAV_PARAM_TYPE_REAL32;
    seekValue.resetToInitial = false;

    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id()),
                                      Q_ARG(QList<ParamSeekValue>, {seekValue})));
    QCOMPARE(fact->rawValue().toFloat(), 12.5f);

    // No params file is registered here, so the initial value can only come from the log
    // itself — the first value it was seen to hold, carried on the reset.
    mavlink_param_union_t initial;
    initial.param_float = 4.25f;
    seekValue.rawValue = initial.param_float;
    seekValue.resetToInitial = true;

    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id()),
                                      Q_ARG(QList<ParamSeekValue>, {seekValue})));

    QCOMPARE(fact->rawValue().toFloat(), 4.25f);
}

void ReplaySeekApplierTest::_seekParamInventsNoFactOnLiveVehicle_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    QVERIFY(waitForParametersReady());
    ParameterManager* const paramMgr = vehicle()->parameterManager();

    // A resolution targets whichever vehicle matches the log's sysId, which does not prove
    // that vehicle is the replay. This one is a live MockLink vehicle, so no parameter may
    // be invented on it: a fabricated fact under the default component would satisfy one of
    // _checkInitialLoadComplete's gates and report a real download finished early.
    const QString paramId = QStringLiteral("REPLAY_UNSEEN_PARAM");
    QVERIFY(!paramMgr->parameterExists(MAV_COMP_ID_AUTOPILOT1, paramId));

    mavlink_param_union_t pu;
    pu.param_int32 = 42;

    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = paramId;
    seekValue.rawValue = pu.param_float;
    seekValue.paramType = MAV_PARAM_TYPE_INT32;
    seekValue.resetToInitial = false;

    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id()),
                                      Q_ARG(QList<ParamSeekValue>, {seekValue})));

    QVERIFY(!paramMgr->parameterExists(MAV_COMP_ID_AUTOPILOT1, paramId));
}

void ReplaySeekApplierTest::_seekParamResolvedSkipsUnsupportedType_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    QVERIFY(waitForParametersReady());
    Fact* const fact =
        vehicle()->parameterManager()->getParameter(MAV_COMP_ID_AUTOPILOT1, QStringLiteral("BAT1_V_CHARGED"));
    QVERIFY(fact);
    const QVariant before = fact->rawValue();

    // The timeline records param_type verbatim, so a 64 bit type can reach here. The live
    // PARAM_VALUE path refuses those, and this path must agree - decoding one would read
    // the wrong half of the union and apply a garbage value.
    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = QStringLiteral("BAT1_V_CHARGED");
    seekValue.rawValue = 1.0f;
    seekValue.paramType = MAV_PARAM_TYPE_REAL64;
    seekValue.resetToInitial = false;

    ignoreLogMessage("Comms.ReplaySeekApplier", QtWarningMsg,
                     QRegularExpression(QStringLiteral("unsupported MAV_PARAM_TYPE")));
    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id()),
                                      Q_ARG(QList<ParamSeekValue>, {seekValue})));

    QCOMPARE(fact->rawValue(), before);
}

void ReplaySeekApplierTest::_seekParamResolvedIgnoresOtherVehicle_test()
{
    _connectMockLink();
    SharedLinkConfigurationPtr config =
        std::make_shared<LogReplayConfiguration>(QStringLiteral("ReplaySeekApplierTest"));
    // Declaration order matters: applier is a QObject child of link, so link must
    // outlive it here — reversing this order would double-delete applier on unwind.
    LogReplayLink link(config);
    ReplaySeekApplier applier(&link);

    QVERIFY(waitForParametersReady());
    Fact* const fact =
        vehicle()->parameterManager()->getParameter(MAV_COMP_ID_AUTOPILOT1, QStringLiteral("BAT1_V_CHARGED"));
    QVERIFY(fact);
    const QVariant before = fact->rawValue();

    mavlink_param_union_t pu;
    pu.param_float = 99.0f;

    ParamSeekValue seekValue;
    seekValue.compId = MAV_COMP_ID_AUTOPILOT1;
    seekValue.paramId = QStringLiteral("BAT1_V_CHARGED");
    seekValue.rawValue = pu.param_float;
    seekValue.paramType = MAV_PARAM_TYPE_REAL32;
    seekValue.resetToInitial = false;

    QVERIFY(QMetaObject::invokeMethod(&link, "replaySeekParamResolved", Q_ARG(quint32, vehicle()->id() + 1),
                                      Q_ARG(QList<ParamSeekValue>, {seekValue})));

    QCOMPARE(fact->rawValue(), before);
}

void ReplaySeekApplierTest::_seekKeepsRebuiltFlightPath_test()
{
    // A seek replaces the mission, which clears the vehicle's flight path. The rebuilt path
    // and its flight time and distance must arrive after that, or the seek shows no path.
    _startReplay(SyntheticTlog::canonicalFlight());
    QVERIFY(_replayVehicle);
    QCOMPARE(LinkManager::instance()->activeLogReplayLink(), _replayLink.data());

    QSignalSpy completeSpy(_replayLink, &LogReplayLink::seekReplayComplete);
    _replayLink->movePlayhead(40.0);
    QVERIFY_SIGNAL_WAIT(completeSpy, TestTimeout::mediumMs());

    QCOMPARE(_replayVehicle->missionManager()->missionItems().count(), 2);
    const TrajectoryPoints* const trajectory = _replayVehicle->property("trajectoryPoints").value<TrajectoryPoints*>();
    QVERIFY(trajectory);
    QVERIFY(trajectory->list().count() > 0);
    QVERIFY(_replayVehicle->flightDistance()->rawValue().toDouble() > 0.0);
    const double flightTimeSecs = completeSpy.last().at(1).toDouble();
    QVERIFY(flightTimeSecs > 0.0);
    QCOMPARE(_replayVehicle->getFact(QStringLiteral("flightTime"))->rawValue().toDouble(), flightTimeSecs);
}

UT_REGISTER_TEST(ReplaySeekApplierTest, TestLabel::Integration, TestLabel::Vehicle)

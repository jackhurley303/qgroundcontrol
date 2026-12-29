#pragma once

#include <QtCore/QPointer>
#include <QtCore/QTemporaryDir>

#include "VehicleTestManualConnect.h"

class LogReplayLink;
class Vehicle;

/// Tests the applier and the seek path against a replay session which LinkManager starts
/// from a synthetic log, and checks that a live MockLink vehicle takes none of it.
class ReplaySeekApplierTest : public VehicleTestManualConnect
{
    Q_OBJECT

private slots:
    void cleanup() override;

    void _missionUploadAppliesItems_test();
    void _missionUploadMarksSameIndexAgain_test();
    void _unreadableLogReleasesLink_test();
    void _stopBeforeConnectReleasesLink_test();
    void _laterConnectStreamsAtOnce_test();
    void _seekMissionResolvedRestoresWithoutPlanFile_test();
    void _seekMissionResolvedReloadsPlanFile_test();
    void _seekParamResolvedSetsAndResets_test();
    void _seekParamResolvedSkipsUnsupportedType_test();
    void _seekParamResolvedIgnoresOtherVehicle_test();
    void _seekIgnoresLiveVehicle_test();
    void _liveVehicleIgnoresReplaySeek_test();
    void _seekKeepsRebuiltFlightPath_test();
    void _highLatencyReplayRunsNoFlightTime_test();
    void _flightTimeGrowsAfterSeekPastHighLatency_test();
    void _flightTimeGrowsAfterSeekFromHighLatencyStart_test();
    void _missionLoadRefusedIsRetried_test();
    void _replayItemsConvertAsDownload_test();

private:
    /// Starts a replay of tlog with the stream deferred, and waits for its vehicle
    void _startReplay(const QByteArray& tlog);
    /// Writes tlog to a file named after the test function. Returns an empty name on failure.
    QString _writeLogFile(const QByteArray& tlog);
    /// Emits one parameter seek resolution on the replay link. value is the parameter's raw
    /// bits, as the float field of PARAM_VALUE carries them.
    void _resolveParam(quint32 sysId, const QString& paramId, int32_t value, uint8_t paramType, bool resetToInitial);

    QTemporaryDir _tempDir;
    QPointer<LogReplayLink> _replayLink;
    QPointer<Vehicle> _replayVehicle;
};

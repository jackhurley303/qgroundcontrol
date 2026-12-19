#pragma once

#include <QtCore/QPointer>
#include <QtCore/QTemporaryDir>

#include "VehicleTestManualConnect.h"

class LogReplayLink;
class Vehicle;

/// Tests the applier against a live MockLink vehicle, and the whole seek path against a
/// replay session which LinkManager starts from a synthetic log.
class ReplaySeekApplierTest : public VehicleTestManualConnect
{
    Q_OBJECT

private slots:
    void cleanup() override;

    void _missionUploadAppliesItems_test();
    void _seekMissionResolvedRestoresWithoutPlanFile_test();
    void _seekParamResolvedSetsValue_test();
    void _seekParamResetUsesTlogInitialWithoutParamsFile_test();
    void _seekParamInventsNoFactOnLiveVehicle_test();
    void _seekParamResolvedSkipsUnsupportedType_test();
    void _seekParamResolvedIgnoresOtherVehicle_test();
    void _seekKeepsRebuiltFlightPath_test();
    void _replayItemsConvertAsDownload_test();

private:
    /// Starts a replay of tlog with the stream deferred, and waits for its vehicle
    void _startReplay(const QByteArray& tlog);

    QTemporaryDir _tempDir;
    QPointer<LogReplayLink> _replayLink;
    QPointer<Vehicle> _replayVehicle;
};

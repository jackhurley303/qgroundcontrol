#pragma once

#include <QtCore/QList>
#include <QtCore/QPair>

#include "BaseClasses/VehicleTestManualConnect.h"
#include "MAVLinkMessageType.h"

class InitialConnectTest : public VehicleTestManualConnect
{
    Q_OBJECT

private slots:
    void _performTestCases_data();
    void _performTestCases();
    void _boardVendorProductId();
    void _notCompleteUntilSequenceFinishes();
    void _progressTracking();
    void _highLatencySkipsPlanRequests();
    void _genericAutopilotVersionFailureSkipsUnsupportedPlanTypes();
    void _logReplaySkipsStandardModes();
    void _logReplayUsesRecordedStandardModes();
    void _multipleReconnects();
    void _rallyFailurePathDoesNotLeakCompletionHandler();
    void _subsystemFailureFallsThrough_data();
    void _subsystemFailureFallsThrough();
    void _stateRunMatrix_data();
    void _stateRunMatrix();

private:
    /// Writes the messages to logFile, each at its second of the log, and replays it until the vehicle is created
    void _startLogReplay(const QString& logFile, const QList<QPair<int, mavlink_message_t>>& messages);
    void _stopLogReplay();
};

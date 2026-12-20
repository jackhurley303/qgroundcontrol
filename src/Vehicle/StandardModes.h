#pragma once

#include <QtCore/QMap>
#include <QtCore/QObject>
#include <QtCore/QString>

#include "FirmwarePlugin.h"
#include "MAVLinkEnums.h"
#include "MAVLinkMessageType.h"
#include "VehicleTypes.h"
class Vehicle;

class StandardModes : public QObject
{
    Q_OBJECT

public:
    struct Mode
    {
        QString name;
        uint8_t standardMode;
        bool advanced;
        bool cannotBeSet;
    };

    StandardModes(QObject* parent, Vehicle* vehicle);

    void request();

    const FlightModeList& modeList() const { return _modeList; }

    void availableModesMonitorReceived(uint8_t seq);

    void gotMessage(MAV_RESULT result, VehicleTypes::RequestMessageResultHandlerFailureCode_t failureCode, const mavlink_message_t& message);

signals:
    void modesUpdated();
    void requestCompleted();

private:
    void requestMode(int modeIndex);
    void startRequest();
    void addMode(const mavlink_message_t& message);
    void installModes();
    void ensureUniqueModeNames();
    /// A log replay answers no request, so its modes come from the AVAILABLE_MODES messages in the log
    void collectFromReplay(const mavlink_message_t& message);
    bool isLogReplay() const;

    Vehicle* const _vehicle;

    bool _requestActive{false};
    bool _wantReset{false};

    int _lastSeq{-1};
    uint8_t _requestSeq{0};
    int _sequenceRestartCount{0};

    static constexpr int kMaxSequenceRestarts = 3;

    FlightModeList _modeList;

    QMap<int, mavlink_message_t> _replayedModes;  ///< AVAILABLE_MODES by mode index
};

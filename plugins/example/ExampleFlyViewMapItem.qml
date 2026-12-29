import QtPositioning
import QtQuick

import QGroundControl.PluginUI

/// Fly View map item. The host sets `scene` and `surfaceModel`, which GeoMapPin already declares.
GeoMapPin {
    objectName: "exampleFlyViewMapPin"
    label: "E"

    readonly property var _vehicle: QGCPluginUIGlobal.multiVehicleManager.activeVehicle
    property var _initialMapCenter

    // 50 m east of the vehicle, or of where the map was when this item was made
    coordinate: {
        const origin = _vehicle && _vehicle.coordinate.isValid ? _vehicle.coordinate : _initialMapCenter
        return origin ? origin.atDistanceAndAzimuth(50, 90) : QtPositioning.coordinate()
    }

    Component.onCompleted: _initialMapCenter = QGCPluginUIGlobal.flightMapPosition
}

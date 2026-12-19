import QtQuick

import QGroundControl.PluginUI

// Custom dock item for the plan-view plugin strip.
//
// This component fills the row allocated by the dock strip.
// Use it to show your plugin name, status indicators, notification badges, etc.
// The size of this item is controlled by the dock strip — do not set width/height here.
Item {
    anchors.fill: parent

    QGCPalette { id: qgcPal }

    Text {
        anchors.centerIn: parent
        text:             qsTr("Example")
        color:            qgcPal.textPrimary
        font.pointSize:   ScreenTools.smallFontPointSize
    }
}

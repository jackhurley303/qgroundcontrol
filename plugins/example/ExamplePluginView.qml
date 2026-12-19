import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import QGroundControl.PluginUI

/// Example plugin view demonstrating custom tool UI
Rectangle {
    color: qgcPal.window

    QGCPalette { id: qgcPal }

    ColumnLayout {
        anchors.fill:           parent
        anchors.margins:        ScreenTools.defaultFontPixelWidth * 2
        spacing:                ScreenTools.defaultFontPixelHeight * 0.5

        QGCLabel {
            text:               qsTr("Example Plugin")
            font.pointSize:     ScreenTools.largeFontPointSize
            font.bold:          true
            Layout.alignment:   Qt.AlignHCenter
        }

        QGCLabel {
            text:               qsTr("This is an example plugin demonstrating the QGC plugin architecture.")
            wrapMode:           Text.WordWrap
            Layout.fillWidth:   true
            Layout.alignment:   Qt.AlignHCenter
            horizontalAlignment: Text.AlignHCenter
        }

        Rectangle {
            Layout.fillWidth:       true
            Layout.preferredHeight: 1
            color:                  qgcPal.borderSubtle
        }

        QGCLabel {
            text:               qsTr("Plugin Information")
            font.bold:          true
        }

        QGCLabel {
            text:               qsTr("• Plugin loaded successfully")
            Layout.leftMargin:  ScreenTools.defaultFontPixelWidth * 4
        }

        QGCLabel {
            text:               qsTr("• Plugin interface version: 1")
            Layout.leftMargin:  ScreenTools.defaultFontPixelWidth * 4
        }

        QGCLabel {
            text:               qsTr("• Custom tool menu item added")
            Layout.leftMargin:  ScreenTools.defaultFontPixelWidth * 4
        }

        QGCLabel {
            text:               qsTr("• Resources initialized and loaded")
            Layout.leftMargin:  ScreenTools.defaultFontPixelWidth * 4
        }

        Item {
            Layout.fillHeight: true
        }
    }
}

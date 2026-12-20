/****************************************************************************
 *
 * (c) 2009-2024 QGROUNDCONTROL PROJECT <http://www.qgroundcontrol.org>
 *
 * QGroundControl is licensed according to the terms in the file
 * COPYING.md in the root of the source code directory.
 *
 ****************************************************************************/

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts

import QGroundControl
import QGroundControl.Controls
import QGroundControl.FactControls

SettingsPage {
    id: root

    property var _pluginSettings: QGroundControl.settingsManager.pluginSettings

    // Runtime plugin unload/reload supported on desktop platforms and Android
    // Note: Plugin code changes still require rebuilding the app
    readonly property bool _isAndroid: Qt.platform.os === "android"
    readonly property bool _supportsRuntimeReload: Qt.platform.os === "osx" ||
                                                     Qt.platform.os === "linux" ||
                                                     Qt.platform.os === "windows" ||
                                                     _isAndroid

    QGCPalette { id: qgcPal }

    // Plugin text for a label which may show rich text. The tag makes the label treat the text as
    // rich, so it always decodes the escapes.
    function _boldEscaped(text) {
        return "<b>" + text.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;") + "</b>"
    }

    QGCFileDialog {
        id:             installDialog
        title:          qsTr("Select plugin package")
        selectFolder:   false
        nameFilters:    [qsTr("QGC Plugin Packages (*.qgcplugin)")]

        onAcceptedForLoad: (file) => {
            const error = QGroundControl.pluginManager.installPlugin(file)
            if (error.length > 0) {
                installErrorDialog.text = error
                installErrorDialog.open()
            }
        }
    }

    MessageDialog {
        id:         installErrorDialog
        title:      qsTr("Plugin install failed")
        buttons:    MessageDialog.Ok
    }

    PluginCatalogInstaller {
        id: catalogInstaller
    }

    // On Android QGCFileDialog lists only one folder, so "Install plugin…" uses the native picker
    PluginPackagePicker {
        id: packagePicker

        onInstallFailed: (errorString) => {
            installErrorDialog.text = errorString
            installErrorDialog.open()
        }
    }

    QGCGroupBox {
        Layout.fillWidth:   true
        heading:            qsTr("Installed")
        visible:            root.sectionFilter !== 1

        QGCLabel {
            Layout.fillWidth:   true
            // A disabled plugin stops, but its library stays loaded until QGroundControl exits
            text:               _supportsRuntimeReload ?
                                qsTr("Enable or disable plugins. Plugins load at run time: an installed plugin starts at once, and disabling a plugin stops it.") :
                                qsTr("This platform does not load plugins.")
            wrapMode:           Text.WordWrap
        }

        QGCLabel {
            id:                 crashBanner
            Layout.fillWidth:   true
            property var _crashedPlugins: QGroundControl.pluginManager.knownPlugins.filter(p => p.state === "Quarantined")
            visible:            _crashedPlugins.length > 0
            textFormat:         Text.PlainText
            text:               qsTr("QGC crashed while loading %1 last run — re-enable to retry.").arg(_crashedPlugins.map(p => p.name).join(", "))
            wrapMode:           Text.WordWrap
            color:              qgcPal.colorRed
        }

        QGCButton {
            Layout.alignment:   Qt.AlignRight
            text:               qsTr("Install plugin…")
            visible:            _supportsRuntimeReload
            enabled:            PluginCatalogManager.installingId === "" && !packagePicker.picking
            onClicked:          _isAndroid ? packagePicker.pick() : installDialog.openForLoad()
        }

        Repeater {
            model: QGroundControl.pluginManager.knownPlugins

            RowLayout {
                Layout.fillWidth:   true

                ColumnLayout {
                    Layout.fillWidth:   true
                    spacing:            0

                    QGCLabel {
                        Layout.fillWidth:   true
                        textFormat:         Text.PlainText
                        text:               modelData.name + " " + modelData.version + " — " + modelData.vendor
                        wrapMode:           Text.WordWrap
                    }

                    QGCLabel {
                        Layout.fillWidth:   true
                        textFormat:         Text.PlainText
                        text:               modelData.description
                        wrapMode:           Text.WordWrap
                        font.pointSize:     ScreenTools.smallFontPointSize
                        visible:            modelData.description.length > 0
                    }

                    QGCLabel {
                        Layout.fillWidth:   true
                        // Tier and source lead because they say what kind of plugin this
                        // is and who manages it — the two facts that decide which of the
                        // controls to the right apply to it.
                        textFormat:         Text.PlainText
                        text:               modelData.tier + " · " + modelData.sourceText + " · " + modelData.statusText
                        wrapMode:           Text.WordWrap
                        font.pointSize:     ScreenTools.smallFontPointSize
                        color: {
                            switch (modelData.state) {
                            case "Active":
                                return qgcPal.colorGreen
                            case "Incompatible":
                            case "Failed":
                            case "Quarantined":
                                return qgcPal.colorRed
                            case "NeedsApproval":
                                return qgcPal.colorOrange
                            default:
                                return qgcPal.textPrimary
                            }
                        }
                    }

                    QGCLabel {
                        Layout.fillWidth:   true
                        textFormat:         Text.PlainText
                        text:               modelData.buildText
                        wrapMode:           Text.WordWrap
                        font.pointSize:     ScreenTools.smallFontPointSize
                        color:              qgcPal.textPrimary
                        visible:            modelData.buildText.length > 0

                        // The full marker is the identity; the line above is only its
                        // readable half, so keep the string you would actually diff
                        // against a log line reachable.
                        ToolTip.text:       modelData.buildMarker
                        ToolTip.visible:    markerHover.hovered && modelData.buildMarker.length > 0

                        HoverHandler { id: markerHover }
                    }

                    PluginCatalogInstalledExtras {
                        plugin:     modelData
                        installer:  catalogInstaller
                    }
                }

                QGCButton {
                    text:       qsTr("Enable")
                    visible:    modelData.state === "NeedsApproval"
                    onClicked:  QGroundControl.pluginManager.approvePlugin(modelData.id)
                }

                PluginCatalogUpdateButton {
                    plugin:     modelData
                    installer:  catalogInstaller
                }

                FactCheckBoxSlider {
                    id:                 pluginEnabledSlider
                    fact:               _pluginSettings.pluginEnabledFact(modelData.id)
                    visible:            fact !== null && modelData.state !== "NeedsApproval"

                    Connections {
                        target: pluginEnabledSlider.fact
                        enabled: _supportsRuntimeReload  // Only hook up reload on supported platforms

                        function onValueChanged() {
                            QGroundControl.pluginManager.setPluginEnabled(modelData.id, pluginEnabledSlider.fact.value)
                        }
                    }
                }

                QGCButton {
                    text:       qsTr("Remove")
                    visible:    modelData.removable && _supportsRuntimeReload
                    enabled:    PluginCatalogManager.installingId === ""
                    onClicked:  QGroundControl.showMessageDialog(
                                    root,
                                    qsTr("Remove Plugin"),
                                    qsTr("Are you sure you want to remove '%1'? This deletes it from disk.").arg(root._boldEscaped(modelData.name)),
                                    Dialog.Ok | Dialog.Cancel,
                                    function () {
                                        const error = QGroundControl.pluginManager.removePlugin(modelData.id)
                                        if (error.length > 0) {
                                            installErrorDialog.text = error
                                            installErrorDialog.open()
                                        }
                                    })
                }
            }
        }

        QGCLabel {
            Layout.fillWidth:   true
            visible:            QGroundControl.pluginManager.knownPlugins.length === 0
            text:               qsTr("No plugins found.")
            wrapMode:           Text.WordWrap
            font.italic:        true
        }
    }

    PluginCatalogBrowse {
        visible:    root.sectionFilter !== 0
        installer:  catalogInstaller
    }
}

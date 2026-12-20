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
import QtQuick.Layouts

import QGroundControl
import QGroundControl.Controls

/// What the Installed and Browse sections of the Plugins page share: the catalog fetch error,
/// the progress and result of the running install, and the consent dialog every install and
/// update goes through. Starts the fetch when the page opens.
ColumnLayout {
    id: root

    Layout.fillWidth:   true
    spacing:            ScreenTools.defaultFontPixelHeight / 2

    // The last install's outcome, kept so the banner still says it after the entries refresh.
    property string _resultText:    ""
    property bool   _resultIsError: false

    /// Ask the user to consent to installing or updating the plugin in `entry`, a
    /// PluginCatalogManager entry, and start the install on accept.
    function requestInstall(entry) {
        consentDialogFactory.open({ entry: entry })
    }

    /// The current PluginCatalogManager entry for pluginId, or null. Read through a function so a
    /// binding that calls it re-evaluates when the entries change.
    function entryFor(pluginId) {
        const entries = PluginCatalogManager.entries
        for (let i = 0; i < entries.length; i++) {
            if (entries[i].id === pluginId) {
                return entries[i]
            }
        }
        return null
    }

    // install() offers the newest version in the catalog as it is when called, which a fetch
    // that finished while the dialog was open may have changed. Install only what the user saw;
    // otherwise ask again about what is on offer now.
    function _startInstall(shown) {
        const current = entryFor(shown.id)
        if (current === null || !current.compatible) {
            _resultText     = qsTr("%1 is no longer available from the catalog.").arg(shown.name)
            _resultIsError  = true
            return
        }
        if (current.name !== shown.name || current.author !== shown.author || current.repository !== shown.repository ||
                current.packageHash !== shown.packageHash || current.version !== shown.version || current.tier !== shown.tier || current.installed !== shown.installed ||
                current.verified !== shown.verified || current.openSource !== shown.openSource ||
                current.verifiedBy !== shown.verifiedBy || current.verifiedDate !== shown.verifiedDate) {
            requestInstall(current)
            return
        }
        _resultText = ""
        const error = PluginCatalogManager.install(current.id)
        if (error.length > 0) {
            _resultText     = qsTr("Could not start installing %1: %2").arg(current.name).arg(error)
            _resultIsError  = true
        }
    }

    function _nameFor(pluginId) {
        const entry = entryFor(pluginId)
        return entry ? entry.name : pluginId
    }

    QGCPalette { id: qgcPal }

    Component.onCompleted: PluginCatalogManager.fetch()

    Connections {
        target: PluginCatalogManager

        // A new read of the catalog, from the page opening or a URL edit, starts a clean banner.
        function onFetchStateChanged() {
            if (PluginCatalogManager.fetchState === PluginCatalogManager.Fetching) {
                root._resultText = ""
            }
        }

        function onInstallFinished(pluginId, success, errorString, staged) {
            const name = root._nameFor(pluginId)
            root._resultIsError = !success
            if (!success) {
                root._resultText = qsTr("Installing %1 failed: %2").arg(name).arg(errorString)
            } else if (staged) {
                root._resultText = Qt.platform.os === "android" ?
                                   qsTr("The update to %1 is ready. Close QGroundControl from its menu, or swipe it out of Recents, to finish the update.").arg(name) :
                                   qsTr("The update to %1 is ready. Restart QGroundControl to finish the update.").arg(name)
            } else {
                root._resultText = qsTr("%1 is installed.").arg(name)
            }
        }
    }

    QGCLabel {
        objectName:         "pluginCatalogFetchError"
        Layout.fillWidth:       true
        // Without a preferred width the unwrapped text sets the page's minimum width.
        Layout.preferredWidth:  ScreenTools.defaultFontPixelWidth * 50
        // Failed keeps the entries of the last good read, so this line sits above the old
        // cards rather than replacing them.
        visible:            PluginCatalogManager.fetchState === PluginCatalogManager.Failed
        textFormat:         Text.PlainText  // the error can quote the index
        text:               PluginCatalogManager.fetchError
        wrapMode:           Text.Wrap
        color:              qgcPal.colorRed
    }

    ColumnLayout {
        Layout.fillWidth:   true
        spacing:            ScreenTools.defaultFontPixelHeight / 4
        visible:            PluginCatalogManager.installingId !== ""

        QGCLabel {
            objectName:         "pluginCatalogInstallingLabel"
            Layout.fillWidth:       true
            Layout.preferredWidth:  ScreenTools.defaultFontPixelWidth * 50
            textFormat:         Text.PlainText
            text:               qsTr("Installing %1...").arg(root._nameFor(PluginCatalogManager.installingId))
            wrapMode:           Text.Wrap
        }

        ProgressBar {
            objectName:         "pluginCatalogInstallProgress"
            Layout.fillWidth:   true
            from:               0
            to:                 1
            value:              PluginCatalogManager.installProgress
        }
    }

    QGCLabel {
        objectName:             "pluginCatalogInstallResult"
        Layout.fillWidth:       true
        Layout.preferredWidth:  ScreenTools.defaultFontPixelWidth * 50
        visible:            text !== "" && PluginCatalogManager.installingId === ""
        textFormat:         Text.PlainText
        text:               root._resultText
        wrapMode:           Text.Wrap
        color:              root._resultIsError ? qgcPal.colorRed : qgcPal.colorGreen
    }

    QGCPopupDialogFactory {
        id:                 consentDialogFactory
        dialogComponent:    consentDialogComponent
    }

    Component {
        id: consentDialogComponent

        // Accepting is the consent to run the plugin: it is what the file dialog is for a
        // manual install, so the text names who made it and what kind of code it is. The name
        // is in the body, not the title, because the title label shows rich text.
        QGCPopupDialog {
            id:         consentDialog
            title:      consentDialog.entry.installed ? qsTr("Update plugin?") : qsTr("Install plugin?")
            buttons:    Dialog.Ok | Dialog.Cancel

            property var entry: ({})

            onAccepted: root._startInstall(consentDialog.entry)

            ColumnLayout {
                id: consentColumn

                // A plain width: the dialog's content parent is an Item, which ignores Layout.*
                width:      ScreenTools.defaultFontPixelWidth * 55
                spacing:    ScreenTools.defaultFontPixelHeight / 2

                // Native code, no public source and no maintainer review: the case that needs
                // the plainest warning.
                readonly property bool _strongestWarning:   consentDialog.entry.tier === "sdk" && !consentDialog.entry.openSource && !consentDialog.entry.verified

                QGCLabel {
                    objectName:         "pluginCatalogConsentName"
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    font.bold:          true
                    textFormat:         Text.PlainText
                    text:               consentDialog.entry.name
                }

                QGCLabel {
                    objectName:         "pluginCatalogConsentText"
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    font.bold:          consentColumn._strongestWarning
                    color:              consentColumn._strongestWarning ? qgcPal.colorRed : qgcPal.textPrimary
                    text:               consentColumn._strongestWarning ?
                                            qsTr("Warning: this plugin runs native code on your computer, with the same access as QGroundControl itself. Its source code is not public, and no maintainer has reviewed it. Install it only if you fully trust its author.") :
                                        consentDialog.entry.tier === "sdk" ?
                                            qsTr("This plugin runs native code on your computer, with the same access as QGroundControl itself. Install it only if you trust its author.") :
                                            qsTr("This plugin adds QML pages to QGroundControl. Install it only if you trust its author.")
                }

                QGCLabel {
                    objectName:         "pluginCatalogConsentSource"
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    text:               consentDialog.entry.openSource ? qsTr("Open source: its source code is public.") :
                                                                         qsTr("Closed source: its source code is not public.")
                }

                QGCLabel {
                    objectName:         "pluginCatalogConsentVerified"
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    textFormat:         Text.PlainText  // the reviewer name comes from the index
                    text:               consentDialog.entry.verified ?
                                            qsTr("Verified: %1 reviewed this version on %2.").arg(consentDialog.entry.verifiedBy).arg(consentDialog.entry.verifiedDate) :
                                            qsTr("Not verified: no maintainer has reviewed this version.")
                }

                QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    textFormat:         Text.PlainText
                    text:               qsTr("Author: %1").arg(consentDialog.entry.author)
                }

                QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    textFormat:         Text.PlainText
                    text:               qsTr("Repository: %1").arg(consentDialog.entry.repository)
                    visible:            consentDialog.entry.repository !== ""
                }

                QGCLabel {
                    Layout.fillWidth:   true
                    wrapMode:           Text.Wrap
                    text:               qsTr("Type: %1 plugin, version %2").arg(consentDialog.entry.tier).arg(consentDialog.entry.version)
                }
            }
        }
    }
}

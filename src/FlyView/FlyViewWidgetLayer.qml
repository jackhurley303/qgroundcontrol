import QtQuick
import QtQuick.Window

import QGroundControl
import QGroundControl.Controls
import QGroundControl.FlyView
import QGroundControl.FlightMap
import QGroundControl.GeoMap
import QGroundControl.Viewer3D

// This is the ui overlay layer for the widgets/tools for Fly View
Item {
    id: _root

    property rect   pipViewRect:            Qt.rect(0, height, 0, 0)
    property var    occluders:              _occluders
    property var    mapControl
    property var    viewer3DCameraController

    property var    _activeVehicle:         QGroundControl.multiVehicleManager.activeVehicle
    property var    _planMasterController:  globals.planMasterControllerFlyView
    property var    _missionController:     _planMasterController.missionController
    property var    _geoFenceController:    _planMasterController.geoFenceController
    property var    _rallyPointController:  _planMasterController.rallyPointController
    property var    _guidedController:      globals.guidedControllerFlyView
    property real   _margins:               ScreenTools.defaultFontPixelWidth / 2
    property real   _toolsMargin:           ScreenTools.defaultFontPixelWidth * 0.75
    property real   _rightPanelWidth:       ScreenTools.defaultFontPixelWidth * 30
    property bool   _layoutSpacing:         ScreenTools.defaultFontPixelWidth
    property bool   _showSingleVehicleUI:   true

    FlyViewOccluders {
        id:         _occluders
        pipView:    pipViewRect
        toolStrip:  toolStrip.visible ? Qt.rect(toolStrip.x, toolStrip.y, toolStrip.width, toolStrip.height) : Qt.rect(0, 0, 0, 0)
        mapScale:   mapScaleRow.coversMap ? Qt.rect(mapScaleRow.x, mapScaleRow.y, mapScaleRow.width, mapScaleRow.height) : Qt.rect(mapScaleRow.x, mapScaleRow.y, 0, 0)
        topRight: {
            if (topRightPanel.visible) {
                return Qt.rect(topRightPanel.x, topRightPanel.y, topRightPanel.width, topRightPanel.height)
            }
            const column = topRightColumnLayout
            return column.visible ? Qt.rect(column.x, column.y, column.width, column.childrenRect.height) : Qt.rect(_root.width, 0, 0, 0)
        }
        bottomRight: {
            const row = bottomRightRowLayout
            return row.visible ? Qt.rect(row.x, row.y, row.width, row.height) : Qt.rect(_root.width, _root.height, 0, 0)
        }
        // The loader spans the full width but only the stick pads at each end cover the map
        virtualJoystickLeft: {
            const vj = virtualJoystickMultiTouch
            return vj.visible ? Qt.rect(vj.x, vj.y, vj.height, vj.height) : Qt.rect(0, _root.height, 0, 0)
        }
        virtualJoystickRight: {
            const vj = virtualJoystickMultiTouch
            return vj.visible ? Qt.rect(vj.x + vj.width - vj.height, vj.y, vj.height, vj.height) : Qt.rect(_root.width, _root.height, 0, 0)
        }
    }

    FlyViewTopRightPanel {
        id:                     topRightPanel
        anchors.top:            parent.top
        anchors.right:          parent.right
        maximumHeight:          parent.height - (bottomRightRowLayout.height + _margins * 4)
    }

    FlyViewTopRightColumnLayout {
        id:                 topRightColumnLayout
        anchors.top:        parent.top
        anchors.right:      parent.right
        spacing:            _layoutSpacing
        visible:           !topRightPanel.visible
    }

    FlyViewBottomRightRowLayout {
        id:                 bottomRightRowLayout
        objectName:         "flyViewBottomRightRowLayout"
        anchors.bottom:     parent.bottom
        anchors.right:      parent.right
        spacing:            _layoutSpacing
    }

    FlyViewMissionCompleteDialog {
        missionController:      _missionController
        geoFenceController:     _geoFenceController
        rallyPointController:   _rallyPointController
    }

    // Prevent the map's PinchHandler from stealing touch grabs from the joystick pads (issue #13450)
    Binding {
        target:   mapControl
        property: "pinchZoomDisabledByVirtualJoysticks"
        value:    virtualJoystickMultiTouch.visible && virtualJoystickMultiTouch.item && virtualJoystickMultiTouch.item.stickActive
    }

    //-- Virtual Joystick
    Loader {
        id:                         virtualJoystickMultiTouch
        z:                          QGroundControl.zOrderTopMost + 1
        anchors.right:              parent.right
        anchors.rightMargin:        anchors.leftMargin
        height:                     Math.min(parent.height * 0.25, ScreenTools.defaultFontPixelWidth * 16)
        visible:                    _virtualJoystickEnabled && !QGroundControl.videoManager.fullScreen && !(_activeVehicle ? _activeVehicle.usingHighLatencyLink : false)
        anchors.bottom:             parent.bottom
        anchors.bottomMargin:       bottomLoaderMargin
        anchors.left:               parent.left
        anchors.leftMargin:         ( y > toolStrip.y + toolStrip.height ? toolStrip.width / 2 : toolStrip.width * 1.05 + toolStrip.x)
        source:                     "qrc:/qml/QGroundControl/FlyView/VirtualJoystick.qml"
        active:                     _virtualJoystickEnabled && !(_activeVehicle ? _activeVehicle.usingHighLatencyLink : false)

        property bool autoCenterThrottle:      QGroundControl.settingsManager.appSettings.virtualJoystickAutoCenterThrottle.rawValue
        property bool leftHandedMode:          QGroundControl.settingsManager.appSettings.virtualJoystickLeftHandedMode.rawValue
        property bool _virtualJoystickEnabled: QGroundControl.settingsManager.appSettings.virtualJoystick.rawValue
        property var  _pipViewMargin:          pipViewRect.height > 0 ? _root.height - pipViewRect.y + ScreenTools.defaultFontPixelHeight * 2 :
                                               bottomRightRowLayout.height + ScreenTools.defaultFontPixelHeight * 1.5

        property var  bottomLoaderMargin:      _pipViewMargin >= parent.height / 2 ? parent.height / 2 : _pipViewMargin

        property real rootWidth:            _root.width
        property var  itemX:                virtualJoystickMultiTouch.x   // real X on screen

        onRootWidthChanged: virtualJoystickMultiTouch.status == Loader.Ready && visible ? virtualJoystickMultiTouch.item.uiTotalWidth = rootWidth : undefined
        onItemXChanged:     virtualJoystickMultiTouch.status == Loader.Ready && visible ? virtualJoystickMultiTouch.item.uiRealX = itemX : undefined

        //Loader status logic
        onLoaded: {
            if (virtualJoystickMultiTouch.visible) {
                virtualJoystickMultiTouch.item.calibration = true
                virtualJoystickMultiTouch.item.uiTotalWidth = rootWidth
                virtualJoystickMultiTouch.item.uiRealX = itemX
            } else {
                virtualJoystickMultiTouch.item.calibration = false
            }
        }
    }

    FlyViewToolStrip {
        id:                     toolStrip
        anchors.left:           parent.left
        anchors.top:            parent.top
        z:                      QGroundControl.zOrderWidgets
        maxHeight:              pipViewRect.y - y - _toolsMargin
        visible:                !QGroundControl.videoManager.fullScreen
    }

    VehicleWarnings {
        anchors.centerIn:   parent
        z:                  QGroundControl.zOrderTopMost
    }

    Row {
        id:                 mapScaleRow
        anchors.left:       toolStrip.right
        anchors.leftMargin: _toolsMargin
        anchors.top:        parent.top
        spacing:            _toolsMargin

        // MapScale auto-hides by fading opacity, not visibility
        property bool coversMap: geoMapControls.visible || (mapScale.visible && mapScale.opacity > 0)

        // Google Earth-style camera controls, GeoMap engine only
        GeoMapControls {
            id:      geoMapControls
            geoMap:  mapControl && mapControl.geoMap ? mapControl.geoMap : null
            visible: !!geoMap && !ScreenTools.isTinyScreen && QGCViewer3DManager.displayMode !== QGCViewer3DManager.View3D && mapControl.pipState.state === mapControl.pipState.fullState
        }

        MapScale {
            id:                     mapScale
            anchors.verticalCenter: parent.verticalCenter
            mapControl:             _mapControl
            autoHide:               true
            // geoMap check: scale is ill-defined under the GeoMap engine's 3D
            // tilt; isTopDown keeps it hidden until the 3D->2D tilt animation lands
            visible:                !ScreenTools.isTinyScreen && QGroundControl.corePlugin.options.flyView.showMapScale && QGCViewer3DManager.displayMode !== QGCViewer3DManager.View3D && mapControl && mapControl.pipState.state === mapControl.pipState.fullState &&
                                    (!mapControl.geoMap || (mapControl.geoMap.camera.mode === GeoMapCamera.Mode2D && mapControl.geoMap.camera.isTopDown))
        }
    }

    // Expanded state keyed by plugin id: { "org.example.plugin": true } = floating panel visible
    property var _panelExpanded: ({})

    function _setPanelExpanded(pluginId, val) {
        var s = Object.assign({}, _panelExpanded)
        s[pluginId] = val
        _panelExpanded = s
    }

    function _popOutPanel(panelItem, panelRef) {
        var pluginId = panelItem.pluginId
        var loader   = panelRef.contentLoader
        _setPanelExpanded(pluginId, "popped")   // hides floating panel AND dock row
        // A child of the panel, so the window closes when a disabled plugin's panel is destroyed
        var win = _windowedPluginPanel.createObject(panelRef)
        win.panelTitle    = panelItem.name
        win.closeCallback = function() {
            // Return the Loader to its original ColumnLayout in the floating panel.
            // Must clear anchors.fill first so the Layout can take over sizing again.
            loader.anchors.fill = undefined
            loader.parent       = panelRef.contentArea
            _setPanelExpanded(pluginId, false)
        }
        // Move the existing Loader into the window — state is preserved.
        loader.parent       = win.contentSlot
        loader.anchors.fill = win.contentSlot
    }

    Component {
        id: _windowedPluginPanel

        Window {
            property string panelTitle
            property var    closeCallback: null
            property alias  contentSlot: _contentSlot

            title:   qsTr("%1 (Fly View)").arg(panelTitle)
            width:   ScreenTools.defaultFontPixelWidth  * 60
            height:  ScreenTools.defaultFontPixelHeight * 25
            visible: true

            QGCPalette { id: _windowPal }

            Rectangle {
                anchors.fill: parent
                color:        _windowPal.window

                Item {
                    id:              _contentSlot
                    anchors.fill:    parent
                    anchors.margins: ScreenTools.defaultFontPixelWidth
                }
            }

            onClosing: {
                if (closeCallback) closeCallback()
                destroy()
            }
        }
    }

    // Plugin button strip — below the main action tool strip
    FlyViewPluginButtonStrip {
        id:                _pluginStrip
        anchors.left:      parent.left
        anchors.top:       toolStrip.bottom
        anchors.topMargin: _toolsMargin
        expandedSet:       _panelExpanded
        onExpandPlugin:    function(idx) {
            var item = QGroundControl.pluginManager.flyViewPanelItems[idx]
            if (item) _setPanelExpanded(item.pluginId, true)
        }
    }

    // One floating panel per plugin
    Repeater {
        model: QGroundControl.pluginManager.flyViewPanelItems
        FlyViewPluginPanel {
            id:          _thisPanel
            panelItem:   modelData
            panelIndex:  index
            expanded:    _panelExpanded[modelData.pluginId] === true
            onMinimized: _setPanelExpanded(modelData.pluginId, false)
            onPoppedOut: _popOutPanel(modelData, _thisPanel)

            // Read once: the model entry can be gone by the time the panel is destroyed
            property string _pluginId

            Component.onCompleted: _pluginId = modelData.pluginId
            // Its pop-out window is destroyed with it and never runs closeCallback, so clear
            // "popped" here. Otherwise the plugin's button stays hidden until a restart.
            Component.onDestruction: {
                if (_panelExpanded[_pluginId] === "popped") {
                    _setPanelExpanded(_pluginId, false)
                }
            }
        }
    }

    Viewer3DScaleBar {
        objectName:         "viewer3DScaleBar"
        anchors.left:       toolStrip.right
        anchors.leftMargin: _toolsMargin
        anchors.top:        parent.top
        controller:         _root.viewer3DCameraController
        autoHide:           true
        visible:            !ScreenTools.isTinyScreen && QGroundControl.corePlugin.options.flyView.showMapScale && QGCViewer3DManager.displayMode === QGCViewer3DManager.View3D && !!_root.viewer3DCameraController
    }
}

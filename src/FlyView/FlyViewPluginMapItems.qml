import QtQuick

import QGroundControl

/// Fly-view map items contributed by plugins ("flyViewMap" in the manifest)
Repeater {
    id: root

    property var scene
    property var surfaceModel

    model: QGroundControl.pluginManager.flyViewMapItems

    // One Loader each, so an item which fails to load costs only itself
    delegate: Loader {
        required property var modelData

        Component.onCompleted: setSource(modelData.source, {
            scene: root.scene,
            surfaceModel: root.surfaceModel
        })
    }

    // Detach the item now: the Repeater deletes the Loader later, after the plugin object is deleted
    onItemRemoved: (index, item) => item.source = ""
}

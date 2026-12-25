/*
    Provides an image which can be given different colours programmatically with tintColor
*/
import QtQuick
import QtQuick.Controls.impl
Item {
    id: root
    property color tintColor: "black"
    property real colorization: 0
    property alias source: img.source
    // The tint's alpha over the image: colorization scales the tint's own.
    readonly property real tintAlpha: Math.max(0, Math.min(1, tintColor.a * colorization))
    implicitHeight: img.implicitHeight
    implicitWidth: img.implicitWidth
    Image {
        id: img
        anchors.fill: parent
        fillMode: Image.PreserveAspectFit
        sourceSize: Qt.size(width,height)
        // Under an opaque tint only the tinted copy shows.
        visible: root.tintAlpha < 1
    }
    // ColorImage colours the image itself, not through a shader effect, so the
    // tint also shows where Qt Quick has no GPU. It has the plain image's
    // geometry and draws in the same place.
    ColorImage {
        objectName: "tintOverlay"
        anchors.fill: parent
        fillMode: Image.PreserveAspectFit
        sourceSize: Qt.size(width,height)
        source: root.tintAlpha > 0 ? img.source : ""
        color: Qt.rgba(root.tintColor.r, root.tintColor.g, root.tintColor.b, 1)
        opacity: root.tintAlpha
        visible: root.tintAlpha > 0
    }
}

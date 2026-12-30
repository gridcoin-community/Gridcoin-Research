/*
    A text header with an underline, typically used for a 'panel' of information
*/
import QtQuick
import MMPTheme 1.0
Item {
    id: titleRow
    property alias text: title.text
    // The width on the right that the title leaves to other items.
    property real reservedRight: 0
    implicitHeight: title.implicitHeight+separator.implicitHeight+separator.anchors.topMargin

    Text {
        id: title
        color: MMPTheme.textColor
        font.weight: Font.DemiBold
        font.pointSize: 13
        // Too long a title gets smaller first, then it is cut with an ellipsis.
        fontSizeMode: Text.HorizontalFit
        minimumPointSize: 9
        elide: Text.ElideRight
        // The debug window gives the item no width: there the title keeps its own.
        width: titleRow.width > 0 ? Math.max(0, titleRow.width - titleRow.reservedRight) : implicitWidth
        anchors {
            verticalCenter: parent.verticalCenter
            left: parent.left
        }
    }
    Rectangle {
        id: separator
        height: 1
        width: parent.width
        color: MMPTheme.separatorColor
        anchors {
            horizontalCenter: parent.horizontalCenter
            top: titleRow.bottom
            topMargin: 5
        }
    }
}

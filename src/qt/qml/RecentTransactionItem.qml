/*
    Item used in overview view to show recent transactions alongside an icon
    Each state represents a different transaction type
*/
import QtQuick
import QtQml
import QtQuick.Controls
import MMPTheme 1.0

Item {
    id: main
    property string amountText
    property bool negative
    property bool confirmed
    // An unconfirmed amount is in brackets, sign and unit included.
    readonly property string signedAmount: (negative ? "" : Qt.locale().positiveSign) + amountText
    property date transactionDate
    readonly property string dateText: transactionDate.toLocaleDateString(Qt.locale(), Locale.ShortFormat)
    readonly property string dateTimeText: dateText + " " + transactionDate.toLocaleTimeString(Qt.locale(), Locale.ShortFormat)
    property alias account: addressLabel.text
    property alias icon: transactionIcon.source
    height: 42  //Chosen to have a fit of 7 transactions on the page
    width: parent ? parent.width : 0

    HoverHandler {
        id: hover
    }
    ToolTip {
        objectName: "dateToolTip"
        visible: hover.hovered
        delay: 500
        text: main.dateTimeText
    }

    Image {
        id: transactionIcon
        height: 30
        width: 30
        sourceSize: Qt.size(width, height)
        anchors {
            verticalCenter: parent.verticalCenter
            left: parent.left
        }
    }
    Column {
        id: transactionInfoColumn
        anchors {
            verticalCenter: parent.verticalCenter
            left: transactionIcon.right
            right: parent.right
            leftMargin: 10
        }
        Item {
            id: transactionInfoTopRow
            width: parent.width
            height: amountLabel.implicitHeight
            anchors {
                left: parent.left
                right: parent.right
            }
            readonly property int gap: 8
            // What the whole amount leaves for the date.
            readonly property real dateRoom: width - amountLabel.implicitWidth - gap

            TextMetrics {
                id: dateTimeMetrics
                font: dateLabel.font
                text: main.dateTimeText
            }
            TextMetrics {
                id: dateMetrics
                font: dateLabel.font
                text: main.dateText
            }

            Text {
                id: amountLabel
                objectName: "amountLabel"
                text: confirmed ? signedAmount : "[" + signedAmount + "]"
                // The date gives way first. Only an amount wider than the row gets smaller.
                fontSizeMode: Text.HorizontalFit
                minimumPointSize: 8
                color: negative ? MMPTheme.cCarminePink : MMPTheme.cDullLime
                anchors {
                    left: parent.left
                    right: parent.right
                    rightMargin: dateLabel.text === "" ? 0 : dateLabel.implicitWidth + transactionInfoTopRow.gap
                }
            }
            Text {
                id: dateLabel
                objectName: "dateLabel"
                horizontalAlignment: Text.AlignRight
                text: Math.ceil(dateTimeMetrics.advanceWidth) <= transactionInfoTopRow.dateRoom ? main.dateTimeText
                    : Math.ceil(dateMetrics.advanceWidth) <= transactionInfoTopRow.dateRoom ? main.dateText : ""
                font.weight: Font.Light
                font.pointSize: 10
                color: MMPTheme.lightTextColor
                anchors {
                    top: parent.top
                    bottom: parent.bottom
                    right: parent.right
                }
            }
        }
        Text {
            id: addressLabel
            objectName: "addressLabel"
            width: parent.width
            textFormat: Text.PlainText
            text: account
            font.pixelSize: 11
            color: MMPTheme.lightTextColor
            elide: Text.ElideRight
        }
    }

}

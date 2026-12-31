/*
    Asks for the first and the last day the transaction history shows, both
    included. It opens with the range used last.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Dialog {
    id: rangeDialog
    objectName: "dateRangePopup"
    title: qsTr("Date range")
    width: 340
    closePolicy: Popup.CloseOnEscape
    modal: true
    focus: true
    anchors.centerIn: parent
    padding: 15

    background: Rectangle {
        color: MMPTheme.headerColor
        radius: 4
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    header: Label {
        text: rangeDialog.title
        textFormat: Text.PlainText
        font.bold: true
        padding: 15
        height: 40
        color: MMPTheme.textColor
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
            radius: 4
            anchors.margins: 1
        }
    }

    function submit() {
        rangeDialog.refused = !TransactionHistory.setDateRange(fromField.text, toField.text)
        if (!rangeDialog.refused) rangeDialog.close()
    }

    // The days entered last were not accepted.
    property bool refused: false

    onAboutToShow: {
        fromField.text = TransactionHistory.rangeFrom
        toField.text = TransactionHistory.rangeTo
        rangeDialog.refused = false
    }
    onOpened: fromField.forceActiveFocus()

    contentItem: GridLayout {
        columns: 2
        rowSpacing: 10
        columnSpacing: 10

        Text {
            text: qsTr("First day")
            color: MMPTheme.textColor
        }
        TextField {
            id: fromField
            objectName: "rangeFromField"
            Layout.fillWidth: true
            color: MMPTheme.textColor
            placeholderText: qsTr("YYYY-MM-DD")
            selectByMouse: true
            onTextEdited: rangeDialog.refused = false
            onAccepted: rangeDialog.submit()
        }
        Text {
            text: qsTr("Last day")
            color: MMPTheme.textColor
        }
        TextField {
            id: toField
            objectName: "rangeToField"
            Layout.fillWidth: true
            color: MMPTheme.textColor
            placeholderText: qsTr("YYYY-MM-DD")
            selectByMouse: true
            onTextEdited: rangeDialog.refused = false
            onAccepted: rangeDialog.submit()
        }
        Text {
            objectName: "rangeProblem"
            Layout.columnSpan: 2
            Layout.fillWidth: true
            visible: rangeDialog.refused
            text: qsTr("Enter both days as YYYY-MM-DD, the last one not before the first.")
            wrapMode: Text.Wrap
            color: MMPTheme.cCarminePink
        }
    }

    // The buttons carry no button role, so the box does not close the dialog.
    footer: DialogButtonBox {
        Button {
            objectName: "rangeOk"
            text: qsTr("OK")
            onClicked: rangeDialog.submit()
        }
        Button {
            objectName: "rangeCancel"
            text: qsTr("Cancel")
            onClicked: rangeDialog.close()
        }
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
            radius: 4
            anchors.margins: 1
        }
    }
}

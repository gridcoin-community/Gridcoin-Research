/*
    The node's diagnostic tests: one row per test with its result, the overall
    result, and the button that runs them. The texts are the Widgets dialog's.
*/
import QtQuick
import QtQuick.Window
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: diagnosticsWindow
    objectName: "diagnosticsWindow"
    title: qsTranslate("DiagnosticsDialog", "Diagnostics")
    width: 640
    height: 560
    minimumWidth: 400
    minimumHeight: 470
    flags: Qt.Dialog
    color: MMPTheme.backgroundColor

    // By test id, in the order of interfaces::DiagnosticTest.
    readonly property var testLabels: [
        qsTranslate("DiagnosticsDialog", "Check total connections"),
        qsTranslate("DiagnosticsDialog", "Check outbound connections"),
        qsTranslate("DiagnosticsDialog", "Verify wallet is synced"),
        qsTranslate("DiagnosticsDialog", "Check client version"),
        qsTranslate("DiagnosticsDialog", "Verify BOINC path"),
        qsTranslate("DiagnosticsDialog", "Verify CPID has RAC"),
        qsTranslate("DiagnosticsDialog", "Verify CPID has active beacon"),
        qsTranslate("DiagnosticsDialog", "Verify CPID is valid"),
        qsTranslate("DiagnosticsDialog", "Verify clock"),
        qsTranslate("DiagnosticsDialog", "Verify outbound port works"),
        qsTranslate("DiagnosticsDialog", "Check difficulty"),
        // The space at the end is part of the translated text.
        qsTranslate("DiagnosticsDialog", "Check estimated time to stake ")
    ]

    function statusColor(status) {
        switch (status) {
        case Diagnostics.Passed:
            return MMPTheme.cDullLime
        case Diagnostics.Warning:
            return MMPTheme.themeSelect("#b36b00", "#f5a623")
        case Diagnostics.Failed:
            return MMPTheme.cCarminePink
        }
        return MMPTheme.lightTextColor
    }

    // A result's explanation, from the node: never read as markup.
    component PlainToolTip: ToolTip {
        id: plainToolTip
        width: Math.min(implicitWidth, 350)
        contentItem: Text {
            text: plainToolTip.text
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.textColor
        }
        background: Rectangle {
            color: MMPTheme.headerColor
            border.color: MMPTheme.borderColor
        }
    }

    Shortcut {
        sequences: [StandardKey.Close]
        onActivated: diagnosticsWindow.close()
    }
    Rectangle {
        color: MMPTheme.bodyColor
        radius: 4
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
            bottom: testButton.top
            margins: 10
        }
        ListView {
            id: diagnosticsList
            objectName: "diagnosticsList"
            clip: true
            anchors {
                top: parent.top
                left: parent.left
                right: parent.right
                bottom: overallRow.top
                margins: 10
            }
            ScrollIndicator.vertical: ScrollIndicator {}
            // The arrow keys scroll the list, by its current row.
            activeFocusOnTab: true
            model: Diagnostics.rows
            // As high as its texts, which wrap: a result can be a sentence or two.
            delegate: Item {
                id: testRow
                width: diagnosticsList.width
                height: Math.max(28, testLabel.implicitHeight + 8, resultLabel.implicitHeight + 8)
                Accessible.role: Accessible.ListItem
                Accessible.name: testLabel.text + " " + resultLabel.text
                Accessible.description: model.tipText
                Rectangle {
                    anchors.fill: parent
                    visible: testRow.ListView.isCurrentItem && diagnosticsList.activeFocus
                    color: MMPTheme.translucent(MMPTheme.highlightColor, 0.3)
                    radius: 4
                }
                Text {
                    id: testLabel
                    text: diagnosticsWindow.testLabels[model.testId]
                    color: MMPTheme.textColor
                    width: parent.width * 0.55
                    wrapMode: Text.Wrap
                    anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    id: resultLabel
                    text: model.resultText
                    textFormat: Text.PlainText
                    color: diagnosticsWindow.statusColor(model.status)
                    width: parent.width * 0.45 - 10
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignRight
                    anchors {
                        right: parent.right
                        verticalCenter: parent.verticalCenter
                    }
                }
                HoverHandler { id: rowHover }
                PlainToolTip {
                    visible: rowHover.hovered && model.tipText !== ""
                    text: model.tipText
                }
            }
        }
        Item {
            id: overallRow
            height: 30
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
                margins: 10
            }
            Text {
                text: qsTranslate("DiagnosticsDialog", "Overall Result")
                color: MMPTheme.textColor
                font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                objectName: "diagnosticsOverall"
                text: Diagnostics.overallText
                textFormat: Text.PlainText
                color: diagnosticsWindow.statusColor(Diagnostics.overallStatus)
                font.weight: Font.DemiBold
                anchors {
                    right: parent.right
                    verticalCenter: parent.verticalCenter
                }
            }
            HoverHandler { id: overallHover }
            PlainToolTip {
                visible: overallHover.hovered && Diagnostics.overallTip !== ""
                text: Diagnostics.overallTip
            }
        }
    }
    Button {
        id: testButton
        objectName: "diagnosticsTestButton"
        text: qsTranslate("DiagnosticsDialog", "Test")
        enabled: !Diagnostics.running
        onClicked: Diagnostics.run()
        anchors {
            right: closeButton.left
            bottom: parent.bottom
            margins: 10
        }
    }
    Button {
        id: closeButton
        objectName: "diagnosticsCloseButton"
        text: qsTranslate("DiagnosticsDialog", "Close")
        onClicked: diagnosticsWindow.close()
        anchors {
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
    }
}

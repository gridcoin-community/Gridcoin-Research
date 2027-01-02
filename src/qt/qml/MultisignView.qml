/*
    The Multisign page: one partially signed transaction (PSGT) as base64 text,
    and what can be done with it. The texts and the actions are PsgtWorkbench's,
    so both go on when the page is left. The labels, but for "Back", are those
    of the Widgets dialog MultisignPSGTDialog, so the existing translations
    apply.

    A PSGT can come from somebody else: every text that can hold a part of one
    is shown as plain text.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: multisignView
    objectName: "multisignView"
    color: MMPTheme.backgroundColor

    // The user is done with the page; the main window shows the view before it.
    signal backRequested()

    // Strips a "(&X)" mnemonic group, then each "&" marker ("&&" shows one
    // "&"), as WalletPromptDialog.qml shows the Widgets labels.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    component BoxLabel: Text {
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: MMPTheme.textColor
        Layout.fillWidth: true
    }

    component ActionButton: Button {
        property string hint: ""

        ToolTip.visible: hovered && hint !== ""
        ToolTip.delay: 500
        ToolTip.text: hint
    }

    // A text box with a scroll bar. `edited` says that the box now holds
    // another text, typed or set. The font is a fixed-width one.
    component TextBox: ScrollView {
        id: box
        property alias areaName: area.objectName
        property alias placeholderText: area.placeholderText
        property alias readOnly: area.readOnly
        property alias wrapMode: area.wrapMode
        property string text: ""

        signal edited(string newText)

        clip: true
        // A box that shows its whole text leaves the wheel to the page.
        wheelEnabled: contentHeight > height
        Layout.fillWidth: true

        TextArea {
            id: area
            text: box.text
            textFormat: TextEdit.PlainText
            wrapMode: TextEdit.WrapAnywhere
            selectByMouse: true
            font.family: Fonts.fixedFamily
            onTextChanged: box.edited(area.text)
        }
    }

    Rectangle {
        id: header
        color: MMPTheme.headerColor
        height: 70
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
        }

        Rectangle {
            height: 1
            color: MMPTheme.themeSelect("transparent", MMPTheme.cBlack)
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 22
            anchors.rightMargin: 20
            spacing: 10

            Text {
                text: qsTranslate("MultisignPSGTDialog", "Multisign (PSGT)")
                font.weight: Font.DemiBold
                font.pixelSize: 22
                color: MMPTheme.textColor
                Layout.alignment: Qt.AlignVCenter | Qt.AlignLeft
            }

            Item {
                Layout.fillWidth: true
            }

            Button {
                objectName: "backButton"
                text: qsTr("Back")
                onClicked: multisignView.backRequested()
            }
        }
    }

    // Scrolls when the window is too low for the page.
    Flickable {
        id: flick
        objectName: "multisignFlickable"
        anchors {
            top: header.bottom
            bottom: parent.bottom
            left: parent.left
            right: parent.right
        }
        clip: true
        contentWidth: width
        contentHeight: column.height + 20
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {}

        // An outcome is told on the status line, under the row of actions: the
        // page scrolls up to that row when it is above what the window shows.
        Connections {
            target: PsgtWorkbench
            function onStatusChanged() {
                if (PsgtWorkbench.statusText !== "") flick.contentY = Math.min(flick.contentY, column.y + actions.y)
            }
        }

        // Not in a layout with the header: inside another layout a wrapped text
        // can keep the height of one line when the page opens with texts in its
        // boxes.
        ColumnLayout {
            id: column
            objectName: "multisignColumn"
            x: 10
            y: 10
            width: flick.width - 20
            height: Math.max(flick.height - 20, implicitHeight)
            spacing: 6

            BoxLabel {
                text: qsTranslate("MultisignPSGTDialog", "Load a Partially Signed Gridcoin Transaction (PSGT), inspect it, sign your inputs with this wallet, combine signatures from co-signers, and finalize it to a broadcast-ready raw transaction. Paste the base64 PSGT below.")
            }

            BoxLabel {
                text: qsTranslate("MultisignPSGTDialog", "PSGT (base64):")
            }
            TextBox {
                areaName: "psgtInput"
                Layout.preferredHeight: 70
                placeholderText: qsTranslate("MultisignPSGTDialog", "Paste a base64 PSGT (e.g. from createpsgt)")
                readOnly: PsgtWorkbench.busy
                text: PsgtWorkbench.input
                onEdited: (newText) => { PsgtWorkbench.input = newText }
            }

            Flow {
                id: actions
                Layout.fillWidth: true
                spacing: 6

                ActionButton {
                    objectName: "inspectButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "&Inspect"))
                    hint: qsTranslate("MultisignPSGTDialog", "Decode the PSGT and show its inputs, outputs and signing status")
                    enabled: !PsgtWorkbench.busy
                    onClicked: PsgtWorkbench.inspect()
                }
                ActionButton {
                    objectName: "signButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "&Sign with wallet"))
                    hint: qsTranslate("MultisignPSGTDialog", "Sign every input this wallet has keys for, then update the working PSGT")
                    enabled: !PsgtWorkbench.busy
                    onClicked: PsgtWorkbench.sign()
                }
                ActionButton {
                    objectName: "submitButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "Submit to &pool"))
                    hint: qsTranslate("MultisignPSGTDialog", "Relay this PSGT to co-signers through the network PSGT pool (requires v15 and at least one of your signatures)")
                    enabled: !PsgtWorkbench.busy
                    onClicked: PsgtWorkbench.submitToPool()
                }
                ActionButton {
                    objectName: "finalizeButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "&Finalize \u2192 hex"))
                    hint: qsTranslate("MultisignPSGTDialog", "If fully signed, extract the completed raw transaction (hex) for broadcast")
                    enabled: !PsgtWorkbench.busy
                    onClicked: PsgtWorkbench.finalize()
                }
                ActionButton {
                    objectName: "clearButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "Clear &All"))
                    hint: qsTranslate("MultisignPSGTDialog", "Clear all fields")
                    enabled: !PsgtWorkbench.busy
                    onClicked: PsgtWorkbench.clear()
                }
            }

            Text {
                objectName: "statusLine"
                visible: text !== ""
                text: PsgtWorkbench.statusText
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: PsgtWorkbench.statusIsError ? MMPTheme.cCarminePink : MMPTheme.textColor
                Layout.fillWidth: true
            }

            BoxLabel {
                text: qsTranslate("MultisignPSGTDialog", "Decoded:")
            }
            TextBox {
                areaName: "psgtReport"
                Layout.fillHeight: true
                Layout.minimumHeight: 60
                Layout.preferredHeight: 60
                placeholderText: qsTranslate("MultisignPSGTDialog", "Click \"Inspect\" to decode the PSGT")
                readOnly: true
                wrapMode: TextEdit.Wrap
                text: PsgtWorkbench.report
            }

            BoxLabel {
                text: qsTranslate("MultisignPSGTDialog", "Out-of-band: co-signers' PSGTs to combine (one base64 PSGT per line):")
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6

                TextBox {
                    areaName: "psgtCosigners"
                    Layout.preferredHeight: 60
                    placeholderText: qsTranslate("MultisignPSGTDialog", "One base64 PSGT per line")
                    readOnly: PsgtWorkbench.busy
                    text: PsgtWorkbench.cosigners
                    onEdited: (newText) => { PsgtWorkbench.cosigners = newText }
                }
                ActionButton {
                    objectName: "combineButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "&Combine"))
                    hint: qsTranslate("MultisignPSGTDialog", "Merge the co-signers' PSGTs into the working PSGT (out-of-band)")
                    enabled: !PsgtWorkbench.busy
                    onClicked: PsgtWorkbench.combine()
                }
            }

            BoxLabel {
                text: qsTranslate("MultisignPSGTDialog", "Result (signed PSGT base64, or finalized transaction hex):")
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6

                TextBox {
                    areaName: "psgtResult"
                    Layout.preferredHeight: 60
                    readOnly: true
                    text: PsgtWorkbench.result
                }
                ActionButton {
                    objectName: "copyButton"
                    text: multisignView.mnemonicFree(qsTranslate("MultisignPSGTDialog", "Cop&y"))
                    hint: qsTranslate("MultisignPSGTDialog", "Copy the result to the clipboard")
                    enabled: PsgtWorkbench.result !== ""
                    onClicked: PsgtWorkbench.copyResult()
                }
            }
        }
    }
}

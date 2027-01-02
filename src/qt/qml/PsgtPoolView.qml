/*
    The PSGT pool page: the multisig transactions that wait for signatures, and
    what can be done with the selected one. The rows, the selection and the
    actions are PsgtPool's; the main window shows what they have to tell, and
    the PSGT that Details opens. The labels, but for "Back", are those of the
    Widgets page PSGTPoolPage, so the existing translations apply.

    The entries come from the network: every text of one is plain text.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: poolView
    objectName: "psgtPoolView"
    color: MMPTheme.backgroundColor

    // The user is done with the page; the main window shows the view before it.
    signal backRequested()

    // Strips a "(&X)" mnemonic group, then each "&" marker ("&&" shows one
    // "&"), as WalletPromptDialog.qml shows the Widgets labels.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    component ActionButton: Button {
        property string hint: ""

        ToolTip.visible: hovered && hint !== ""
        ToolTip.delay: 500
        ToolTip.text: hint
    }

    component Cell: Text {
        textFormat: Text.PlainText
        color: MMPTheme.textColor
        elide: Text.ElideRight
        leftPadding: 8
        rightPadding: 4
        height: parent ? parent.height : 0
        verticalAlignment: Text.AlignVCenter

        // The whole of a text that is cut off, as plain text too.
        HoverHandler {
            id: cellHover
            enabled: parent.truncated
        }
        ToolTip {
            id: cellTip
            visible: cellHover.hovered && parent.truncated
            delay: 500
            contentItem: Text {
                text: cellTip.parent ? cellTip.parent.text : ""
                textFormat: Text.PlainText
                color: MMPTheme.textColor
            }
            background: Rectangle {
                color: MMPTheme.headerColor
                border {
                    color: MMPTheme.borderColor
                    width: 1
                }
            }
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
                text: qsTranslate("PSGTPoolPage", "PSGT Pool")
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
                onClicked: poolView.backRequested()
            }
        }
    }

    // Anchored, and not in a layout with the header, as MultisignView.qml says.
    ColumnLayout {
        anchors {
            top: header.bottom
            bottom: parent.bottom
            left: parent.left
            right: parent.right
            margins: 10
        }
        spacing: 6

        Text {
            text: qsTranslate("PSGTPoolPage", "Multisig transactions awaiting signatures.")
            color: MMPTheme.textColor
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }
        Text {
            objectName: "poolBanner"
            visible: text !== ""
            text: PsgtPool.bannerText
            color: MMPTheme.textColor
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }

        Rectangle {
            id: table
            color: MMPTheme.bodyColor
            radius: 4
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: 80
            border {
                width: poolList.activeFocus ? 1 : 0
                color: MMPTheme.textColor
            }

            // The two addresses share what the other columns leave.
            readonly property int statusWidth: Math.max(155, Math.round(width * 0.2))
            readonly property int amountWidth: Math.max(110, Math.round(width * 0.16))
            readonly property int signaturesWidth: Math.max(85, Math.round(width * 0.1))
            readonly property int ageWidth: Math.max(85, Math.round(width * 0.1))
            readonly property int destinationWidth: Math.round((width - 2 - statusWidth - amountWidth - signaturesWidth - ageWidth) / 2)
            readonly property int addressWidth: width - 2 - statusWidth - destinationWidth - amountWidth - signaturesWidth - ageWidth

            Row {
                id: headers
                x: 1
                height: 25

                Repeater {
                    model: [
                        { text: qsTranslate("PSGTPoolTableModel", "Status"), width: table.statusWidth },
                        { text: qsTranslate("PSGTPoolTableModel", "Destination"), width: table.destinationWidth },
                        { text: qsTranslate("PSGTPoolTableModel", "Amount"), width: table.amountWidth },
                        { text: qsTranslate("PSGTPoolTableModel", "Signatures"), width: table.signaturesWidth },
                        { text: qsTranslate("PSGTPoolTableModel", "Age"), width: table.ageWidth },
                        { text: qsTranslate("PSGTPoolTableModel", "Multisig address"), width: table.addressWidth }
                    ]
                    delegate: Cell {
                        required property var modelData
                        width: modelData.width
                        text: modelData.text
                        color: MMPTheme.lightTextColor
                    }
                }
            }

            ListView {
                id: poolList
                objectName: "poolList"
                clip: true
                activeFocusOnTab: true
                // The selected row is PsgtPool's: the list moves its own on
                // a reset.
                currentIndex: -1
                anchors {
                    top: headers.bottom
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    margins: 1
                }
                model: PsgtPool

                function selectRow(row) {
                    if (count === 0) return
                    PsgtPool.select(Math.max(0, Math.min(count - 1, row)))
                    positionViewAtIndex(PsgtPool.selectedRow, ListView.Contain)
                }
                Keys.onUpPressed: selectRow(PsgtPool.selectedRow - 1)
                Keys.onDownPressed: selectRow(PsgtPool.selectedRow + 1)

                // Each read of the pool replaces every row, and the list
                // then starts at the top again. It is put back where it was
                // once it has the new rows, which is after onModelReset.
                property real scrolledTo: 0
                function restoreScroll() {
                    forceLayout()
                    contentY = Math.max(0, Math.min(scrolledTo, contentHeight - height))
                }
                function showSelected() {
                    if (PsgtPool.selectedRow >= 0) positionViewAtIndex(PsgtPool.selectedRow, ListView.Contain)
                }
                Component.onCompleted: Qt.callLater(showSelected)
                Connections {
                    target: PsgtPool
                    function onModelAboutToBeReset() { poolList.scrolledTo = poolList.contentY }
                    function onModelReset() { Qt.callLater(poolList.restoreScroll) }
                }

                ScrollIndicator.vertical: ScrollIndicator {}

                delegate: Rectangle {
                    id: poolRow
                    objectName: "poolRow"
                    required property var model
                    required property int index
                    readonly property bool selected: index === PsgtPool.selectedRow

                    width: ListView.view.width
                    height: 25
                    // Sign and Remove act on the selected row, so it is marked
                    // without the focus too. The table's border shows that.
                    color: selected ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                    border {
                        width: selected ? 1 : 0
                        color: MMPTheme.textColor
                    }
                    // An entry that has left the pool.
                    opacity: model.pooled ? 1 : 0.6
                    Accessible.role: Accessible.ListItem
                    Accessible.name: model.accessibleText
                    Accessible.selectable: true
                    Accessible.selected: selected
                    Accessible.onPressAction: PsgtPool.select(index)

                    Row {
                        anchors.fill: parent

                        Cell {
                            objectName: "statusCell"
                            width: table.statusWidth
                            text: poolRow.model.statusText
                        }
                        Cell {
                            objectName: "destinationCell"
                            width: table.destinationWidth
                            text: poolRow.model.destination
                            elide: Text.ElideMiddle
                        }
                        Cell {
                            width: table.amountWidth
                            text: poolRow.model.amountText
                        }
                        Cell {
                            width: table.signaturesWidth
                            text: poolRow.model.signaturesText
                        }
                        Cell {
                            width: table.ageWidth
                            text: poolRow.model.ageText
                        }
                        Cell {
                            width: table.addressWidth
                            text: poolRow.model.address
                            elide: Text.ElideMiddle
                        }
                    }
                    MouseArea {
                        anchors.fill: parent
                        onPressed: {
                            poolList.forceActiveFocus()
                            PsgtPool.select(poolRow.index)
                        }
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 6

            ActionButton {
                objectName: "poolSignButton"
                text: poolView.mnemonicFree(qsTranslate("PSGTPoolPage", "&Sign"))
                hint: qsTranslate("PSGTPoolPage", "Sign the selected PSGT with this wallet and, if it completes the multisig, broadcast the transaction")
                enabled: PsgtPool.canSign
                onClicked: PsgtPool.sign()
            }
            ActionButton {
                objectName: "poolRemoveButton"
                text: poolView.mnemonicFree(qsTranslate("PSGTPoolPage", "&Remove"))
                hint: qsTranslate("PSGTPoolPage", "Remove the selected PSGT from this node's pool (local only; other nodes keep their copies)")
                enabled: PsgtPool.canRemove
                onClicked: PsgtPool.remove()
            }
            ActionButton {
                objectName: "poolDetailsButton"
                text: poolView.mnemonicFree(qsTranslate("PSGTPoolPage", "&Details..."))
                hint: qsTranslate("PSGTPoolPage", "Open the selected PSGT in the Multisign dialog")
                enabled: PsgtPool.canShowDetails
                onClicked: PsgtPool.details()
            }
            Item {
                Layout.fillWidth: true
            }
            ActionButton {
                objectName: "poolRefreshButton"
                text: poolView.mnemonicFree(qsTranslate("PSGTPoolPage", "Re&fresh"))
                onClicked: PsgtPool.refresh()
            }
        }
    }
}

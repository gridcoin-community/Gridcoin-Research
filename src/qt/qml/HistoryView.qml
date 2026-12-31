/*
    View in the wallet showing transaction history
*/
import QtQuick
import QtQuick.Controls
import QtQml.Models
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: main
    objectName: "historyView"
    color: MMPTheme.backgroundColor

    // The filters, the sort and the current row live in TransactionHistory:
    // this page is made again on each visit and shows what they are.
    Component.onCompleted: {
        tableHeaderRect.restoreSort(TransactionHistory.sortIndex, TransactionHistory.sortAscending)
        Qt.callLater(transactionListView.showCurrentRow)
    }
    Connections {
        target: TransactionHistory
        function onSortChanged() {
            tableHeaderRect.restoreSort(TransactionHistory.sortIndex, TransactionHistory.sortAscending)
        }
        function onModelReset() {
            Qt.callLater(transactionListView.reportVisibleRows)
        }
        function onShowRow(row) {
            transactionListView.showTransaction(row)
        }
    }

    function askExportFile() {
        exportDialog.open()
    }

    // As TransactionView: a saved address is edited, any other one can be saved
    // as somebody else's.
    function editLabel() {
        const address = TransactionHistory.currentAddress
        if (address === "") return
        const entry = AddressBook.entry(address)
        if (entry.found) {
            editAddressDialog.dialogMode = entry.receiving ? "EditReceivingAddress" : "EditSendingAddress"
        } else {
            editAddressDialog.dialogMode = "NewSendingAddress"
        }
        editAddressDialog.address = address
        editAddressDialog.label = entry.label
        editAddressDialog.open()
    }

    // Each answer opens a window of its own, which the main window owns: it stays
    // when the user goes to another page.
    Connections {
        target: TransactionHistory
        function onDetailsReady(html) {
            if (Shell.quitRequested || !window.visible) return
            window.openWindow("TransactionDetailsWindow.qml", { html: html })
        }
    }
    HistoryMenu {
        id: historyMenu
        onEditLabel: main.editLabel()
    }
    EditAddressDialog {
        id: editAddressDialog
        objectName: "historyEditAddress"
    }
    DateRangePopup {
        id: dateRangePopup
    }
    ExportDialog {
        id: exportDialog
    }

    Rectangle {
        id: header
        color: MMPTheme.headerColor
        height: 70
        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
        }
        Rectangle {
            id: bottomBorder
            height: 1
            color: MMPTheme.themeSelect("transparent", MMPTheme.cBlack)
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
        }

        Text {
            id: titleText
            text: qsTr("Transaction History")
            font.weight: Font.DemiBold
            font.pixelSize: 22
            color: MMPTheme.textColor
            anchors {
                verticalCenter: parent.verticalCenter
                left: parent.left
                leftMargin: 22
            }
        }
        SearchBox {
            id: searchBox
            objectName: "searchBox"
            placeholderText: qsTranslate("TransactionView", "Search by address or label")
            text: TransactionHistory.searchText
            // SearchBox has no signal for the user's edits alone; the adapter
            // ignores a text it already has.
            onTextChanged: TransactionHistory.searchText = text
            anchors {
                verticalCenter: parent.verticalCenter
                right: exportButton.left
                rightMargin: 10
            }
        }
        Button {
            id: exportButton
            objectName: "exportButton"
            text: qsTr("Export...")
            enabled: !TransactionHistory.exporting
            onClicked: main.askExportFile()
            anchors {
                verticalCenter: parent.verticalCenter
                right: parent.right
                rightMargin: 20
            }
        }
    }
    Rectangle {
        id: filterRect
        color: MMPTheme.secondaryBodyColor
        height: 40
        width: parent.width
        anchors.top: header.bottom
        MouseArea {
            id: dateSelectionBox
            objectName: "dateSelectionBox"
            // The text and the two icons with their margins: a range has two
            // dates in the locale's form.
            width: Math.max(170, Math.ceil(dateBoxDisplayText.implicitWidth) + 52)
            height: 24
            onPressed: forceActiveFocus(Qt.MouseFocusReason)
            onClicked: dateMenu.open()
            anchors {
                left: parent.left
                verticalCenter: parent.verticalCenter
                leftMargin: 20
            }
            Rectangle {
                //id: dateBackground
                border.width: 1
                radius: 4
                color: MMPTheme.themeSelect(MMPTheme.cWhite, MMPTheme.cOxfordOffBlue)
                border.color: MMPTheme.themeSelect(MMPTheme.translucent(MMPTheme.cOxfordBlue, dateSelectionBox.activeFocus ? 0.7 : 0.3),
                                                   dateSelectionBox.activeFocus ? MMPTheme.translucent(MMPTheme.cWhite, 0.7) : MMPTheme.cOxfordBlue)
                anchors.fill: parent
                Image {
                    id: calendarIcon
                    source: MMPTheme.themeSelect("qrc:/icons/generic/ic_date_light.svg","qrc:/icons/generic/ic_date_dark.svg")
                    sourceSize: Qt.size(10, 10)
                    opacity: dateSelectionBox.activeFocus ? 1 : 0.7
                    anchors {
                        verticalCenter: parent.verticalCenter
                        left: parent.left
                        leftMargin: 10
                    }
                }
                Image {
                    id: dateBoxDownChevron
                    source: MMPTheme.themeSelect("qrc:/icons/generic/ic_chevron_down_light.svg", "qrc:/icons/generic/ic_chevron_down_dark.svg")
                    opacity: dateSelectionBox.activeFocus ? 1 : 0.7
                    sourceSize: Qt.size(15, 15)
                    anchors {
                        verticalCenter: parent.verticalCenter
                        right: parent.right
                        rightMargin: 5
                    }
                }
                Text {
                    id: dateBoxDisplayText
                    objectName: "dateBoxText"
                    text: TransactionHistory.dateIndex === TransactionHistory.customDateIndex
                          ? TransactionHistory.rangeText : TransactionHistory.dateChoices[TransactionHistory.dateIndex]
                    verticalAlignment: Text.AlignVCenter
                    color: MMPTheme.textColor
                    opacity: dateSelectionBox.activeFocus ? 1 : 0.7
                    elide: Text.ElideRight
                    anchors {
                        left: calendarIcon.right
                        right: dateBoxDownChevron.left
                        top: parent.top
                        bottom: parent.bottom
                        leftMargin: 6
                        rightMargin: 5
                    }
                }
            }
            Menu {
                id: dateMenu
                objectName: "dateMenu"
                y: dateSelectionBox.height + 1

                palette.text: MMPTheme.textColor
                palette.windowText: MMPTheme.textColor
                palette.buttonText: MMPTheme.textColor
                palette.brightText: MMPTheme.textColor
                palette.highlightedText: MMPTheme.textColor
                palette.highlight: MMPTheme.ternaryBodyColor

                background: Rectangle {
                    implicitWidth: 170
                    color: MMPTheme.headerColor
                    border {
                        color: MMPTheme.borderColor
                        width: 1
                    }
                }

                Instantiator {
                    model: TransactionHistory.dateChoices
                    delegate: MenuItem {
                        objectName: "dateChoice" + index
                        text: modelData
                        onTriggered: {
                            if (index === TransactionHistory.customDateIndex) {
                                dateRangePopup.open()
                            } else {
                                TransactionHistory.dateIndex = index
                            }
                        }
                    }
                    onObjectAdded: (index, object) => dateMenu.insertItem(index, object)
                    onObjectRemoved: (index, object) => dateMenu.removeItem(object)
                }
            }
        }
        ComboBox {
            id: typeComboBox
            objectName: "typeComboBox"
            width: 170
            height: 24
            currentIndex: TransactionHistory.typeIndex
            onActivated: (index) => TransactionHistory.typeIndex = index
            focus: false
            anchors {
                left: dateSelectionBox.right
                verticalCenter: parent.verticalCenter
                leftMargin: 10
            }
            model: TransactionHistory.typeChoices
        }
        TextField {
            id: minAmountField
            objectName: "minAmountField"
            width: 140
            placeholderText: qsTr("Min. Amount")
            text: TransactionHistory.minAmountText
            onTextEdited: TransactionHistory.minAmountText = text
            // A point, never a decimal comma or an exponent, whatever the
            // system's locale is. Eight decimals are what the largest unit
            // has; setMinAmountText() rounds up what the display unit cannot
            // hold.
            validator: RegularExpressionValidator { regularExpression: /[0-9]*\.?[0-9]{0,8}/ }
            anchors {
                right: parent.right
                verticalCenter: parent.verticalCenter
                rightMargin: 10
            }
        }
    }

    Rectangle {
        id: historyPanel
        color: MMPTheme.bodyColor
        radius: 4
        anchors {
            top: filterRect.bottom
            left: parent.left
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
        Rectangle {
            id: transactionBackgroundRect
            property int statusColumnWidth: 25
            property int dateColumnWidth: Math.max(140, width*0.2)
            property int typeColumnWidth: Math.max(100, width*0.2)
            property int addressColumnWidth: width-statusColumnWidth-dateColumnWidth-typeColumnWidth-amountColumnWidth
            property int amountColumnWidth: Math.max(140, width*0.2)
            color: MMPTheme.themeSelect(MMPTheme.cWhite, "#17222c")
            border.color: MMPTheme.themeSelect("#c3c7ce", "#3b475d")
            radius: 4
            anchors {
                fill: parent
                margins: 10
            }
            TableHeader {
                id: tableHeaderRect
                objectName: "historyHeader"
                height: 25
                radius: parent.radius
                // In the order of TransactionHistory's sort columns.
                model: [
                    { text: "", width: transactionBackgroundRect.statusColumnWidth },
                    { text: qsTr("Date"), width: transactionBackgroundRect.dateColumnWidth },
                    { text: qsTr("Type"), width: transactionBackgroundRect.typeColumnWidth },
                    { text: qsTr("Address"), width: transactionBackgroundRect.addressColumnWidth },
                    { text: qsTr("Amount"), width: transactionBackgroundRect.amountColumnWidth }
                ]
                onColumnSortOrderChanged: (columnIndex, ascending) => TransactionHistory.setSort(columnIndex, ascending)
            }
            ListView {
                id: transactionListView
                objectName: "historyList"
                clip: true
                // The current row is TransactionHistory's: the list moves its
                // own on inserts and resets.
                currentIndex: -1

                readonly property int rowHeight: 25

                // The rows near the reported ones are read from the wallet if
                // they are not loaded.
                function reportVisibleRows() {
                    if (count === 0 || height <= 0) {
                        return
                    }
                    var top = contentY - originY
                    var first = Math.max(0, Math.min(count - 1, Math.floor(top / rowHeight)))
                    var last = Math.max(first, Math.min(count - 1, Math.floor((top + height - 1) / rowHeight)))
                    TransactionHistory.reportVisibleRows(first, last)
                }
                function showTransaction(row) {
                    positionViewAtIndex(row, ListView.Contain)
                    reportVisibleRows()
                }
                function showCurrentRow() {
                    if (TransactionHistory.currentRow >= 0) {
                        showTransaction(TransactionHistory.currentRow)
                    } else {
                        reportVisibleRows()
                    }
                }
                onContentYChanged: reportVisibleRows()
                onHeightChanged: reportVisibleRows()
                onCountChanged: reportVisibleRows()

                ScrollIndicator.vertical: ScrollIndicator {
                    parent: transactionListView.parent
                    anchors {
                        top: transactionListView.top
                        bottom: transactionListView.bottom
                        right: transactionListView.right
                        rightMargin: 1
                    }
                }
                anchors {
                    top: tableHeaderRect.bottom
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    leftMargin: 1
                    rightMargin: 1
                }
                model: TransactionHistory
                delegate: MouseArea {
                    id: transactionRow
                    readonly property bool selected: TransactionHistory.currentRow === index
                    width: parent ? parent.width : 0
                    height: transactionListView.rowHeight
                    hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onClicked: (mouse) => {
                        TransactionHistory.currentRow = index
                        if (mouse.button === Qt.RightButton) {
                            const at = transactionRow.mapToItem(main, mouse.x, mouse.y)
                            historyMenu.popup(at.x, at.y)
                        }
                    }
                    onDoubleClicked: (mouse) => {
                        if (mouse.button !== Qt.LeftButton) return
                        TransactionHistory.currentRow = index
                        TransactionHistory.requestDetails()
                    }
                    Accessible.role: Accessible.ListItem
                    Accessible.name: model.accessibleText
                    ToolTip {
                        id: rowToolTip
                        objectName: "rowToolTip"
                        delay: 500
                        visible: transactionRow.containsMouse && model.loaded
                        text: model.toolTipText
                        contentItem: Text {
                            text: rowToolTip.text
                            textFormat: Text.PlainText
                            color: MMPTheme.textColor
                        }
                        background: Rectangle {
                            color: MMPTheme.bodyColor
                            radius: 4
                            border.color: MMPTheme.borderColor
                            border.width: 1
                        }
                    }
                    Rectangle {
                        anchors.fill: parent
                        color: transactionRow.selected ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                        Item {
                            id: statusItem
                            height: parent.height
                            width: transactionBackgroundRect.statusColumnWidth
                            Image {
                                objectName: "statusIcon"
                                sourceSize: Qt.size(15, 15)
                                anchors.centerIn: parent
                                source: model.statusIcon
                            }
                        }
                        Item {
                            id: dateItem
                            height: parent.height
                            width: transactionBackgroundRect.dateColumnWidth
                            anchors.left: statusItem.right
                            Text {
                                id: dateText
                                text: model.loaded ? model.date.toLocaleString(Qt.locale(), Locale.ShortFormat) : ""
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                height: parent.height
                                verticalAlignment: Text.AlignVCenter
                                color: MMPTheme.translucent(MMPTheme.textColor, transactionRow.selected ? 1 : 0.7)
                                anchors {
                                    left: parent.left
                                    leftMargin: 10
                                    right: parent.right
                                }
                            }
                        }
                        Item {
                            id: typeItem
                            height: parent.height
                            width: transactionBackgroundRect.typeColumnWidth
                            anchors.left: dateItem.right
                            Text {
                                id: typeText
                                text: model.typeText
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                height: parent.height
                                verticalAlignment: Text.AlignVCenter
                                color: MMPTheme.textColor
                                anchors {
                                    left: parent.left
                                    leftMargin: 10
                                    right: typeIcon.left
                                }
                            }
                            Image {
                                id: typeIcon
                                sourceSize: Qt.size(15,15)
                                anchors {
                                    right: parent.right
                                    verticalCenter: parent.verticalCenter
                                }
                                source: model.typeIcon
                            }
                        }
                        Item {
                            id: addressItem
                            height: parent.height
                            width: transactionBackgroundRect.addressColumnWidth
                            anchors.left: typeItem.right
                            Text {
                                id: addressText
                                objectName: "addressText"
                                text: model.addressText
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                height: parent.height
                                verticalAlignment: Text.AlignVCenter
                                color: MMPTheme.translucent(MMPTheme.textColor, transactionRow.selected ? 1 : 0.7)
                                anchors {
                                    left: parent.left
                                    leftMargin: 10
                                    right: parent.right
                                }
                            }
                        }
                        Item {
                            id: amountItem
                            height: parent.height
                            width: transactionBackgroundRect.amountColumnWidth
                            anchors.left: addressItem.right
                            Text {
                                id: amountText
                                objectName: "amountText"
                                text: {
                                    var output = ""
                                    if (model.loaded && !model.negative) {
                                        output="+"
                                    }
                                    output += model.amountText
                                    return output
                                }
                                textFormat: Text.PlainText
                                // Dimmed while it does not count for the balance
                                opacity: model.counted ? 1 : 0.5
                                elide: Text.ElideRight
                                height: parent.height
                                verticalAlignment: Text.AlignVCenter
                                color: MMPTheme.translucent(MMPTheme.textColor, transactionRow.selected ? 1 : 0.7)
                                anchors {
                                    left: parent.left
                                    leftMargin: 10
                                    right: parent.right
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

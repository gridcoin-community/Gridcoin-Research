/*
    Picks one address from a list of the address book, as AddressBookPage does
    when it is opened for sending: a double click, Return or OK picks the
    selected entry. The page that opens it answers picked().
*/
import QtQuick
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Dialog {
    id: addressPicker

    // The address list to pick from. The dialog sets its search and its order,
    // so it is a list no page shows: AddressBook.picker or
    // AddressBook.pickerReceiving.
    property var list: AddressBook.picker
    // The address selected last, or empty. Its entry can have gone since: see
    // selectedRow.
    property string selectedAddress: ""
    // The current row if it is the selected address's, or null. When the entry
    // goes, or a change made elsewhere moves it, while the dialog is open,
    // another row is current: that one was not selected, and is not picked.
    readonly property var selectedRow: {
        var item = addressListView.currentItem
        return item && item.entryAddress === addressPicker.selectedAddress ? item : null
    }

    // An entry was picked, with its label as saved. The dialog has been closed.
    signal picked(string address, string label)

    // Selects the entry of `address`, or none when the list does not have it.
    function select(address) {
        var row = address === "" ? -1 : addressPicker.list.rowOf(address)
        addressListView.currentIndex = row
        addressPicker.selectedAddress = row < 0 ? "" : address
    }

    // Selects the entry the view has moved to.
    function selectCurrent() {
        var item = addressListView.currentItem
        addressPicker.select(item ? item.entryAddress : "")
    }

    function pick() {
        var row = addressPicker.selectedRow
        if (!row) return
        var address = row.entryAddress
        var label = row.entryLabel
        addressPicker.close()
        addressPicker.picked(address, label)
    }

    title: qsTranslate("AddressBookPage", "Address Book")
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    padding: 10
    width: parent ? Math.min(600, parent.width - 40) : 600
    height: 420
    anchors.centerIn: parent

    // The list outlives this dialog, and keeps the search and the order of the
    // last opening. The view keeps its place.
    onAboutToShow: {
        searchBox.text = ""
        addressPicker.list.filterText = ""
        tableHeader.restoreSort(0, true)
        addressPicker.list.sortBy(0, true)
        addressPicker.select("")
        addressListView.positionViewAtBeginning()
    }
    onOpened: searchBox.forceActiveFocus()

    background: Rectangle {
        anchors.fill: parent
        color: MMPTheme.headerColor
        radius: 4
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    header: Label {
        text: addressPicker.title
        textFormat: Text.PlainText
        font.bold: true
        padding: 15
        color: MMPTheme.textColor
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
            radius: 4
            anchors.margins: 1
        }
    }

    contentItem: Item {
        // The search box has the focus from the opening, and passes these keys on.
        Keys.onReturnPressed: addressPicker.pick()
        Keys.onEnterPressed: addressPicker.pick()
        // The arrow keys start from the selected entry: a change made elsewhere
        // can have moved it, or it has gone.
        Keys.onDownPressed: {
            addressPicker.select(addressPicker.selectedAddress)
            addressListView.incrementCurrentIndex()
            addressPicker.selectCurrent()
        }
        Keys.onUpPressed: {
            addressPicker.select(addressPicker.selectedAddress)
            addressListView.decrementCurrentIndex()
            addressPicker.selectCurrent()
        }

        SearchBox {
            id: searchBox
            objectName: "pickerSearch"
            placeholderText: qsTr("Search by label or address")
            onTextChanged: {
                addressPicker.list.filterText = text
                // The selection stays while its entry is listed.
                addressPicker.select(addressPicker.selectedAddress)
            }
            anchors {
                top: parent.top
                left: parent.left
                right: parent.right
            }
        }

        Rectangle {
            id: addressListRect
            property int columnWidth: width*0.5
            color: MMPTheme.themeSelect(MMPTheme.cWhite, "#17222c")
            border.color: MMPTheme.themeSelect("#c3c7ce", "#3b475d")
            radius: 4
            anchors {
                top: searchBox.bottom
                left: parent.left
                right: parent.right
                bottom: parent.bottom
                topMargin: 10
            }

            TableHeader {
                id: tableHeader
                height: 25
                radius: parent.radius
                model: [
                    { text: qsTr("Label"), width: addressListRect.columnWidth },
                    { text: qsTr("Address"), width: addressListRect.columnWidth }
                ]
                currentAscending: true
                onColumnSortOrderChanged: (column, ascending) => {
                    addressPicker.list.sortBy(column, ascending)
                    addressPicker.select(addressPicker.selectedAddress)
                }
            }

            ListView {
                id: addressListView
                objectName: "pickerList"
                clip: true
                currentIndex: -1
                model: addressPicker.list
                ScrollIndicator.vertical: ScrollIndicator {
                    parent: addressListView.parent
                    anchors {
                        top: addressListView.top
                        bottom: addressListView.bottom
                        right: addressListView.right
                        rightMargin: 1
                    }
                }
                anchors {
                    top: tableHeader.bottom
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    margins: 1
                }

                delegate: MouseArea {
                    id: addressRow
                    width: ListView.view ? ListView.view.width : 0
                    height: 25
                    // The raw label, empty for an entry without one.
                    readonly property string entryLabel: model.label
                    readonly property string entryAddress: model.address
                    readonly property bool selected: addressPicker.selectedRow === addressRow
                    onClicked: addressPicker.select(addressRow.entryAddress)
                    onDoubleClicked: {
                        addressPicker.select(addressRow.entryAddress)
                        addressPicker.pick()
                    }
                    Rectangle {
                        anchors.fill: parent
                        color: addressRow.selected ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                        Text {
                            objectName: "labelText"
                            width: addressListRect.columnWidth - 20
                            height: parent.height
                            textFormat: Text.PlainText
                            text: addressRow.entryLabel === "" ? qsTr("(no label)") : addressRow.entryLabel
                            color: MMPTheme.translucent(MMPTheme.textColor, addressRow.selected ? 1 : 0.7)
                            verticalAlignment: Text.AlignVCenter
                            elide: Text.ElideRight
                            anchors {
                                left: parent.left
                                leftMargin: 10
                            }
                        }
                        Text {
                            objectName: "addressText"
                            width: addressListRect.columnWidth - 20
                            height: parent.height
                            textFormat: Text.PlainText
                            text: addressRow.entryAddress
                            color: MMPTheme.translucent(MMPTheme.textColor, addressRow.selected ? 1 : 0.7)
                            verticalAlignment: Text.AlignVCenter
                            elide: Text.ElideRight
                            anchors {
                                left: parent.left
                                leftMargin: addressListRect.columnWidth + 10
                            }
                        }
                    }
                }
            }
        }
    }

    // The buttons carry no button role: the dialog's accepted() and rejected()
    // are not used.
    footer: DialogButtonBox {
        Button {
            objectName: "pickerOk"
            text: qsTr("OK")
            enabled: addressPicker.selectedRow !== null
            onClicked: addressPicker.pick()
        }
        Button {
            objectName: "pickerCancel"
            text: qsTr("Cancel")
            onClicked: addressPicker.close()
        }

        background: Rectangle {
            anchors.fill: parent
            color: MMPTheme.ternaryBodyColor
            radius: 4
            anchors.margins: 1
        }
    }
}

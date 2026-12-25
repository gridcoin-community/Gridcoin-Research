/*
    View in wallet showing favourite addresses
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: main
    color: MMPTheme.backgroundColor

    // The address to make current once its row is in the list; empty while there
    // is none.
    property string pendingAddress: ""

    // The user wants to verify a message signed with `address`.
    signal verifyRequested(string address)

    function requestVerify() {
        if (addressListView.currentItem) main.verifyRequested(addressListView.currentItem.entryAddress)
    }

    // Makes the row of `address` current, now or once the list has it: the
    // wallet's notification can arrive after the answer.
    function selectAddress(address) {
        main.pendingAddress = address
        var row = AddressBook.sending.rowOf(address)
        if (row < 0 || addressListView.count !== AddressBook.sending.count) return
        addressListView.currentIndex = row
        addressListView.positionViewAtIndex(row, ListView.Contain)
        main.pendingAddress = ""
    }

    // The list outlives this page; its search box and header do not.
    Component.onCompleted: {
        AddressBook.sending.filterText = ""
        AddressBook.sending.sortBy(0, true)
        addressListView.currentIndex = 0
    }

    // The current entry can be deleted now.
    readonly property bool canDelete: addressListView.currentItem !== null && !AddressBook.busy
    // The entry the delete question is about, kept when it opens: another row
    // can be current by its answer.
    property string deleteAddress: ""

    function askDelete() {
        var entry = addressListView.currentItem
        if (!entry) return
        main.deleteAddress = entry.entryAddress
        deletePrompt.text = qsTr("Delete \"%1\" from your favourites?").arg(entry.entryLabel !== "" ? entry.entryLabel : entry.entryAddress)
        deletePrompt.open()
    }

    // A list sorted again, by its header or for a changed label, leaves the view
    // at the same row number: the selected entry is selected again. With none
    // selected, as in a search that finds nothing, the view chooses.
    Connections {
        target: AddressBook.sending
        property string selected: ""
        function onLayoutAboutToBeChanged() {
            selected = addressListView.currentItem ? addressListView.currentItem.entryAddress : ""
        }
        function onLayoutChanged() {
            if (selected !== "") addressListView.currentIndex = AddressBook.sending.rowOf(selected)
        }
    }

    EditAddressDialog {
        id: editAddressDialog
        onSaved: (address) => main.selectAddress(address)
    }

    AddressMenu {
        id: addressMenu
        canDelete: true
        deleteEnabled: main.canDelete
        canVerify: true
        entryCurrent: addressListView.currentItem !== null
        onCopyLabel: if (addressListView.currentItem) Clipboard.setText(addressListView.currentItem.entryLabel)
        onCopyAddress: if (addressListView.currentItem) Clipboard.setText(addressListView.currentItem.entryAddress)
        onEdit: if (addressListView.currentItem) addressListView.currentItem.launchEditDialog()
        onVerify: main.requestVerify()
        onRemove: main.askDelete()
    }

    WalletPromptDialog {
        id: deletePrompt
        objectName: "deletePrompt"
        title: qsTr("Delete favourite")
        onAnswered: (yes) => { if (yes) AddressBook.requestDelete(main.deleteAddress) }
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
            text: qsTr("Favourites")
            font.weight: Font.DemiBold
            font.pixelSize: 22
            color: MMPTheme.textColor
            anchors {
                verticalCenter: parent.verticalCenter
                left: parent.left
                leftMargin: 22
            }
        }
        Rectangle {
            id: recordSeparator
            color: MMPTheme.separatorColor
            height: titleText.height*0.625
            width: 1
            anchors {
                bottom: titleText.baseline
                bottomMargin: -1
                left: titleText.right
                leftMargin: 8
            }
        }

        property string recordString: qsTr("%n record(s)", "", AddressBook.sending.count)
        Text {
            id: recordNumText
            objectName: "favouritesCount"
            text: AddressBook.sending.count
            color: MMPTheme.highlightColor
            font.weight: Font.DemiBold
            anchors {
                baseline: titleText.baseline
                baselineOffset: -2
                left: recordSeparator.right
                leftMargin: 8
            }
        }
        Text {
            id: recordLabelText
            height: recordSeparator.height
            text:  parent.recordString.slice(String(AddressBook.sending.count).length)
            color: MMPTheme.textColor
            anchors {
                baseline: recordNumText.baseline
                left: recordNumText.right
            }
        }

        SearchBox {
            objectName: "favouritesSearch"
            placeholderText: qsTr("Search by label or address")
            onTextChanged: AddressBook.sending.filterText = text
            anchors {
                verticalCenter: parent.verticalCenter
                right: parent.right
                rightMargin: 20
            }
        }
    }
    Rectangle {
        id: favoritesPanel
        color: MMPTheme.bodyColor
        radius: 4
        anchors {
            top: header.bottom
            left: parent.left
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
        Rectangle {
            id: addressListRect
            property int labelColumnWidth: width*0.5
            property int addressColumnWidth: width*0.5
            color: MMPTheme.themeSelect(MMPTheme.cWhite, "#17222c")
            border.color: MMPTheme.themeSelect("#c3c7ce", "#3b475d")
            radius: 4
            anchors {
                top: parent.top
                left: parent.left
                right: parent.right
                bottom: bottomAccentItem.top
                margins: 10
            }

            TableHeader {
                id: tableHeaderRect
                height: 25
                radius: parent.radius
                model: [
                    { text: qsTr("Label"), width: addressListRect.labelColumnWidth },
                    { text: qsTr("Address"), width: addressListRect.addressColumnWidth }
                ]
                currentAscending: true
                onColumnSortOrderChanged: (column, ascending) => AddressBook.sending.sortBy(column, ascending)
            }
            ListView {
                id: addressListView
                objectName: "favouritesList"
                clip: true
                currentIndex: 0
                // The view's own signal: a current row set before the view has
                // taken a new row in is moved by that insertion.
                onCountChanged: if (main.pendingAddress !== "") main.selectAddress(main.pendingAddress)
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
                    top: tableHeaderRect.bottom
                    left: parent.left
                    right: parent.right
                    bottom: tableFooterRect.top
                    leftMargin: 1
                    rightMargin: 1
                }

                model: AddressBook.sending
                delegate: MouseArea {
                    id: addressRow
                    width: ListView.view ? ListView.view.width : 0
                    height: 25
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    // The raw label, empty for an entry without one.
                    readonly property string entryLabel: model.label
                    readonly property string entryAddress: model.address
                    onClicked: (mouse) => {
                        main.pendingAddress = ""
                        addressListView.currentIndex=index
                        if (mouse.button === Qt.RightButton) {
                            var at = addressRow.mapToItem(main, mouse.x, mouse.y)
                            addressMenu.popup(at.x, at.y)
                        }
                    }
                    function launchEditDialog() {
                        editAddressDialog.dialogMode = "EditSendingAddress"
                        editAddressDialog.label = model.label
                        editAddressDialog.address = model.address
                        editAddressDialog.open()
                    }
                    onDoubleClicked: (mouse) => { if (mouse.button === Qt.LeftButton) launchEditDialog() }
                    Rectangle {
                        anchors.fill: parent
                        color: addressListView.currentIndex===index ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                        Item {
                            id: labelTextItem
                            height: parent.height
                            width: addressListRect.labelColumnWidth
                            Text {
                                id: labelText
                                objectName: "labelText"
                                height: parent.height
                                textFormat: Text.PlainText
                                text: model.label === "" ? qsTr("(no label)") : model.label
                                color: MMPTheme.translucent(MMPTheme.textColor, addressListView.currentIndex===index ? 1 : 0.7)
                                verticalAlignment: Text.AlignVCenter
                                elide: Text.ElideRight
                                anchors {
                                    left: parent.left
                                    leftMargin: 10
                                }
                            }
                        }
                        Text {
                            id: addressText
                            objectName: "addressText"
                            height: parent.height
                            textFormat: Text.PlainText
                            text: model.address
                            color: MMPTheme.translucent(MMPTheme.textColor, addressListView.currentIndex===index ? 1 : 0.7)
                            verticalAlignment: Text.AlignVCenter
                            elide: Text.ElideRight
                            anchors {
                                left: labelTextItem.right
                                leftMargin: 10
                                right: copyButton.visible ? copyButton.left : parent.right
                                rightMargin: 1
                            }
                        }
                        Button {
                            id: copyButton
                            objectName: "copyButton"
                            visible: addressListView.currentIndex===index
                            icon.source: MMPTheme.themeSelect("qrc:/icons/generic/ic_copy_light.svg","qrc:/icons/generic/ic_copy_dark.svg")
                            anchors {
                                top: parent.top
                                bottom: parent.bottom
                                right: editButton.left
                            }
                            background: Item {}
                            onClicked: Clipboard.setText(model.address)
                        }
                        Button {
                            id: editButton
                            objectName: "editButton"
                            visible: addressListView.currentIndex===index
                            icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_sign_light.svg","qrc:/icons/buttons/ic_btn_sign_dark.svg")
                            anchors {
                                top: parent.top
                                bottom: parent.bottom
                                right: parent.right
                                rightMargin: 2
                            }
                            background: Item {}
                            onClicked: launchEditDialog()
                        }
                    }
                }
            }
            TableFooter {
                id: tableFooterRect
                borderColor: MMPTheme.lightBorderColor
                RowLayout {
                    id: buttonRow
                    y: 1
                    height: parent.height-1
                    spacing: 0

                    Button {
                        id: addAddressButton
                        objectName: "addAddressButton"
                        Layout.fillHeight: true
                        implicitWidth: 30
                        icon.source: MMPTheme.themeSelect("qrc:/icons/generic/ic_add_light.svg","qrc:/icons/generic/ic_add_dark.svg")
                        background: Item{}
                        onClicked: {
                            editAddressDialog.dialogMode = "NewSendingAddress"
                            editAddressDialog.label = ""
                            editAddressDialog.address = ""
                            editAddressDialog.open()
                        }
                    }
                    Rectangle {
                        id: buttonSeparator
                        color: addressListRect.border.color
                        Layout.fillHeight: true
                        width: 1
                    }
                    Button {
                        id: removeAddressButton
                        objectName: "removeAddressButton"
                        enabled: main.canDelete
                        Layout.fillHeight: true
                        implicitWidth: 30
                        icon.source: MMPTheme.themeSelect("qrc:/icons/generic/ic_remove_light.svg","qrc:/icons/generic/ic_remove_dark.svg")
                        background: Item{}
                        onClicked: main.askDelete()
                    }
                    Rectangle {
                        color: addressListRect.border.color
                        width: 1
                        Layout.fillHeight: true
                    }
                }
            }
        }
        Item {
            id: bottomAccentItem
            height: 40
            width: parent.width
            anchors.bottom: parent.bottom
            //Background
            Rectangle {
                id: bottomCurvedRect
                color: MMPTheme.secondaryBodyColor
                width: parent.width
                height: 2*radius
                radius: favoritesPanel.radius
                anchors.bottom: parent.bottom
            }
            Rectangle {
                id: bottomAccentRect
                width: parent.width
                height: 40
                color: MMPTheme.secondaryBodyColor
                anchors {
                    top: parent.top
                    bottom: bottomCurvedRect.verticalCenter
                }
            }

            Button {
                objectName: "showQrButton"
                visible: false
                text: qsTr("Show QR Code")
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_qr_code_light.svg","qrc:/icons/buttons/ic_btn_qr_code_dark.svg")
                anchors {
                    verticalCenter: parent.verticalCenter
                    left: parent.left
                    leftMargin: 10
                }
            }
            Button {
                objectName: "verifyMessageButton"
                text: qsTr("Verify Message")
                enabled: addressListView.currentItem !== null
                onClicked: main.requestVerify()
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_verify_light.svg","qrc:/icons/buttons/ic_btn_verify_dark.svg")
                anchors {
                    verticalCenter: parent.verticalCenter
                    right: parent.right
                    rightMargin: 10
                }
            }
        }
    }
}

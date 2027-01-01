import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Dialog {
    id: editAddressDialog
    objectName: "editAddressDialog"
    title: {
        if (dialogMode === "NewReceivingAddress") return qsTr("New receiving address")
        if (dialogMode === "NewSendingAddress") return qsTr("New sending address")
        if (dialogMode === "EditReceivingAddress") return qsTr("Edit receiving address")
        if (dialogMode === "EditSendingAddress") return qsTr("Edit sending address")
        if (dialogMode === "AddExistingReceivingAddress") return qsTr("Add existing receiving address")
        return qsTr("Edit Address")
    }
    modal: true
    closePolicy: Popup.CloseOnEscape
    width: 400
    height: 180 + (errorLabel.visible ? errorLabel.implicitHeight + 10 : 0)
    anchors.centerIn: parent

    property string dialogMode: "NewReceivingAddress"
    // The entry's address and label; for an edit, the address names the entry.
    property string address: ""
    property string label: ""
    property var unbookedAddresses: []
    // The change this dialog waits for, and the read of the unbooked addresses;
    // 0 while there is none.
    property double requestId: 0
    property double unbookedId: 0
    // The error the dialog shows; empty while there is none.
    property string errorText: ""

    // The book holds the address now, or will once the wallet's notification
    // has arrived.
    signal saved(string address)

    // Sends the change. The dialog stays open until its answer,
    // unless the user closes it.
    function submit() {
        if (editAddressDialog.requestId !== 0 || !okButton.enabled) return
        editAddressDialog.errorText = ""
        var id = 0
        switch (editAddressDialog.dialogMode) {
        case "NewReceivingAddress":
            id = AddressBook.requestNewReceiving(labelField.text)
            break
        case "AddExistingReceivingAddress":
            id = AddressBook.requestAddExisting(labelField.text, addressComboBox.currentText)
            break
        case "NewSendingAddress":
            id = AddressBook.requestNewSending(labelField.text, addressField.text)
            break
        case "EditReceivingAddress":
        case "EditSendingAddress":
            id = AddressBook.requestEdit(editAddressDialog.address, labelField.text, addressField.text)
            break
        }
        if (id === 0) {
            editAddressDialog.errorText = qsTranslate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.")
            return
        }
        editAddressDialog.requestId = id
        // The fields are disabled now, and Escape must still reach the dialog.
        cancelButton.forceActiveFocus()
    }

    // The dialog goes: a change already sent goes on, and WalletPrompts shows
    // its failure.
    function forget() {
        if (editAddressDialog.requestId !== 0) AddressBook.abandon(editAddressDialog.requestId)
        editAddressDialog.requestId = 0
        editAddressDialog.unbookedId = 0
    }

    Connections {
        target: AddressBook
        function onFinished(id, outcome, message, address) {
            if (editAddressDialog.requestId === 0 || id !== editAddressDialog.requestId) return
            editAddressDialog.requestId = 0
            if (outcome === AddressBook.Done || outcome === AddressBook.Unchanged) {
                if (outcome === AddressBook.Done) editAddressDialog.saved(address)
                editAddressDialog.close()
                return
            }
            // A cancelled passphrase prompt needs no text.
            if (outcome !== AddressBook.Cancelled) editAddressDialog.errorText = message
            labelField.forceActiveFocus()
        }
        function onUnbookedReady(id, addresses) {
            if (editAddressDialog.unbookedId === 0 || id !== editAddressDialog.unbookedId) return
            editAddressDialog.unbookedId = 0
            editAddressDialog.unbookedAddresses = addresses
            if (addresses.length > 0) {
                addressComboBox.currentIndex = 0
            } else {
                editAddressDialog.errorText = qsTr("No unbooked addresses")
            }
        }
    }

    onOpened: {
        labelField.text = label
        addressField.text = address
        errorText = ""
        unbookedAddresses = []
        if (dialogMode === "AddExistingReceivingAddress") {
            unbookedId = AddressBook.requestUnbooked()
        }
        labelField.forceActiveFocus()
    }

    onClosed: {
        forget()
        labelField.text = ""
        addressField.text = ""
        errorText = ""
        unbookedAddresses = []
    }

    // The page can go with the dialog open.
    Component.onDestruction: forget()

    background: Rectangle {
        id: background
        anchors.fill: parent
        color: MMPTheme.headerColor
        radius: 4
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    header: Label {
        text: editAddressDialog.title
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
        Rectangle {
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
            height: 1
            color: MMPTheme.borderColor
        }
    }

    contentItem: Item {
        anchors.margins: 10
        anchors {
            top: editAddressDialog.header.bottom
            bottom: editAddressDialog.footer.top
            left: parent.left
            right: parent.right
            leftMargin: 1
            rightMargin: 1
        }

        GridLayout {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.bottomMargin: errorLabel.visible ? errorLabel.implicitHeight + 10 : 0
            columns: 2
            rowSpacing: 15
            columnSpacing: 10

            Text {
                text: qsTr("Label")
                color: MMPTheme.textColor
                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
            }

            TextField {
                id: labelField
                objectName: "labelField"
                Layout.fillWidth: true
                color: MMPTheme.textColor
                enabled: editAddressDialog.requestId === 0
                onAccepted: {
                    addressField.visible && addressField.enabled ? addressField.forceActiveFocus() : editAddressDialog.submit()
                }
            }

            Text {
                text: qsTr("Address")
                color: MMPTheme.textColor
                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                visible: dialogMode !== "NewReceivingAddress"
            }

            TextField {
                id: addressField
                objectName: "addressField"
                Layout.fillWidth: true
                color: MMPTheme.textColor
                onAccepted: editAddressDialog.submit()
                enabled: dialogMode !== "EditReceivingAddress" && editAddressDialog.requestId === 0
                visible: dialogMode !== "AddExistingReceivingAddress" && dialogMode !== "NewReceivingAddress"
            }

            ComboBox {
                id: addressComboBox
                objectName: "addressBox"
                Layout.fillWidth: true
                visible: dialogMode === "AddExistingReceivingAddress"
                model: editAddressDialog.unbookedAddresses
                enabled: count > 0 && editAddressDialog.requestId === 0
            }
        }

        Text {
            id: errorLabel
            objectName: "addressError"
            visible: text !== ""
            text: editAddressDialog.errorText
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.cCarminePink
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
                leftMargin: 10
                rightMargin: 10
            }
        }
    }

    // The buttons carry no button role, so the box neither accepts nor rejects
    // the dialog: OK keeps it open until the answer.
    footer: DialogButtonBox {
        Button {
            id: okButton
            objectName: "okButton"
            text: qsTr("OK")
            enabled: editAddressDialog.requestId === 0 && !AddressBook.busy
                     && (dialogMode !== "AddExistingReceivingAddress" || addressComboBox.count > 0)
            onClicked: editAddressDialog.submit()
        }
        Button {
            id: cancelButton
            objectName: "cancelButton"
            text: qsTr("Cancel")
            onClicked: editAddressDialog.close()
        }

        background: Rectangle {
            anchors.fill: parent
            color: MMPTheme.ternaryBodyColor
            radius: 4
            anchors.margins: 1
        }
    }
}

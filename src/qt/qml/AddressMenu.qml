/*
    The context menu of an address-book row: AddressBookPage's Copy, Copy Label,
    Edit, Delete for an entry that can be deleted, and Sign Message for an
    address of this wallet or Verify Message for somebody else's; without its QR
    code entry. The page that opens it answers its signals for the current row.
*/
import QtQuick
import QtQuick.Controls
import MMPTheme 1.0

Menu {
    id: addressMenu
    objectName: "addressMenu"

    // Delete is offered, and can be used now.
    property bool canDelete: false
    property bool deleteEnabled: true
    // Sign Message and Verify Message are offered, and can be used while the
    // page has a current row.
    property bool canSign: false
    property bool canVerify: false
    property bool entryCurrent: true

    signal copyLabel()
    signal copyAddress()
    signal edit()
    signal remove()
    signal sign()
    signal verify()

    // The labels are AddressBookPage's, with the translations those have. The
    // mnemonic marker is removed, as in WalletPromptDialog.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    palette.text: MMPTheme.textColor
    palette.windowText: MMPTheme.textColor
    palette.buttonText: MMPTheme.textColor
    palette.brightText: MMPTheme.textColor
    palette.highlightedText: MMPTheme.textColor
    palette.highlight: MMPTheme.ternaryBodyColor

    background: Rectangle {
        implicitWidth: 220
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    MenuItem {
        objectName: "menuCopyAddress"
        text: addressMenu.mnemonicFree(qsTranslate("AddressBookPage", "&Copy"))
        onTriggered: addressMenu.copyAddress()
    }
    MenuItem {
        objectName: "menuCopyLabel"
        text: addressMenu.mnemonicFree(qsTranslate("AddressBookPage", "Copy &Label"))
        onTriggered: addressMenu.copyLabel()
    }
    MenuItem {
        objectName: "menuEdit"
        text: addressMenu.mnemonicFree(qsTranslate("AddressBookPage", "&Edit"))
        onTriggered: addressMenu.edit()
    }
    MenuItem {
        objectName: "menuDelete"
        text: addressMenu.mnemonicFree(qsTranslate("AddressBookPage", "&Delete"))
        visible: addressMenu.canDelete
        height: addressMenu.canDelete ? implicitHeight : 0
        enabled: addressMenu.deleteEnabled
        onTriggered: addressMenu.remove()
    }
    MenuItem {
        objectName: "menuSign"
        text: addressMenu.mnemonicFree(qsTranslate("AddressBookPage", "Sign &Message"))
        visible: addressMenu.canSign
        height: addressMenu.canSign ? implicitHeight : 0
        enabled: addressMenu.entryCurrent
        onTriggered: addressMenu.sign()
    }
    MenuItem {
        objectName: "menuVerify"
        text: addressMenu.mnemonicFree(qsTranslate("AddressBookPage", "&Verify Message"))
        visible: addressMenu.canVerify
        height: addressMenu.canVerify ? implicitHeight : 0
        enabled: addressMenu.entryCurrent
        onTriggered: addressMenu.verify()
    }
}

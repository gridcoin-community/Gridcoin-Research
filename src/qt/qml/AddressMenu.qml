/*
    The context menu of an address-book row: AddressBookPage's Copy, Copy Label,
    Edit, and Delete for an entry that can be deleted, without its QR code, sign
    and verify entries. The page that opens it answers its signals for the
    current row.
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

    signal copyLabel()
    signal copyAddress()
    signal edit()
    signal remove()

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
}

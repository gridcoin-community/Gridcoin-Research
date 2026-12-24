/*
    The wallet's security actions, as BitcoinGUI's Settings menu offers them
    for the wallet's state: Encrypt while unencrypted; Unlock and Change
    Passphrase while locked; Lock and Change Passphrase while unlocked. The
    wallet's backup comes last in each state. Each item's text is its
    BitcoinGUI twin's, so the existing translations apply; the "&" marks the
    item's mnemonic.
*/
import QtQuick
import QtQuick.Controls
import QtQml.Models
import MMPTheme 1.0
import Gridcoin.Qml

Menu {
    id: securityActionsMenu
    objectName: "securityActionsMenu"

    // The items for the wallet's state, none while it is not known yet.
    readonly property var actions: !WalletSummary.encryptionStatusKnown ? []
        : WalletSummary.encryptionStatus === WalletSummary.Unencrypted ? ["encrypt", "backup"]
        : WalletSummary.encryptionStatus === WalletSummary.Locked ? ["unlock", "changePassphrase", "backup"]
        : ["lock", "changePassphrase", "backup"]

    function actionText(action) {
        switch (action) {
        case "encrypt":
            return qsTranslate("BitcoinGUI", "&Encrypt Wallet...")
        case "unlock":
            return qsTranslate("BitcoinGUI", "&Unlock Wallet...")
        case "changePassphrase":
            return qsTranslate("BitcoinGUI", "&Change Passphrase...")
        case "backup":
            return qsTranslate("BitcoinGUI", "&Back Up Wallet and Settings...")
        }
        return qsTranslate("BitcoinGUI", "&Lock Wallet")
    }

    function run(action) {
        switch (action) {
        case "encrypt":
            Security.requestEncrypt()
            break
        case "unlock":
            Security.requestStakingUnlock()
            break
        case "changePassphrase":
            Security.requestChangePassphrase()
            break
        case "backup":
            WalletBackup.start()
            break
        default:
            Security.lock()
        }
    }

    palette.text: MMPTheme.textColor
    palette.windowText: MMPTheme.textColor
    palette.buttonText: MMPTheme.textColor
    palette.brightText: MMPTheme.textColor
    palette.highlightedText: MMPTheme.textColor
    palette.highlight: MMPTheme.ternaryBodyColor

    background: Rectangle {
        implicitWidth: 250
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    // Rebuilt when the state changes, so the menu only ever holds its state's
    // items, in BitcoinGUI's order.
    Instantiator {
        model: securityActionsMenu.actions
        delegate: MenuItem {
            objectName: modelData + "Item"
            text: securityActionsMenu.actionText(modelData)
            onTriggered: securityActionsMenu.run(modelData)
        }
        onObjectAdded: (index, object) => securityActionsMenu.insertItem(index, object)
        onObjectRemoved: (index, object) => securityActionsMenu.removeItem(object)
    }
}

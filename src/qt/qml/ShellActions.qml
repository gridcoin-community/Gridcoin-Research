/*
    What the main window's menu (AppMenu.qml), the menu bar of macOS and the
    tray's menu (both in WindowManager.qml) offer, defined once: the text, the
    state and the handler of each entry. The lock button's menu,
    SecurityActionsMenu.qml, has its own. The texts are BitcoinGUI's, so the
    existing translations apply; the "&" marks the mnemonic.

    No action has a shortcut: the main window defines each key once, because Qt
    runs neither of two shortcuts with the same key.
*/
import QtQuick
import QtQuick.Controls
import Gridcoin.Qml

QtObject {
    id: shellActions

    // For the root, which has the windows these need.
    signal pageRequested(string path)
    signal toggleWindowRequested()
    signal debugWindowRequested()
    signal blockchainResetRequested()
    signal aboutRequested()

    readonly property bool mainWindowReady: Shell.shown && !Shell.quitRequested

    component LinkAction: Action {
        property int link
        onTriggered: Shell.openLink(link)
    }

    readonly property Action backup: Action {
        text: qsTranslate("BitcoinGUI", "&Back Up Wallet and Settings...")
        enabled: WalletSummary.encryptionStatusKnown
        onTriggered: WalletBackup.start()
    }
    // Disabled where the core is a program of its own: the blockchain data is
    // the core's there, and the text says so.
    readonly property Action resetBlockchain: Action {
        text: Shell.ipcActive
              ? qsTranslate("BitcoinGUI", "&Reset blockchain data (not available in multiprocess mode)")
              : qsTranslate("BitcoinGUI", "&Reset blockchain data")
        enabled: shellActions.mainWindowReady && !Shell.ipcActive
        onTriggered: shellActions.blockchainResetRequested()
    }
    // Always enabled: on macOS it stands for the application menu's Quit, which
    // also ends a wallet that is still starting.
    readonly property Action exit: Action {
        text: qsTranslate("BitcoinGUI", "E&xit")
        onTriggered: Shell.requestExit()
    }

    // In the tray's menu only: the window has its tab menu for the two pages.
    readonly property Action toggleWindow: Action {
        text: qsTranslate("BitcoinGUI", "&Show / Hide")
        enabled: shellActions.mainWindowReady
        onTriggered: shellActions.toggleWindowRequested()
    }
    readonly property Action send: Action {
        text: qsTranslate("BitcoinGUI", "&Send")
        enabled: shellActions.mainWindowReady
        onTriggered: shellActions.pageRequested("SendView.qml")
    }
    readonly property Action receive: Action {
        text: qsTranslate("BitcoinGUI", "&Receive")
        enabled: shellActions.mainWindowReady
        onTriggered: shellActions.pageRequested("ReceiveView.qml")
    }

    // Encrypt while unencrypted, Change Passphrase once encrypted, Unlock while
    // locked, Lock while unlocked. A menu hides Unlock and Lock while disabled.
    readonly property Action encrypt: Action {
        text: qsTranslate("BitcoinGUI", "&Encrypt Wallet...")
        enabled: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus === WalletSummary.Unencrypted
        onTriggered: Security.requestEncrypt()
    }
    readonly property Action changePassphrase: Action {
        text: qsTranslate("BitcoinGUI", "&Change Passphrase...")
        enabled: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus !== WalletSummary.Unencrypted
        onTriggered: Security.requestChangePassphrase()
    }
    readonly property Action unlock: Action {
        text: qsTranslate("BitcoinGUI", "&Unlock Wallet...")
        enabled: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus === WalletSummary.Locked
        onTriggered: Security.requestStakingUnlock()
    }
    readonly property Action lock: Action {
        text: qsTranslate("BitcoinGUI", "&Lock Wallet")
        enabled: WalletSummary.encryptionStatusKnown
                 && (WalletSummary.encryptionStatus === WalletSummary.Unlocked
                     || WalletSummary.encryptionStatus === WalletSummary.UnlockedForStakingOnly)
        onTriggered: Security.lock()
    }
    readonly property Action options: Action {
        text: qsTranslate("BitcoinGUI", "&Options...")
        enabled: shellActions.mainWindowReady
        onTriggered: shellActions.pageRequested("SettingsView.qml")
    }
    readonly property Action openConfigFile: Action {
        text: qsTranslate("BitcoinGUI", "Open config &file...")
        enabled: Settings.configFileAvailable
        onTriggered: Settings.openConfigFile()
    }
    readonly property Action maskValues: Action {
        text: qsTranslate("BitcoinGUI", "&Mask values")
        checkable: true
        checked: WalletSummary.maskValues
        onTriggered: {
            WalletSummary.setMaskValues(!WalletSummary.maskValues)
            // The click has set the check mark by itself; the setting has the
            // last word, also when it did not change.
            checked = Qt.binding(function() { return WalletSummary.maskValues })
        }
    }

    readonly property Action blockExplorer: LinkAction {
        text: qsTranslate("BitcoinGUI", "&Block Explorer")
        link: Shell.BlockExplorer
    }
    readonly property Action exchange: LinkAction {
        text: qsTranslate("BitcoinGUI", "&Exchange")
        link: Shell.Exchange
    }
    readonly property Action boincStatistics: LinkAction {
        text: qsTranslate("BitcoinGUI", "&BOINC")
        link: Shell.BoincStatistics
    }
    readonly property Action chat: LinkAction {
        text: qsTranslate("BitcoinGUI", "&GRC Chat Room")
        link: Shell.Chat
    }
    readonly property Action website: LinkAction {
        text: qsTranslate("BitcoinGUI", "&Web Site")
        link: Shell.Website
    }

    readonly property Action wiki: LinkAction {
        text: qsTranslate("BitcoinGUI", "Gridcoin &Wiki")
        link: Shell.Wiki
    }
    readonly property Action faq: LinkAction {
        text: qsTranslate("BitcoinGUI", "&FAQ")
        link: Shell.Faq
    }
    readonly property Action guides: LinkAction {
        text: qsTranslate("BitcoinGUI", "&Guides")
        link: Shell.Guides
    }
    readonly property Action debugWindow: Action {
        text: qsTranslate("BitcoinGUI", "&Debug window")
        enabled: shellActions.mainWindowReady
        onTriggered: shellActions.debugWindowRequested()
    }
    readonly property Action about: Action {
        text: qsTranslate("BitcoinGUI", "&About Gridcoin")
        enabled: shellActions.mainWindowReady
        onTriggered: shellActions.aboutRequested()
    }
}

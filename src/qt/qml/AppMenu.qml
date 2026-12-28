/*
    The main window's menu on Windows and Linux, as BitcoinGUI's menu button
    has one: the entries of ShellActions.qml. TabMenu.qml opens it at its button.
*/
import QtQuick
import QtQuick.Controls
import QtQml.Models
import MMPTheme 1.0

Menu {
    id: appMenu
    objectName: "appMenu"

    // Null until the binding that sets it has run.
    property ShellActions shellActions: null

    palette.text: MMPTheme.textColor
    palette.windowText: MMPTheme.textColor
    palette.buttonText: MMPTheme.textColor
    palette.brightText: MMPTheme.textColor
    palette.highlightedText: MMPTheme.textColor
    palette.highlight: MMPTheme.ternaryBodyColor

    background: Rectangle {
        // The menu does not widen for its entries, and this one's text carries
        // the reason when it is disabled.
        implicitWidth: Math.max(250, resetBlockchainItem.implicitWidth + appMenu.leftPadding + appMenu.rightPadding)
        color: MMPTheme.headerColor
        border.color: MMPTheme.borderColor
    }

    component Entry: MenuItem {
        opacity: enabled ? 1 : 0.5
    }

    component SubMenu: Menu {
        palette.text: MMPTheme.textColor
        palette.windowText: MMPTheme.textColor
        palette.buttonText: MMPTheme.textColor
        palette.brightText: MMPTheme.textColor
        palette.highlightedText: MMPTheme.textColor
        palette.highlight: MMPTheme.ternaryBodyColor
        background: Rectangle {
            implicitWidth: 220
            color: MMPTheme.headerColor
            border.color: MMPTheme.borderColor
        }
    }

    Entry { action: appMenu.shellActions ? appMenu.shellActions.backup : null }
    MenuSeparator {}
    Entry {
        id: resetBlockchainItem
        action: appMenu.shellActions ? appMenu.shellActions.resetBlockchain : null
    }
    MenuSeparator {}
    SubMenu {
        id: settingsMenu
        title: qsTranslate("BitcoinGUI", "&Settings")
        Entry { action: appMenu.shellActions ? appMenu.shellActions.encrypt : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.changePassphrase : null }
        // Unlock or Lock comes third, or neither: a hidden item would leave a gap.
        Instantiator {
            model: !appMenu.shellActions ? []
                 : appMenu.shellActions.unlock.enabled ? ["unlock"]
                 : appMenu.shellActions.lock.enabled ? ["lock"] : []
            delegate: Entry { action: appMenu.shellActions[modelData] }
            onObjectAdded: (index, object) => settingsMenu.insertItem(2 + index, object)
            onObjectRemoved: (index, object) => settingsMenu.removeItem(object)
        }
        MenuSeparator {}
        Entry { action: appMenu.shellActions ? appMenu.shellActions.options : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.openConfigFile : null }
        MenuSeparator {}
        Entry { action: appMenu.shellActions ? appMenu.shellActions.maskValues : null }
    }
    SubMenu {
        title: qsTranslate("BitcoinGUI", "&Community")
        Entry { action: appMenu.shellActions ? appMenu.shellActions.blockExplorer : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.exchange : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.boincStatistics : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.chat : null }
        MenuSeparator {}
        Entry { action: appMenu.shellActions ? appMenu.shellActions.website : null }
    }
    SubMenu {
        title: qsTranslate("BitcoinGUI", "&Help")
        Entry { action: appMenu.shellActions ? appMenu.shellActions.wiki : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.faq : null }
        Entry { action: appMenu.shellActions ? appMenu.shellActions.guides : null }
        MenuSeparator {}
        Entry { action: appMenu.shellActions ? appMenu.shellActions.debugWindow : null }
        MenuSeparator {}
        Entry { action: appMenu.shellActions ? appMenu.shellActions.about : null }
    }
    MenuSeparator {}
    Entry { action: appMenu.shellActions ? appMenu.shellActions.exit : null }
}

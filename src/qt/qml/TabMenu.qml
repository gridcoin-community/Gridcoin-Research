/*
    Menu allowing for the selection of views in the main window
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: backgroundRect
    property int buttonHeight: 50
    signal menuButtonClicked(identification: string)

    // Selects the entry whose path is `path` and switches to its view, as a
    // click on that entry does.
    function select(path) {
        for (var i = 0; i < menuModel.count; ++i) {
            if (menuModel.get(i).path === path) {
                menuList.currentIndex = i
                backgroundRect.menuButtonClicked(path)
                return
            }
        }
    }

    // Marks the entry whose path is `path`, and switches to no view.
    function highlight(path) {
        for (var i = 0; i < menuModel.count; ++i) {
            if (menuModel.get(i).path === path) {
                menuList.currentIndex = i
                return
            }
        }
    }
    color:  MMPTheme.themeSelect(MMPTheme.cViolentViolet, MMPTheme.cSpaceBlack)

    Shortcut {
        sequences: [StandardKey.Preferences]
        onActivated: {
            menuList.currentIndex = 6
            backgroundRect.menuButtonClicked("SettingsView.qml")
        }
    }

    // As the Widgets front end's Alt+7: unlock a locked wallet (for staking,
    // as its Unlock Wallet action does), lock an unlocked one.
    Shortcut {
        sequence: "Alt+7"
        enabled: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus !== WalletSummary.Unencrypted
        onActivated: {
            if (WalletSummary.encryptionStatus === WalletSummary.Locked) {
                Security.requestStakingUnlock()
            } else {
                Security.lock()
            }
        }
    }

    SecurityActionsMenu {
        id: securityMenu
        parent: lockButton
        y: lockButton.height
    }

    ListModel {
        id: menuModel
        ListElement {
            label: qsTr("Overview")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_overview_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_overview_blue.svg"
            path: "OverviewView.qml"
        }
        ListElement {
            label: qsTr("Send")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_send_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_send_blue.svg"
            path: "SendView.qml"
        }
        ListElement {
            label: qsTr("Receive")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_receive_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_receive_blue.svg"
            path: "ReceiveView.qml"
        }
        ListElement {
            label: qsTr("History")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_history_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_history_blue.svg"
            path: "HistoryView.qml"
        }
        ListElement {
            label: qsTr("Favourites")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_favorites_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_favorites_blue.svg"
            path: "FavoritesView.qml"
        }
        ListElement {
            label: qsTr("Polls")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_polls_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_polls_blue.svg"
            path: "PollView.qml"
        }
//        ListElement {
//            label: qsTr("News")
//            lightImageSource: "qrc:/icons/tabmenu/ic_menu_news_white.svg"
//            darkImageSource: "qrc:/icons/tabmenu/ic_menu_news_blue.svg"
//        }
        ListElement {
            label: qsTr("Settings")
            lightImageSource: "qrc:/icons/tabmenu/ic_menu_settings_white.svg"
            darkImageSource: "qrc:/icons/tabmenu/ic_menu_settings_blue.svg"
            path: "SettingsView.qml"
        }
    }

    Rectangle {
        //id: rightBorderRect
        z:2
        width: 1
        color: MMPTheme.themeSelect("transparent", MMPTheme.cBlack)
        anchors {
            right: parent.right
            top: parent.top
            bottom: parent.bottom
        }
    }

    Rectangle {
        id: logoRect
        implicitWidth: parent.width
        implicitHeight: 70
        color: "transparent"
        Rectangle {
            //id: bottomBorder
            color: MMPTheme.themeSelect("#4b1a75", MMPTheme.cBlack)
            height: 1
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
        }
        Image {
            //id: gridcoinLogo
            source: "qrc:/icons/logos/ic_logo_app_gradient_white.svg"
            anchors.centerIn: parent
            width: parent.width - 20
            height: parent.height - 20
            sourceSize: Qt.size(width, height)
            fillMode: Image.PreserveAspectFit
        }
    }
    Column {
        //id: buttonColumn
        width: parent.width
        anchors {
            top: logoRect.bottom
            bottom: boinc.top
            bottomMargin: 10
        }

        ListView {
            id: menuList
            objectName: "menuList"
            height: Math.min(buttonHeight*count, parent.height-separator.height-lockButton.height)
            implicitHeight: contentItem.height
            implicitWidth: parent.width
            clip: true
            interactive: buttonHeight*count > height
            model: menuModel
            currentIndex: 0
            delegate: MenuButton {
                width: parent ? parent.width : 0
                height: buttonHeight
                labelText: label
                imagePath: MMPTheme.themeSelect(lightImageSource, darkImageSource)
                current: ListView.isCurrentItem
                onClicked: {
                    menuList.currentIndex = index
                    backgroundRect.menuButtonClicked(path)
                }
            }
        }
        Item {
            id: separator
            height: 20
            width: parent.width
            Rectangle {
                height: 1
                anchors.centerIn: parent
                width: parent.width - 50
                color: MMPTheme.translucent(MMPTheme.cWhite, 0.7)

            }
        }
        MenuButton{
            id: lockButton
            objectName: "lockButton"
            height: buttonHeight+15
            width: parent.width-30
            // Until the wallet's state is known the button reads as it always
            // did, and is disabled.
            enabled: WalletSummary.encryptionStatusKnown
            labelText: !WalletSummary.encryptionStatusKnown ? qsTr("Lock Wallet")
                       : WalletSummary.encryptionStatus === WalletSummary.Unencrypted ? qsTr("Encrypt Wallet")
                       : WalletSummary.encryptionStatus === WalletSummary.Locked ? qsTr("Unlock Wallet")
                       : qsTr("Lock Wallet")
            imagePath: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus === WalletSummary.Locked
                       ? MMPTheme.themeSelect("qrc:/icons/tabmenu/ic_menu_unlock_white.svg","qrc:/icons/tabmenu/ic_menu_unlock_blue.svg")
                       : MMPTheme.themeSelect("qrc:/icons/tabmenu/ic_menu_lock_white.svg","qrc:/icons/tabmenu/ic_menu_lock_blue.svg")
            anchors.horizontalCenter: parent.horizontalCenter
            onClicked: securityMenu.open()
        }
    }
    Image {
        id: boinc
        source: "qrc:/icons/logos/ic_logo_boinc_color.svg"
        width: parent.width-30
        height: 30
        sourceSize: Qt.size(width, height)
        fillMode: Image.PreserveAspectFit

        anchors {
            horizontalCenter: parent.horizontalCenter
            bottom: parent.bottom
            bottomMargin: 10
        }

    }
}

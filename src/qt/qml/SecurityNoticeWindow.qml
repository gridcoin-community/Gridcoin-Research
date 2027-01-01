/*
    One message about the wallet, in one instance. SecurityHost.qml shows how
    an encryption or a passphrase change ended, a failure, or a busy wallet;
    BackupHost.qml shows how a backup ended, or a busy wallet. Closing it, by
    OK or by the window's own close, emits dismissed() once.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import MMPTheme 1.0

Window {
    id: noticeWindow
    objectName: "securityNoticeWindow"

    // The caption, and the text shown as styled text: our own fixed strings
    // only, never core or user text.
    property string caption: ""
    property string text: ""
    // Text that can hold a name from the core, shown as it is.
    property string plainMessage: ""
    // The automatic backups an encryption left unencrypted, by path, shown as
    // they are: the first ones in the notice, all of them in its details.
    property var oldBackups: []
    readonly property int backupsNamed: 10
    property bool detailsShown: false
    // As tall as the message needs, up to the screen's height less room for a
    // title bar and a panel.
    readonly property int fittedHeight: Math.min(header.height + message.implicitHeight + buttons.height,
                                                 Math.max(240, Math.min(Screen.height, Screen.desktopAvailableHeight) - 80))
    // The request the notice reports, which SecurityHost acknowledges.
    property var requestId: 0
    // Set on the first dismissed() and never cleared: once per instance, and
    // one instance shows one notice.
    property bool dismissedOnce: false

    signal dismissed()

    flags: Qt.Dialog | Qt.CustomizeWindowHint | Qt.WindowTitleHint | Qt.WindowCloseButtonHint
    title: noticeWindow.caption
    width: noticeWindow.oldBackups.length > 0 ? 620 : 480
    height: noticeWindow.fittedHeight
    minimumWidth: 360
    minimumHeight: Math.min(240, noticeWindow.fittedHeight)
    color: MMPTheme.headerColor

    // Strips a "(&X)" mnemonic group, then each "&" marker ("&&" shows one
    // "&"), as WalletPromptDialog.qml shows the Widgets labels.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    onClosing: {
        if (noticeWindow.dismissedOnce) return
        noticeWindow.dismissedOnce = true
        noticeWindow.dismissed()
    }

    Shortcut {
        sequences: [StandardKey.Cancel]
        onActivated: noticeWindow.close()
    }

    Rectangle {
        id: background
        anchors.fill: parent
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    Label {
        id: header
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
        }
        text: noticeWindow.caption
        textFormat: Text.PlainText
        font.bold: true
        padding: 15
        height: 40
        elide: Text.ElideRight
        color: MMPTheme.textColor
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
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

    // The message scrolls between the caption and the buttons when the screen
    // is too small for it.
    ScrollView {
        id: messageView
        objectName: "messageView"
        anchors {
            top: header.bottom
            left: parent.left
            right: parent.right
            bottom: buttons.top
        }
        clip: true
        contentWidth: noticeWindow.width
        contentHeight: message.implicitHeight
        ScrollBar.horizontal.policy: ScrollBar.AlwaysOff

        Column {
            id: message
            width: noticeWindow.width
            padding: 15
            spacing: 15

            Text {
                id: noticeText
                objectName: "noticeText"
                width: parent.width - 30
                visible: text !== ""
                text: noticeWindow.text
                textFormat: Text.StyledText
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }

            Text {
                id: plainText
                objectName: "noticePlainText"
                width: parent.width - 30
                visible: text !== ""
                text: noticeWindow.plainMessage
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }

            // AskPassphraseDialog's list of the backups made before the
            // encryption, with its texts.
            Column {
                id: backupList
                objectName: "backupList"
                width: parent.width - 30
                visible: noticeWindow.oldBackups.length > 0
                spacing: 8

                Text {
                    width: parent.width
                    text: qsTranslate("AskPassphraseDialog", "These automatic backups were made before the encryption and still hold your unencrypted keys:")
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: MMPTheme.textColor
                }
                Text {
                    id: backupNames
                    objectName: "backupNames"
                    width: parent.width
                    text: noticeWindow.oldBackups.slice(0, noticeWindow.backupsNamed).join("\n")
                    textFormat: Text.PlainText
                    wrapMode: Text.WrapAnywhere
                    color: MMPTheme.textColor
                }
                Text {
                    id: backupsMore
                    objectName: "backupsMore"
                    width: parent.width
                    visible: noticeWindow.oldBackups.length > noticeWindow.backupsNamed
                    text: qsTranslate("AskPassphraseDialog", "and %n more, all listed under Show Details.", "", Math.max(0, noticeWindow.oldBackups.length - noticeWindow.backupsNamed))
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: MMPTheme.textColor
                }
                Text {
                    width: parent.width
                    text: qsTranslate("AskPassphraseDialog", "Once you have checked that the new passphrase works and made a fresh backup of the encrypted wallet, delete them by hand, with any backup you made by hand before encryption.")
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: MMPTheme.textColor
                }
                TextArea {
                    id: backupDetails
                    objectName: "backupDetails"
                    width: parent.width
                    visible: noticeWindow.detailsShown
                    readOnly: true
                    selectByMouse: true
                    text: noticeWindow.oldBackups.join("\n")
                    textFormat: TextEdit.PlainText
                    wrapMode: TextEdit.WrapAnywhere
                }
            }
        }
    }

    Row {
        id: buttons
        anchors {
            right: parent.right
            bottom: parent.bottom
        }
        padding: 15
        spacing: 10

        Button {
            id: detailsButton
            objectName: "detailsButton"
            visible: noticeWindow.oldBackups.length > noticeWindow.backupsNamed
            text: noticeWindow.detailsShown ? qsTr("Hide Details") : qsTr("Show Details")
            onClicked: noticeWindow.detailsShown = !noticeWindow.detailsShown
        }
        Button {
            id: okButton
            objectName: "noticeOkButton"
            text: noticeWindow.mnemonicFree(qsTranslate("OptionsDialog", "&OK"))
            focus: true
            onClicked: noticeWindow.close()
            Keys.onReturnPressed: noticeWindow.close()
            Keys.onEnterPressed: noticeWindow.close()
        }
    }
}

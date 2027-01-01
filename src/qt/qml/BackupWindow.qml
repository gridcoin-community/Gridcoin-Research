/*
    A window of a wallet backup: the form that asks where to save, or the
    progress of the copy. BackupHost.qml creates one instance for each and shows
    it. It is application-modal, so none may be open while the main window asks
    for the wallet's passphrase.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: backupWindow
    objectName: "backupWindow"

    property var requestId: 0
    property bool copying: false
    // What the form's fields hold when it opens.
    property string walletText: WalletBackup.walletPath
    property string secondText: WalletBackup.secondPath
    // The folder the user had open when the folder dialog was cancelled. Qt's
    // own dialog returns a folder of its list, never the one that is open.
    property url offeredFolder
    // A property so that a test can name a missing file.
    property string folderDialogFile: "SaveFolderDialog.qml"
    property var folderComponent: null
    property var folderDialog: null
    readonly property bool dialogOpen: backupWindow.folderDialog !== null && backupWindow.folderDialog.visible

    // The form was accepted.
    signal submitted()
    // A new form with these properties is to take this one's place.
    signal replaced(var properties)

    flags: Qt.Dialog | Qt.CustomizeWindowHint | Qt.WindowTitleHint | Qt.WindowCloseButtonHint
    modality: Qt.ApplicationModal
    title: qsTranslate("BitcoinGUI", "Backup Wallet")
    width: minimumWidth
    height: minimumHeight
    // Qt 6.4 draws its folder dialog inside the form, 600 by 400 at least.
    minimumWidth: backupWindow.copying ? 480 : 640
    minimumHeight: Math.max(backupWindow.copying ? 160 : 480, content.implicitHeight)
    color: MMPTheme.headerColor

    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    function save() {
        if (WalletBackup.submit(backupWindow.requestId, walletField.text, secondField.text)) backupWindow.submitted()
    }

    function useFolder(folder) {
        WalletBackup.setFolder(backupWindow.requestId, folder, walletField.text, secondField.text)
        backupWindow.replaced({})
    }

    function chooseFolder() {
        const started = WalletBackup.startFolder(walletField.text)
        const dialog = backupWindow.folderComponent.createObject(content, { currentFolder: started })
        dialog.accepted.connect(function() { backupWindow.useFolder(dialog.selectedFolder) })
        dialog.rejected.connect(function() {
            const moved = WalletBackup.localFolder(dialog.currentFolder) !== WalletBackup.localFolder(started)
            backupWindow.replaced({
                walletText: walletField.text,
                secondText: secondField.text,
                offeredFolder: moved ? dialog.currentFolder : ""
            })
        })
        backupWindow.folderDialog = dialog
        dialog.open()
        if (!dialog.visible) console.warn("BackupWindow: the folder dialog did not open")
    }

    // Qt sends the dialog's rejected() from here.
    function closeFolderDialog() {
        if (backupWindow.dialogOpen) backupWindow.folderDialog.close()
    }

    Component.onCompleted: {
        if (backupWindow.copying) return
        const component = Qt.createComponent(backupWindow.folderDialogFile)
        if (component.status === Component.Ready) {
            backupWindow.folderComponent = component
        } else {
            console.warn("BackupWindow: no folder dialog: " + component.errorString())
        }
    }

    // Closing the form cancels the backup, or only the folder dialog while
    // that is open. Closing the progress asks the copy to stop, and the window
    // stays until it has. After a quit was made every close is accepted.
    onClosing: (close) => {
        if (Shell.quitRequested) return
        close.accepted = !backupWindow.dialogOpen && !backupWindow.copying
        if (backupWindow.dialogOpen) {
            backupWindow.closeFolderDialog()
        } else {
            WalletBackup.cancel(backupWindow.requestId)
        }
    }

    Shortcut {
        sequences: [StandardKey.Cancel]
        onActivated: backupWindow.close()
    }

    Rectangle {
        anchors.fill: parent
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    // Disabled here and not at the window's content item, which holds the
    // folder dialog on Qt 6.4. Qt's own folder dialog does not block its parent
    // window, whatever its modality.
    Column {
        id: content
        width: parent.width
        enabled: !backupWindow.dialogOpen

        Label {
            width: parent.width
            text: backupWindow.title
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
        }

        Column {
            visible: !backupWindow.copying
            width: parent.width
            padding: 15
            spacing: 10

            Text {
                width: parent.width - 30
                text: qsTr("Where should the backup be saved? An existing file is not replaced.")
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }
            Text {
                text: qsTr("Wallet file")
                color: MMPTheme.textColor
            }
            TextField {
                id: walletField
                objectName: "walletField"
                width: parent.width - 30
                focus: true
                text: backupWindow.walletText
                readOnly: WalletBackup.folderOnly
                selectByMouse: true
                onAccepted: backupWindow.save()
            }
            Text {
                text: WalletBackup.settingsInstead ? qsTr("Settings file") : qsTr("Configuration file")
                color: MMPTheme.textColor
            }
            TextField {
                id: secondField
                objectName: "secondField"
                width: parent.width - 30
                text: backupWindow.secondText
                readOnly: WalletBackup.folderOnly
                selectByMouse: true
                onAccepted: backupWindow.save()
            }
            Text {
                objectName: "settingsNote"
                width: parent.width - 30
                visible: WalletBackup.settingsInstead
                text: qsTranslate("BitcoinGUI", "The configuration file belongs to the administrator in this mode; the settings file is backed up instead.")
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }
            Button {
                objectName: "chooseFolderButton"
                visible: backupWindow.folderComponent !== null
                text: qsTr("Choose folder...")
                onClicked: backupWindow.chooseFolder()
            }
            // The path is a text of its own: a button's label would read "&"
            // in it as a mnemonic.
            Text {
                objectName: "offeredFolder"
                width: parent.width - 30
                visible: text !== ""
                text: WalletBackup.localFolder(backupWindow.offeredFolder)
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
                color: MMPTheme.textColor
            }
            Button {
                objectName: "useFolderButton"
                visible: WalletBackup.localFolder(backupWindow.offeredFolder) !== ""
                text: qsTr("Use this folder")
                onClicked: backupWindow.useFolder(backupWindow.offeredFolder)
            }
            Text {
                objectName: "problemText"
                width: parent.width - 30
                visible: text !== ""
                text: WalletBackup.problem
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
                color: MMPTheme.cCarminePink
            }
            Button {
                objectName: "saveButton"
                text: qsTr("Save")
                onClicked: backupWindow.save()
            }
        }

        Column {
            visible: backupWindow.copying
            width: parent.width
            padding: 15
            spacing: 15

            Text {
                objectName: "progressText"
                width: parent.width - 30
                text: WalletBackup.statusText
                textFormat: Text.PlainText
                wrapMode: Text.WrapAnywhere
                color: MMPTheme.textColor
            }
            ProgressBar {
                objectName: "progressBar"
                width: parent.width - 30
                indeterminate: WalletBackup.progress < 0
                value: Math.max(0, WalletBackup.progress)
            }
        }

        Button {
            objectName: "cancelButton"
            x: 15
            text: backupWindow.mnemonicFree(qsTranslate("OptionsDialog", "&Cancel"))
            enabled: !WalletBackup.cancelling
            onClicked: backupWindow.close()
        }
        Item {
            width: 1
            height: 15
        }
    }
}

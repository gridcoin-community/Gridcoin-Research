/*
    Asks where to export the transaction history to, and starts the export: a
    typed path, and Qt's folder dialog where QtQuick.Dialogs is installed. An
    existing file is replaced only after a question.
*/
import QtQuick
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Dialog {
    id: exportDialog
    objectName: "exportDialog"
    title: qsTranslate("TransactionView", "Export Transaction Data")
    width: 560
    closePolicy: exportDialog.choosing ? Popup.NoAutoClose : Popup.CloseOnEscape
    modal: true
    focus: true
    anchors.centerIn: parent
    padding: 15

    background: Rectangle {
        color: MMPTheme.headerColor
        radius: 4
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    header: Label {
        text: exportDialog.title
        textFormat: Text.PlainText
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
    }

    property string problem: ""
    // The folder the user had open when the folder dialog was cancelled. Qt's
    // own dialog returns a folder of its list, never the one that is open.
    property url offeredFolder
    // A property so that a test can name a missing file.
    property string folderDialogFile: "SaveFolderDialog.qml"
    property var folderComponent: null
    property var folderDialog: null
    readonly property bool choosing: exportDialog.folderDialog !== null

    function submit(replace) {
        exportDialog.problem = ""
        switch (TransactionHistory.exportCsv(pathField.text, replace)) {
        case TransactionHistory.ExportStarted:
            exportDialog.close()
            break
        case TransactionHistory.ExportExists:
            // Set here and not bound: exportTarget() looks at the disk.
            replacePrompt.text = qsTr("%1 already exists. Do you want to replace it?").arg(TransactionHistory.exportTarget(pathField.text))
            replacePrompt.open()
            break
        case TransactionHistory.ExportBadPath:
            exportDialog.problem = TransactionHistory.exportFolderOnly
                ? qsTr("Choose a folder for the file.") : qsTr("Enter a full path: the folder and the file name.")
            break
        default:
            exportDialog.problem = qsTr("The export cannot start now. Please try again.")
        }
    }

    function useFolder(folder) {
        const path = TransactionHistory.exportPathIn(folder, pathField.text)
        exportDialog.offeredFolder = ""
        exportDialog.problem = path === "" ? qsTr("That is not a folder on this computer. Choose another one.") : ""
        if (path !== "") pathField.text = path
    }

    function chooseFolder() {
        const started = TransactionHistory.exportFolder(pathField.text)
        const dialog = exportDialog.folderComponent.createObject(content, { currentFolder: started })
        exportDialog.folderDialog = dialog
        dialog.accepted.connect(function() {
            exportDialog.useFolder(dialog.selectedFolder)
            exportDialog.dropFolderDialog()
        })
        dialog.rejected.connect(function() {
            const moved = dialog.currentFolder.toString() !== started.toString()
            const local = TransactionHistory.exportPathIn(dialog.currentFolder, pathField.text) !== ""
            exportDialog.offeredFolder = moved && local ? dialog.currentFolder : ""
            exportDialog.dropFolderDialog()
        })
        dialog.open()
        if (!dialog.visible) {
            console.warn("ExportDialog: the folder dialog did not open")
            exportDialog.dropFolderDialog()
        }
    }

    // A new one is made for each opening.
    function dropFolderDialog() {
        const dialog = exportDialog.folderDialog
        exportDialog.folderDialog = null
        if (dialog) dialog.destroy()
    }

    // The front end hides every window of the application itself. A native
    // folder dialog is none, so it is closed here.
    Connections {
        target: Shell
        function onHideMainRequested() {
            if (exportDialog.folderDialog) exportDialog.folderDialog.close()
        }
    }
    // The page can go with the dialog open.
    Component.onDestruction: if (exportDialog.folderDialog) exportDialog.folderDialog.close()

    onAboutToShow: {
        pathField.text = TransactionHistory.suggestedExportPath()
        exportDialog.problem = ""
        exportDialog.offeredFolder = ""
        if (exportDialog.folderComponent !== null) return
        const component = Qt.createComponent(exportDialog.folderDialogFile)
        if (component.status === Component.Ready) {
            exportDialog.folderComponent = component
        } else {
            console.warn("ExportDialog: no folder dialog: " + component.errorString())
        }
    }
    onOpened: pathField.forceActiveFocus()

    WalletPromptDialog {
        id: replacePrompt
        objectName: "replacePrompt"
        title: exportDialog.title
        onAnswered: (yes) => { if (yes) exportDialog.submit(true) }
    }

    contentItem: Column {
        id: content
        spacing: 10
        // Qt's own folder dialog does not block its parent, whatever its
        // modality.
        enabled: !exportDialog.choosing

        Text {
            width: parent.width
            text: qsTr("Every transaction that the filters show is written to this file, as comma-separated values.")
            wrapMode: Text.Wrap
            color: MMPTheme.textColor
        }
        TextField {
            id: pathField
            objectName: "exportPathField"
            width: parent.width
            color: MMPTheme.textColor
            readOnly: TransactionHistory.exportFolderOnly
            selectByMouse: true
            onAccepted: exportDialog.submit(false)
        }
        Button {
            objectName: "exportFolderButton"
            visible: exportDialog.folderComponent !== null
            text: qsTr("Choose folder...")
            onClicked: exportDialog.chooseFolder()
        }
        // The path is a text of its own: a button's label would read "&" in it
        // as a mnemonic.
        Text {
            objectName: "exportOffered"
            width: parent.width
            visible: text !== ""
            text: TransactionHistory.exportPathIn(exportDialog.offeredFolder, pathField.text)
            textFormat: Text.PlainText
            wrapMode: Text.WrapAnywhere
            color: MMPTheme.textColor
        }
        Button {
            id: useFolderButton
            objectName: "exportUseFolder"
            visible: exportDialog.offeredFolder.toString() !== ""
            text: qsTr("Use this folder")
            onClicked: exportDialog.useFolder(exportDialog.offeredFolder)
        }
        Text {
            objectName: "exportProblem"
            width: parent.width
            visible: text !== ""
            text: exportDialog.problem
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.cCarminePink
        }
    }

    // The buttons carry no button role, so the box does not close the dialog.
    footer: DialogButtonBox {
        enabled: !exportDialog.choosing
        Button {
            objectName: "exportOk"
            text: qsTr("Export")
            onClicked: exportDialog.submit(false)
        }
        Button {
            objectName: "exportCancel"
            text: qsTr("Cancel")
            onClicked: exportDialog.close()
        }
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
            radius: 4
            anchors.margins: 1
        }
    }
}

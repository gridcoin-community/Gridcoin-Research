/*
    The folder dialog of BackupWindow.qml and ExportDialog.qml, which create one
    for each opening and set currentFolder then: Qt applies it only when a dialog is first
    shown. It is a file of its own because QtQuick.Dialogs may not be installed;
    nothing else imports it, so only the folder buttons are then missing.
    The modality stays Qt's default, Qt.WindowModal: on macOS an
    application-modal dialog is not shown by open().
*/
import QtQuick.Dialogs

FolderDialog {
    objectName: "saveFolderDialog"
}

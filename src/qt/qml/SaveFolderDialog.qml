/*
    The folder dialog of BackupWindow.qml, which creates one for each opening
    and sets currentFolder then: Qt applies it only when a dialog is first
    shown. It is a file of its own because QtQuick.Dialogs may not be installed;
    nothing else imports it, so only the folder button is then missing.
    The modality stays Qt's default, Qt.WindowModal: on macOS an
    application-modal dialog is not shown by open().
*/
import QtQuick.Dialogs

FolderDialog {
    objectName: "saveFolderDialog"
}

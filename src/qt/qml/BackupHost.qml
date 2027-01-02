/*
    Hosts the windows of a wallet backup. It answers the WalletBackup
    singleton's signals and decides nothing about a backup itself. Like
    SecurityHost.qml it shows and hides its windows only through the QWindow
    methods, and destroys one only after the handler that ended it.
*/
import QtQuick
import QtQuick.Window
import Gridcoin.Qml

Item {
    id: backupHost
    objectName: "backupHost"

    // The open backup's form or progress, or null.
    property Window backupWindow: null
    // For a test, as in BackupWindow.qml.
    property string folderDialogFile: "SaveFolderDialog.qml"

    function showWindow(w) {
        w.show()
        w.raise()
        if (!Shell.raiseModalWindow()) w.requestActivate()
    }

    function release() {
        const w = backupHost.backupWindow
        if (w === null) return
        backupHost.backupWindow = null
        w.hide()
        Qt.callLater(function() { w.destroy() })
    }

    // Shows a new window in place of the one that is open. A form that had a
    // folder dialog is replaced too: where Qt draws the dialog in a window of
    // its own, that window belongs to the form's and goes only with it, and
    // under some compositors (WSLg) a hidden window stays on screen.
    function open(id, properties) {
        backupHost.release()
        properties.requestId = id
        properties.folderDialogFile = backupHost.folderDialogFile
        const w = windowComponent.createObject(backupHost, properties)
        w.submitted.connect(backupHost.release)
        // Closing the folder dialog at a quit sends this too, and no form may
        // follow then.
        w.replaced.connect(function(next) {
            if (!Shell.quitRequested && w === backupHost.backupWindow) backupHost.open(id, next)
        })
        backupHost.backupWindow = w
        backupHost.showWindow(w)
    }

    Component {
        id: windowComponent
        BackupWindow {}
    }
    Component {
        id: noticeComponent
        SecurityNoticeWindow {}
    }

    // Once Shell.quitRequested is set, no window opens. The backup goes on until
    // the detach, which would only hide a window, and under some compositors
    // (WSLg) a hidden one stays on screen.
    Connections {
        target: WalletBackup
        function onFormRequested(id) {
            if (Shell.quitRequested) return
            backupHost.open(id, {})
        }
        function onCopyStarted(id) {
            if (Shell.quitRequested) return
            backupHost.open(id, { copying: true })
        }
        function onFinished(id, result, title, text) {
            if (backupHost.backupWindow !== null && id === backupHost.backupWindow.requestId) backupHost.release()
            if (text === "" || Shell.quitRequested) return
            const notice = noticeComponent.createObject(backupHost, { caption: title, plainMessage: text, modality: Qt.ApplicationModal })
            notice.dismissed.connect(function() { Qt.callLater(function() { notice.destroy() }) })
            backupHost.showWindow(notice)
        }
    }

    // The front end hides every window of the application itself. A native
    // folder dialog is none, so it is closed here, and its answer is ignored.
    Connections {
        target: Shell
        function onHideMainRequested() {
            const w = backupHost.backupWindow
            backupHost.backupWindow = null
            if (w !== null) w.closeFolderDialog()
        }
    }
}

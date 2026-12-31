/*
    Hosts the wallet's security windows: one passphrase window per request and
    one notice window per notice. It answers the Security singleton's signals
    and shows and hides its windows only through the QWindow methods (show,
    raise, requestActivate, hide), never by writing a window's visibility.
*/
import QtQuick
import QtQuick.Window
import Gridcoin.Qml

Item {
    id: securityHost
    objectName: "securityHost"

    // The live notices, each its own window.
    property var notices: []
    // The open request's passphrase window, or null.
    property Window passphraseWindow: null
    // The file a notice is created from. A property so that a test can name a
    // missing one.
    property string noticeFile: "SecurityNoticeWindow.qml"

    readonly property string busyText: qsTranslate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.")

    // An open modal window blocks a notice that is not modal itself, so it stays
    // above it.
    function showWindow(window) {
        window.show()
        window.raise()
        if (!Shell.raiseModalWindow()) window.requestActivate()
    }

    // Puts the open notices above a main window that was just raised. Returns
    // the last one, for the caller to activate, or null.
    function raiseNotices() {
        var last = null
        for (const n of securityHost.notices) {
            n.show()
            n.raise()
            last = n
        }
        return last
    }

    // Creates and shows a notice with these initial properties, of which
    // caption and requestId are always given. A notice that cannot be created
    // is acknowledged at once: its hold on a quit must not outlive a window
    // that never opened.
    function showNotice(properties) {
        var component = Qt.createComponent(securityHost.noticeFile)
        var notice = component.status === Component.Ready ? component.createObject(securityHost, properties) : null
        if (notice === null) {
            console.warn("SecurityHost: the notice \"" + properties.caption + "\" could not be shown: " + component.errorString())
            Security.acknowledge(properties.requestId)
            return null
        }
        notice.dismissed.connect(function() { securityHost.noticeDismissed(notice) })
        securityHost.notices = securityHost.notices.concat([notice])
        securityHost.showWindow(notice)
        return notice
    }

    // Every notice is acknowledged: Security knows which ones hold a quit and
    // what closing them does. The instance is destroyed after its closing
    // chain has finished.
    function noticeDismissed(notice) {
        securityHost.notices = securityHost.notices.filter(function(n) { return n !== notice })
        Security.acknowledge(notice.requestId)
        Qt.callLater(function() { notice.destroy() })
    }

    // Each request gets its own passphrase window, and a finished request's
    // window is destroyed, not only hidden: under some compositors (WSLg) a
    // hidden top-level window stays on screen until it is destroyed. A cancel
    // finishes the request from inside the window's own closing handler, so,
    // as for a notice, the instance is destroyed after that chain.
    function releasePassphraseWindow() {
        var w = securityHost.passphraseWindow
        if (w === null) return
        securityHost.passphraseWindow = null
        w.hide()
        Qt.callLater(function() { w.destroy() })
    }

    // A further Busy while a Busy notice is open raises that notice.
    function showBusy() {
        for (const n of securityHost.notices) {
            if (n.text === securityHost.busyText) {
                securityHost.showWindow(n)
                return
            }
        }
        securityHost.showNotice({ caption: qsTr("Wallet busy"), text: securityHost.busyText, requestId: 0 })
    }

    function failedCaption(op) {
        if (op === Security.Encrypt) return qsTranslate("AskPassphraseDialog", "Wallet encryption failed")
        if (op === Security.ChangePassphrase) return qsTranslate("AskPassphraseDialog", "Passphrase change failed")
        return qsTranslate("AskPassphraseDialog", "Wallet unlock failed")
    }

    Component {
        id: passphraseComponent
        PassphraseWindow {}
    }

    Connections {
        target: Security
        function onPassphraseRequested(id, op) {
            var w = passphraseComponent.createObject(securityHost)
            securityHost.passphraseWindow = w
            w.prepare(id, op)
            securityHost.showWindow(w)
            w.focusFirstField()
        }
        function onEncryptConfirmationRequested(id) {
            if (securityHost.passphraseWindow === null || id !== securityHost.passphraseWindow.requestId) return
            securityHost.passphraseWindow.showConfirmation()
        }
        // The notices of an ending the user must read are application-modal,
        // set as they are created, before they are shown: otherwise one click
        // on the main window's close button would take the message away.
        function onFinished(id, result, message) {
            var w = securityHost.passphraseWindow
            var own = w !== null && id === w.requestId
            var op = own ? w.op : Security.UnlockStaking
            if (own) securityHost.releasePassphraseWindow()
            switch (result) {
            case Security.Encrypted:
                securityHost.showNotice({ caption: qsTranslate("AskPassphraseDialog", "Wallet encrypted"), text: message, oldBackups: Security.oldBackups, requestId: id, modality: Qt.ApplicationModal })
                break
            case Security.Changed:
                // Its text can name the file of the autounlock helper.
                securityHost.showNotice({ caption: qsTranslate("AskPassphraseDialog", "Wallet encrypted"), plainMessage: message, requestId: id, modality: Qt.ApplicationModal })
                break
            case Security.NotChanged:
                securityHost.showNotice({ caption: qsTranslate("AskPassphraseDialog", "Passphrase change failed"), text: message, requestId: id, modality: Qt.ApplicationModal })
                break
            case Security.Unknown:
                securityHost.showNotice({ caption: securityHost.failedCaption(op), text: message, requestId: id, modality: Qt.ApplicationModal })
                break
            case Security.Failed:
                // An encryption's failure is captioned by its operation. The
                // other two failures, a lock's and that of a request whose
                // lock-state read threw, have no window. A call that threw is
                // logged; a lock that returned false is not.
                if (own) securityHost.showNotice({ caption: securityHost.failedCaption(op), text: message, requestId: id })
                break
            case Security.Busy:
                securityHost.showBusy()
                break
            }
        }
    }

    // The root's rule for the windows it keeps: hide, which sends no close, so
    // no cancel and no acknowledgement follows.
    Connections {
        target: Shell
        function onHideMainRequested() {
            if (securityHost.passphraseWindow !== null) securityHost.passphraseWindow.hide()
            for (const n of securityHost.notices) n.hide()
        }
    }
}

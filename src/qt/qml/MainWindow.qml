/*
    The primary window of the wallet containg the various views and a menu to select from them
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import MMPTheme 1.0
import Gridcoin.Qml
ApplicationWindow {
    id: window
    height: minimumHeight
    minimumHeight: 640
    minimumWidth: 720
    visible: true
    title: qsTr("Gridcoin Wallet") + (ClientStatus.isTestNet ? " " + qsTranslate("BitcoinGUI", "[testnet]") : "")
    opacity: 1

    // Shell.requestClose() hides the window to the tray (and refuses the
    // close) or quits the application. It also refuses the close while the
    // quit is held for a passphrase change or an encryption's message; once the
    // message about how that ended is closed, the application quits by itself,
    // and this window goes with it.
    onClosing: (close) => {
        close.accepted = Shell.requestClose()
    }

    Behavior on opacity {
        NumberAnimation { duration: 1000 }
    }

    UnlockDialog {
        id: unlockDialog
    }

    // The send, fee, result and out-of-sync prompts. They live here, not in a
    // view, so a prompt never closes with the view that asked for it.
    WalletPrompts {
        id: walletPrompts
        objectName: "walletPrompts"
    }

    // It lives here, not in a page, so a page change does not close it.
    SignVerifyDialog {
        id: signVerifyDialog
    }

    // Opens the sign or the verify tab; an empty address leaves the fields as
    // they are. While a prompt is open it does nothing: the dialog would cover
    // the prompt and take the keyboard from its passphrase field.
    function openSignVerify(verify, address) {
        if (unlockDialog.visible || walletPrompts.promptOpen) return
        if (verify) {
            signVerifyDialog.openVerify(address)
        } else {
            signVerifyDialog.openSign(address)
        }
    }

    // The view on show: the path the tab menu last switched to. The loader's
    // source holds a resolved URL, so it is not compared with a path.
    property string currentPath: "OverviewView.qml"

    // Shows the view at `path`. Send asks first while the wallet is out of
    // sync; No puts the tab menu back on the view on show.
    function navigate(path) {
        if (path === window.currentPath) return
        if (path === "SendView.qml" && !ClientStatus.inSync) {
            walletPrompts.askOutOfSync(function () { window.showView(path) },
                                       function () { menu.select(window.currentPath) })
            return
        }
        window.showView(path)
    }

    function showView(path) {
        window.currentPath = path
        loader.source = path
    }

    // Opens a new window from `file`, with `properties` as its initial values,
    // and returns it, or null when it cannot be created. It is created here
    // and not in the view whose button asks for it: a window's bindings and
    // handlers end with the context that created it, and a view's goes when
    // another view is shown. An open modal window stays above it.
    function openWindow(file, properties) {
        const component = Qt.createComponent(file)
        const opened = component.status === Component.Ready ? component.createObject(window, properties) : null
        if (opened === null) {
            console.warn("MainWindow: \"" + file + "\" could not be opened: " + component.errorString())
            return null
        }
        // Closed by the user, it is destroyed once its closing has finished.
        // Hiding it sends no closing signal, so a hidden window is kept. The
        // comparison is false too for a window that has already gone.
        opened.closing.connect(function() {
            Qt.callLater(function() { if (opened.visible === false) opened.destroy() })
        })
        opened.show()
        opened.raise()
        if (!Shell.raiseModalWindow()) opened.requestActivate()
        return opened
    }

    // Shell.ipcGitCommitMismatch is set before this window is created, so the
    // banner reads the property, not the signal.
    BuildMismatchBanner {
        id: buildBanner
        anchors {
            top: parent.top
            left: parent.left
            right: parent.right
        }
    }

    TabMenu{
        id: menu
        objectName: "tabMenu"
        width: 90
        onMenuButtonClicked: (path) => window.navigate(path)
        anchors{
            top: buildBanner.bottom
            bottom: statusBar.top
            left: parent.left
        }
    }

    Loader {
        id: loader
        objectName: "viewLoader"
        source: "OverviewView.qml"
        anchors {
            top: buildBanner.bottom
            bottom: statusBar.top
            right: parent.right
            left: menu.right
        }
    }

    // A view asks for another view by its path; the tab menu switches to it. An
    // address page asks to sign with, or verify against, its current address.
    Connections {
        target: loader.item
        ignoreUnknownSignals: true
        function onNavigateRequested(path) { menu.select(path) }
        function onSignRequested(address) { window.openSignVerify(false, address) }
        function onVerifyRequested(address) { window.openSignVerify(true, address) }
    }

    // An accepted URI has filled the send page: switch to it. The root shows
    // the window.
    Connections {
        target: SendCoins
        function onUriAccepted() {
            menu.select("SendView.qml")
        }
    }

    // A URI dropped on the window takes the path a received URI takes.
    DropArea {
        anchors.fill: parent
        onDropped: (drop) => {
            for (var i = 0; i < drop.urls.length; ++i) {
                SendCoins.acceptUri(drop.urls[i].toString())
            }
        }
    }

    Shortcut {
        sequence: "Ctrl+Shift+M"
        onActivated: WalletSummary.setMaskValues(!WalletSummary.maskValues)
    }
    StatusFooter {
        id: statusBar
        height: 24
        anchors {
            left: parent.left
            right: parent.right
            bottom: parent.bottom
        }
    }
}

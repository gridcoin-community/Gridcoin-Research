/*
    The primary window of the wallet containg the various views and a menu to select from them
*/
import QtQml.Models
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
    title: qsTr("Gridcoin Wallet") + (ClientStatus.isTestNet ? " " + qsTranslate("BitcoinGUI", "[testnet]") : "")
    opacity: 1

    // Both set by the root, which makes the window.
    property ShellActions shellActions: null
    property bool nativeMenuBar: false

    // Shell.requestClose() minimizes the window or hides it to the tray (and
    // refuses the close) or quits the application. It also refuses the close
    // while it asks whether to exit, and while the quit is held for a
    // passphrase change or an encryption's message; once the message about how
    // that ended is closed, the application quits by itself, and this window
    // goes with it.
    onClosing: (close) => {
        close.accepted = Shell.requestClose()
    }

    // Deferred: the signal can come from inside the call that minimizes the
    // window.
    onVisibilityChanged: {
        if (window.visibility === Window.Minimized) Qt.callLater(window.hideIfMinimized)
    }

    function hideIfMinimized() {
        if (window.visibility === Window.Minimized && Shell.hidesWhenMinimized()) window.hide()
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

    // As a click on the tab menu's Settings entry.
    function showOptions() {
        menu.select("SettingsView.qml")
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
        // comparison holds too for a window that has already gone.
        opened.closing.connect(function() {
            Qt.callLater(function() {
                if (opened.visible !== false) return
                // Forgotten now: the object itself goes only later.
                if (opened === window.debugWindow) window.debugWindow = null
                opened.destroy()
            })
        })
        opened.show()
        window.raiseOpened(opened)
        return opened
    }

    // Raises a window that openWindow() opened, below an open modal window.
    function raiseOpened(opened) {
        opened.raise()
        if (!Shell.raiseModalWindow()) opened.requestActivate()
    }

    // The debug window, or null while there is none. There is one at most.
    property Window debugWindow: null

    // Shows the debug window on `tab`, one of its currentTab values: the one
    // that is open, or else a new one.
    function openDebugWindow(tab) {
        if (window.debugWindow === null) {
            window.debugWindow = window.openWindow("DebugConsoleWindow.qml", { initialTab: tab })
            return
        }
        window.debugWindow.showTab(tab)
        if (!window.debugWindow.visible || window.debugWindow.visibility === Window.Minimized) {
            window.debugWindow.showNormal()
        }
        window.raiseOpened(window.debugWindow)
    }

    // Whether a modal dialog is open inside the window: a wallet prompt, the
    // unlock dialog or one of the view on show. A menu is not modal.
    function promptOpen() {
        if (unlockDialog.visible) return true
        for (const item of [walletPrompts, loader.item]) {
            if (item === null) continue
            for (let i = 0; i < item.resources.length; ++i) {
                const child = item.resources[i]
                if (child.modal === true && child.visible) return true
            }
        }
        return false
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
        shellActions: window.shellActions
        appMenuShown: !window.nativeMenuBar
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

    // A view asks for another view by its path; the tab menu switches to it.
    Connections {
        target: loader.item
        ignoreUnknownSignals: true
        function onNavigateRequested(path) { menu.select(path) }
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

    // In an item: Qt holds back the shortcuts of an item, and not those of the
    // window itself, while a popup such as a wallet prompt is open.
    Item {
        // Alt+1 to Alt+6 open the pages in the tab menu's order. Alt+7 is the
        // lock button's, in TabMenu.qml.
        Instantiator {
            model: 6
            delegate: Shortcut {
                required property int index
                sequence: "Alt+" + (index + 1)
                onActivated: menu.select(menu.pathAt(index))
            }
        }

        Shortcut {
            sequence: "Ctrl+Q"
            onActivated: window.shellActions.exit.trigger()
        }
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

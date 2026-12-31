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

    // A poll window asks for the passphrase itself.
    UnlockDialog {
        id: unlockDialog
        accepts: function (id) { return id !== PollActions.unlockId }
    }

    // The send, fee, remove, result and out-of-sync prompts. They live here, not in a
    // view, so a prompt never closes with the view that asked for it.
    WalletPrompts {
        id: walletPrompts
        objectName: "walletPrompts"
    }

    // The view on show: the path last passed to showView(), a tab's or a
    // page's. The loader's source holds a resolved URL, so it is not compared
    // with a path.
    property string currentPath: "OverviewView.qml"
    // The tab last shown. Its entry stays marked while a page, a view without
    // a tab, is on show.
    property string tabPath: "OverviewView.qml"
    // The views goBack() returns to, the last one last. Empty while a tab's
    // view is on show.
    property var backStack: []

    // Shows the tab's view at `path`. Send asks first while the wallet is out
    // of sync; No leaves the view as it is and marks the last tab again. The
    // polls need the sync, so their view does not open without it.
    function navigate(path) {
        if (path === window.currentPath) return
        if (path === "SendView.qml" && !ClientStatus.inSync) {
            walletPrompts.askOutOfSync(function () { window.showTab(path) },
                                       function () { menu.highlight(window.tabPath) })
            return
        }
        if (path === "PollView.qml" && !ClientStatus.inSync) {
            walletPrompts.showResult(qsTranslate("BitcoinGUI", "Wallet Not In Sync"),
                                     qsTranslate("BitcoinGUI", "The wallet must be in sync to access the voting system. Please wait for synchronization to complete."))
            menu.highlight(window.tabPath)
            return
        }
        window.showTab(path)
    }

    function showTab(path) {
        window.backStack = []
        window.tabPath = path
        window.showView(path)
    }

    // Shows a page over the view on show, which goBack() returns to.
    function openPage(path) {
        if (path === window.currentPath) return
        window.backStack = window.backStack.concat([window.currentPath])
        window.showView(path)
    }

    // Leaves a page for the view it was opened from. Nothing is asked: the
    // user was there already.
    function goBack() {
        if (window.backStack.length === 0) return
        var path = window.backStack[window.backStack.length - 1]
        window.backStack = window.backStack.slice(0, -1)
        window.showView(path)
    }

    function showView(path) {
        // Details asked for on the pool page open no page once it was left.
        if (window.currentPath === "PsgtPoolView.qml") PsgtPool.dropDetails()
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

    // A view asks for another view by its path: the tab menu switches to a
    // tab's, and a page opens over the view on show. A page asks to go back.
    Connections {
        target: loader.item
        ignoreUnknownSignals: true
        function onNavigateRequested(path) { menu.select(path) }
        function onPageRequested(path) { window.openPage(path) }
        function onBackRequested() { window.goBack() }
    }

    // An accepted URI has filled the send page: switch to it. The root shows
    // the window.
    Connections {
        target: SendCoins
        function onUriAccepted() {
            menu.select("SendView.qml")
        }
    }

    // An action of the Multisign page has ended. While its page is on show the
    // page's status line says so; otherwise it is told here.
    Connections {
        target: PsgtWorkbench
        function onActionFinished(title, text) {
            if (window.currentPath !== "MultisignView.qml") walletPrompts.showResult(title, text)
        }
    }

    // The Multisign page has a pooled PSGT to show.
    Connections {
        target: PsgtPool
        function onDetailsReady() { window.openPage("MultisignView.qml") }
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

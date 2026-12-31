/*
A root qml item that allows for the managment of windows, menu bar/tray icon managment
Acts as the parent item for windows. This is to prevent unwanted garbage collection
*/
import QtQuick
import QtQuick.Window
import QtQml
import Qt.labs.platform
import Gridcoin.Qml
import MMPTheme 1.0
Item {
    id: root

    property MainWindow mainWindow: null
    property AboutWindow aboutWindow: null
    property var splashWindow: null
    property var onboardingWindow: null

    // Core messages wait here in arrival order; one is shown at a time.
    property var coreMessages: []
    // The message on screen, or null.
    property var currentMessage: null
    // The window of the current message, or of the last dismissed one until
    // showNextCoreMessage() destroys it.
    property var coreMessageWindow: null
    // The open exit question, or null. The file is a property so that a test
    // can name one that does not load.
    property var confirmExitWindow: null
    property string confirmExitFile: "ConfirmExitWindow.qml"
    // The same for the question before a blockchain reset.
    property var confirmResetWindow: null
    property string confirmResetFile: "ConfirmResetWindow.qml"
    // Whether the menus are in the menu bar of macOS. Not read-only, so that a
    // test can set it.
    property bool nativeMenuBar: Qt.platform.os === "osx"

    // The stored theme. The root loads before the models attach, so this
    // first shows the default and then follows Settings.appliedTheme, at
    // attach and at each Apply that changes the stored theme.
    Binding {
        target: MMPTheme
        property: "theme"
        value: Settings.appliedTheme === "light" ? MMPTheme.lightTheme : MMPTheme.darkTheme
    }

    // The splash may already be active when the root loads: the front end
    // creates it before it loads the root.
    Component.onCompleted: {
        if (Splash.active && !Splash.finished) showSplashScreen()
    }

    Connections {
        target: Splash
        function onActiveChanged() {
            if (Splash.active && !Splash.finished) showSplashScreen()
        }
    }
    Connections {
        target: Shell
        function onShowMainRequested(minimized) {
            // A quit was requested first: the process is about to exit.
            if (Shell.quitRequested) return
            if (minimized) {
                showMainWindowMinimized()
            } else {
                showMainWindow()
            }
        }
        function onHideMainRequested() {
            // Every window the root keeps: Qt's quit closes none of them, and
            // no event loop runs for the rest of the teardown.
            if (mainWindow) mainWindow.hide()
            if (aboutWindow) aboutWindow.hide()
            if (coreMessageWindow) coreMessageWindow.hide()
            if (confirmExitWindow) confirmExitWindow.hide()
            if (confirmResetWindow) confirmResetWindow.hide()
            if (splashWindow) splashWindow.hide()
            if (onboardingWindow) onboardingWindow.hide()
        }
        function onHideToTrayRequested() {
            if (mainWindow) mainWindow.hide()
        }
        function onMinimizeRequested() {
            Shell.minimizeWindow()
        }
        function onExitConfirmationRequested() {
            showConfirmExitWindow()
        }
        function onExitConfirmationClosed() {
            const answered = confirmExitWindow
            confirmExitWindow = null
            destroyQuestion(answered)
        }
        function onResetConfirmationRequested() {
            showConfirmResetWindow()
        }
        function onResetConfirmationClosed() {
            const answered = confirmResetWindow
            confirmResetWindow = null
            destroyQuestion(answered)
        }
        function onCoreMessage(caption, message, modal) {
            // The front end wrote a modal message to the log when it was
            // posted; a non-modal one is logged here, so each is logged once.
            if (!modal) console.warn("core message: " + caption + ": " + message)
            coreMessages = coreMessages.concat([{ caption: caption, message: message, modal: modal }])
            Qt.callLater(showNextCoreMessage)
        }
    }

    // An accepted URI has filled the send page, and the main window switches to
    // it. The window is brought back here, below what is open.
    Connections {
        target: SendCoins
        function onUriAccepted() {
            // A quit was requested first, as for the tray.
            if (Shell.quitRequested) return
            if (mainWindow) showMainWindow()
        }
    }

    // The wallet's passphrase window and its notices. It hides its own windows
    // on Shell.hideMainRequested, as the root does.
    SecurityHost {
        id: securityHost
    }

    // The windows of a wallet backup, by the same rule. Each is modal, so
    // Shell.raiseModalWindow() keeps it above the main window.
    BackupHost {
        id: backupHost
    }

    SystemTrayIcon {
        id: trayIcon
        objectName: "trayIcon"
        visible: true
        // The Widgets pictures and text. The network is known only once the
        // models are attached.
        icon.source: ClientStatus.isTestNet ? "qrc:/images/gridcoin_testnet" : "qrc:/images/gridcoin"
        tooltip: qsTranslate("BitcoinGUI", "Gridcoin client")
                 + (ClientStatus.isTestNet ? " " + qsTranslate("BitcoinGUI", "[testnet]") : "")
        onActivated: (reason) => {
            if (reason !== SystemTrayIcon.Trigger || !shellActions.toggleWindow.enabled) return
            // On macOS the same click opens the menu, so it must not hide the
            // window; the menu's Show / Hide does.
            if (nativeMenuBar) {
                showMainWindow()
            } else {
                shellActions.toggleWindow.trigger()
            }
        }
        menu: Menu {
            TrayMenuItem {
                entry: shellActions.toggleWindow
                onTriggered: entry.trigger()
            }
            MenuSeparator {}
            TrayMenuItem {
                entry: shellActions.send
                onTriggered: runFromTray(entry)
            }
            TrayMenuItem {
                entry: shellActions.receive
                onTriggered: runFromTray(entry)
            }
            MenuSeparator {}
            TrayMenuItem {
                entry: shellActions.options
                onTriggered: runFromTray(entry)
            }
            TrayMenuItem {
                entry: shellActions.debugWindow
                onTriggered: runFromTray(entry)
            }
            MenuSeparator {}
            TrayMenuItem {
                id: trayQuit
                entry: shellActions.exit
                onTriggered: entry.trigger()
            }
        }
    }

    // One of the shell's actions in the tray's menu. As in the Widgets front
    // end, the tray offers none until the main window has been shown.
    component TrayMenuItem: MenuItem {
        // Null until the binding that sets it has run.
        property var entry: null
        role: MenuItem.NoRole
        text: entry ? entry.text : ""
        enabled: Shell.shown && entry !== null && entry.enabled
    }

    ShellActions {
        id: shellActions
        onPageRequested: (path) => {
            if (bringMainWindowBack()) mainWindow.showPage(path)
        }
        onToggleWindowRequested: {
            if (!Shell.toggleWindow()) showMainWindow()
        }
        onDebugWindowRequested: {
            if (bringMainWindowBack()) mainWindow.openDebugWindow("information")
        }
        // An open modal window is raised instead: what it waits for comes first.
        // A send that waits for its confirmation is a prompt in the main window.
        onBlockchainResetRequested: {
            if (bringMainWindowBack() && !Shell.raiseModalWindow()) Shell.requestBlockchainReset()
        }
        onAboutRequested: showAboutWindow()
    }

    Loader {
        id: nativeMenuBarLoader
        objectName: "nativeMenuBarLoader"
        active: root.nativeMenuBar
        sourceComponent: nativeMenuBarComponent
    }

    // One of the shell's actions in the menu bar. The role is always named: Qt
    // would else guess one from the text and move the entry.
    component NativeMenuItem: MenuItem {
        // Null until the binding that sets it has run.
        property var entry: null
        role: MenuItem.NoRole
        text: entry ? entry.text : ""
        enabled: entry !== null && entry.enabled
        checkable: entry !== null && entry.checkable
        checked: entry !== null && entry.checked
        onTriggered: entry.trigger()
    }

    Component {
        id: nativeMenuBarComponent
        MenuBar {
            Menu {
                title: qsTranslate("BitcoinGUI", "&File")
                NativeMenuItem {
                    objectName: "backupMenuItem"
                    entry: shellActions.backup
                }
                MenuSeparator {}
                NativeMenuItem { entry: shellActions.resetBlockchain }
                MenuSeparator {}
                NativeMenuItem {
                    entry: shellActions.exit
                    role: MenuItem.QuitRole
                }
            }
            Menu {
                title: qsTranslate("BitcoinGUI", "&Settings")
                NativeMenuItem { entry: shellActions.encrypt }
                NativeMenuItem { entry: shellActions.changePassphrase }
                NativeMenuItem {
                    entry: shellActions.unlock
                    visible: shellActions.unlock.enabled
                }
                NativeMenuItem {
                    entry: shellActions.lock
                    visible: shellActions.lock.enabled
                }
                MenuSeparator {}
                NativeMenuItem {
                    entry: shellActions.options
                    role: MenuItem.PreferencesRole
                }
                NativeMenuItem { entry: shellActions.openConfigFile }
                MenuSeparator {}
                NativeMenuItem { entry: shellActions.maskValues }
            }
            Menu {
                title: qsTranslate("BitcoinGUI", "&Community")
                NativeMenuItem { entry: shellActions.blockExplorer }
                NativeMenuItem { entry: shellActions.exchange }
                NativeMenuItem { entry: shellActions.boincStatistics }
                NativeMenuItem { entry: shellActions.chat }
                MenuSeparator {}
                NativeMenuItem { entry: shellActions.website }
            }
            Menu {
                title: qsTranslate("BitcoinGUI", "&Help")
                NativeMenuItem { entry: shellActions.wiki }
                NativeMenuItem { entry: shellActions.faq }
                NativeMenuItem { entry: shellActions.guides }
                MenuSeparator {}
                NativeMenuItem { entry: shellActions.debugWindow }
                MenuSeparator {}
                NativeMenuItem {
                    entry: shellActions.about
                    role: MenuItem.AboutRole
                }
            }
        }
    }

    // For an entry that shows something in the main window or above it: the menu
    // bar is there while the window is hidden or minimized. False when there is
    // no window to use, or while a prompt is open in it: the page behind the
    // prompt stays until the user has answered.
    function bringMainWindowBack() {
        if (Shell.quitRequested || mainWindow === null) return false
        if (!mainWindow.visible || mainWindow.visibility === Window.Minimized) showMainWindow()
        return !mainWindow.promptOpen()
    }

    // For the tray's entries: the main window comes to the front first. Under an
    // open modal window that is all: nothing changes behind it. The same holds
    // for a prompt inside the main window: see bringMainWindowBack().
    function runFromTray(action) {
        if (action.enabled && showMainWindow()) action.trigger()
    }

    function showSplashScreen() {
        if (splashWindow) return
        var component = Qt.createComponent("SplashScreen.qml")
        splashWindow = component.createObject(root)
        splashWindow.show()
    }

    // The main window's state is changed only through the QWindow methods:
    // Qt 6.7 and later defer a QML property write that shows or minimizes a
    // window whose parent is this Item, which is in no window itself.
    // Returns false when a modal window is open, which then has the focus.
    function showMainWindow() {
        createMainWindow()
        Shell.restoreWindow()
        mainWindow.raise()
        // Three stay above it: the core message on screen, restored if it was
        // minimized, the wallet's notices and, last, the modal window that
        // blocks the others. Only the last one raised is activated: X11
        // activates a window that is being shown once it has appeared, which
        // is after the raises here.
        let active = mainWindow
        if (coreMessageWindow !== null && coreMessageWindow.visible) {
            if (coreMessageWindow.visibility === Window.Minimized) coreMessageWindow.showNormal()
            coreMessageWindow.raise()
            active = coreMessageWindow
        }
        const notice = securityHost.raiseNotices()
        if (notice !== null) active = notice
        if (Shell.raiseModalWindow()) return false
        active.requestActivate()
        return true
    }

    function showMainWindowMinimized() {
        createMainWindow()
        // Straight to the tray, never minimized: see ShellAdapter::requestClose().
        if (Shell.hidesWhenMinimized()) return
        Shell.minimizeWindow()
        mainWindow.setVisible(true)
    }

    function createMainWindow() {
        if (!mainWindow) {
            var component = Qt.createComponent("MainWindow.qml")
            mainWindow = component.createObject(root, {
                objectName: "mainWindow",
                shellActions: shellActions,
                nativeMenuBar: Qt.binding(function() { return root.nativeMenuBar })
            })
            Shell.prepareWindow(mainWindow)
        }
    }

    // Runs only through Qt.callLater, so a window is created only after the
    // previous one's close has finished.
    function showNextCoreMessage() {
        // The current message was dismissed: destroy its window.
        if (currentMessage === null && coreMessageWindow !== null) {
            coreMessageWindow.hide()
            coreMessageWindow.destroy()
            coreMessageWindow = null
        }
        // After a quit no queued message is shown; each is already in the log.
        if (Shell.quitRequested) {
            coreMessages = []
            return
        }
        if (currentMessage !== null) return
        if (coreMessages.length === 0) {
            // The last message is closed. A modal window it covered may be
            // below the main window by now, brought back meanwhile.
            Shell.raiseModalWindow()
            return
        }
        currentMessage = coreMessages[0]
        coreMessages = coreMessages.slice(1)
        var component = Qt.createComponent("CoreMessageWindow.qml")
        // The modality is an initial property: Qt registers a modal window
        // only when it is shown.
        coreMessageWindow = component.createObject(root, {
            caption: currentMessage.caption,
            text: currentMessage.message,
            modalMessage: currentMessage.modal
        })
        coreMessageWindow.dismissed.connect(coreMessageDismissed)
        coreMessageWindow.show()
        coreMessageWindow.raise()
        // An open modal window blocks a message that is not modal itself, so
        // it stays above it. A modal message is the last one opened.
        if (!Shell.raiseModalWindow()) coreMessageWindow.requestActivate()
    }

    function coreMessageDismissed() {
        currentMessage = null
        Qt.callLater(showNextCoreMessage)
    }

    // Without its window nobody could answer the question, and the close button
    // would do nothing, so it is then answered with Yes.
    function showConfirmExitWindow() {
        if (confirmExitWindow !== null) {
            Shell.raiseModalWindow()
            return
        }
        var component = Qt.createComponent(confirmExitFile)
        confirmExitWindow = component.status === Component.Ready ? component.createObject(root) : null
        if (confirmExitWindow === null) {
            console.warn("WindowManager: the exit question could not be shown: " + component.errorString())
            Shell.answerExitConfirmation(true)
            return
        }
        confirmExitWindow.show()
        confirmExitWindow.raise()
        if (!Shell.raiseModalWindow()) confirmExitWindow.requestActivate()
    }

    // Without its window the question is answered No: only a user who read it
    // may have the data deleted.
    function showConfirmResetWindow() {
        if (confirmResetWindow !== null) {
            Shell.raiseModalWindow()
            return
        }
        var component = Qt.createComponent(confirmResetFile)
        confirmResetWindow = component.status === Component.Ready ? component.createObject(root) : null
        if (confirmResetWindow === null) {
            console.warn("WindowManager: the blockchain reset question could not be shown: " + component.errorString())
            Shell.answerBlockchainReset(false)
            return
        }
        confirmResetWindow.show()
        confirmResetWindow.raise()
        if (!Shell.raiseModalWindow()) confirmResetWindow.requestActivate()
    }

    // Destroys an answered question as SecurityHost.qml destroys its windows,
    // and after the window's own closing handler, which can be the caller. Null
    // when its window could not be created.
    function destroyQuestion(answered) {
        if (answered === null) return
        answered.hide()
        Qt.callLater(function() {
            answered.destroy()
            // Another modal window it covered may be below the main window.
            if (!Shell.quitRequested) Shell.raiseModalWindow()
        })
    }

    function showOnboardingWindow() {
        var component = Qt.createComponent("OnboardingWindow.qml")
        onboardingWindow = component.createObject(root)
        onboardingWindow.onboardingFinished.connect(showMainWindow)
        onboardingWindow.show()
    }

    function showAboutWindow() {
        if (!aboutWindow) {
            var component = Qt.createComponent("AboutWindow.qml")
            aboutWindow = component.createObject(root)
            aboutWindow.onClosing.connect(function(){
                aboutWindow = null
            })
        }
        aboutWindow.show()
        aboutWindow.raise()
        if (!Shell.raiseModalWindow()) aboutWindow.requestActivate()
    }
}

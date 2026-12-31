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
            if (splashWindow) splashWindow.hide()
            if (onboardingWindow) onboardingWindow.hide()
        }
        function onHideToTrayRequested() {
            if (mainWindow) mainWindow.hide()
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
        icon.source: "qrc:/icons/logos/ic_logo_app_gradient_white.svg"
        onActivated: (reason) => {
            if (reason === SystemTrayIcon.Trigger && Shell.shown && !Shell.quitRequested) showMainWindow()
        }
        menu: Menu {
            MenuItem {
                objectName: "traySignMessage"
                text: qsTranslate("BitcoinGUI", "Sign &message...")
                enabled: Shell.shown
                onTriggered: showSignVerify(false)
            }
            MenuItem {
                objectName: "trayVerifyMessage"
                text: qsTranslate("BitcoinGUI", "&Verify message...")
                enabled: Shell.shown
                onTriggered: showSignVerify(true)
            }
            MenuItem {
                id: trayQuit
                text: qsTr("Quit")
                // As in the Widgets front end, the tray offers no action until
                // the main window has been shown.
                enabled: Shell.shown
                onTriggered: Qt.quit()
            }
        }
    }
    MenuBar {
        Menu {
            title: qsTr("File")
            MenuItem {
                objectName: "backupMenuItem"
                text: qsTranslate("BitcoinGUI", "&Back Up Wallet and Settings...")
                enabled: WalletSummary.encryptionStatusKnown
                onTriggered: WalletBackup.start()
            }
            MenuItem {
                text: qsTr("Export")
                enabled: false
            }
            MenuItem { text: qsTr("Snapshot Download")}
            MenuItem {text: qsTr("Export")}
            Menu {
                objectName: "signMenu"
                title: qsTranslate("BitcoinGUI", "Sign &message")
                MenuItem {
                    objectName: "fileSignMessage"
                    text: qsTranslate("BitcoinGUI", "Sign &message...")
                    enabled: Shell.shown
                    onTriggered: showSignVerify(false)
                }
                MenuItem {
                    objectName: "fileVerifyMessage"
                    text: qsTranslate("BitcoinGUI", "&Verify message...")
                    enabled: Shell.shown
                    onTriggered: showSignVerify(true)
                }
            }
            MenuItem {
                id: aboutMenuItem
                role: MenuItem.AboutRole
                text: qsTr("About")
                enabled: Shell.shown
                onTriggered: showAboutWindow()
            }
        }
        // The Widgets front end's Settings menu: Encrypt while unencrypted,
        // Change Passphrase once encrypted, Unlock while locked, Lock while
        // unlocked.
        Menu {
            id: settingsMenu
            title: qsTranslate("BitcoinGUI", "&Settings")
            MenuItem {
                objectName: "encryptMenuItem"
                text: qsTranslate("BitcoinGUI", "&Encrypt Wallet...")
                enabled: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus === WalletSummary.Unencrypted
                onTriggered: Security.requestEncrypt()
            }
            MenuItem {
                objectName: "changePassphraseMenuItem"
                text: qsTranslate("BitcoinGUI", "&Change Passphrase...")
                enabled: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus !== WalletSummary.Unencrypted
                onTriggered: Security.requestChangePassphrase()
            }
            MenuItem {
                objectName: "unlockMenuItem"
                text: qsTranslate("BitcoinGUI", "&Unlock Wallet...")
                visible: WalletSummary.encryptionStatusKnown && WalletSummary.encryptionStatus === WalletSummary.Locked
                onTriggered: Security.requestStakingUnlock()
            }
            MenuItem {
                objectName: "lockMenuItem"
                text: qsTranslate("BitcoinGUI", "&Lock Wallet")
                visible: WalletSummary.encryptionStatusKnown
                         && (WalletSummary.encryptionStatus === WalletSummary.Unlocked
                             || WalletSummary.encryptionStatus === WalletSummary.UnlockedForStakingOnly)
                onTriggered: Security.lock()
            }
        }
        Menu {
            id: editMenu
            title: qsTr("&Edit")
        }
        Menu {
            id: viewMenu
            title: qsTr("&View")
        }
        Menu {
            id: helpMenu
            title: qsTr("&Help")
        }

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
    // Returns true when the main window is the one activated.
    function showMainWindow() {
        createMainWindow()
        // setVisible(true) keeps a maximized window maximized; show() would
        // restore it to its normal size.
        if (mainWindow.visibility === Window.Minimized) {
            mainWindow.showNormal()
        } else {
            mainWindow.setVisible(true)
        }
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
        return active === mainWindow
    }

    // Brings the main window back and opens its sign or verify tab, unless
    // showMainWindow() activated another window: that one has the keyboard,
    // and a field here would get it when it closes. Nothing happens before the
    // main window was first shown, or once Shell.quitRequested is set.
    function showSignVerify(verify) {
        if (!Shell.shown || Shell.quitRequested) return
        if (showMainWindow()) mainWindow.openSignVerify(verify, "")
    }

    function showMainWindowMinimized() {
        createMainWindow()
        mainWindow.showMinimized()
    }

    function createMainWindow() {
        if (!mainWindow) {
            var component = Qt.createComponent("MainWindow.qml")
            mainWindow = component.createObject(root, { objectName: "mainWindow" })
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

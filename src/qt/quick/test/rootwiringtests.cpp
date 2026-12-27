// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "rootwiringtests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "windowtestutil.h"

#include <qt/guifrontend.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/splashadapter.h>

#include <QCoreApplication>
#include <QDebug>
#include <QEvent>
#include <QFile>
#include <QGuiApplication>
#include <QIODevice>
#include <QMetaObject>
#include <QPointer>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRect>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QWindow>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <thread>
#include <utility>

//!
//! \file rootwiringtests.cpp
//! \brief The carried root, WindowManager.qml, wired to Gridcoin.Qml: its
//! splash, main window, tray, core messages and quit, driven through the real
//! QmlFrontEnd. Under QApplication, QCoreApplication::quit() and a posted quit
//! event close only top-level widgets: no quit closes or consults a QML window,
//! so the root's close handler sees only the closes of its own windows.
//!

namespace {

using namespace std::chrono_literals;
using qml_test::LoopReturns;
using qml_test::NoQuitOnLastWindow;
using qml_test::ReapPool;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! Every message text Qt's message handler receives while CollectMessage is
//! installed; the previous handler still gets each message.
QStringList g_messages;
QtMessageHandler g_previous_handler = nullptr;

void CollectMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    g_messages << message;
    if (g_previous_handler) g_previous_handler(type, context, message);
}

//! A window the root holds in the QML property `name`, or null.
QQuickWindow* RootWindow(QmlFrontEnd& fe, const char* name)
{
    QObject* root = fe.rootObject();
    return root ? qobject_cast<QQuickWindow*>(root->property(name).value<QObject*>()) : nullptr;
}

//! The window of the core message on screen. Each message has its own window,
//! so callers read it afresh at each check.
QQuickWindow* MessageWindow(QmlFrontEnd& fe)
{
    return RootWindow(fe, "coreMessageWindow");
}

//! True while the message window is visible and shows this caption.
bool Showing(QmlFrontEnd& fe, const char* caption)
{
    QQuickWindow* window = MessageWindow(fe);
    return window && window->isVisible() && window->property("caption").toString() == QLatin1String(caption);
}

//! Clicks the message window's OK button: emits its clicked() signal.
bool ClickOk(QmlFrontEnd& fe)
{
    QQuickWindow* window = MessageWindow(fe);
    QObject* ok = window ? window->findChild<QObject*>(QStringLiteral("coreMessageOk")) : nullptr;
    return ok && QMetaObject::invokeMethod(ok, "clicked");
}

//! A core message, as the core bridge's slot delivers it to the shell.
void Notify(QmlFrontEnd& fe, const char* caption, const char* message, bool modal)
{
    fe.provider().shell().notifyCoreMessage(QString::fromLatin1(caption), QString::fromLatin1(message), modal);
}

//! Evaluates `expression` in the root's own context, where the root's ids and
//! imports resolve. `error` holds the engine's message when it fails.
QVariant Evaluate(QmlFrontEnd& fe, const QString& expression, QString& error)
{
    QObject* root = fe.rootObject();
    QQmlExpression expr(QQmlEngine::contextForObject(root), root, expression);
    QVariant value = expr.evaluate();
    error = expr.hasError() ? expr.error().toString() : QString();
    return value;
}

//! The front end's construct(), as GuiMain calls it, returning the core
//! bridge. If construct() throws, the throw is logged and nullptr returned,
//! so the test fails on its own root check instead of the exception ending
//! the test binary.
QObject* Construct(QmlFrontEnd& fe)
{
    try {
        return fe.construct();
    } catch (const std::exception& e) {
        qWarning().noquote() << "construct() threw:" << e.what();
        return nullptr;
    }
}

//! What GuiMain does before its event loop: the splash, the root, then the
//! main window. False when the root did not load.
bool Start(QmlFrontEnd& fe)
{
    fe.createSplash();
    Construct(fe);
    if (!fe.rootObject()) return false;
    fe.showMain(false);
    return true;
}

//! Two modal messages from a core thread: the thread never waits, and both are
//! shown in turn.
void CoreThreadMessages()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.createSplash();
    QObject* bridge = Construct(fe);
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.showMain(false);

    std::atomic<bool> returned{false};
    CoreMessageDelivery first = CoreMessageDelivery::Blocking;
    CoreMessageDelivery second = CoreMessageDelivery::Blocking;
    bool returned_unpumped = false;
    {
        qml_test::Watchdog dog("coreMessages");
        std::thread poster([&] {
            first = DeliverCoreMessage(bridge, &fe, "c1", "m1", true);
            second = DeliverCoreMessage(bridge, &fe, "c2", "m2", true);
            returned = true;
        });
        // No event is processed here, so a poster that waits for the GUI
        // thread cannot return.
        const auto deadline = std::chrono::steady_clock::now() + 2000ms;
        while (!returned && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        returned_unpumped = returned.load();
        // A poster that waits is released here, so the join cannot hang.
        qml_test::PumpUntil([&] { return returned.load(); }, 2s);
        poster.join();
    }
    QVERIFY2(returned_unpumped, "DeliverCoreMessage waited for the GUI thread");
    QVERIFY(first == CoreMessageDelivery::QueuedAndLogged);
    QVERIFY(second == CoreMessageDelivery::QueuedAndLogged);

    QVERIFY2(qml_test::PumpUntil([&] {
                 return Showing(fe, "c1") && MessageWindow(fe)->property("text").toString() == QStringLiteral("m1");
             }, 2s),
             "the first message was not shown");
    QVERIFY(ClickOk(fe));
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c2"); }, 2s),
             "the second message was not shown after the first was dismissed");
    QVERIFY(ClickOk(fe));
    QVERIFY2(qml_test::PumpUntil([&] { return MessageWindow(fe) == nullptr; }, 2s),
             "the last message's window was not cleared");
}

//! A message closed by its window's close button, not by OK, is dismissed too.
void CloseShowsNext()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "c1", "m1", false);
    Notify(fe, "c2", "m2", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c1"); }, 2s), "the first message was not shown");
    MessageWindow(fe)->close();
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c2"); }, 2s),
             "closing the first message did not show the second");
}

//! After a quit, neither a queued message nor a later one is shown.
void QuitClearsQueue()
{
    std::atomic<int> disconnects{0};
    qml_test::ForwardingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "c1", "m1", false);
    Notify(fe, "c2", "m2", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c1"); }, 2s), "the first message was not shown");
    // Outside the event loop the quit only sets Shell.quitRequested.
    fe.requestQuit();
    MessageWindow(fe)->close();
    qml_test::PumpFor(200ms);
    QVERIFY2(MessageWindow(fe) == nullptr, "a message queued before the quit was shown after it");

    Notify(fe, "q1", "late", true);
    qml_test::PumpFor(200ms);
    QVERIFY2(MessageWindow(fe) == nullptr, "a message posted after the quit was shown");
}

//! One message at a time: arrivals while a message is open wait for it, in
//! arrival order.
void OneAtATime()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "c1", "m1", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c1"); }, 2s), "the first message was not shown");
    MessageWindow(fe)->close();
    Notify(fe, "c2", "m2", false);
    Notify(fe, "c3", "m3", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c2"); }, 2s), "the second message was not shown");
    qml_test::PumpFor(200ms);
    QVERIFY2(Showing(fe, "c2"), "a later message replaced the open one");
    Notify(fe, "c4", "m4", false);
    qml_test::PumpFor(200ms);
    QVERIFY2(Showing(fe, "c2"), "a message that arrived while one was open replaced it");
    QVERIFY(ClickOk(fe));
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c3"); }, 2s),
             "the next message in arrival order was not shown");
}

//! The next message is shown only after the closing window's close has
//! finished: QWindow::close() runs the close handler before it returns.
void DeferredShow()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "c1", "m1", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c1"); }, 2s), "the first message was not shown");
    Notify(fe, "c2", "m2", false);
    qml_test::PumpFor(200ms);
    QVERIFY2(Showing(fe, "c1"), "the second message replaced the open one");

    QPointer<QQuickWindow> w1 = MessageWindow(fe);
    w1->close();
    QVERIFY2(MessageWindow(fe) == w1.data() && !w1->isVisible(),
             "the next message was shown inside the closing window's close");
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c2"); }, 2s), "the second message was not shown");
    // destroy() is a deferred delete: process it now, so the check does not
    // depend on when the event loop gets to it.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY2(w1.isNull(), "the dismissed message's window was not destroyed");
}

//! A message shown before the main window stays above the main window.
void ShownBeforeMain()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.createSplash();
    Construct(fe);
    QVERIFY2(fe.rootObject(), "the root did not load");

    Notify(fe, "c1", "m1", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "c1"); }, 2s), "the message was not shown");
    fe.showMain(false);
    QVERIFY2(qml_test::PumpUntil([&] {
                 return MessageWindow(fe) != nullptr && QGuiApplication::focusWindow() == MessageWindow(fe);
             }, 2s),
             "showing the main window took the focus from the message");
    QQuickWindow* main = RootWindow(fe, "mainWindow");
    QVERIFY(main && main->isVisible());
}

//! A window takes its message's modality before it is shown, so a modal
//! message's window is registered as the application's modal window.
void Modality()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "g1", "x", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "g1"); }, 2s), "the non-modal message was not shown");
    QCOMPARE(MessageWindow(fe)->modality(), Qt::NonModal);
    QVERIFY(QGuiApplication::modalWindow() != MessageWindow(fe));
    QVERIFY(ClickOk(fe));

    Notify(fe, "g2", "y", true);
    QVERIFY2(qml_test::PumpUntil([&] {
                 return Showing(fe, "g2") && MessageWindow(fe)->modality() == Qt::ApplicationModal;
             }, 2s),
             "the modal message was not shown application-modal");
    QVERIFY2(QGuiApplication::modalWindow() == MessageWindow(fe),
             "the modal message's window is not the application's modal window");
}

//! The root logs a non-modal message once and a modal one never: the front end
//! logs each modal message when it is posted.
void WhoLogs()
{
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "mc", "mtext", true);
    Notify(fe, "nc", "ntext", false);
    const bool logged = qml_test::PumpUntil([&] {
        for (const QString& message : std::as_const(g_messages)) {
            if (message.contains(QLatin1String("ntext"))) return true;
        }
        return false;
    }, 2s);
    QVERIFY2(logged, "the root did not log the non-modal message");
    qml_test::PumpFor(200ms);
    int nonmodal = 0;
    bool modal = false;
    for (const QString& message : std::as_const(g_messages)) {
        if (message.contains(QLatin1String("core message: nc: ntext"))) ++nonmodal;
        if (message.contains(QLatin1String("mtext"))) modal = true;
    }
    QCOMPARE(nonmodal, 1);
    QVERIFY2(!modal, "the root logged a modal message, which the front end logs when it is posted");
}

//! Arrival order whatever the modality: a modal message waits for an open
//! non-modal one.
void FifoAcrossModality()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");

    Notify(fe, "n1", "x", false);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "n1"); }, 2s), "the non-modal message was not shown");
    Notify(fe, "m1", "y", true);
    qml_test::PumpFor(200ms);
    QVERIFY2(Showing(fe, "n1"), "the modal message replaced the open non-modal one");
    QCOMPARE(MessageWindow(fe)->modality(), Qt::NonModal);
    QVERIFY(QGuiApplication::modalWindow() != MessageWindow(fe));
    QVERIFY(ClickOk(fe));
    QVERIFY2(qml_test::PumpUntil([&] {
                 return Showing(fe, "m1") && MessageWindow(fe)->modality() == Qt::ApplicationModal;
             }, 2s),
             "the modal message was not shown after the non-modal one");
    QVERIFY2(QGuiApplication::modalWindow() == MessageWindow(fe),
             "the modal message's window is not the application's modal window");
}

//! A click on the tray icon.
void ClickTray(QmlFrontEnd& fe)
{
    QString error;
    Evaluate(fe, QStringLiteral("trayIcon.activated(SystemTrayIcon.Trigger)"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
}

//! One run of the program with the models attached: shows the main window,
//! minimized when asked, hands it to `act` and detaches at once, which stores
//! the window's position. `harness` outlives the run and holds the settings.
void Session(qml_test::ModelHarness& harness, bool minimized,
             const std::function<void(QmlFrontEnd&, QQuickWindow*)>& act)
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    Construct(fe);
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.attachModels(harness.bundle());
    fe.showMain(minimized);
    QQuickWindow* main = RootWindow(fe, "mainWindow");
    QVERIFY(main);
    QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible(); }, qml_test::WAIT_BOUND), "the main window was not shown");
    act(fe, main);
}

//! Longer than the time MainWindowKeeper lets a new rectangle settle.
constexpr std::chrono::milliseconds SETTLED{600};

//! Maximizes `main` as its title bar does.
void Maximize(QQuickWindow* main)
{
    main->showMaximized();
    QVERIFY(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Maximized; }, qml_test::WAIT_BOUND));
}

//! Checks that `main` is maximized and goes back to `normal`.
void CheckMaximizedOver(QQuickWindow* main, const QRect& normal)
{
    QVERIFY2(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Maximized; }, qml_test::WAIT_BOUND),
             "the main window did not come back maximized");
    main->showNormal();
    QVERIFY(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Windowed; }, qml_test::WAIT_BOUND));
    QCOMPARE(main->geometry(), normal);
}

} // namespace

void QmlRootWiringTests::rootBindsNoLegacyNames()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });

    std::atomic<int> disconnects{0};
    {
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        fe.createSplash();
        Construct(fe);
        QVERIFY2(fe.rootObject(), "the root did not load");
        fe.showMain(false);
        // Only a shown message creates its window, so one message loads the
        // message window's file.
        Notify(fe, "t1", "x", false);
        QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "t1"); }, 2s), "the core message was not shown");
        MessageWindow(fe)->close();
        QVERIFY2(qml_test::PumpUntil([&] { return MessageWindow(fe) == nullptr; }, 2s),
                 "the dismissed message's window was not cleared");
        ShellAdapter& shell = fe.provider().shell();
        shell.setMacCloseRule(false);
        shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
        QVERIFY(!shell.requestExit());
        QVERIFY2(RootWindow(fe, "confirmExitWindow") && RootWindow(fe, "confirmExitWindow")->isVisible(),
                 "the exit question was not shown");
        QVERIFY(qml_test::PumpThrough(50ms));
        shell.answerExitConfirmation(false);
        shell.requestBlockchainReset();
        QVERIFY2(RootWindow(fe, "confirmResetWindow") && RootWindow(fe, "confirmResetWindow")->isVisible(),
                 "the blockchain reset question was not shown");
        QVERIFY(qml_test::PumpThrough(50ms));
        shell.answerBlockchainReset(false);
        // showAboutWindow is the About window's only creator, so the call
        // loads the window's file.
        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY2(qml_test::PumpUntil([&] { QQuickWindow* about = RootWindow(fe, "aboutWindow"); return about && about->isVisible(); }, 2s), "the About window was not shown");
    }

    // No models are attached, so no version window, no recent-list delegate,
    // no passphrase window, no security notice and no window of a backup (each
    // created on demand) is created: those six files are listed, but only the
    // others are evaluated here.
    const QStringList files{QStringLiteral("SplashScreen.qml"), QStringLiteral("WindowManager.qml"),
                            QStringLiteral("MainWindow.qml"), QStringLiteral("TabMenu.qml"),
                            QStringLiteral("CoreMessageWindow.qml"), QStringLiteral("OverviewView.qml"),
                            QStringLiteral("StatusFooter.qml"), QStringLiteral("RecentTransactionItem.qml"),
                            QStringLiteral("AboutWindow.qml"), QStringLiteral("BuildMismatchBanner.qml"),
                            QStringLiteral("VersionInfoWindow.qml"), QStringLiteral("UnlockDialog.qml"),
                            QStringLiteral("WalletPromptDialog.qml"), QStringLiteral("WalletPrompts.qml"),
                            QStringLiteral("PassphraseWindow.qml"), QStringLiteral("SecurityNoticeWindow.qml"),
                            QStringLiteral("SecurityActionsMenu.qml"), QStringLiteral("SecurityHost.qml"),
                            QStringLiteral("BackupHost.qml"), QStringLiteral("BackupWindow.qml"),
                            QStringLiteral("SaveFolderDialog.qml"),
                            QStringLiteral("ConfirmExitWindow.qml"), QStringLiteral("ShellActions.qml"),
                            QStringLiteral("AppMenu.qml"), QStringLiteral("ConfirmResetWindow.qml")};
    QStringList problems;
    for (const QString& message : std::as_const(g_messages)) {
        for (const QString& file : files) {
            if (message.contains(QStringLiteral("qrc:/qt/qml/Gridcoin/App/") + file)) problems << message;
        }
    }
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlRootWiringTests::splashFollowsSplashState()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    // As in GuiMain, the splash is active before the root loads.
    fe.createSplash();
    Construct(fe);
    QVERIFY2(fe.rootObject(), "the root did not load");

    QPointer<QQuickWindow> splash = RootWindow(fe, "splashWindow");
    QVERIFY2(splash, "the root did not create the splash");
    QCOMPARE(splash->objectName(), QStringLiteral("splashScreen"));
    QVERIFY2(qml_test::PumpUntil([&] { return splash->isVisible(); }, 2s), "the splash was not shown");
    QObject* progress = splash->findChild<QObject*>(QStringLiteral("splashProgress"));
    QVERIFY(progress);

    fe.provider().splash().showMessage(QStringLiteral("12/100 Blocks Loaded (12%)"), 0);
    QVERIFY2(qml_test::PumpUntil([&] { return qAbs(progress->property("value").toReal() - 0.12) < 1e-6; }, 2s),
             "the progress bar does not follow Splash.loaded and Splash.total");

    fe.finishSplash();
    QVERIFY2(qml_test::PumpUntil([&] { return splash.isNull() || !splash->isVisible(); }, 2s),
             "the splash did not close when Splash.finished was set");
}

void QmlRootWiringTests::showMainFollowsShell()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    std::atomic<int> disconnects{0};
    {
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        fe.createSplash();
        Construct(fe);
        QVERIFY2(fe.rootObject(), "the root did not load");

        fe.showMain(false);
        QPointer<QQuickWindow> main = RootWindow(fe, "mainWindow");
        QVERIFY2(main, "showMain did not create the main window");
        QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible(); }, 2s), "showMain did not show the main window");

        fe.showMain(false);
        QCOMPARE(RootWindow(fe, "mainWindow"), main.data());
        int mains = 0;
        for (QQuickWindow* window : fe.rootObject()->findChildren<QQuickWindow*>()) {
            if (window->objectName() == QStringLiteral("mainWindow")) ++mains;
        }
        QCOMPARE(mains, 1);

        fe.showMain(true);
        QVERIFY2(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Minimized; }, 2s),
                 "showMain(true) did not minimize the main window");

        // The next show un-minimizes the window.
        fe.showMain(false);
        QCOMPARE(RootWindow(fe, "mainWindow"), main.data());
        QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible() && main->visibility() == QWindow::Windowed; }, 2s),
                 "showMain(false) did not restore the minimized main window");
    }

    // The -min start: GuiMain creates no splash, and the first show minimizes
    // a window that was never shown.
    {
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        Construct(fe);
        QVERIFY2(fe.rootObject(), "the root did not load");

        fe.showMain(true);
        QPointer<QQuickWindow> main = RootWindow(fe, "mainWindow");
        QVERIFY2(main, "showMain(true) did not create the main window");
        QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible() && main->visibility() == QWindow::Minimized; }, 2s),
                 "a first showMain(true) did not show the main window minimized");

        // showMain has set Shell.shown, so a tray click restores the window.
        QString error;
        Evaluate(fe, QStringLiteral("trayIcon.activated(SystemTrayIcon.Trigger)"), error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Windowed; }, 2s),
                 "a tray click did not restore the minimized main window");
    }
}

void QmlRootWiringTests::coreMessages()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    // Each case loads its own front end and root, so each starts with no
    // message queued or shown.
    CoreThreadMessages();
    if (QTest::currentTestFailed()) return;
    CloseShowsNext();
    if (QTest::currentTestFailed()) return;
    QuitClearsQueue();
    if (QTest::currentTestFailed()) return;
    OneAtATime();
    if (QTest::currentTestFailed()) return;
    DeferredShow();
    if (QTest::currentTestFailed()) return;
    ShownBeforeMain();
    if (QTest::currentTestFailed()) return;
    Modality();
    if (QTest::currentTestFailed()) return;
    WhoLogs();
    if (QTest::currentTestFailed()) return;
    FifoAcrossModality();
}

void QmlRootWiringTests::closeQuitsWithoutTray()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::ForwardingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setTrayAvailableProbe([] { return false; });
    // Neither option may keep the window: nothing could bring it back.
    shell.setWindowOptions(/*minimize_to_tray=*/true, /*minimize_on_close=*/true, /*confirm_on_close=*/false);
    QVERIFY2(Start(fe), "the root did not load");
    QQuickWindow* main = RootWindow(fe, "mainWindow");
    QVERIFY(main);

    // The event loop's bound: a close that does not quit ends it with 2.
    QTimer bound;
    bound.setSingleShot(true);
    bound.setInterval(qml_test::WAIT_BOUND);
    QObject::connect(&bound, &QTimer::timeout, &bound, [] { QCoreApplication::exit(2); });
    bound.start();
    QMetaObject::invokeMethod(main, "close", Qt::QueuedConnection);
    int rc = -1;
    {
        qml_test::Watchdog dog("closeQuitsWithoutTray");
        rc = qApp->exec();
    }
    bound.stop();
    QCOMPARE(fe.quits, 1);
    QVERIFY(fe.provider().shell().quitRequested());
    QCOMPARE(rc, 0);
}

// Minimize-on-close minimizes the window, with minimize-to-tray it hides the
// window at once, and a tray click brings the same window back, maximized.
void QmlRootWiringTests::closeMinimizesThenHides()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::ForwardingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setTrayAvailableProbe([] { return true; });
    QVERIFY2(Start(fe), "the root did not load");
    QPointer<QQuickWindow> main = RootWindow(fe, "mainWindow");
    QVERIFY(main);
    Maximize(main);
    if (QTest::currentTestFailed()) return;
    const auto comes_back = [&] {
        ClickTray(fe);
        return qml_test::PumpUntil([&] { return main && main->isVisible() && main->visibility() == QWindow::Maximized; }, qml_test::WAIT_BOUND);
    };

    shell.setWindowOptions(/*minimize_to_tray=*/false, /*minimize_on_close=*/true, /*confirm_on_close=*/false);
    main->close();
    QVERIFY(qml_test::PumpThrough(200ms));
    QVERIFY2(main && main->isVisible() && main->visibility() == QWindow::Minimized,
             "a close with minimize-on-close did not minimize the main window");
    QCOMPARE(fe.quits, 0);
    QVERIFY2(comes_back(), "the tray did not restore the minimized main window maximized");

    shell.setWindowOptions(/*minimize_to_tray=*/true, /*minimize_on_close=*/true, /*confirm_on_close=*/false);
    main->close();
    QVERIFY2(!main->isVisible(), "a close with both minimize options did not hide the main window");
    QVERIFY2(!(main->windowStates() & Qt::WindowMinimized), "the window was minimized before it was hidden");
    QCOMPARE(fe.quits, 0);

    // A core message shown while the main window is hidden leaves it hidden.
    Notify(fe, "t5", "x", false);
    QVERIFY2(qml_test::PumpUntil([&] {
                 return Showing(fe, "t5") && QGuiApplication::focusWindow() == MessageWindow(fe);
             }, qml_test::WAIT_BOUND),
             "the core message was not shown and activated");
    QVERIFY2(!main->isVisible(), "showing a core message brought the hidden main window back");

    QVERIFY2(comes_back(), "the tray did not restore the hidden main window maximized");
    QCOMPARE(RootWindow(fe, "mainWindow"), main.data());

    // Once a quit was requested the tray restores nothing.
    main->hide();
    shell.setQuitRequested();
    ClickTray(fe);
    QVERIFY(qml_test::PumpThrough(200ms));
    QVERIFY2(!main->isVisible(), "the tray restored the main window after a quit was requested");
}

// Minimizing hides the window only while a tray can bring it back.
void QmlRootWiringTests::minimizeHidesOnlyWithTray()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    {
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        ShellAdapter& shell = fe.provider().shell();
        shell.setMacCloseRule(false);
        shell.setWindowOptions(/*minimize_to_tray=*/true, /*minimize_on_close=*/false, /*confirm_on_close=*/false);
        bool tray = false;
        shell.setTrayAvailableProbe([&tray] { return tray; });
        QVERIFY2(Start(fe), "the root did not load");
        QQuickWindow* main = RootWindow(fe, "mainWindow");
        QVERIFY(main);

        main->showMinimized();
        QVERIFY(qml_test::PumpThrough(200ms));
        QVERIFY2(main->isVisible() && main->visibility() == QWindow::Minimized, "the window was hidden with no tray");

        // Qt 6.7 and later tell QML of a new visibility inside the call that
        // makes it, Qt 6.4 to 6.6 from the event loop. So the signal is sent
        // here as the later ones do, for a window that is minimized already.
        const auto report_minimized = [main] {
            return QMetaObject::invokeMethod(main, "visibilityChanged", Qt::DirectConnection,
                                             Q_ARG(QWindow::Visibility, QWindow::Minimized));
        };

        // Restored between the signal and the hide: it stays.
        tray = true;
        QVERIFY(report_minimized());
        main->showNormal();
        QVERIFY(qml_test::PumpThrough(200ms));
        QVERIFY2(main->isVisible(), "a window that was restored at once was hidden");

        main->showMinimized();
        QVERIFY2(qml_test::PumpUntil([&] { return !main->isVisible(); }, qml_test::WAIT_BOUND), "the minimized window was not hidden to the tray");

        // The signal alone hides the window, but not before it returns.
        tray = false;
        main->showNormal();
        main->showMinimized();
        QVERIFY(qml_test::PumpThrough(200ms));
        QVERIFY(main->isVisible() && main->visibility() == QWindow::Minimized);
        tray = true;
        QVERIFY(report_minimized());
        QVERIFY2(main->isVisible(), "the window was hidden inside the signal");
        QVERIFY2(qml_test::PumpUntil([&] { return !main->isVisible(); }, qml_test::WAIT_BOUND), "the signal did not hide the minimized window");
    }

    // The -min start.
    {
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        ShellAdapter& shell = fe.provider().shell();
        shell.setMacCloseRule(false);
        shell.setWindowOptions(/*minimize_to_tray=*/true, /*minimize_on_close=*/false, /*confirm_on_close=*/false);
        shell.setTrayAvailableProbe([] { return true; });
        Construct(fe);
        QVERIFY2(fe.rootObject(), "the root did not load");
        fe.showMain(true);
        QQuickWindow* main = RootWindow(fe, "mainWindow");
        QVERIFY(main);
        QVERIFY2(!main->isVisible(), "a -min start with minimize-to-tray showed the window");
        QVERIFY2(!(main->windowStates() & Qt::WindowMinimized), "a -min start minimized the window it did not show");
        QVERIFY(qml_test::PumpThrough(100ms));
        QVERIFY2(!main->isVisible(), "a -min start with minimize-to-tray showed the window later");
        ClickTray(fe);
        QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible() && main->visibility() == QWindow::Windowed; }, qml_test::WAIT_BOUND),
                 "a tray click did not show the window after a -min start");
    }
}

void QmlRootWiringTests::quitBeforeTheLoopStillQuits()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    std::atomic<int> disconnects{0};
    qml_test::ForwardingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.createSplash();
    Construct(fe);
    QVERIFY2(fe.rootObject(), "the root did not load");

    QString error;
    const bool enabled_before = Evaluate(fe, QStringLiteral("trayQuit.enabled"), error).toBool();
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(!enabled_before, "the tray's Quit was enabled before the main window was shown");

    // A quit handled before the event loop runs, as StartGridcoinQt's readiness wait
    // handles a queued quit request: outside the loop it only records the quit.
    fe.requestQuit();
    fe.showMain(false);
    QVERIFY2(RootWindow(fe, "mainWindow") == nullptr, "the main window was created after a quit was requested");
    const bool enabled_after = Evaluate(fe, QStringLiteral("trayQuit.enabled"), error).toBool();
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(enabled_after, "the tray's Quit was not enabled once the main window was requested");

    // Nothing processes events before the loop starts, as in StartGridcoinQt.
    QTimer bound;
    bound.setSingleShot(true);
    bound.setInterval(2000);
    QObject::connect(&bound, &QTimer::timeout, &bound, [] { QCoreApplication::exit(2); });
    bound.start();
    int rc = -1;
    {
        qml_test::Watchdog dog("quitBeforeTheLoopStillQuits");
        rc = qApp->exec();
    }
    bound.stop();
    QCOMPARE(rc, 0);
    QCOMPARE(fe.quits, 1);
}

void QmlRootWiringTests::hideMainHidesTheRootsWindows()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");
    QString error;
    Evaluate(fe, QStringLiteral("showAboutWindow()"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    Notify(fe, "hidetest", "m", true);
    QVERIFY2(qml_test::PumpUntil([&] { return Showing(fe, "hidetest"); }, 2s), "the core message was not shown");
    Evaluate(fe, QStringLiteral("showOnboardingWindow()"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    const QPointer<QQuickWindow> main = RootWindow(fe, "mainWindow");
    const QPointer<QQuickWindow> about = RootWindow(fe, "aboutWindow");
    const QPointer<QQuickWindow> message = MessageWindow(fe);
    const QPointer<QQuickWindow> splash = RootWindow(fe, "splashWindow");
    const QPointer<QQuickWindow> onboarding = RootWindow(fe, "onboardingWindow");
    QVERIFY2(qml_test::PumpUntil([&] {
                 return main && main->isVisible() && about && about->isVisible() && message &&
                        message->isVisible() && splash && splash->isVisible() && onboarding &&
                        onboarding->isVisible();
             }, 2s),
             "not every one of the root's five windows was shown");

    // The root's own hide, without QmlFrontEnd::hideMain()'s sweep of every
    // top-level window, which would hide them all anyway.
    fe.provider().shell().notifyHideMain();

    QVERIFY2(!main->isVisible(), "the main window stayed visible after hideMainRequested");
    QVERIFY2(!about->isVisible(), "the About window stayed visible after hideMainRequested");
    QVERIFY2(!message->isVisible(), "the core-message window stayed visible after hideMainRequested");
    QVERIFY2(!splash->isVisible(), "the splash stayed visible after hideMainRequested");
    QVERIFY2(!onboarding->isVisible(), "the onboarding window stayed visible after hideMainRequested");
}

void QmlRootWiringTests::hideMainHidesAViewsWindow()
{
    const bool old_quit = qApp->quitOnLastWindowClosed();
    qApp->setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY2(Start(fe), "the root did not load");
    // As SettingsView opens its debug console: through the main window, so the
    // root keeps no reference and the main window is its transient parent.
    QString error;
    QObject* const opened = Evaluate(fe,
                                     QStringLiteral("mainWindow.openWindow('DebugConsoleWindow.qml', {})"),
                                     error)
                                .value<QObject*>();
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const QPointer<QQuickWindow> console = qobject_cast<QQuickWindow*>(opened);
    QVERIFY2(console, "the debug console was not created");
    QVERIFY2(console->transientParent() && console->transientParent() == RootWindow(fe, "mainWindow"),
             "the main window is not the debug console's transient parent");
    QVERIFY2(qml_test::PumpUntil([&] { return console->isVisible(); }, 2s), "the debug console was not shown");

    fe.detachModels();

    QVERIFY2(!console->isVisible(), "a window a view opened stayed visible after hideMain");
}

// The root's own hide takes the exit question too, without the sweep of every
// window that QmlFrontEnd::hideMain() makes.
void QmlRootWiringTests::hideMainHidesTheQuestion()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    QVERIFY2(Start(fe), "the root did not load");
    QVERIFY(!shell.requestExit());
    const QPointer<QQuickWindow> question = RootWindow(fe, "confirmExitWindow");
    QVERIFY(question && question->isVisible());
    shell.notifyHideMain();
    QVERIFY2(question && !question->isVisible(), "the exit question stayed visible after hideMainRequested");
}

// The tray's Quit and the close button open one question; Yes quits, and No,
// Escape and its own close keep the wallet open. It is destroyed each time.
void QmlRootWiringTests::confirmWindowWiring()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setTrayAvailableProbe([] { return false; });
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    QVERIFY2(Start(fe), "the root did not load");
    QQuickWindow* main = RootWindow(fe, "mainWindow");
    QVERIFY(main);
    qml_test::CloseSignals seen(shell);
    QPointer<QQuickWindow> question;
    const auto gone = [&] {
        if (RootWindow(fe, "confirmExitWindow")) return false;
        // Past the deferred destroy().
        if (!qml_test::PumpThrough(100ms)) return false;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        return question.isNull() && !RootWindow(fe, "confirmExitWindow");
    };
    const auto click = [&](const char* name) {
        QObject* button = question ? question->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
        return button && QMetaObject::invokeMethod(button, "clicked");
    };

    // The tray's Quit, then the close button: one question.
    QString error;
    Evaluate(fe, QStringLiteral("trayQuit.triggered()"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    question = RootWindow(fe, "confirmExitWindow");
    QVERIFY2(question && question->isVisible(), "the tray's Quit did not ask");
    QCOMPARE(question->modality(), Qt::ApplicationModal);
    QVERIFY(!shell.requestClose());
    QCOMPARE(RootWindow(fe, "confirmExitWindow"), question.data());
    // A further request brings the open question back.
    question->showMinimized();
    QVERIFY(!shell.requestExit());
    QCOMPARE(RootWindow(fe, "confirmExitWindow"), question.data());
    QVERIFY2(!(question->windowStates() & Qt::WindowMinimized), "a further exit left the question minimized");
    QVERIFY(click("confirmExitNo"));
    QVERIFY2(!question || !question->isVisible(), "the answered question stayed on screen");
    QVERIFY2(gone(), "the question was not destroyed after No");

    // The close button of the main window, then Escape.
    QVERIFY(!main->close());
    QVERIFY(main->isVisible());
    question = RootWindow(fe, "confirmExitWindow");
    QVERIFY2(question && question->isVisible(), "the close did not ask");
    question->requestActivate();
    QVERIFY(qml_test::PumpUntil([&] { return question && question->isActive(); }, qml_test::WAIT_BOUND));
    QTest::keyClick(question.data(), Qt::Key_Escape);
    QVERIFY2(gone(), "the question was not destroyed after Escape");

    // The question's own close button.
    QVERIFY(!shell.requestExit());
    question = RootWindow(fe, "confirmExitWindow");
    QVERIFY(question);
    question->close();
    QVERIFY2(gone(), "the question was not destroyed after its close");
    QCOMPARE(fe.quits, 0);
    QVERIFY2(main->isVisible(), "the main window did not stay open");
    QCOMPARE(seen.take(), QStringLiteral("ask ask ask closed ask closed ask closed"));

    // Yes.
    QVERIFY(!shell.requestExit());
    question = RootWindow(fe, "confirmExitWindow");
    QVERIFY(click("confirmExitYes"));
    QCOMPARE(fe.quits, 1);
    QVERIFY2(gone(), "the question was not destroyed after Yes");
    QCOMPARE(seen.take(), QStringLiteral("ask closed"));

    // A file that does not load: the close quits, once, without an error in a
    // handler, and the log names the file.
    QObject scope;
    QStringList errors;
    QObject::connect(QQmlEngine::contextForObject(fe.rootObject())->engine(), &QQmlEngine::warnings, &scope,
                     [&errors](const QList<QQmlError>& warnings) {
                         for (const QQmlError& warning : warnings) errors << warning.toString();
                     });
    const QVariant file = fe.rootObject()->property("confirmExitFile");
    QVERIFY(fe.rootObject()->setProperty("confirmExitFile", QStringLiteral("Missing.qml")));
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    main->close();
    const bool waited = qml_test::PumpThrough(100ms);
    qInstallMessageHandler(g_previous_handler);
    QVERIFY(waited);
    // The root answers inside the request's signal, which it hears before
    // `seen` does, so the end of the question is recorded first.
    QCOMPARE(seen.take(), QStringLiteral("closed ask"));
    const QStringList logged = g_messages.filter(QStringLiteral("the exit question could not be shown"));
    QCOMPARE(logged.size(), qsizetype(1));
    QVERIFY2(logged.front().contains(QStringLiteral("Missing.qml")), qPrintable(logged.front()));
    QCOMPARE(fe.quits, 2);
    QVERIFY(!RootWindow(fe, "confirmExitWindow"));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));

    // A file that loads, but nothing can be created from it: the close quits
    // here too.
    QTemporaryDir dir;
    QFile needs(dir.filePath(QStringLiteral("NeedsAProperty.qml")));
    QVERIFY(needs.open(QIODevice::WriteOnly));
    QVERIFY(needs.write("import QtQuick\nItem { required property int neverGiven }\n") > 0);
    needs.close();
    QVERIFY(fe.rootObject()->setProperty("confirmExitFile", QUrl::fromLocalFile(needs.fileName()).toString()));
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    main->close();
    const bool waited_again = qml_test::PumpThrough(100ms);
    qInstallMessageHandler(g_previous_handler);
    QVERIFY(waited_again);
    QVERIFY2(seen.take() == QLatin1String("closed ask"), "a question that cannot be created was left open");
    QCOMPARE(g_messages.filter(QStringLiteral("the exit question could not be shown")).size(), qsizetype(1));
    QCOMPARE(fe.quits, 3);
    QVERIFY(!RootWindow(fe, "confirmExitWindow"));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));
    QVERIFY(fe.rootObject()->setProperty("confirmExitFile", file));

    // A quit from elsewhere takes the question away.
    QVERIFY(!shell.requestExit());
    question = RootWindow(fe, "confirmExitWindow");
    QVERIFY(question);
    shell.setQuitRequested();
    QVERIFY2(gone(), "the question was not destroyed by a quit");
    QCOMPARE(fe.quits, 3);
    QCOMPARE(seen.take(), QStringLiteral("ask closed"));
}

// Return and Enter press the button that has the focus, and Yes has it first.
void QmlRootWiringTests::confirmWindowKeys()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    QVERIFY2(Start(fe), "the root did not load");
    int quits = 0;
    for (const bool yes : {true, false}) {
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter}) {
            QVERIFY(!shell.requestExit());
            const QPointer<QQuickWindow> question = RootWindow(fe, "confirmExitWindow");
            QVERIFY(question);
            question->requestActivate();
            QVERIFY(qml_test::PumpUntil([&] { return question && question->isActive(); }, qml_test::WAIT_BOUND));
            if (!yes) {
                QQuickItem* no = question->findChild<QQuickItem*>(QStringLiteral("confirmExitNo"));
                QVERIFY(no);
                no->forceActiveFocus();
            }
            QTest::keyClick(question.data(), key);
            if (yes) ++quits;
            QVERIFY2(!RootWindow(fe, "confirmExitWindow"), "the key did not answer the question");
            // Past the deferred destroy().
            QVERIFY(qml_test::PumpThrough(100ms));
            QCOMPARE(fe.quits, quits);
        }
    }
}

// A URI, a tray click and a core message leave the open question active.
// Another modal window comes back after it.
void QmlRootWiringTests::nothingCoversTheQuestion()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    QVERIFY2(Start(fe), "the root did not load");
    QQuickWindow* main = RootWindow(fe, "mainWindow");
    QVERIFY(main);
    QVERIFY(!shell.requestExit());
    const QPointer<QQuickWindow> question = RootWindow(fe, "confirmExitWindow");
    QVERIFY(question);
    // The offscreen platform reports no stacking; the activation, which goes
    // with each raise, stands for it.
    const auto active = [&] {
        return qml_test::PumpThrough(200ms) && question && QGuiApplication::focusWindow() == question.data();
    };

    main->hide();
    emit fe.provider().sendAdapter().uriAccepted();
    QVERIFY2(active(), "a URI covered the question");
    QVERIFY(main->isVisible());

    main->hide();
    ClickTray(fe);
    QVERIFY2(active(), "a tray click covered the question");
    QVERIFY(main->isVisible());

    Notify(fe, "c1", "m1", false);
    QVERIFY(qml_test::PumpUntil([&] { return Showing(fe, "c1"); }, qml_test::WAIT_BOUND));
    QVERIFY2(active(), "a core message covered the question");

    // A modal message, then the question over it, then the main window between.
    shell.answerExitConfirmation(false);
    QVERIFY(MessageWindow(fe)->close());
    QVERIFY(qml_test::PumpUntil([&] { return MessageWindow(fe) == nullptr; }, qml_test::WAIT_BOUND));
    Notify(fe, "c2", "m2", true);
    QVERIFY(qml_test::PumpUntil([&] { return Showing(fe, "c2"); }, qml_test::WAIT_BOUND));
    QVERIFY(!shell.requestExit());
    ClickTray(fe);
    QVERIFY(qml_test::PumpThrough(200ms));
    QVERIFY(QGuiApplication::focusWindow() == RootWindow(fe, "confirmExitWindow"));
    shell.answerExitConfirmation(false);
    QVERIFY2(qml_test::PumpUntil([&] { return QGuiApplication::focusWindow() == MessageWindow(fe); }, qml_test::WAIT_BOUND),
             "the modal message did not come back after the question");

    // When a quit closes the question, the windows it covered are left alone.
    MessageWindow(fe)->showMinimized();
    QVERIFY(!shell.requestExit());
    shell.setQuitRequested();
    QVERIFY(qml_test::PumpThrough(200ms));
    QVERIFY(!RootWindow(fe, "confirmExitWindow"));
    QVERIFY2(MessageWindow(fe) && (MessageWindow(fe)->windowStates() & Qt::WindowMinimized),
             "a quit brought a minimized message back");
}

// Qt's own quit event is neither refused nor asked about with minimize-on-close
// and confirm-on-close on: a session that ends must not wait for this program.
void QmlRootWiringTests::quitEventIsNotRefused()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setTrayAvailableProbe([] { return true; });
    shell.setWindowOptions(false, /*minimize_on_close=*/true, /*confirm_on_close=*/true);
    QVERIFY2(Start(fe), "the root did not load");
    qml_test::CloseSignals seen(shell);

    bool accepted = false;
    bool returned = false;
    {
        qml_test::Watchdog dog("quitEventIsNotRefused");
        returned = LoopReturns([&accepted] {
            QEvent quit(QEvent::Quit);
            QCoreApplication::sendEvent(qApp, &quit);
            accepted = quit.isAccepted();
        }, qml_test::WAIT_BOUND);
    }
    QVERIFY(accepted);
    QVERIFY(returned);
    QCOMPARE(seen.take(), QString());
    QCOMPARE(fe.quits, 0);
}

// A window minimized while it was maximized comes back maximized.
void QmlRootWiringTests::restoreKeepsMaximized()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    for (const bool uri : {true, false}) {
        Session(harness, /*minimized=*/false, [uri](QmlFrontEnd& fe, QQuickWindow* main) {
            Maximize(main);
            if (QTest::currentTestFailed()) return;
            fe.showMain(true);
            QVERIFY(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Minimized; }, qml_test::WAIT_BOUND));
            if (uri) {
                emit fe.provider().sendAdapter().uriAccepted();
            } else {
                ClickTray(fe);
            }
            QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible() && main->visibility() == QWindow::Maximized; }, qml_test::WAIT_BOUND),
                     uri ? "a URI did not bring the window back maximized" : "a tray click did not bring the window back maximized");
        });
        if (QTest::currentTestFailed()) return;
    }
}

// The main window's rectangle and maximized state survive a restart after a run
// that ended with the window moved, closed, hidden, minimized or maximized.
void QmlRootWiringTests::geometryRoundTrip()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    // Each above the window's minimum size and inside the offscreen screen.
    const QRect a(20, 30, 730, 650);
    const QRect b(25, 40, 740, 660);
    const QRect c(30, 50, 750, 670);
    const QRect d(35, 60, 760, 680);
    const QRect e(15, 20, 770, 690);
    const auto opens_at = [&](const QRect& rect) {
        Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
            QCOMPARE(main->visibility(), QWindow::Windowed);
            QCOMPARE(main->geometry(), rect);
        });
    };

    // (a) Moved, then ended at once, before the new place has settled.
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
        QVERIFY(qml_test::PumpThrough(SETTLED));
        main->setGeometry(a);
    });
    if (QTest::currentTestFailed()) return;
    opens_at(a);
    if (QTest::currentTestFailed()) return;

    // (b) Moved, then closed at once: the accepted close destroys the platform
    // window before the position is stored.
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
        QVERIFY(qml_test::PumpThrough(SETTLED));
        main->setGeometry(b);
        main->close();
        QVERIFY2(!main->handle(), "the close did not destroy the platform window");
    });
    if (QTest::currentTestFailed()) return;
    opens_at(b);
    if (QTest::currentTestFailed()) return;

    // (c) Moved, then hidden, as in the tray.
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
        QVERIFY(qml_test::PumpThrough(SETTLED));
        main->setGeometry(c);
        main->hide();
    });
    if (QTest::currentTestFailed()) return;
    opens_at(c);
    if (QTest::currentTestFailed()) return;

    // (d) Minimized from maximized when it ended.
    Session(harness, false, [&](QmlFrontEnd& fe, QQuickWindow* main) {
        main->setGeometry(d);
        QVERIFY(qml_test::PumpThrough(SETTLED));
        Maximize(main);
        if (QTest::currentTestFailed()) return;
        fe.showMain(true);
        QVERIFY(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Minimized; }, qml_test::WAIT_BOUND));
    });
    if (QTest::currentTestFailed()) return;
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) { CheckMaximizedOver(main, d); });
    if (QTest::currentTestFailed()) return;

    // (e) Two runs that never leave the maximized state keep the rectangle.
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
        main->setGeometry(e);
        QVERIFY(qml_test::PumpThrough(SETTLED));
        Maximize(main);
    });
    if (QTest::currentTestFailed()) return;
    for (int run = 0; run < 2; ++run) {
        Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
            QVERIFY(qml_test::PumpThrough(SETTLED));
            QCOMPARE(main->visibility(), QWindow::Maximized);
        });
        if (QTest::currentTestFailed()) return;
    }
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) { CheckMaximizedOver(main, e); });
}

// Once the models are detached the settings are not read any more.
void QmlRootWiringTests::geometryNotReadAfterDetach()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    const QRect stored(20, 30, 730, 650);
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) { main->setGeometry(stored); });
    if (QTest::currentTestFailed()) return;
    // The control: the next run reads it.
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) { QCOMPARE(main->geometry(), stored); });
    if (QTest::currentTestFailed()) return;

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    Construct(fe);
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.attachModels(harness.bundle());
    fe.detachModels();
    // The first show makes the main window.
    QVERIFY(!RootWindow(fe, "mainWindow"));
    fe.showMain(false);
    QQuickWindow* main = RootWindow(fe, "mainWindow");
    QVERIFY(main);
    QVERIFY2(main->geometry() != stored, "the main window took its place from the settings after the detach");
}

// A minimized start of a window that was maximized is minimized, and it is
// maximized once it is brought back.
void QmlRootWiringTests::minStartKeepsMaximized()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    const QRect normal(20, 30, 730, 650);
    Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) {
        main->setGeometry(normal);
        QVERIFY(qml_test::PumpThrough(SETTLED));
        Maximize(main);
    });
    if (QTest::currentTestFailed()) return;

    // The run that ends minimized stores the same again.
    for (const bool restore : {false, true}) {
        Session(harness, /*minimized=*/true, [&](QmlFrontEnd& fe, QQuickWindow* main) {
            QCOMPARE(main->visibility(), QWindow::Minimized);
            if (!restore) return;
            ClickTray(fe);
            if (QTest::currentTestFailed()) return;
            CheckMaximizedOver(main, normal);
        });
        if (QTest::currentTestFailed()) return;
    }
}

// On X11 the window manager clears the state of a hidden window, and Qt then
// reports it as normal with its maximized rectangle. The tray click and the
// stored position go by the state from before the hide.
void QmlRootWiringTests::hiddenWindowKeepsItsState()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    const QRect normal(20, 30, 730, 650);
    for (const bool minimized : {false, true}) {
        for (const bool comes_back : {true, false}) {
            Session(harness, false, [&](QmlFrontEnd& fe, QQuickWindow* main) {
                main->showNormal();
                main->setGeometry(normal);
                QVERIFY(qml_test::PumpThrough(SETTLED));
                Maximize(main);
                if (QTest::currentTestFailed()) return;
                const QRect maximized = main->geometry();
                if (minimized) {
                    fe.showMain(true);
                    QVERIFY(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Minimized; }, qml_test::WAIT_BOUND));
                }
                main->hide();
                main->setWindowStates(Qt::WindowNoState);
                main->setGeometry(maximized);
                QVERIFY(qml_test::PumpThrough(SETTLED));
                if (!comes_back) return;
                ClickTray(fe);
                QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible() && main->visibility() == QWindow::Maximized; }, qml_test::WAIT_BOUND),
                         "a tray click did not bring the hidden window back maximized");
            });
            if (QTest::currentTestFailed()) return;
        }
        Session(harness, false, [&](QmlFrontEnd&, QQuickWindow* main) { CheckMaximizedOver(main, normal); });
        if (QTest::currentTestFailed()) return;
    }
}

// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "bridgetests.h"

#include "interfacefakes_qml.h"
#include "qmltestutil.h"
#include "windowtestutil.h"

#include <qt/guifrontend.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/splashadapter.h>

#include <QApplication>
#include <QByteArray>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMessageBox>
#include <QMetaObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQmlEngine>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

//!
//! \file bridgetests.cpp
//! \brief The core bridges' slots, the splash's parsing of the core's start-up
//! messages, and the front end's queued delivery of core messages, detach and
//! quit.
//!

namespace {

using namespace std::chrono_literals;

//! A front end whose first detach hook throws.
class ThrowingHideFrontEnd : public QmlFrontEnd
{
public:
    using QmlFrontEnd::QmlFrontEnd;

protected:
    void hideMain() override { throw std::runtime_error("hideMain threw"); }
};

//! A policy that treats both of libmultiprocess's disconnect messages as a lost
//! connection and counts each notification into `notified`.
QmlCallRunner::DisconnectPolicy CountingPolicy(std::atomic<int>& notified)
{
    return QmlCallRunner::DisconnectPolicy{
        [](const std::string& what) {
            return what.find("interrupted by disconnect") != std::string::npos ||
                   what.find("called after disconnect") != std::string::npos;
        },
        [&notified](const std::string&) { ++notified; },
        qml_test::RecordFailure};
}

//! Waits for every global-pool job when a test leaves, on every path.
class PoolReaper
{
public:
    ~PoolReaper() { QThreadPool::globalInstance()->waitForDone(); }
};

} // namespace

namespace {

//! Set in the children that unloadableRootEndsTheGui and
//! guiThreadExceptionCaughtInPlace start, before the child builds its
//! application object.
std::atomic<bool> g_guimain_child{false};

//! The child's front-end factory: a QML front end whose root does not exist.
std::unique_ptr<GuiFrontEnd> MakeUnloadableQmlFrontEnd()
{
    QmlFrontEnd::Callbacks callbacks{
        IsDaemonDisconnectMessage,
        [](const std::string&) {
            QuitOnDaemonConnectionLost("a QML front-end call was interrupted by the daemon disconnecting");
        },
        HandleGuiThreadException,
        // Not RequestBlockchainReset: this child runs all of GuiMain.
        [] {}};
    return std::make_unique<QmlFrontEnd>(QUrl(QStringLiteral("qrc:/qmltest/missing.qml")), std::move(callbacks));
}

//! Runs when an application object is built. In the children only, it closes
//! each modal message box shown there, after printing its text, so a child
//! never waits for a user.
void CloseGuiMainMessageBoxes()
{
    if (!g_guimain_child) return;
    auto* timer = new QTimer(QCoreApplication::instance());
    QObject::connect(timer, &QTimer::timeout, timer, [] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
            std::cout << "MESSAGE BOX: " << box->text().toStdString() << std::endl;
            box->close();
        }
    });
    timer->start(50);
}

} // namespace

Q_COREAPP_STARTUP_FUNCTION(CloseGuiMainMessageBoxes)

int qml_test::RunGuiMainChild(int argc, char* argv[])
{
    // Every setting GuiMain reads or writes goes to an INI store under the
    // directory the parent names, on every platform: the native stores of macOS
    // and Windows are the user's own, and regtest shares mainnet's.
    const QByteArray settings_dir = qgetenv("GRC_QMLTEST_SETTINGS_DIR");
    if (settings_dir.isEmpty()) {
        std::cerr << "the GuiMain child needs GRC_QMLTEST_SETTINGS_DIR; it will not open the real settings" << std::endl;
        return EXIT_FAILURE;
    }
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, QString::fromLocal8Bit(settings_dir));
    g_guimain_child = true;
    // GuiMain gets every argument but the child flag.
    std::vector<char*> args{argv[0]};
    for (int i = 2; i < argc; ++i) args.push_back(argv[i]);
    args.push_back(nullptr);
    const int rc = GuiMain(static_cast<int>(args.size()) - 1, args.data(), MakeUnloadableQmlFrontEnd);
    std::cout << "GUIMAIN RETURNED " << rc << std::endl;
    return rc;
}

int qml_test::RunGuiThreadExceptionChild(int argc, char* argv[])
{
    const std::string mode{argv[2]};
    std::exception_ptr ep;
    if (mode == "disconnect") {
        ep = std::make_exception_ptr(std::runtime_error("a call was interrupted by disconnect"));
    } else if (mode == "runaway-std") {
        ep = std::make_exception_ptr(std::runtime_error("boom-route"));
    } else if (mode == "runaway-nonstd") {
        ep = std::make_exception_ptr(42);
    } else {
        std::cout << "UNKNOWN MODE " << mode << std::endl;
        return 5;
    }
    // A plain QApplication: not GuiMain's, not the tests' own, so nothing but
    // this function's try block can catch what the handler lets out.
    g_guimain_child = true;
    QApplication app(argc, argv);
    try {
        HandleGuiThreadException(ep);
    } catch (...) {
        std::cout << "ESCAPED" << std::endl;
        return 3;
    }
    if (mode != "disconnect") {
        std::cout << "HANDLER RETURNED" << std::endl;
        return 2;
    }
    QTimer::singleShot(10000, &app, [] {
        std::cout << "CHILD TIMED OUT" << std::endl;
        QCoreApplication::exit(4);
    });
    const int rc = app.exec();
    std::cout << "EXEC RETURNED " << rc << std::endl;
    return rc;
}

void QmlBridgeTests::bridgeSlotSignatures()
{
    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    QmlCoreBridge bridge(provider.shell());
    SplashAdapter splash(1);

    const bool error_ok = QMetaObject::invokeMethod(&bridge, "error", Qt::DirectConnection,
                                                    Q_ARG(QString, QStringLiteral("c")),
                                                    Q_ARG(QString, QStringLiteral("m")),
                                                    Q_ARG(bool, false));
    const bool update_ok = QMetaObject::invokeMethod(&bridge, "update", Qt::DirectConnection,
                                                     Q_ARG(QString, QStringLiteral("c")),
                                                     Q_ARG(QString, QStringLiteral("v")),
                                                     Q_ARG(int, 1),
                                                     Q_ARG(QString, QStringLiteral("m")));
    const bool uri_ok = QMetaObject::invokeMethod(&bridge, "handleURI", Qt::DirectConnection,
                                                  Q_ARG(QString, QStringLiteral("gridcoin:x")));
    const bool splash_ok = QMetaObject::invokeMethod(&splash, "showMessage", Qt::DirectConnection,
                                                     Q_ARG(QString, QStringLiteral("m")),
                                                     Q_ARG(int, 0));

    QVERIFY2(error_ok, "error(QString,QString,bool)");
    QVERIFY2(update_ok, "update(QString,QString,int,QString)");
    QVERIFY2(uri_ok, "handleURI(QString)");
    QVERIFY2(splash_ok, "showMessage(QString,int)");
}

void QmlBridgeTests::splashParsesInitMessages()
{
    SplashAdapter s(1);

    s.showMessage(QStringLiteral("1234/5678 Blocks Loaded (21%)"), 0);
    QCOMPARE(s.loaded(), 1234);
    QCOMPARE(s.total(), 5678);
    QCOMPARE(s.message(), QStringLiteral("1234/5678 Blocks Loaded (21%)"));

    s.showMessage(QStringLiteral("12/100 Blocks Verified"), 0);
    QCOMPARE(s.loaded(), 12);
    QCOMPARE(s.total(), 100);

    s.showMessage(QStringLiteral("Loading wallet..."), 0);
    QCOMPARE(s.loaded(), 0);
    QCOMPARE(s.total(), 0);
    QCOMPARE(s.message(), QStringLiteral("Loading wallet..."));
}

void QmlBridgeTests::splashMessageArrivesOnGuiThread()
{
    SplashAdapter s(1);
    std::atomic<QThread*> arrived_on{nullptr};
    QObject::connect(&s, &SplashAdapter::messageChanged, &s, [&arrived_on] { arrived_on = QThread::currentThread(); });

    // As bitcoin.cpp's InitMessage bridge does, from another thread.
    std::thread poster([&s] {
        QMetaObject::invokeMethod(&s, "showMessage", Qt::QueuedConnection,
                                  Q_ARG(QString, QStringLiteral("1/2 Blocks Loaded (50%)")), Q_ARG(int, 0));
    });
    poster.join();
    qml_test::PumpUntil([&] { return arrived_on.load() != nullptr; }, 2s);

    QVERIFY(arrived_on.load() != nullptr);
    QCOMPARE(arrived_on.load(), qApp->thread());
}

void QmlBridgeTests::showMainSetsShellShown()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    QSignalSpy spy(&shell, &ShellAdapter::shownChanged);
    std::vector<std::string> order;
    QObject::connect(&shell, &ShellAdapter::showMainRequested, &shell,
                     [&order] { order.emplace_back("showMainRequested"); });
    QObject::connect(&shell, &ShellAdapter::shownChanged, &shell,
                     [&order] { order.emplace_back("shownChanged"); });

    fe.showMain(false);

    QCOMPARE(spy.count(), 1);
    QVERIFY(shell.shown());
    QVERIFY2(order == std::vector<std::string>({"showMainRequested", "shownChanged"}),
             "shownChanged was not emitted after showMainRequested");
}

void QmlBridgeTests::requestCloseDecides_data()
{
    QTest::addColumn<bool>("minimize");
    QTest::addColumn<bool>("to_tray");
    QTest::addColumn<bool>("tray");
    QTest::addColumn<bool>("confirm");
    QTest::addColumn<bool>("quitting");
    QTest::addColumn<QString>("outcome");
    const QString quit = QStringLiteral("quit");
    const QString minimize = QStringLiteral("minimize");
    const QString ask = QStringLiteral("ask");
    QTest::newRow("no option") << false << false << true << false << false << quit;
    QTest::newRow("no option, no tray") << false << false << false << false << false << quit;
    QTest::newRow("to the tray only when minimized") << false << true << true << false << false << quit;
    QTest::newRow("minimize") << true << false << true << false << false << minimize;
    QTest::newRow("minimize to the tray") << true << true << true << false << false << QStringLiteral("hide");
    // Without a tray the option does nothing.
    QTest::newRow("minimize, no tray") << true << true << false << false << false << quit;
    QTest::newRow("confirm") << false << false << true << true << false << ask;
    QTest::newRow("confirm, no tray") << false << false << false << true << false << ask;
    // A window that is only minimized or hidden is not asked about.
    QTest::newRow("all three") << true << true << true << true << false << QStringLiteral("hide");
    QTest::newRow("minimize and confirm") << true << false << true << true << false << minimize;
    QTest::newRow("minimize and confirm, no tray") << true << false << false << true << false << ask;
    QTest::newRow("quit requested") << true << true << true << true << true << QStringLiteral("close");
}

// What a close of the main window does for these sets of options.
void QmlBridgeTests::requestCloseDecides()
{
    QFETCH(bool, minimize);
    QFETCH(bool, to_tray);
    QFETCH(bool, tray);
    QFETCH(bool, confirm);
    QFETCH(bool, quitting);
    QFETCH(QString, outcome);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setTrayAvailableProbe([tray] { return tray; });
    shell.setWindowOptions(to_tray, minimize, confirm);
    if (quitting) shell.setQuitRequested();
    qml_test::CloseSignals seen(shell);
    const bool closes = outcome == QLatin1String("quit") || outcome == QLatin1String("close");

    QCOMPARE(shell.requestClose(), closes);

    QCOMPARE(fe.quits, outcome == QLatin1String("quit") ? 1 : 0);
    // The other outcomes are named after their signal.
    QCOMPARE(seen.take(), closes ? QString() : outcome);
}

// The question is answered once: No keeps the wallet open and the next exit
// asks again, Yes quits, and an answer with no question open does nothing.
void QmlBridgeTests::exitAsksOnce()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    qml_test::CloseSignals seen(shell);

    // Each request reports, so that the open question is raised.
    QVERIFY(!shell.requestExit());
    QVERIFY(!shell.requestExit());
    QCOMPARE(seen.take(), QStringLiteral("ask ask"));

    shell.answerExitConfirmation(false);
    QCOMPARE(seen.take(), QStringLiteral("closed"));
    shell.answerExitConfirmation(true);
    QCOMPARE(seen.take(), QString());
    QCOMPARE(fe.quits, 0);

    QVERIFY(!shell.requestExit());
    QCOMPARE(seen.take(), QStringLiteral("ask"));
    shell.answerExitConfirmation(true);
    QCOMPARE(seen.take(), QStringLiteral("closed"));
    QCOMPARE(fe.quits, 1);
    shell.answerExitConfirmation(true);
    QCOMPARE(seen.take(), QString());
    QCOMPARE(fe.quits, 1);
}

// An exit is not asked about once a quit is certain, and the question then
// closes; when the quit is not certain after all, it is asked about again.
void QmlBridgeTests::certainQuitIsNotAsked()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    int user_quits = 0;
    shell.setUserQuit([&user_quits] { ++user_quits; return false; });
    qml_test::CloseSignals seen(shell);

    QVERIFY(!shell.requestExit());
    QCOMPARE(seen.take(), QStringLiteral("ask"));
    shell.setQuitPending(true);
    QCOMPARE(seen.take(), QStringLiteral("closed"));
    QVERIFY(!shell.requestExit());
    QCOMPARE(seen.take(), QString());
    QCOMPARE(user_quits, 1);

    shell.setQuitPending(false);
    QVERIFY(!shell.requestExit());
    QCOMPARE(seen.take(), QStringLiteral("ask"));
    QCOMPARE(user_quits, 1);

    // The end of a hold leaves the open question, and it is closed once.
    shell.setQuitPending(false);
    QCOMPARE(seen.take(), QString());
    shell.setQuitPending(true);
    shell.setQuitPending(true);
    QCOMPARE(seen.take(), QStringLiteral("closed"));
    QCOMPARE(user_quits, 1);
    QCOMPARE(fe.quits, 0);
}

// A quit that sets quitRequested closes the open question, and a late Yes does
// not quit again.
void QmlBridgeTests::quitClosesTheQuestion()
{
    for (const bool core_stop : {false, true}) {
        std::atomic<int> disconnects{0};
        qml_test::ForwardingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
        ShellAdapter& shell = fe.provider().shell();
        shell.setMacCloseRule(false);
        shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
        qml_test::CloseSignals seen(shell);
        QVERIFY(!shell.requestExit());
        QCOMPARE(seen.take(), QStringLiteral("ask"));

        if (core_stop) {
            fe.requestQuitForCoreStop();
        } else {
            fe.requestQuit();
        }
        QCOMPARE(fe.quits, 1);
        QCOMPARE(seen.take(), QStringLiteral("closed"));
        shell.answerExitConfirmation(true);
        QCOMPARE(fe.quits, 1);
        QVERIFY(shell.requestExit());
        QCOMPARE(fe.quits, 1);
        QCOMPARE(seen.take(), QString());
    }
}

// macOS keeps its rule: the close hides to the tray, or quits, and nothing is
// asked.
void QmlBridgeTests::macCloseRuleUnchanged()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(true);
    bool tray = true;
    shell.setTrayAvailableProbe([&tray] { return tray; });
    shell.setWindowOptions(/*minimize_to_tray=*/false, /*minimize_on_close=*/true, /*confirm_on_close=*/true);
    qml_test::CloseSignals seen(shell);

    QVERIFY(!shell.requestClose());
    QCOMPARE(seen.take(), QStringLiteral("hide"));
    QCOMPARE(fe.quits, 0);

    tray = false;
    QVERIFY(shell.requestClose());
    QCOMPARE(fe.quits, 1);

    QVERIFY(shell.requestExit());
    QCOMPARE(fe.quits, 2);

    QCOMPARE(seen.take(), QString());
}

// A minimized window is hidden only when every condition holds.
void QmlBridgeTests::hidesWhenMinimizedDecides()
{
    enum Flipped { Nothing, Quit, Mac, Option, Tray };
    for (const Flipped flipped : {Nothing, Quit, Mac, Option, Tray}) {
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
        ShellAdapter& shell = fe.provider().shell();
        if (flipped == Quit) shell.setQuitRequested();
        shell.setMacCloseRule(flipped == Mac);
        shell.setWindowOptions(/*minimize_to_tray=*/flipped != Option, /*minimize_on_close=*/false, /*confirm_on_close=*/false);
        shell.setTrayAvailableProbe([flipped] { return flipped != Tray; });
        QVERIFY2(shell.hidesWhenMinimized() == (flipped == Nothing), qPrintable(QString::number(flipped)));
    }

    // The close rule that no test has replaced is the platform's.
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    shell.setWindowOptions(/*minimize_to_tray=*/true, /*minimize_on_close=*/false, /*confirm_on_close=*/false);
    shell.setTrayAvailableProbe([] { return true; });
#ifdef Q_OS_MACOS
    QVERIFY(!shell.hidesWhenMinimized());
#else
    QVERIFY(shell.hidesWhenMinimized());
#endif
}

void QmlBridgeTests::throwingHideMainStillClosesRunner()
{
    QVERIFY2(QThreadPool::globalInstance()->waitForDone(5000), "global pool busy before the test");
    PoolReaper reaper;

    std::atomic<bool> flag{false};
    std::atomic<int> disconnects{0};
    ThrowingHideFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));

    try {
        fe.detachModels();
    } catch (const std::runtime_error&) {
    }
    const bool posted = fe.callRunner().postPooled([&] { flag = true; }, {});
    qml_test::PumpFor(500ms);

    QVERIFY2(!flag, "a pooled call ran after a detach whose first hook threw");
    QVERIFY(QThreadPool::globalInstance()->waitForDone(0));
    QVERIFY(!posted);
}

void QmlBridgeTests::nativeWindowIdIsAHiddenWindow()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    const QWindowList before = QGuiApplication::topLevelWindows();
    QVERIFY(fe.construct());
    QWindowList added;
    for (QWindow* w : QGuiApplication::topLevelWindows()) {
        if (!before.contains(w)) added << w;
    }

    QVERIFY2(added.size() == 1, "construct() did not add exactly one top-level window");
    // Read before anything calls nativeWindowId(): winId() would create the
    // native window itself.
    QVERIFY2(added[0]->handle() != nullptr, "the anchor window has no native window after construct()");
    QVERIFY2(!added[0]->isVisible(), "the anchor window is visible");
    QCOMPARE(fe.nativeWindowId(), added[0]->winId());
    fe.destroyMain();
    QCOMPARE(fe.nativeWindowId(), WId(0));
}

void QmlBridgeTests::destroyMainClosesRunner()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY(fe.construct());
    fe.destroyMain();

    QVERIFY2(fe.callRunner().closed(), "destroyMain() left the call runner open");
    QVERIFY2(!fe.callRunner().postSerial([] {}, [] {}), "the call runner took a post after destroyMain()");
}

void QmlBridgeTests::hideMainHidesBeforeDrain()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    std::atomic<bool> hidden{false};
    std::atomic<bool> started{false};
    std::atomic<bool> saw_hidden{false};
    QObject::connect(&fe.provider().shell(), &ShellAdapter::hideMainRequested, &fe.provider().shell(),
                     [&hidden] { hidden = true; });
    const bool posted = fe.callRunner().postSerial(
        [&] {
            started = true;
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (!hidden && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(1ms);
            }
            saw_hidden = hidden.load();
        },
        {});
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!started && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    fe.detachModels();

    QVERIFY(posted);
    QVERIFY(started);
    QVERIFY2(saw_hidden, "the main window was hidden only after the in-flight serial call finished");
}

void QmlBridgeTests::hideMainHidesEveryTopLevelWindow()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    // A window the root does not know, as a view's createObject(window) makes.
    QWindow stray;
    stray.show();
    QVERIFY(stray.isVisible());
    fe.detachModels();

    QVERIFY2(!stray.isVisible(), "a top-level window the root does not know stayed visible after hideMain");
}

void QmlBridgeTests::constructTwiceThrows()
{
    std::atomic<int> disconnects{0};
    {
        QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
        QVERIFY(fe.construct());
        QVERIFY_THROWS_EXCEPTION(std::logic_error, fe.construct());
    }
    {
        QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
        QVERIFY(fe.construct());
        fe.destroyMain();
        QVERIFY_THROWS_EXCEPTION(std::logic_error, fe.construct());
    }
}

void QmlBridgeTests::emptyOnFailureRefused()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd::Callbacks callbacks = qml_test::CountingCallbacks(disconnects);
    callbacks.on_failure = nullptr;
    // The runner refuses an empty fail() with the same exception type, so only
    // the text shows that the front end's own check refused it.
    try {
        QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, callbacks);
        QFAIL("a front end was built with an empty on_failure");
    } catch (const std::invalid_argument& e) {
        QVERIFY2(std::string(e.what()).find("on_failure") != std::string::npos, e.what());
    }
}

void QmlBridgeTests::qtQuitAndExitReachRequestQuit()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QVERIFY(fe.construct());
    QQmlEngine* const engine = qmlEngine(fe.rootObject());
    QVERIFY(engine);
    Q_EMIT engine->quit();
    QCOMPARE(fe.quits, 1);
    Q_EMIT engine->exit(3);
    QVERIFY2(fe.quits == 2, "Qt.exit did not reach requestQuit");
}

void QmlBridgeTests::rootLoadErrorsReachStderr()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(QUrl(QStringLiteral("qrc:/qmltest/missing.qml")), qml_test::CountingCallbacks(disconnects));
    std::ostringstream err;
    std::streambuf* const old_cerr = std::cerr.rdbuf(err.rdbuf());
    qml_test::ScopeExit restore([old_cerr] { std::cerr.rdbuf(old_cerr); });
    try {
        fe.construct();
    } catch (const GuiFrontEndUnusable&) {
    }
    std::cerr.rdbuf(old_cerr);

    QVERIFY2(err.str().find("QML: qrc:/qmltest/missing.qml") != std::string::npos,
             "the QML errors were not written to stderr");
}

void QmlBridgeTests::unloadableRootEndsTheGui()
{
    // GuiMain builds its own application object, so it runs in a child copy of
    // this binary, with a data directory and settings of its own.
    constexpr int CHILD_BOUND_MS = 120000;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString datadir = dir.filePath(QStringLiteral("datadir"));
    QVERIFY(QDir().mkpath(datadir));
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), dir.filePath(QStringLiteral("config")));
    env.insert(QStringLiteral("GRC_QMLTEST_SETTINGS_DIR"), dir.filePath(QStringLiteral("config")));
    QProcess child;
    child.setProcessEnvironment(env);
    child.start(QCoreApplication::applicationFilePath(),
                {QString::fromLatin1(qml_test::GUIMAIN_CHILD_ARG), QStringLiteral("-regtest"),
                 QStringLiteral("-listen=0"), QStringLiteral("-datadir=") + datadir});
    QVERIFY2(child.waitForStarted(), "the GuiMain child did not start");
    const bool ended = child.waitForFinished(CHILD_BOUND_MS);
    if (!ended) {
        child.kill();
        child.waitForFinished();
    }
    const QString out = QString::fromLocal8Bit(child.readAllStandardOutput());
    const QString err = QString::fromLocal8Bit(child.readAllStandardError());
    const QByteArray tail = (QStringLiteral("\nchild stdout: ") + out.right(600) +
                             QStringLiteral("\nchild stderr: ") + err.right(600)).toLocal8Bit();

    QVERIFY2(ended, (QByteArray("the GuiMain child did not end") + tail).constData());
    QVERIFY2(out.contains(QStringLiteral("GUIMAIN RETURNED 1")),
             (QByteArray("GuiMain did not return: the process ended inside it") + tail).constData());
    QCOMPARE(child.exitStatus(), QProcess::NormalExit);
    QCOMPARE(child.exitCode(), EXIT_FAILURE);
    QVERIFY2(out.contains(QStringLiteral("MESSAGE BOX: The GUI could not start:")),
             (QByteArray("no message box named the failure") + tail).constData());
    QVERIFY2(err.contains(QStringLiteral("Error: the GUI could not start: QML: the root qrc:/qmltest/missing.qml")),
             (QByteArray("the failure was not written to stderr") + tail).constData());
    QVERIFY2(QFileInfo::exists(dir.filePath(QStringLiteral("config/Gridcoin/Gridcoin-Qt.ini"))),
             "the child's settings did not go to the temp directory");
}

void QmlBridgeTests::guiThreadExceptionCaughtInPlace()
{
    // HandleGuiThreadException runs in a child copy of this binary, once per
    // mode: a lost connection latches the process-wide disconnect state, and a
    // runaway exception ends in a modal and exit(1).
    constexpr int CHILD_BOUND_MS = 60000;
    for (const char* mode : {"disconnect", "runaway-std", "runaway-nonstd"}) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        QProcess child;
        child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(),
                    {QString::fromLatin1(qml_test::GUITHREAD_EXCEPTION_CHILD_ARG), QString::fromLatin1(mode)});
        const bool started = child.waitForStarted();
        const bool ended = started && child.waitForFinished(CHILD_BOUND_MS);
        if (started && !ended) {
            child.kill();
            child.waitForFinished();
        }
        const QString out = QString::fromLocal8Bit(child.readAllStandardOutput());
        const QString err = QString::fromLocal8Bit(child.readAllStandardError());
        const QByteArray tail = (QStringLiteral("\nchild stdout: ") + out.right(600) +
                                 QStringLiteral("\nchild stderr: ") + err.right(600)).toLocal8Bit();
        const auto why = [&](const char* text) {
            return QByteArray(mode) + QByteArray(": ") + QByteArray(text) + tail;
        };
        const bool lost_connection = std::string(mode) == "disconnect";

        QVERIFY2(started, why("the child did not start").constData());
        QVERIFY2(ended, why("the child did not end").constData());
        QVERIFY2(!out.contains(QStringLiteral("ESCAPED")), why("the handler let the exception escape").constData());
        QVERIFY2(child.exitStatus() == QProcess::NormalExit, why("the child did not exit normally").constData());
        if (lost_connection) {
            QVERIFY2(!out.contains(QStringLiteral("CHILD TIMED OUT")),
                     why("the quiet quit did not end the event loop").constData());
            QVERIFY2(!out.contains(QStringLiteral("MESSAGE BOX: A fatal error occurred")),
                     why("a lost connection took the runaway path").constData());
            QVERIFY2(out.contains(QStringLiteral("EXEC RETURNED 0")),
                     why("the event loop did not return 0").constData());
            QVERIFY2(child.exitCode() == 0, why("the child's exit code is not 0").constData());
        } else {
            QVERIFY2(!out.contains(QStringLiteral("HANDLER RETURNED")),
                     why("the handler returned instead of ending the process").constData());
            QVERIFY2(out.contains(QStringLiteral("MESSAGE BOX: A fatal error occurred")),
                     why("no runaway message box was shown").constData());
            QVERIFY2(child.exitCode() == 1, why("the child's exit code is not 1").constData());
        }
    }
}

void QmlBridgeTests::requestQuitSetsQuitRequested()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QSignalSpy spy(&fe.provider().shell(), &ShellAdapter::quitRequestedChanged);

    // The call RequestGuiQuit() makes on the registered front end, outside
    // any event loop.
    fe.requestQuit();

    QVERIFY2(fe.provider().shell().quitRequested(), "requestQuit() did not record the quit on the shell");
    QCOMPARE(spy.count(), 1);
}

void QmlBridgeTests::modalMessageReachesShellWithoutWaiting()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QmlCoreBridge bridge(fe.provider().shell());
    QSignalSpy spy(&fe.provider().shell(), &ShellAdapter::coreMessage);
    std::mutex m;
    std::atomic<bool> returned{false};

    bool returned_unpumped = false;
    int spy_before_pump = -1;
    {
        qml_test::Watchdog dog("modalMessageReachesShellWithoutWaiting");
        std::thread poster([&] {
            std::lock_guard<std::mutex> lock(m);
            DeliverCoreMessage(&bridge, &fe, "caption", "message", true);
            returned = true;
        });
        // No event is processed here, so a poster that waits for the GUI
        // thread cannot return.
        const auto deadline = std::chrono::steady_clock::now() + qml_test::WAIT_BOUND;
        while (!returned && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        returned_unpumped = returned.load();
        spy_before_pump = spy.count();
        if (returned_unpumped) {
            // The poster has let go of the lock the GUI thread wants.
            std::lock_guard<std::mutex> lock(m);
        }
        qml_test::PumpUntil([&] { return spy.count() == 1; }, qml_test::WAIT_BOUND);
        poster.join();
    }

    QVERIFY2(returned_unpumped, "the modal caller waited for the QML front end");
    QCOMPARE(spy_before_pump, 0);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toString(), QStringLiteral("caption"));
    QCOMPARE(spy.at(0).at(1).toString(), QStringLiteral("message"));
    QCOMPARE(spy.at(0).at(2).toBool(), true);
}

void QmlBridgeTests::serialRunnerThreadNeverWaits()
{
    qml_test::QueuingFrontEnd ack;
    qml_test::CoreMessageTarget target;
    std::atomic<int> notified{0};
    std::mutex m;
    std::atomic<bool> holds{false};
    std::atomic<bool> done{false};
    CoreMessageDelivery outcome = CoreMessageDelivery::Queued;
    QmlCallRunner runner(CountingPolicy(notified));

    bool posted = false;
    bool held = false;
    {
        qml_test::Watchdog dog("serialRunnerThreadNeverWaits");
        posted = runner.postSerial(
            [&] {
                std::lock_guard<std::mutex> lock(m);
                holds = true;
                outcome = DeliverCoreMessage(&target, &ack, "c", "m", true);
                done = true;
            },
            {});
        // No event is pumped before the GUI thread takes `m`, so a worker that
        // waits for the GUI thread while holding `m` deadlocks deterministically.
        const auto deadline = std::chrono::steady_clock::now() + qml_test::WAIT_BOUND;
        while (!holds && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        held = holds.load();
        if (posted && held) {
            {
                std::lock_guard<std::mutex> lock(m);
            }
            qml_test::PumpUntil([&] { return done.load(); }, qml_test::WAIT_BOUND);
        }
        runner.drain();
    }

    QVERIFY(posted);
    QVERIFY2(held, "the job never took the lock");
    QVERIFY2(outcome == CoreMessageDelivery::QueuedAndLogged, "a serial-lane modal message was not delivered queued and logged");
}

void QmlBridgeTests::pooledRunnerThreadNeverWaits()
{
    QVERIFY2(QThreadPool::globalInstance()->waitForDone(5000), "global pool busy before the test");

    qml_test::QueuingFrontEnd ack;
    qml_test::CoreMessageTarget target;
    std::atomic<int> notified{0};
    std::mutex m;
    std::atomic<bool> holds{false};
    std::atomic<bool> done{false};
    CoreMessageDelivery outcome = CoreMessageDelivery::Queued;
    QmlCallRunner runner(CountingPolicy(notified));
    PoolReaper reaper;

    bool posted = false;
    bool held = false;
    {
        qml_test::Watchdog dog("pooledRunnerThreadNeverWaits");
        posted = runner.postPooled(
            [&] {
                std::lock_guard<std::mutex> lock(m);
                holds = true;
                outcome = DeliverCoreMessage(&target, &ack, "c", "m", true);
                done = true;
            },
            {});
        const auto deadline = std::chrono::steady_clock::now() + qml_test::WAIT_BOUND;
        while (!holds && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        held = holds.load();
        if (posted && held) {
            {
                std::lock_guard<std::mutex> lock(m);
            }
            qml_test::PumpUntil([&] { return done.load(); }, qml_test::WAIT_BOUND);
        }
        runner.drain();
        QThreadPool::globalInstance()->waitForDone();
    }

    QVERIFY(posted);
    QVERIFY2(held, "the job never took the lock");
    QVERIFY2(outcome == CoreMessageDelivery::QueuedAndLogged, "a pooled-lane modal message was not delivered queued and logged");
}

void QmlBridgeTests::constructFailsWhenRootDoesNotLoad()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd fe(QUrl(QStringLiteral("qrc:/qmltest/missing.qml")), qml_test::CountingCallbacks(disconnects));

    // StartGridcoinQt then reports it in a message box and on stderr and
    // returns EXIT_FAILURE (unloadableRootEndsTheGui), instead of running
    // with no window.
    QVERIFY_THROWS_EXCEPTION(std::runtime_error, fe.construct());
}

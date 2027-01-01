// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/guifrontendtests.h"

#include "logging.h"
#include "qt/bitcoingui.h"
#include "qt/guifrontend.h"
#include "qt/splashscreen.h"
#include "qt/widgetsfrontend.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

//!
//! \file guifrontendtests.cpp
//! \brief The GuiFrontEnd seam's teardown contract (the detach order, its
//! idempotence, its resumption after a hook throws and the exception-path
//! guard), the slot signatures the string-invoked core bridges in
//! bitcoin.cpp depend on, and how DeliverCoreMessage routes a core message:
//! blocking for a front end that does not queue, queued and logged for one
//! that does. Also how long the messages of a failed start keep the GUI.
//!

namespace {

//! Records each detach hook it receives, in call order. Its public virtuals are
//! trivial: the tests drive only the non-virtual detachModels() and the guard.
class FakeGuiFrontEnd : public GuiFrontEnd
{
public:
    std::vector<std::string> calls;
    //! Hooks named here record their call and then throw std::runtime_error, on
    //! their first call only.
    std::set<std::string> throw_in;
    //! How many times onDetachStarting() ran.
    int closing_calls{0};
    //! The value of closing_calls when hideMain() ran.
    int closing_calls_seen_by_hide{-1};
    //! Run by hideMain() after it records, when set.
    std::function<void()> on_hide_main;

    QObject* construct() override { return nullptr; }
    void destroyMain() override {}
    QObject* createSplash() override { return nullptr; }
    void finishSplash() override {}
    void destroySplash() override {}
    void showBuildMismatchWarning(const QString&, const QString&) override {}
    void setIpcConnectionInfo(const GuiIpcInfo&) override {}
    void attachModels(const ModelBundle&) override {}
    void showMain(bool) override {}
    WId nativeWindowId() override { return 0; }
    void requestQuit() override {}

protected:
    void hideMain() override
    {
        closing_calls_seen_by_hide = closing_calls;
        Record("hideMain");
        if (on_hide_main) on_hide_main();
    }
    void detachClient() override { Record("detachClient"); }
    void detachWallet() override { Record("detachWallet"); }
    void detachMRC() override { Record("detachMRC"); }
    void detachResearcher() override { Record("detachResearcher"); }
    void detachVoting() override { Record("detachVoting"); }
    void detachPSGT() override { Record("detachPSGT"); }
    void onDetachStarting() noexcept override { ++closing_calls; }

private:
    void Record(const std::string& name)
    {
        calls.emplace_back(name);
        if (throw_in.erase(name) > 0) throw std::runtime_error(name + " threw");
    }
};

//! A front end that queues modal core messages.
class QueuingFakeGuiFrontEnd : public FakeGuiFrontEnd
{
public:
    bool queuesModalCoreMessages() const override { return true; }
};

//! Every event pump and no-pump window in these tests: a deadlock never
//! resolves, so a generous bound loses no power and keeps the emulated CI legs
//! green, as in GuiEventLoopTests.
constexpr std::chrono::seconds WAIT_BOUND{30};
//! The watchdog's bound: above 3 x WAIT_BOUND, the most any one test waits, so
//! a failure that is not a deadlock fails its case instead of aborting the
//! binary.
constexpr std::chrono::seconds WATCHDOG_BOUND{120};
static_assert(WATCHDOG_BOUND.count() == 120, "the watchdog's message names 120 s");
//! How long CoreMessageTarget::error() waits for its caller to come back, when
//! asked to. A caller blocked until the slot returns cannot come back during
//! the wait, so on correct code it always runs out and its length costs only
//! time. A caller that does not wait comes back a few instructions after its
//! post, so the check misses it only if that thread is not scheduled at all
//! for the whole window.
constexpr std::chrono::seconds CALLER_RETURN_WINDOW{2};

//! Processes events until `done()` holds or `bound` passes; returns done().
bool PumpUntil(const std::function<bool()>& done, std::chrono::milliseconds bound)
{
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

//! Aborts the process, naming the test, if it is not destroyed within
//! WATCHDOG_BOUND: a test that deadlocks then fails loudly instead of hanging.
class Watchdog
{
public:
    explicit Watchdog(const char* name)
        : m_thread([this, name] {
              std::unique_lock<std::mutex> lock(m_mutex);
              if (!m_cv.wait_for(lock, WATCHDOG_BOUND, [this] { return m_disarmed; })) {
                  // C stdio: a test that points std::cerr elsewhere still
                  // gets its name reported.
                  std::fputs("WATCHDOG: ", stderr);
                  std::fputs(name, stderr);
                  std::fputs(" did not finish within 120 s\n", stderr);
                  std::fflush(stderr);
                  // With QTest's SIGABRT handler installed, an abort from this
                  // thread printed its signal report without end. Restore the
                  // default action first, so the process ends at once.
                  std::signal(SIGABRT, SIG_DFL);
                  std::abort();
              }
          })
    {
    }

    ~Watchdog()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_disarmed = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_disarmed{false};
    std::thread m_thread;
};

//! Runs a function when it goes out of scope, on every exit path of a test.
class ScopeExit
{
public:
    explicit ScopeExit(std::function<void()> fn) : m_fn(std::move(fn)) {}
    ~ScopeExit()
    {
        if (m_fn) m_fn();
    }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

private:
    std::function<void()> m_fn;
};

//! Compare the recorded hooks element by element, so a failure names the first
//! hook that arrived out of order.
void CompareCalls(const std::vector<std::string>& calls, const std::vector<std::string>& expected)
{
    QCOMPARE(calls.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        QCOMPARE(QString::fromStdString(calls[i]), QString::fromStdString(expected[i]));
    }
}

} // namespace

// Outside the anonymous namespace: moc cannot process a Q_OBJECT class in one.
namespace gui_frontend_test {

//! A core-message target: error() counts into `calls` and records the last
//! `modal` flag and the thread it ran on.
class CoreMessageTarget : public QObject
{
    Q_OBJECT

public:
    std::atomic<int> calls{0};
    //! When set, error() waits up to CALLER_RETURN_WINDOW for the caller to set
    //! it, and saw_caller_returned records whether it did.
    std::atomic<bool>* caller_returned{nullptr};
    bool saw_caller_returned{false};
    std::atomic<bool> last_modal{false};
    std::atomic<QThread*> slot_thread{nullptr};

public Q_SLOTS:
    void error(const QString& caption, const QString& message, bool modal)
    {
        Q_UNUSED(caption);
        Q_UNUSED(message);
        if (caller_returned) {
            const auto deadline = std::chrono::steady_clock::now() + CALLER_RETURN_WINDOW;
            while (!caller_returned->load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            saw_caller_returned = caller_returned->load();
        }
        last_modal = modal;
        slot_thread = QThread::currentThread();
        ++calls;
    }
};

} // namespace gui_frontend_test

void GUIFrontEndTests::cleanupTestCase()
{
    // The log-capture tests each add a callback to the core logger that
    // test_main started, and must remove only that callback. While the logger
    // buffers, LogPrintStr keeps a line for later and calls no callback, so the
    // line logged here reaches this callback only if the logger still runs.
    std::mutex mutex;
    bool saw_sentinel = false;
    {
        const auto callback = LogInstance().PushBackCallback([&mutex, &saw_sentinel](const std::string& line) {
            std::lock_guard<std::mutex> lock(mutex);
            if (line.find("GUIFrontEndTests logger sentinel") != std::string::npos) saw_sentinel = true;
        });
        ScopeExit remove([callback] { LogInstance().DeleteCallback(callback); });
        LogPrintf("GUIFrontEndTests logger sentinel");
    }
    std::lock_guard<std::mutex> lock(mutex);
    QVERIFY2(saw_sentinel, "the core logger is buffering after GUIFrontEndTests (a test's restore disconnected it)");
}

void GUIFrontEndTests::detachSequence()
{
    FakeGuiFrontEnd fake;

    fake.detachModels();

    const std::vector<std::string> expected{
        "hideMain", "detachClient", "detachWallet", "detachMRC",
        "detachResearcher", "detachVoting", "detachPSGT"};
    CompareCalls(fake.calls, expected);
    if (QTest::currentTestFailed()) return;

    // Idempotent: the normal-path call and the exception-path guard can both run.
    fake.detachModels();
    CompareCalls(fake.calls, expected);
}

void GUIFrontEndTests::guardRunsDetachOnThrow()
{
    FakeGuiFrontEnd fake;

    try {
        FrontEndDetachGuard guard{fake};
        throw std::runtime_error("x");
    } catch (const std::runtime_error&) {
    }

    QCOMPARE(fake.calls.size(), size_t{7});
    QCOMPARE(QString::fromStdString(fake.calls.front()), QStringLiteral("hideMain"));
}

void GUIFrontEndTests::detachResumesAfterThrowingHook()
{
    FakeGuiFrontEnd fake;
    fake.throw_in = {"detachClient"};

    {
        FrontEndDetachGuard guard{fake};
        bool threw = false;
        size_t calls_at_throw = 0;
        try {
            fake.detachModels();
        } catch (const std::runtime_error&) {
            // detachClient threw out of the explicit call. Leaving the block runs
            // the guard, which must resume at the next hook.
            threw = true;
            calls_at_throw = fake.calls.size();
        }
        // detachModels() lets a hook's exception propagate to its caller.
        QVERIFY(threw);
        // The explicit call stopped at the hook that threw: only hideMain and
        // detachClient ran before the exception left it.
        QCOMPARE(calls_at_throw, size_t{2});
    }

    CompareCalls(fake.calls, {"hideMain", "detachClient", "detachWallet", "detachMRC",
                              "detachResearcher", "detachVoting", "detachPSGT"});
}

void GUIFrontEndTests::guardRunsEveryHookPastTwoThrows()
{
    FakeGuiFrontEnd fake;
    fake.throw_in = {"detachClient", "detachResearcher"};

    try {
        FrontEndDetachGuard guard{fake};
        throw std::runtime_error("unwind");
    } catch (const std::runtime_error&) {
    }

    // The guard alone, during unwinding, gets past both throwing hooks.
    CompareCalls(fake.calls, {"hideMain", "detachClient", "detachWallet", "detachMRC",
                              "detachResearcher", "detachVoting", "detachPSGT"});
}

void GUIFrontEndTests::bridgeSlotSignatures()
{
    // These are the slots bitcoin.cpp's bridges invoke by name through
    // QMetaObject::invokeMethod. A rename or a parameter-type change compiles
    // cleanly and only fails at run time, so pin them here. A second front
    // end's targets must provide the same slots.
    const QMetaObject& gui = BitcoinGUI::staticMetaObject;
    for (const char* slot : {"error(QString,QString,bool)",
                             "update(QString,QString,int,QString)",
                             "handleURI(QString)"}) {
        QVERIFY2(gui.indexOfSlot(QMetaObject::normalizedSignature(slot)) >= 0, slot);
    }

    const QMetaObject& splash = SplashScreen::staticMetaObject;
    QVERIFY2(splash.indexOfSlot(QMetaObject::normalizedSignature("showMessage(QString,int)")) >= 0,
             "showMessage(QString,int)");
}

// A front end that holds no quit need not override requestQuitForCoreStop():
// the base class's quits at once, through requestQuit().
void GUIFrontEndTests::coreStopQuitDefaultsToRequestQuit()
{
    struct CountingFrontEnd : FakeGuiFrontEnd
    {
        int quits{0};
        void requestQuit() override { ++quits; }
    } fake;

    fake.requestQuitForCoreStop();

    QCOMPARE(fake.quits, 1);
}

void GUIFrontEndTests::failedStartWaitsForItsMessages_data()
{
    QTest::addColumn<bool>("start_failed");
    QTest::addColumn<bool>("multiprocess");
    QTest::addColumn<QString>("messages"); // the answer after each pump, Unread, Closed or Dropped; the last one stays
    QTest::addColumn<int>("stop_after");   // a stop is asked for in this pump; 0: never
    QTest::addColumn<QString>("calls");
    QTest::addColumn<bool>("read");

    QTest::newRow("started") << false << false << QStringLiteral("U") << 0 << QStringLiteral("shutdown") << true;
    QTest::newRow("started, split build") << false << true << QStringLiteral("U") << 0 << QStringLiteral("") << true;
    QTest::newRow("failed, split build") << true << true << QStringLiteral("U") << 0 << QStringLiteral("") << true;
    QTest::newRow("failed, no message") << true << false << QStringLiteral("C") << 0 << QStringLiteral("shutdown pump") << true;
    QTest::newRow("failed, message closed") << true << false << QStringLiteral("UUC") << 0
                                            << QStringLiteral("shutdown pump pump pump") << true;
    QTest::newRow("failed, message dropped") << true << false << QStringLiteral("UD") << 0
                                             << QStringLiteral("shutdown pump pump") << false;
    QTest::newRow("failed, stop") << true << false << QStringLiteral("U") << 2 << QStringLiteral("shutdown pump pump") << false;
    QTest::newRow("failed, closed as the stop came") << true << false << QStringLiteral("UC") << 2
                                                     << QStringLiteral("shutdown pump pump") << true;
}

// The core is shut down first, so an open message holds up nothing but the end
// of the process. Only a failed start of the one-process build waits.
void GUIFrontEndTests::failedStartWaitsForItsMessages()
{
    QFETCH(bool, start_failed);
    QFETCH(bool, multiprocess);
    QFETCH(QString, messages);
    QFETCH(int, stop_after);
    QFETCH(QString, calls);
    QFETCH(bool, read);

    struct AnsweringFrontEnd : FakeGuiFrontEnd
    {
        StartupMessages answer{StartupMessages::Unread};
        StartupMessages startupMessages() const override { return answer; }
    } fake;

    QStringList seen;
    int pumps = 0;
    bool result = false;
    const auto pump = [&] {
        // A wait that asks for no stop would go on, and `seen` grow, for ever.
        if (pumps >= 20) throw std::runtime_error("the wait does not end");
        seen << QStringLiteral("pump");
        ++pumps;
        const QChar answer = messages.at(std::min<int>(pumps, messages.size()) - 1);
        fake.answer = answer == QLatin1Char('U') ? StartupMessages::Unread
                    : answer == QLatin1Char('C') ? StartupMessages::Closed
                                                 : StartupMessages::Dropped;
    };
    try {
        result = WaitForStartupMessages(
            fake, start_failed, multiprocess, [&] { seen << QStringLiteral("shutdown"); }, pump,
            // The bound of a wait that does not end: the calls then differ.
            [&] { return (stop_after > 0 && pumps >= stop_after) || pumps >= 10; });
    } catch (const std::runtime_error& e) {
        QFAIL(e.what());
    }

    QCOMPARE(seen.join(QLatin1Char(' ')), calls);
    QCOMPARE(result, read);

    // A front end that holds the core until a message is answered has none left.
    QVERIFY(FakeGuiFrontEnd().startupMessages() == StartupMessages::Closed);
}

void GUIFrontEndTests::widgetsPathBlocksUntilSlotReturns()
{
    FakeGuiFrontEnd fake;
    gui_frontend_test::CoreMessageTarget target;
    std::atomic<bool> caller_returned{false};
    target.caller_returned = &caller_returned;

    CoreMessageDelivery outcome = CoreMessageDelivery::Queued;
    {
        Watchdog dog("widgetsPathBlocksUntilSlotReturns");
        std::thread caller([&] {
            outcome = DeliverCoreMessage(&target, &fake, "caption", "message", true);
            caller_returned = true;
        });
        PumpUntil([&] { return target.calls == 1; }, WAIT_BOUND);
        caller.join();
    }

    QVERIFY2(outcome == CoreMessageDelivery::Blocking, "the Widgets path did not use the blocking connection");
    QVERIFY2(target.calls == 1, "the target's error slot did not run exactly once");
    QVERIFY2(target.slot_thread.load() == qApp->thread(), "the target's error slot did not run on the GUI thread");
    QVERIFY2(!target.saw_caller_returned, "the caller returned before the target's error slot returned");
}

void GUIFrontEndTests::detachClosesBeforeFirstHook()
{
    FakeGuiFrontEnd fake;
    fake.detachModels();
    QCOMPARE(fake.closing_calls, 1);
    QVERIFY2(fake.closing_calls_seen_by_hide == 1, "hideMain ran before onDetachStarting()");

    // A detach resumed after a throwing hook does not run the step again.
    FakeGuiFrontEnd fake2;
    fake2.throw_in = {"hideMain"};
    try {
        fake2.detachModels();
    } catch (const std::runtime_error&) {
    }
    fake2.detachModels();
    QCOMPARE(fake2.closing_calls, 1);
}

void GUIFrontEndTests::queuedModalMessageNeverBlocksPostingThread()
{
    QueuingFakeGuiFrontEnd fe;
    gui_frontend_test::CoreMessageTarget target;
    std::mutex m;
    std::atomic<bool> returned{false};

    CoreMessageDelivery outcome = CoreMessageDelivery::Queued;
    bool returned_unpumped = false;
    int calls_before_pump = -1;
    int calls_after_gui_post = -1;
    {
        Watchdog dog("queuedModalMessageNeverBlocksPostingThread");
        std::thread poster([&] {
            std::lock_guard<std::mutex> lock(m);
            outcome = DeliverCoreMessage(&target, &fe, "caption", "message", true);
            returned = true;
        });
        // No event is processed here, so a poster that waits for the GUI
        // thread cannot return.
        const auto deadline = std::chrono::steady_clock::now() + WAIT_BOUND;
        while (!returned && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        returned_unpumped = returned.load();
        calls_before_pump = target.calls.load();
        if (returned_unpumped) {
            // The poster has let go of the lock the GUI thread wants.
            std::lock_guard<std::mutex> lock(m);
        }
        PumpUntil([&] { return target.calls == 1; }, WAIT_BOUND);
        poster.join();

        // On the GUI thread too, the message is posted, not run inline.
        DeliverCoreMessage(&target, &fe, "c2", "m2", true);
        calls_after_gui_post = target.calls.load();
        PumpUntil([&] { return target.calls == 2; }, WAIT_BOUND);
    }

    QVERIFY2(returned_unpumped, "the modal caller waited for the GUI thread");
    QCOMPARE(calls_before_pump, 0);
    QCOMPARE(target.calls.load(), 2);
    QVERIFY(target.last_modal.load());
    QVERIFY(target.slot_thread.load() == qApp->thread());
    QVERIFY(outcome == CoreMessageDelivery::QueuedAndLogged);
    QCOMPARE(calls_after_gui_post, 1);
}

void GUIFrontEndTests::queuedModalMessageIsLogged()
{
    QueuingFakeGuiFrontEnd fe;
    gui_frontend_test::CoreMessageTarget target;

    std::mutex log_mutex;
    std::vector<std::string> log_lines;
    std::ostringstream err_capture;
    std::streambuf* const old_cerr = std::cerr.rdbuf();
    // test_main has already started the core logger, so this only adds a
    // callback. The restore removes that callback and puts std::cerr back on
    // every exit path, and leaves the logger running for the later tests.
    const auto callback = LogInstance().PushBackCallback([&log_mutex, &log_lines](const std::string& line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        log_lines.push_back(line);
    });
    ScopeExit restore([old_cerr, callback] {
        LogInstance().DeleteCallback(callback);
        std::cerr.rdbuf(old_cerr);
    });
    std::cerr.rdbuf(err_capture.rdbuf());

    bool pumped = false;
    {
        Watchdog dog("queuedModalMessageIsLogged");
        std::thread poster([&] {
            DeliverCoreMessage(&target, &fe, "mcap", "mtext", true);
            DeliverCoreMessage(&target, &fe, "ncap", "ntext", false);
        });
        // Pumped before the join: a modal call that waits for the GUI thread
        // returns only once its slot has run.
        pumped = PumpUntil([&] { return target.calls == 2; }, WAIT_BOUND);
        poster.join();
    }

    const std::string err = err_capture.str();
    int err_count = 0;
    for (auto pos = err.find("mcap: mtext"); pos != std::string::npos; pos = err.find("mcap: mtext", pos + 1)) {
        ++err_count;
    }
    int log_count = 0;
    int log_ncap = 0;
    {
        std::lock_guard<std::mutex> lock(log_mutex);
        for (const std::string& line : log_lines) {
            if (line.find("mcap: mtext") != std::string::npos) ++log_count;
            if (line.find("ncap") != std::string::npos) ++log_ncap;
        }
    }

    QVERIFY2(pumped, "the target's error slot did not run for both messages");
    QVERIFY2(err_count == 1, "a modal message was not written to stderr");
    QVERIFY2(err.find("ncap") == std::string::npos, "a non-modal message was written to stderr");
    QVERIFY2(log_count == 1, "a modal message was not written to the GUI log");
    QVERIFY2(log_ncap == 0, "a non-modal message was written to the GUI log");
}

void GUIFrontEndTests::widgetsFrontEndKeepsTheOldRouting()
{
    const std::unique_ptr<GuiFrontEnd> widgets = MakeWidgetsFrontEnd();
    QVERIFY2(!widgets->queuesModalCoreMessages(), "the Widgets front end queues modal core messages");

    gui_frontend_test::CoreMessageTarget target;
    std::mutex log_mutex;
    std::vector<std::string> log_lines;
    std::ostringstream err_capture;
    std::streambuf* const old_cerr = std::cerr.rdbuf();
    const auto callback = LogInstance().PushBackCallback([&log_mutex, &log_lines](const std::string& line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        log_lines.push_back(line);
    });
    ScopeExit restore([old_cerr, callback] {
        LogInstance().DeleteCallback(callback);
        std::cerr.rdbuf(old_cerr);
    });
    std::cerr.rdbuf(err_capture.rdbuf());

    CoreMessageDelivery modal_outcome = CoreMessageDelivery::Queued;
    CoreMessageDelivery plain_outcome = CoreMessageDelivery::Blocking;
    bool pumped = false;
    bool plain_returned_unpumped = false;
    int calls_before_plain = -1;
    int calls_after_plain = -1;
    {
        Watchdog dog("widgetsFrontEndKeepsTheOldRouting");
        std::thread caller([&] {
            modal_outcome = DeliverCoreMessage(&target, widgets.get(), "wcap", "wtext", true);
        });
        const bool modal_pumped = PumpUntil([&] { return target.calls == 1; }, WAIT_BOUND);
        caller.join();

        calls_before_plain = target.calls.load();
        std::atomic<bool> plain_returned{false};
        std::thread plain_caller([&] {
            plain_outcome = DeliverCoreMessage(&target, widgets.get(), "pcap", "ptext", false);
            plain_returned = true;
        });
        // No event is processed here: a queued call comes back at once with
        // its slot not yet run, a blocking one cannot come back, and a direct
        // one runs the slot on the caller's thread.
        const auto deadline = std::chrono::steady_clock::now() + WAIT_BOUND;
        while (!plain_returned && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        plain_returned_unpumped = plain_returned.load();
        calls_after_plain = target.calls.load();
        pumped = PumpUntil([&] { return target.calls == 2; }, WAIT_BOUND) && modal_pumped;
        plain_caller.join();
    }

    bool logged = false;
    {
        std::lock_guard<std::mutex> lock(log_mutex);
        for (const std::string& line : log_lines) {
            if (line.find("wcap") != std::string::npos || line.find("pcap") != std::string::npos) logged = true;
        }
    }
    const std::string err = err_capture.str();

    QVERIFY2(pumped, "the target's error slot did not run for both messages");
    QVERIFY2(modal_outcome == CoreMessageDelivery::Blocking, "the Widgets path did not use the blocking connection for a modal message");
    QVERIFY2(plain_outcome == CoreMessageDelivery::Queued, "the Widgets path did not queue a non-modal message");
    QVERIFY2(calls_after_plain == calls_before_plain, "the Widgets path ran the non-modal message's slot before the GUI thread processed events");
    QVERIFY2(plain_returned_unpumped, "the Widgets path's non-modal caller waited for the GUI thread");
    QVERIFY2(target.slot_thread.load() == qApp->thread(), "the Widgets path's non-modal slot did not run on the GUI thread");
    QVERIFY2(!logged && err.find("wcap") == std::string::npos && err.find("pcap") == std::string::npos,
             "the Widgets path wrote to stderr or the GUI log");
}

void GUIFrontEndTests::detachGuardReapsGlobalPool()
{
    QVERIFY2(QThreadPool::globalInstance()->waitForDone(5000), "global pool busy before the test");

    bool done_after_normal = false;
    bool done_after_throw = false;
    for (const bool throwing : {false, true}) {
        FakeGuiFrontEnd fake;
        std::atomic<bool> done{false};
        std::atomic<bool> release{false};
        // Spins until released, so the pool is busy while the guard runs.
        QThreadPool::globalInstance()->start([&done, &release] {
            for (int i = 0; i < 30000 && !release; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            done = true;
        });
        std::thread helper([&release] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            release = true;
        });
        try {
            FrontEndDetachGuard guard{fake};
            if (throwing) throw std::runtime_error("unwind");
        } catch (const std::runtime_error&) {
        }
        (throwing ? done_after_throw : done_after_normal) = done.load();
        helper.join();
        QThreadPool::globalInstance()->waitForDone();
    }

    QVERIFY2(done_after_normal, "the guard returned with a global-pool job still running");
    QVERIFY2(done_after_throw, "the guard returned with a global-pool job still running (throwing exit)");
}

void GUIFrontEndTests::detachGuardReapsJobStartedByHook()
{
    QVERIFY2(QThreadPool::globalInstance()->waitForDone(5000), "global pool busy before the test");

    std::atomic<bool> done{false};
    FakeGuiFrontEnd fake;
    fake.on_hide_main = [&done] {
        QThreadPool::globalInstance()->start([&done] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            done = true;
        });
    };
    try {
        FrontEndDetachGuard guard{fake};
        throw std::runtime_error("unwind");
    } catch (const std::runtime_error&) {
    }
    const bool done_after_throw = done.load();
    QThreadPool::globalInstance()->waitForDone();

    QVERIFY2(done_after_throw, "the guard returned before a job its detach started had finished");
}

// The guard waits for the global pool's jobs and leaves its threads: a job
// started after the guard runs on the thread the earlier job used, which still
// holds that job's thread-local mark.
void GUIFrontEndTests::detachGuardKeepsPoolThreads()
{
    // With no thread left in the pool, job A gets a new one.
    QVERIFY2(QThreadPool::globalInstance()->waitForDone(5000), "global pool busy before the test");

    static thread_local bool marked = false;
    std::atomic<bool> release{false};
    std::atomic<bool> a_done{false};
    std::atomic<QThread*> a_thread{nullptr};
    // Spins until released, so the pool is busy while the guard runs.
    QThreadPool::globalInstance()->start([&release, &a_done, &a_thread] {
        a_thread = QThread::currentThread();
        marked = true;
        for (int i = 0; i < 30000 && !release; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        a_done = true;
    });
    // Not a pool job, which would take a second pool thread, and not a timer:
    // the guard's wait runs no events.
    std::thread helper([&release] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        release = true;
    });
    {
        FakeGuiFrontEnd fake;
        FrontEndDetachGuard guard{fake};
    }
    const bool a_done_after_guard = a_done.load();
    helper.join();

    std::atomic<bool> b_done{false};
    std::atomic<bool> b_marked{false};
    QThreadPool::globalInstance()->start([&b_done, &b_marked] {
        b_marked = marked;
        b_done = true;
    });
    QThreadPool::globalInstance()->waitForDone();

    QVERIFY2(a_done_after_guard, "the guard returned with a global-pool job still running");
    QVERIFY2(a_thread.load() != nullptr && a_thread.load() != QThread::currentThread(),
             "job A did not run on a pool thread");
    QVERIFY2(b_done.load(), "job B did not run");
    QVERIFY2(b_marked.load(), "the detach guard ended the global pool's threads");
}

#include "guifrontendtests.moc"

// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_QMLTESTUTIL_H
#define BITCOIN_QT_QUICK_TEST_QMLTESTUTIL_H

#include <qt/quick/qmlfrontend.h>

#include <QApplication>
#include <QCoreApplication>
#include <QObject>
#include <QString>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! Every event pump and no-pump window under the watchdog: a deadlock never
//! resolves, so a generous bound loses no power and keeps slow CI legs green.
constexpr std::chrono::seconds WAIT_BOUND{30};
//! The watchdog's bound, far above WAIT_BOUND: a wait that runs out ends its
//! case well before the watchdog, which would abort the binary. Many slow waits
//! that each succeed under one Watchdog can add up to it.
constexpr std::chrono::seconds WATCHDOG_BOUND{120};
//! The most that one turn of PumpUntil counts against its bound.
constexpr std::chrono::milliseconds TURN_BOUND{100};

//! Processes events until `done()` holds or `bound` passes; returns done().
//! On a loaded machine this thread can stand still for longer than `bound`. A
//! turn therefore counts for TURN_BOUND at most, so that events queued
//! meanwhile still get their turns. By the clock the wait ends after
//! `clock_bound`, or after `bound` when that is longer, however slow the turns
//! are. A wait in which a turn was cut says so on stderr.
inline bool PumpUntil(const std::function<bool()>& done, std::chrono::milliseconds bound,
                      std::chrono::milliseconds clock_bound = WAIT_BOUND)
{
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::duration time) { return std::chrono::duration_cast<std::chrono::milliseconds>(time).count(); };
    const auto start = Clock::now();
    const auto deadline = start + std::max(bound, clock_bound);
    auto last = start;
    Clock::duration counted{0};
    Clock::duration longest{0};
    bool held = false;
    while (!held && counted < bound && last < deadline) {
        QCoreApplication::processEvents();
        held = done();
        if (!held) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto now = Clock::now();
        const Clock::duration turn = now - last;
        counted += std::min<Clock::duration>(turn, TURN_BOUND);
        longest = std::max(longest, turn);
        last = now;
    }
    if (!held) held = done();
    if (longest > TURN_BOUND) {
        std::cerr << "PumpUntil: a turn took " << ms(longest) << " ms; bound " << bound.count() << " ms, waited "
                  << ms(last - start) << " ms, " << (held ? "done" : "not done") << std::endl;
    }
    return held;
}

//! Processes events for `span`.
inline void PumpFor(std::chrono::milliseconds span)
{
    const auto deadline = std::chrono::steady_clock::now() + span;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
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
                  std::cerr << "WATCHDOG: " << name << " did not finish within " << WATCHDOG_BOUND.count()
                            << " s" << std::endl;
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

//! A gate a worker waits on until a test opens it; bounded, so a test that
//! forgets to open it fails instead of hanging.
class Latch
{
public:
    std::atomic<bool> open{false};

    void wait()
    {
        for (int i = 0; i < 30000 && !open; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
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

//! A core-message target: error() counts into `calls`.
class CoreMessageTarget : public QObject
{
    Q_OBJECT

public:
    std::atomic<int> calls{0};
    std::atomic<bool>* caller_returned{nullptr};
    bool saw_caller_returned{false};

public Q_SLOTS:
    void error(const QString& caption, const QString& message, bool modal)
    {
        Q_UNUSED(caption);
        Q_UNUSED(message);
        Q_UNUSED(modal);
        saw_caller_returned = caller_returned && caller_returned->load();
        ++calls;
    }
};

//! What QmlTestApplication swallowed: the text and the thread of each
//! exception, GUI thread only. main() checks it is empty at the end.
inline std::vector<std::pair<std::string, QThread*>> g_rethrown;

//! What the tests' policies were handed through fail(): the text and the
//! thread of each exception. main() checks it is empty at the end.
inline std::vector<std::pair<std::string, QThread*>> g_failed;

//! How often a front end built with CountingCallbacks asked for the blockchain
//! data to be deleted. GUI thread only.
inline int g_reset_requests{0};

//! A policy fail() for the tests: records what it is handed into g_failed.
inline void RecordFailure(std::exception_ptr ep)
{
    try {
        std::rethrow_exception(ep);
    } catch (const std::exception& ex) {
        g_failed.push_back({ex.what(), QThread::currentThread()});
    } catch (...) {
        g_failed.push_back({"<non-std>", QThread::currentThread()});
    }
}

//! Stands in for GridcoinApplication::notify: it catches an exception from an
//! event handler instead of letting it abort the test binary, and records it.
//! What it swallows is checked at the end of main().
class QmlTestApplication : public QApplication
{
public:
    using QApplication::QApplication;

    bool notify(QObject* receiver, QEvent* event) override
    {
        try {
            return QApplication::notify(receiver, event);
        } catch (const std::exception& ex) {
            g_rethrown.push_back({ex.what(), QThread::currentThread()});
            return true;
        } catch (...) {
            g_rethrown.push_back({"<non-std>", QThread::currentThread()});
            return true;
        }
    }
};

//! A front end that counts the quits it is asked for instead of quitting.
class CountingQuitFrontEnd : public QmlFrontEnd
{
public:
    using QmlFrontEnd::QmlFrontEnd;

    //! GUI thread only.
    int quits{0};

    void requestQuit() override { ++quits; }
};

//! A counting front end that also quits as QmlFrontEnd does: the shell records
//! the quit, and the event loop, when one runs, returns.
class ForwardingQuitFrontEnd : public CountingQuitFrontEnd
{
public:
    using CountingQuitFrontEnd::CountingQuitFrontEnd;

    void requestQuit() override
    {
        ++quits;
        QmlFrontEnd::requestQuit();
    }
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_QMLTESTUTIL_H

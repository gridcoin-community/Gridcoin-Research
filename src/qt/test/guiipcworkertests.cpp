// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/guiipcworkertests.h"

#include "qt/guiipcworker.h"
#include "sync.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;

using Role = GuiIpcWorker::Role;

//! The future is ready within ten seconds, so a regression fails rather than hangs.
bool ReadySoon(const std::future<void>& future)
{
    return future.valid() && future.wait_for(10s) == std::future_status::ready;
}

//! The thread \p worker runs its jobs on.
std::thread::id ThreadOf(GuiIpcWorker& worker)
{
    std::thread::id id;
    const std::future<void> done = worker.Post([&id] { id = std::this_thread::get_id(); });
    if (!ReadySoon(done)) return {};
    return id;
}

//! Sets its flag when it is destroyed, which a job that holds the only reference to it does when
//! the job is destroyed. It takes its time first, so that a future made ready before the job was
//! destroyed would be seen before the flag.
class Token
{
public:
    explicit Token(std::atomic<bool>& destroyed) : m_destroyed(destroyed) {}

    ~Token()
    {
        std::this_thread::sleep_for(100ms);
        m_destroyed = true;
    }

    Token(const Token&) = delete;
    Token& operator=(const Token&) = delete;

private:
    std::atomic<bool>& m_destroyed;
};

//! Holds the jobs that wait on it until it is opened, or for ten seconds. Its destructor opens it,
//! so declare it after the worker whose job it holds: the worker's join then cannot wait on it.
class Gate
{
public:
    Gate() : m_opened(m_promise.get_future().share()) {}
    ~Gate() { Open(); }

    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;

    void Open()
    {
        if (!m_done) {
            m_done = true;
            m_promise.set_value();
        }
    }

    //! A job that sets \p ended once the gate has opened.
    std::function<void()> Job(std::atomic<bool>& ended) const
    {
        return [opened = m_opened, &ended] {
            opened.wait_for(10s);
            ended = true;
        };
    }

private:
    std::promise<void> m_promise;
    std::shared_future<void> m_opened;
    bool m_done{false};
};
} // namespace

// Every job runs on one thread, not the GUI's, in the order posted, and one that throws does not
// end that thread. The worker is the process's worker for its role while it lives.
void GuiIpcWorkerTests::runsJobsInOrderOnOneThread()
{
    const std::thread::id gui_thread = std::this_thread::get_id();
    QVERIFY(GuiIpcWorker::Current(Role::Modal) == nullptr);
    QVERIFY(GuiIpcWorker::Current(Role::CoinLoad) == nullptr);

    {
        // Before the worker, so that they outlive any job it still runs as it goes.
        Mutex mutex;
        std::vector<int> order;
        std::vector<std::thread::id> threads;
        std::vector<std::future<void>> done;

        GuiIpcWorker worker(Role::Modal);
        QVERIFY(GuiIpcWorker::Current(Role::Modal) == &worker);
        QVERIFY(GuiIpcWorker::Current(Role::CoinLoad) == nullptr);

        for (int i = 0; i < 3; ++i) {
            done.push_back(worker.Post([&, i] {
                LOCK(mutex);
                order.push_back(i);
                threads.push_back(std::this_thread::get_id());
            }));
        }

        done.push_back(worker.Post([] { throw std::runtime_error("a job that throws"); }));
        done.push_back(worker.Post([&] {
            LOCK(mutex);
            threads.push_back(std::this_thread::get_id());
        }));

        for (const std::future<void>& future : done) {
            QVERIFY(ReadySoon(future));
        }

        LOCK(mutex);
        QVERIFY(order == (std::vector<int>{0, 1, 2}));
        QVERIFY(threads.size() == 4);
        QVERIFY(threads[0] != gui_thread);
        QVERIFY(std::all_of(threads.begin(), threads.end(), [&](const std::thread::id& id) { return id == threads[0]; }));
    }

    QVERIFY(GuiIpcWorker::Current(Role::Modal) == nullptr);
}

// The two roles run on threads of their own, so a coin load runs while a modal job is still busy.
// A second worker for a role is not the process's worker for it.
void GuiIpcWorkerTests::eachRoleHasItsOwnThread()
{
    // Before the workers, so that they outlive any job a worker still runs as it goes.
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::atomic<bool> modal_busy{false};
    std::thread::id coin_thread;

    GuiIpcWorker modal(Role::Modal);
    GuiIpcWorker coin_load(Role::CoinLoad);

    // Lets the modal job go however the case ends, before the workers go.
    struct ReleaseOnExit
    {
        std::promise<void>& promise;
        bool released{false};

        void Now()
        {
            if (!released) {
                released = true;
                promise.set_value();
            }
        }

        ~ReleaseOnExit() { Now(); }
    } release_on_exit{release};

    QVERIFY(GuiIpcWorker::Current(Role::Modal) == &modal);
    QVERIFY(GuiIpcWorker::Current(Role::CoinLoad) == &coin_load);

    {
        GuiIpcWorker second(Role::Modal);
        QVERIFY(GuiIpcWorker::Current(Role::Modal) == &modal);
    }
    QVERIFY(GuiIpcWorker::Current(Role::Modal) == &modal);

    const std::future<void> modal_done = modal.Post([&modal_busy, released] {
        modal_busy = true;
        released.wait_for(10s);
    });

    // The modal job has begun, and holds its worker.
    QTRY_VERIFY_WITH_TIMEOUT(modal_busy.load(), 10000);

    const std::future<void> coin_done = coin_load.Post([&coin_thread] { coin_thread = std::this_thread::get_id(); });

    // The coin load finished while the modal job still waits.
    QVERIFY(ReadySoon(coin_done));
    QVERIFY(modal_done.valid());
    QVERIFY(modal_done.wait_for(0s) != std::future_status::ready);

    release_on_exit.Now();
    QVERIFY(ReadySoon(modal_done));

    const std::thread::id modal_thread = ThreadOf(modal);
    QVERIFY(modal_thread != std::thread::id{});
    QVERIFY(coin_thread != std::thread::id{});
    QVERIFY(modal_thread != coin_thread);
    QVERIFY(modal_thread != std::this_thread::get_id());
    QVERIFY(coin_thread != std::this_thread::get_id());
}

// A job's future is ready only once the job has run and has been destroyed with what it captured;
// also when the job threw.
void GuiIpcWorkerTests::futureIsReadyOnceTheJobIsGone()
{
    std::atomic<bool> destroyed{false};
    std::atomic<bool> destroyed_after_throw{false};
    std::atomic<bool> ran{false};
    std::future<void> done;

    GuiIpcWorker worker(Role::Modal);

    {
        auto token = std::make_shared<Token>(destroyed);
        done = worker.Post([token = std::move(token), &ran] { ran = true; });
    }

    QVERIFY(ReadySoon(done));
    QVERIFY(ran.load());
    QVERIFY(destroyed.load());

    {
        auto token = std::make_shared<Token>(destroyed_after_throw);
        done = worker.Post([token = std::move(token)] { throw std::runtime_error("a job that throws"); });
    }

    QVERIFY(ReadySoon(done));
    QVERIFY(destroyed_after_throw.load());
}

// The worker is joined by its destructor, which runs the jobs still queued first.
void GuiIpcWorkerTests::runsQueuedJobsBeforeItGoes()
{
    std::atomic<int> ran{0};
    std::vector<std::future<void>> done;

    {
        GuiIpcWorker worker(Role::CoinLoad);
        done.push_back(worker.Post([] { std::this_thread::sleep_for(50ms); }));

        for (int i = 0; i < 5; ++i) {
            done.push_back(worker.Post([&ran] { ++ran; }));
        }
    }

    QCOMPARE(ran.load(), 5);

    for (const std::future<void>& future : done) {
        QVERIFY(future.valid());
        QVERIFY(future.wait_for(0s) == std::future_status::ready);
    }
}

// A job posted while the worker is being destroyed is refused: its future is
// invalid and it never runs.
void GuiIpcWorkerTests::postWhileGoingIsRefused()
{
    std::atomic<bool> second_ran{false};
    std::atomic<int> second_valid{-1};
    std::future<void> first;

    {
        GuiIpcWorker worker(Role::CoinLoad);

        first = worker.Post([&worker, &second_ran, &second_valid] {
            // Long enough for the destructor below to have begun.
            std::this_thread::sleep_for(100ms);

            const std::future<void> second = worker.Post([&second_ran] { second_ran = true; });
            second_valid = second.valid() ? 1 : 0;
        });
    }

    QVERIFY(first.valid());
    QVERIFY(first.wait_for(0s) == std::future_status::ready);
    QCOMPARE(second_valid.load(), 0);
    QVERIFY(!second_ran.load());
}

// Drain() returns only once a job posted before it has ended.
void GuiIpcWorkerTests::drainWaitsForTheJobsPosted()
{
    std::atomic<bool> ended{false};
    GuiIpcWorker worker(Role::Modal);
    Gate gate;

    QVERIFY(worker.Post(gate.Job(ended)).valid());

    // What it finds when it returns.
    std::future<bool> drained = std::async(std::launch::async, [&worker, &ended] {
        worker.Drain();
        return ended.load();
    });

    const bool returned_early = drained.wait_for(200ms) == std::future_status::ready;
    gate.Open();

    QVERIFY(!returned_early);
    QVERIFY(drained.wait_for(10s) == std::future_status::ready);
    QVERIFY(drained.get());
}

// A worker that was given no job has no thread, and Drain() does not start one.
void GuiIpcWorkerTests::drainStartsNoThread()
{
    GuiIpcWorker worker(Role::Modal);

    worker.Drain();
    QVERIFY(!worker.Started());

    QVERIFY(ReadySoon(worker.Post([] {})));
    QVERIFY(worker.Started());
}

// The guard waits for the job however its scope ends.
void GuiIpcWorkerTests::drainGuardWaitsOnReturnAndOnThrow()
{
    for (const bool by_throw : {false, true}) {
        std::atomic<bool> ended{false};
        GuiIpcWorker worker(Role::Modal);
        Gate gate;

        QVERIFY(worker.Post(gate.Job(ended)).valid());

        std::future<bool> left = std::async(std::launch::async, [&worker, &ended, by_throw] {
            try {
                const ModalWorkerDrainGuard guard{&worker, /*armed=*/true};
                if (by_throw) throw std::runtime_error("left by an exception");
            } catch (const std::runtime_error&) {
            }
            return ended.load();
        });

        const bool left_early = left.wait_for(200ms) == std::future_status::ready;
        gate.Open();

        QVERIFY2(!left_early, by_throw ? "left by a throw" : "left by a return");
        QVERIFY(left.wait_for(10s) == std::future_status::ready);
        QVERIFY(left.get());
    }
}

// The split build does not arm it. Nor does a missing worker matter.
void GuiIpcWorkerTests::unarmedDrainGuardDoesNotWait()
{
    std::atomic<bool> ended{false};
    GuiIpcWorker worker(Role::Modal);
    Gate gate;

    const std::future<void> done = worker.Post(gate.Job(ended));

    {
        const ModalWorkerDrainGuard unarmed{&worker, /*armed=*/false};
        const ModalWorkerDrainGuard no_worker{nullptr, /*armed=*/true};
    }

    QVERIFY(!ended.load());
    gate.Open();
    QVERIFY(ReadySoon(done));
}

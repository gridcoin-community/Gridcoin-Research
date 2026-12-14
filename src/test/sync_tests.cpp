// Copyright (c) 2012-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <logging.h>
#include <sync.h>
#include <util/threadnames.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <boost/test/unit_test.hpp>

BOOST_AUTO_TEST_SUITE(sync_tests)

BOOST_AUTO_TEST_CASE(potential_deadlock_detected)
{
    #ifdef DEBUG_LOCKORDER
    bool prev_lockorder_abort = GetLockOrderDebugAbort();
    bool prev_lockorder_throw_exception = GetLockOrderDebugThrowException();

    SetLockOrderDebugAbort(false);
    SetLockOrderDebugThrowException(true);

    #endif

    CCriticalSection mutex1, mutex2;
    {
        LOCK2(mutex1, mutex2);
    }
    BOOST_CHECK(LockStackEmpty());
    bool error_thrown = false;
    try {
        LOCK2(mutex2, mutex1);
    } catch (const std::logic_error& e) {
        BOOST_CHECK_EQUAL(e.what(), "potential deadlock detected: mutex1 -> mutex2 -> mutex1");
        error_thrown = true;
    }
    BOOST_CHECK(LockStackEmpty());
    #ifdef DEBUG_LOCKORDER
    BOOST_CHECK(error_thrown);
    #else
    BOOST_CHECK(!error_thrown);
    #endif

    #ifdef DEBUG_LOCKORDER
    SetLockOrderDebugAbort(prev_lockorder_abort);
    SetLockOrderDebugThrowException(prev_lockorder_throw_exception);
    #endif
}

#ifdef DEBUG_LOCKORDER
namespace {
//! Route the checker's verdict to an exception for the duration of a case.
struct ThrowOnReport
{
    const bool m_abort;
    const bool m_throw;
    ThrowOnReport() : m_abort(GetLockOrderDebugAbort()), m_throw(GetLockOrderDebugThrowException())
    {
        SetLockOrderDebugAbort(false);
        SetLockOrderDebugThrowException(true);
    }
    ~ThrowOnReport()
    {
        SetLockOrderDebugAbort(m_abort);
        SetLockOrderDebugThrowException(m_throw);
    }
};

//! Run \p f and return the checker's message, or the empty string if it
//! reported nothing.
template <typename F>
std::string ReportFrom(F&& f)
{
    try {
        f();
    } catch (const std::logic_error& e) {
        return e.what();
    }
    return "";
}

//! Collect the lines the logger prints while in scope. The callback runs on the
//! thread that logs; read the lines only when no other thread is logging.
struct CaptureLog
{
    std::vector<std::string> m_lines;
    std::list<std::function<void(const std::string&)>>::iterator m_callback;

    CaptureLog()
        : m_callback(LogInstance().PushBackCallback([this](const std::string& s) { m_lines.push_back(s); }))
    {
    }
    ~CaptureLog() { LogInstance().DeleteCallback(m_callback); }
    CaptureLog(const CaptureLog&) = delete;
    CaptureLog& operator=(const CaptureLog&) = delete;

    size_t CountContaining(const std::string& needle) const
    {
        return std::count_if(m_lines.begin(), m_lines.end(),
                             [&](const std::string& line) { return line.find(needle) != std::string::npos; });
    }
};

//! Overwrite the stack below the caller, where the frames of the lock calls it
//! has returned from were.
[[gnu::noinline]] void OverwriteStack()
{
    volatile unsigned char buf[64 * 1024];
    for (volatile unsigned char& b : buf) b = 0;
}

// Longer than any std::string keeps inline, so a copy of it is on the heap.
const std::string RECORDER_THREAD{"sync_tests-order-recorder"};
// Short enough for the 64-bit standard libraries to keep inline, so a copy of
// it is in the frame that made the copy.
const std::string HOLDER_THREAD{"sync_holder"};
} // anonymous namespace

// A plain try-lock stays in the hierarchy: the reverse order is reported even
// though a try-lock cannot wait, as upstream chose (bitcoin/bitcoin#9674).
BOOST_AUTO_TEST_CASE(plain_try_lock_in_the_reverse_order_is_still_reported)
{
    ThrowOnReport guard;

    {
        CCriticalSection mutex1, mutex2;
        {
            LOCK(mutex1);
            TRY_LOCK(mutex2, taken);
            BOOST_REQUIRE(taken.owns_lock());
        }
        BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex2, mutex1); }),
                          "potential deadlock detected: mutex1 -> mutex2 -> mutex1");
        BOOST_CHECK(LockStackEmpty());
    }
    {
        CCriticalSection mutex1, mutex2;
        {
            LOCK2(mutex1, mutex2);
        }
        BOOST_CHECK_EQUAL(ReportFrom([&] {
            LOCK(mutex2);
            TRY_LOCK(mutex1, taken);
            BOOST_REQUIRE(taken.owns_lock());
        }), "potential deadlock detected: mutex1 -> mutex2 -> mutex1");
        BOOST_CHECK(LockStackEmpty());
    }
}

// TRY_LOCK_ORDER_EXEMPT is outside the hierarchy: no order is recorded into it
// and none checked, so the same two shapes are silent.
BOOST_AUTO_TEST_CASE(order_exempt_try_lock_in_the_reverse_order_is_not_reported)
{
    ThrowOnReport guard;

    {
        CCriticalSection mutex1, mutex2;
        {
            LOCK(mutex1);
            TRY_LOCK_ORDER_EXEMPT(mutex2, taken);
            BOOST_REQUIRE(taken.owns_lock());
        }
        BOOST_CHECK(LockStackEmpty());
        BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex2, mutex1); }), "");
        BOOST_CHECK(LockStackEmpty());
    }
    {
        CCriticalSection mutex1, mutex2;
        {
            LOCK2(mutex1, mutex2);
        }
        BOOST_CHECK_EQUAL(ReportFrom([&] {
            LOCK(mutex2);
            TRY_LOCK_ORDER_EXEMPT(mutex1, taken);
            BOOST_REQUIRE(taken.owns_lock());
        }), "");
        BOOST_CHECK(LockStackEmpty());
    }
}

// The lock an order-exempt try acquired is held like any other: a blocking lock
// taken while it is held is a real order, and its reverse is a real deadlock.
BOOST_AUTO_TEST_CASE(blocking_lock_taken_while_an_order_exempt_try_lock_is_held_is_still_ordered)
{
    ThrowOnReport guard;

    CCriticalSection mutex1, mutex2;
    {
        TRY_LOCK_ORDER_EXEMPT(mutex2, taken);
        BOOST_REQUIRE(taken.owns_lock());
        LOCK(mutex1);
    }
    BOOST_CHECK(LockStackEmpty());
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex1, mutex2); }),
                      "potential deadlock detected: mutex2 -> mutex1 -> mutex2");
    BOOST_CHECK(LockStackEmpty());
}

// Seeing a pair by an order-exempt try-lock first must not stop the same pair
// from being recorded, and later reported, when it is taken with blocking locks.
BOOST_AUTO_TEST_CASE(a_blocking_order_is_recorded_after_the_same_exempt_order)
{
    ThrowOnReport guard;

    CCriticalSection mutex1, mutex2;
    {
        LOCK(mutex1);
        TRY_LOCK_ORDER_EXEMPT(mutex2, taken);
        BOOST_REQUIRE(taken.owns_lock());
    }
    {
        LOCK2(mutex1, mutex2);
    }
    BOOST_CHECK(LockStackEmpty());
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex2, mutex1); }),
                      "potential deadlock detected: mutex1 -> mutex2 -> mutex1");
    BOOST_CHECK(LockStackEmpty());
}

// A report prints the stack that first took the order, which the checker keeps
// after the thread that took it has exited. Each entry must still name that
// thread.
BOOST_AUTO_TEST_CASE(report_names_the_thread_of_a_historical_order_after_it_exits)
{
    ThrowOnReport guard;

    CCriticalSection mutex1, mutex2;
    std::thread([&] {
        util::ThreadSetInternalName(std::string{RECORDER_THREAD});
        LOCK2(mutex1, mutex2);
    }).join();

    CaptureLog log;
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex2, mutex1); }),
                      "potential deadlock detected: mutex1 -> mutex2 -> mutex1");
    BOOST_CHECK(LockStackEmpty());
    BOOST_CHECK_EQUAL(log.CountContaining("(in thread '" + RECORDER_THREAD + "')"), 2U);
}

// LocksHeld() prints entries pushed by lock calls that have since returned.
BOOST_AUTO_TEST_CASE(held_locks_name_their_thread_after_the_lock_call_returns)
{
    CCriticalSection mutex1;
    std::string held;
    std::thread([&] {
        util::ThreadSetInternalName(std::string{HOLDER_THREAD});
        LOCK(mutex1);
        OverwriteStack();
        held = LocksHeld();
    }).join();

    BOOST_CHECK_MESSAGE(held.find("'mutex1' in ") != std::string::npos &&
                            held.find("(in thread '" + HOLDER_THREAD + "')") != std::string::npos,
                        "LocksHeld() returned: " + held);
}
BOOST_AUTO_TEST_CASE(cs_main_on_the_marked_thread_is_reported)
{
    // A thread that carries the GUI mark and takes cs_main is reported once per
    // acquisition; an unmarked thread, and a marked thread taking another lock,
    // are not.
    BOOST_CHECK(!IsGuiThread());

    const uint64_t before = GuiThreadCsMainReports();

    std::thread unmarked([] {
        LOCK(cs_main);
    });
    unmarked.join();
    BOOST_CHECK_EQUAL(GuiThreadCsMainReports(), before);

    // A Boost check cannot run on another thread, so the thread records what
    // it saw and the case checks it after the join.
    std::atomic<bool> marked_sees_its_mark{false};
    std::thread marked([&marked_sees_its_mark] {
        MarkGuiThread();
        marked_sees_its_mark = IsGuiThread();

        CCriticalSection other;
        {
            LOCK(other);
        }
        // A blocking take of cs_main is reported.
        {
            LOCK(cs_main);
        }
    });
    marked.join();
    BOOST_CHECK(marked_sees_its_mark);
    BOOST_CHECK_EQUAL(GuiThreadCsMainReports(), before + 1);

    // The mark belongs to the thread that set it.
    BOOST_CHECK(!IsGuiThread());
}

BOOST_AUTO_TEST_CASE(the_gui_thread_report_is_one_line)
{
    // The logger ends every log call's line itself, so the report is one line
    // and leaves no blank line after it.
    CaptureLog log;

    std::thread marked([] {
        MarkGuiThread();
        LOCK(cs_main);
    });
    marked.join();

    const auto report = std::find_if(log.m_lines.begin(), log.m_lines.end(), [](const std::string& line) {
        return line.find("GUI-THREAD-CS_MAIN") != std::string::npos;
    });
    BOOST_REQUIRE(report != log.m_lines.end());
    BOOST_CHECK_EQUAL(std::count(report->begin(), report->end(), '\n'), 1);
    BOOST_CHECK_EQUAL(report->back(), '\n');
}

// A double lock: the thread locks a non-recursive mutex it already holds. The
// second acquisition runs in a lambda, which Clang's thread-safety analysis
// reads with nothing held: it rejects a re-acquire in the same body, of a
// RecursiveMutex too, because AnnotatedMixin is not a reentrant capability.
//
// Without the check, a try-lock of a std::mutex the thread holds is undefined
// behaviour (glibc's returns false), and a blocking lock deadlocks.
BOOST_AUTO_TEST_CASE(double_lock_try_lock_of_a_mutex_throws)
{
    ThrowOnReport guard;

    Mutex m;
    {
        LOCK(m);
        BOOST_CHECK(!LockStackEmpty());
        BOOST_CHECK_EQUAL(ReportFrom([&] { TRY_LOCK(m, l2); }), "double lock detected");
    }
    BOOST_CHECK(LockStackEmpty());
}

BOOST_AUTO_TEST_CASE(double_lock_blocking_lock_of_a_mutex_throws)
{
    ThrowOnReport guard;

    Mutex m;
    {
        LOCK(m);
        BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK(m); }), "double lock detected");
    }
    BOOST_CHECK(LockStackEmpty());
}

// The check runs before an order-exempt try-lock leaves the order checks.
BOOST_AUTO_TEST_CASE(double_lock_order_exempt_try_lock_throws)
{
    ThrowOnReport guard;

    Mutex m;
    {
        LOCK(m);
        BOOST_CHECK_EQUAL(ReportFrom([&] { TRY_LOCK_ORDER_EXEMPT(m, l2); }), "double lock detected");
    }
    BOOST_CHECK(LockStackEmpty());
}

// A recursive mutex may be locked again by the thread that holds it.
BOOST_AUTO_TEST_CASE(relocking_a_recursive_mutex_does_not_throw)
{
    ThrowOnReport guard;

    RecursiveMutex rm;
    {
        LOCK(rm);
        BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK(rm); }), "");
    }
    BOOST_CHECK(LockStackEmpty());
}

namespace {
//! Lock m through a guard built in guard_buf and never destroyed, as when Boost
//! catches an abort: the mutex stays locked and its lock-stack entry stays. The
//! lock outlives this function on purpose, so the thread-safety analysis is off
//! here.
void LeakLock(Mutex& m, const char* name, unsigned char* guard_buf) NO_THREAD_SAFETY_ANALYSIS
{
    new (guard_buf) DebugLock<Mutex>(m, name, __FILE__, __LINE__);
}
} // anonymous namespace

// A mutex whose guard is never destroyed and whose storage is then reused, as
// after an abort Boost catches: the new mutex at that address is not taken for
// the dead one.
BOOST_AUTO_TEST_CASE(a_new_mutex_at_a_dead_mutexs_address_is_not_a_double_lock)
{
    ThrowOnReport guard;

    alignas(Mutex) unsigned char mutex_buf[sizeof(Mutex)];
    alignas(DebugLock<Mutex>) unsigned char guard_buf[sizeof(DebugLock<Mutex>)];
    LeakLock(*new (mutex_buf) Mutex, "dead", guard_buf);
    BOOST_CHECK(!LockStackEmpty());

    // The storage is reused; the dead mutex's destructor never ran.
    Mutex* reborn = new (mutex_buf) Mutex;
    BOOST_CHECK(LockStackEmpty());
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK(*reborn); }), "");
    BOOST_CHECK(LockStackEmpty());
    reborn->~Mutex();
    // If the dead entry is still there, drop it, so the cases after this one
    // start with an empty lock stack.
    if (!LockStackEmpty()) LeaveCritical();
}

// Only the dead entry goes: the live entries above it keep their order, so each
// guard still pops its own entry.
BOOST_AUTO_TEST_CASE(a_new_mutex_keeps_the_live_entries_in_order)
{
    ThrowOnReport guard;

    Mutex a;
    Mutex b;
    alignas(Mutex) unsigned char mutex_buf[sizeof(Mutex)];
    alignas(DebugLock<Mutex>) unsigned char guard_buf[sizeof(DebugLock<Mutex>)];
    LeakLock(*new (mutex_buf) Mutex, "dead", guard_buf);
    {
        LOCK(a);
        LOCK(b);
        Mutex* reborn = new (mutex_buf) Mutex;
        const std::string held = LocksHeld();
        BOOST_CHECK(held.find("'dead'") == std::string::npos);
        BOOST_CHECK(held.find("'a'") != std::string::npos);
        BOOST_CHECK(held.find("'b'") != std::string::npos);
        BOOST_CHECK(held.find("'a'") < held.find("'b'"));
        reborn->~Mutex();
    }
    BOOST_CHECK(LockStackEmpty());
    if (!LockStackEmpty()) LeaveCritical();
}

// The lock order recorded for a dead mutex goes too: the new mutex at its
// address may be locked after a mutex the dead one was locked before.
BOOST_AUTO_TEST_CASE(a_new_mutex_at_a_dead_mutexs_address_has_no_lock_order)
{
    ThrowOnReport guard;

    Mutex mutex1;
    alignas(Mutex) unsigned char mutex_buf[sizeof(Mutex)];
    alignas(DebugLock<Mutex>) unsigned char guard_buf[sizeof(DebugLock<Mutex>)];
    LeakLock(*new (mutex_buf) Mutex, "mutex2", guard_buf);
    {
        LOCK(mutex1);
    }

    // The storage is reused; the dead mutex's destructor never ran.
    Mutex* mutex2 = new (mutex_buf) Mutex;
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex1, *mutex2); }), "");
    BOOST_CHECK(LockStackEmpty());
    mutex2->~Mutex();
    if (!LockStackEmpty()) LeaveCritical();
}

// Building a mutex forgets only its own address: a mutex the thread holds keeps
// its entry, and locking it again is still a double lock.
BOOST_AUTO_TEST_CASE(a_new_mutex_leaves_a_held_mutex_on_the_lock_stack)
{
    ThrowOnReport guard;

    Mutex m;
    {
        LOCK(m);
        Mutex unrelated;
        BOOST_CHECK(!LockStackEmpty());
        BOOST_CHECK(LocksHeld().find("'m'") != std::string::npos);
        BOOST_CHECK_EQUAL(ReportFrom([&] { TRY_LOCK(m, l2); }), "double lock detected");
    }
    BOOST_CHECK(LockStackEmpty());
}

// The dead entry is on this thread's lock stack and the new mutex is built on
// another thread: the entry goes all the same.
BOOST_AUTO_TEST_CASE(a_new_mutex_forgets_a_dead_mutex_on_every_thread)
{
    ThrowOnReport guard;

    alignas(Mutex) unsigned char mutex_buf[sizeof(Mutex)];
    alignas(DebugLock<Mutex>) unsigned char guard_buf[sizeof(DebugLock<Mutex>)];
    LeakLock(*new (mutex_buf) Mutex, "dead", guard_buf);
    BOOST_CHECK(!LockStackEmpty());

    Mutex* reborn = nullptr;
    std::thread builder([&] { reborn = new (mutex_buf) Mutex; });
    builder.join();
    BOOST_CHECK(LockStackEmpty());
    reborn->~Mutex();
    if (!LockStackEmpty()) LeaveCritical();
}

// Building a mutex forgets only the lock order at its own address: an order
// recorded between two other mutexes is still checked.
BOOST_AUTO_TEST_CASE(a_new_mutex_keeps_other_lock_orders)
{
    ThrowOnReport guard;

    Mutex mutex1;
    Mutex mutex2;
    {
        LOCK2(mutex1, mutex2);
    }
    Mutex unrelated;
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(mutex2, mutex1); }),
                      "potential deadlock detected: mutex1 -> mutex2 -> mutex1");
    BOOST_CHECK(LockStackEmpty());
}

// The dead mutex was locked after another one, so its pair names it second:
// that pair goes too, and the new mutex at its address may be locked before
// the other one.
BOOST_AUTO_TEST_CASE(a_new_mutex_forgets_a_dead_mutex_locked_after_another)
{
    ThrowOnReport guard;

    Mutex mutex1;
    alignas(Mutex) unsigned char mutex_buf[sizeof(Mutex)];
    Mutex* dead = new (mutex_buf) Mutex;
    {
        LOCK2(mutex1, *dead);
    }

    // The storage is reused; the dead mutex's destructor never ran.
    Mutex* mutex2 = new (mutex_buf) Mutex;
    BOOST_CHECK_EQUAL(ReportFrom([&] { LOCK2(*mutex2, mutex1); }), "");
    BOOST_CHECK(LockStackEmpty());
    mutex2->~Mutex();
}

#endif // DEBUG_LOCKORDER

BOOST_AUTO_TEST_SUITE_END()

#ifdef DEBUG_LOCKORDER
// Disabled, so a run with no filter and the per-suite isolation script skip
// it: its cases call abort(), which Boost catches and reports as a failure.
// Run each case alone, by name, in its own process
// (--run_test=sync_abort_tests/<case>). When Boost catches a case's abort,
// that case's destructors do not run, so the lock-order flags it set stay
// behind for any later case in the same process, and so do the lock-stack
// entries of its guards until a mutex is built at their address.
BOOST_AUTO_TEST_SUITE(sync_abort_tests, *boost::unit_test::disabled())

// With neither flag set, the checker's default, a double lock aborts.
BOOST_AUTO_TEST_CASE(double_lock_aborts_by_default)
{
    BOOST_REQUIRE(!GetLockOrderDebugAbort());
    BOOST_REQUIRE(!GetLockOrderDebugThrowException());

    Mutex outer;
    LOCK(outer);
    Mutex m;
    LOCK(m);
    [&] { TRY_LOCK(m, l2); }();
}

// Sets the two lock-order flags for one case. Its destructor puts back the
// values it found, as sync_tests' ThrowOnReport does, but only when the case
// returns or throws: when Boost catches the abort a case here expects, the
// destructor does not run.
struct LockOrderFlagsForCase
{
    const bool m_abort;
    const bool m_throw;
    LockOrderFlagsForCase(bool abort, bool throw_exception)
        : m_abort(GetLockOrderDebugAbort()), m_throw(GetLockOrderDebugThrowException())
    {
        SetLockOrderDebugAbort(abort);
        SetLockOrderDebugThrowException(throw_exception);
    }
    ~LockOrderFlagsForCase()
    {
        SetLockOrderDebugAbort(m_abort);
        SetLockOrderDebugThrowException(m_throw);
    }
};

// With both flags set, the abort flag wins: a double lock aborts and does
// not throw.
BOOST_AUTO_TEST_CASE(double_lock_aborts_when_both_flags_are_set)
{
    LockOrderFlagsForCase guard(/*abort=*/true, /*throw_exception=*/true);

    Mutex m;
    LOCK(m);
    [&] { TRY_LOCK(m, l2); }();
}

// With only the abort flag set, a double lock aborts and does not throw.
BOOST_AUTO_TEST_CASE(double_lock_aborts_when_only_the_abort_flag_is_set)
{
    LockOrderFlagsForCase guard(/*abort=*/true, /*throw_exception=*/false);

    Mutex m;
    LOCK(m);
    [&] { TRY_LOCK(m, l2); }();
}

BOOST_AUTO_TEST_SUITE_END()
#endif // DEBUG_LOCKORDER

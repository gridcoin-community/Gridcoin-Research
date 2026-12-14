// Copyright (c) 2011-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "sync.h"
#include "chain.h"
#include "util.h"
#include <util/threadnames.h>

#include <algorithm>
#include <atomic>
#include <stdio.h>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

#ifdef DEBUG_LOCKCONTENTION
void PrintLockContention(const char* pszName, const char* pszFile, int nLine)
{
    LogPrintf("LOCKCONTENTION: %s\n", pszName);
    LogPrintf("Locker: %s:%d\n", pszFile, nLine);
}
#endif /* DEBUG_LOCKCONTENTION */

#ifdef DEBUG_LOCKORDER
//
// Early deadlock detection.
// Problem being solved:
//    Thread 1 locks A, then B, then C
//    Thread 2 locks D, then C, then A
//     --> may result in deadlock between the two threads, depending on when they run.
// Solution implemented here:
// Keep track of pairs of locks: (A before B), (A before C), etc.
// Complain if any thread tries to lock in a different order.
//

struct CLockLocation {
    CLockLocation(
        const char* pszName,
        const char* pszFile,
        int nLine,
        bool fTryIn,
        bool fOrderExemptIn,
        std::string&& thread_name
        )
        : fTry(fTryIn),
          fOrderExempt(fOrderExemptIn),
          mutexName(pszName),
          sourceFile(pszFile),
          m_thread_name(std::move(thread_name)),
          sourceLine(nLine) {}

    std::string ToString() const
    {
        return strprintf(
            "'%s' in %s:%s%s (in thread '%s')",
            mutexName, sourceFile, sourceLine, (fTry ? (fOrderExempt ? " (TRY, order-exempt)" : " (TRY)") : ""), m_thread_name);
    }

    std::string Name() const
    {
        return mutexName;
    }

    //! A TRY_LOCK_ORDER_EXEMPT acquisition: outside the lock hierarchy. Only a
    //! try-lock can be, whatever the second flag says: a blocking lock waits.
    bool IsOrderExempt() const
    {
        return fTry && fOrderExempt;
    }

private:
    bool fTry;
    bool fOrderExempt;
    std::string mutexName;
    std::string sourceFile;
    //! A copy: the stack entry outlives the call that pushed it, and the
    //! lock-order map keeps it after its thread has exited.
    const std::string m_thread_name;
    int sourceLine;
};

using LockStackItem = std::pair<void*, CLockLocation>;
using LockStack = std::vector<LockStackItem>;
using LockStacks = std::unordered_map<std::thread::id, LockStack>;

using LockPair = std::pair<void*, void*>;
using LockOrders = std::map<LockPair, LockStack>;
using InvLockOrders = std::set<LockPair>;

struct LockData {
    LockStacks m_lock_stacks;
    LockOrders lockorders;
    InvLockOrders invlockorders;
    std::mutex dd_mutex;
};

LockData& GetLockData() {
    // This approach guarantees that the object is not destroyed until after its last use.
    // The operating system automatically reclaims all the memory in a program's heap when that program exits.
    // Since the ~LockData() destructor is never called, the LockData class and all
    // its subclasses must have implicitly-defined destructors.
    static LockData& lock_data = *new LockData();
    return lock_data;
}

namespace {
// Lock-order debugging flags, extracted from the former sync.h externs so the
// header carries only the (stateless) lock primitives and macros. Defined ahead
// of their in-file readers below; toggled from unit tests through the
// Get/Set accessors (defined at the bottom of the DEBUG_LOCKORDER block).
bool g_debug_lockorder_abort = false;
bool g_debug_lockorder_throw_exception = false;
} // namespace

static void potential_deadlock_detected(const LockPair& mismatch, const LockStack& s1, const LockStack& s2)
{
    // Identify the two conflicting locks by name. Try s2 (current stack) first,
    // fall back to s1 (historical stack) if a lock isn't present in s2.
    // mismatch.first  = lock already held by current thread
    // mismatch.second = lock being acquired now
    // So current order is: mismatch.first -> mismatch.second
    // Historical order was the reverse: mismatch.second -> mismatch.first
    std::string name_a, name_b;
    for (const LockStack* stack : {&s2, &s1}) {
        for (const LockStackItem& i : *stack) {
            if (i.first == mismatch.first && name_a.empty()) name_a = i.second.Name();
            if (i.first == mismatch.second && name_b.empty()) name_b = i.second.Name();
        }
    }
    if (name_a.empty()) name_a = "unknown";
    if (name_b.empty()) name_b = "unknown";

    LogPrintf("\n");
    LogPrintf("POTENTIAL DEADLOCK DETECTED\n");
    LogPrintf("Conflict: '%s' and '%s' acquired in inconsistent orders.\n", name_a, name_b);
    LogPrintf("  Current:    '%s' -> '%s'\n", name_a, name_b);
    LogPrintf("  Historical: '%s' -> '%s'\n", name_b, name_a);
    LogPrintf("\n");

    // Helper to print a lock stack with numbered entries and annotations.
    // Only the first occurrence of each conflicting lock gets the <-- marker;
    // subsequent re-entrant acquisitions are annotated separately.
    auto printStack = [&](const char* label, const LockStack& stack) {
        LogPrintf("%s:\n", label);
        std::set<void*> seen;
        int pos = 1;
        for (const LockStackItem& i : stack) {
            bool is_conflict = (i.first == mismatch.first || i.first == mismatch.second);
            bool is_reentrant = seen.count(i.first) > 0;
            bool mark = is_conflict && !is_reentrant;

            LogPrintf("  #%d %s%s%s\n",
                pos++,
                i.second.ToString(),
                mark ? "  <--" : "",
                is_reentrant ? "  (re-entrant, already held above)" : "");

            seen.insert(i.first);
        }
    };

    printStack("Historical lock stack (where the reverse order was first seen)", s1);
    LogPrintf("\n");
    printStack("Current lock stack (triggering this warning)", s2);
    LogPrintf("\n");

    if (g_debug_lockorder_abort) {
        tfm::format(std::cerr, "Assertion failed: detected inconsistent lock order for '%s' and '%s', details in debug log.\n", name_a, name_b);
        abort();
    }

    if (g_debug_lockorder_throw_exception) {
        throw std::logic_error(strprintf("potential deadlock detected: %s -> %s -> %s", name_b, name_a, name_b));
    } else {
        LogPrintf("potential deadlock detected: %s -> %s -> %s\n", name_b, name_a, name_b);
    }
}

//! A thread locked a non-recursive mutex it already holds. push_lock calls
//! this after it has taken the new entry off the stack and released
//! dd_mutex; lock_stack is the stack with that entry still on top. Unlike an
//! inversion, a double lock never goes on: it throws only when the throw flag
//! is set and the abort flag is not (as sync_tests and DoS_tests set them),
//! and aborts otherwise.
static void double_lock_detected(const void* mutex, const LockStack& lock_stack)
{
    LogPrintf("DOUBLE LOCK DETECTED");
    LogPrintf("Lock order:");
    for (const LockStackItem& i : lock_stack) {
        LogPrintf("%s %s", i.first == mutex ? " (*)" : "", i.second.ToString());
    }
    if (g_debug_lockorder_throw_exception && !g_debug_lockorder_abort) {
        throw std::logic_error("double lock detected");
    }
    tfm::format(std::cerr,
                "Assertion failed: detected double lock for %s, details in debug log.\n",
                lock_stack.back().second.ToString());
    abort();
}

template <typename MutexType>
static void push_lock(MutexType* c, const CLockLocation& locklocation)
{
    constexpr bool is_recursive_mutex = std::is_base_of<std::recursive_mutex, MutexType>::value;

    LockData& lockdata = GetLockData();

    // A double lock is found under dd_mutex and reported after dd_mutex is
    // released. The report aborts, and Boost.Test catches a SIGABRT and goes
    // on with the run; a report made under dd_mutex would leave it locked,
    // and every later push_lock, pop_lock and DeleteLock would wait on it.
    std::optional<LockStack> double_lock_stack;
    {
        std::lock_guard<std::mutex> lock(lockdata.dd_mutex);

        LockStack& lock_stack = lockdata.m_lock_stacks[std::this_thread::get_id()];
        lock_stack.emplace_back(c, locklocation);

        // A non-recursive mutex this thread already holds. Checked before the
        // order-exempt return below, so a TRY_LOCK_ORDER_EXEMPT is caught too.
        // A recursive mutex may be locked again by the thread that holds it.
        for (size_t j = 0; j + 1 < lock_stack.size(); ++j) {
            if (lock_stack[j].first != c) continue;
            if (is_recursive_mutex) break;
            double_lock_stack.emplace(lock_stack);
            lock_stack.pop_back();
            break;
        }

        if (!double_lock_stack) {
            // A TRY_LOCK_ORDER_EXEMPT acquisition is outside the hierarchy: record no
            // order into it and check none. It stays on the stack, because the lock
            // it took is held like any other, and a blocking lock taken while it is
            // held is a real order, recorded and checked below when that lock is
            // pushed. A plain TRY_LOCK is deliberately still ordered (sync.h).
            if (locklocation.IsOrderExempt()) return;

            for (const LockStackItem& i : lock_stack) {
                if (i.first == c)
                    break;

                const LockPair p1 = std::make_pair(i.first, c);
                if (lockdata.lockorders.count(p1))
                    continue;

                const LockPair p2 = std::make_pair(c, i.first);
                if (lockdata.lockorders.count(p2)) {
                    auto lock_stack_copy = lock_stack;
                    // Only pop_back if not continuing program operation
                    if (g_debug_lockorder_abort || g_debug_lockorder_throw_exception) lock_stack.pop_back();
                    potential_deadlock_detected(p1, lockdata.lockorders[p2], lock_stack_copy);
                    // potential_deadlock_detected() does not return unless both g_debug_lockorder_abort and
                    // g_debug_lockorder_throw_exception are false.
                }

                lockdata.lockorders.emplace(p1, lock_stack);
                lockdata.invlockorders.insert(p2);
            }
        }
    }

    if (double_lock_stack) double_lock_detected(c, *double_lock_stack);
}

static void pop_lock()
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);

    LockStack& lock_stack = lockdata.m_lock_stacks[std::this_thread::get_id()];
    lock_stack.pop_back();
    if (lock_stack.empty()) {
        lockdata.m_lock_stacks.erase(std::this_thread::get_id());
    }
}

//! The calling thread's GUI mark (MarkGuiThread). A plain bool, so the
//! thread-local is trivially destructible (see util/threadnames.cpp).
static thread_local bool g_gui_thread{false};

//! How many times cs_main was taken on a marked thread in this process.
static std::atomic<uint64_t> g_gui_thread_cs_main_reports{0};

void MarkGuiThread() { g_gui_thread = true; }
bool IsGuiThread() { return g_gui_thread; }
uint64_t GuiThreadCsMainReports() { return g_gui_thread_cs_main_reports; }

template <typename MutexType>
void EnterCritical(const char* pszName, const char* pszFile, int nLine, MutexType* cs, bool fTry, bool fOrderExempt)
{
    // The GUI never takes cs_main (doc/developer-notes.md, GUI). The lock is
    // identified by its address, not its stringified macro argument, so a lock
    // that merely has the same name is not matched and one reached through a
    // reference or another name is. The report is a log line and a count; it
    // never aborts and never throws, so the acquisition goes on as before.
    if (g_gui_thread && static_cast<void*>(cs) == static_cast<void*>(&cs_main)) {
        ++g_gui_thread_cs_main_reports;
        LogPrintf("GUI-THREAD-CS_MAIN: cs_main taken on the GUI thread at %s:%d%s",
                  pszFile, nLine, fTry ? " (try-lock)" : "");
    }

    push_lock(cs, CLockLocation(pszName, pszFile, nLine, fTry, fOrderExempt, util::ThreadGetInternalName()));
}
template void EnterCritical(const char*, const char*, int, std::mutex*, bool, bool);
template void EnterCritical(const char*, const char*, int, std::recursive_mutex*, bool, bool);

void CheckLastCritical(void* cs, std::string& lockname, const char* guardname, const char* file, int line)
{
    {
        LockData& lockdata = GetLockData();
        std::lock_guard<std::mutex> lock(lockdata.dd_mutex);

        const LockStack& lock_stack = lockdata.m_lock_stacks[std::this_thread::get_id()];
        if (!lock_stack.empty()) {
            const auto& lastlock = lock_stack.back();
            if (lastlock.first == cs) {
                lockname = lastlock.second.Name();
                return;
            }
        }
    }
    throw std::system_error(EPERM, std::generic_category(), strprintf("%s:%s %s was not most recent critical section locked", file, line, guardname));
}

void LeaveCritical()
{
    pop_lock();
}

std::string LocksHeld()
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);

    const LockStack& lock_stack = lockdata.m_lock_stacks[std::this_thread::get_id()];
    std::string result;
    for (const LockStackItem& i : lock_stack)
        result += i.second.ToString() + std::string("\n");
    return result;
}

static bool LockHeld(void* mutex)
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);

    const LockStack& lock_stack = lockdata.m_lock_stacks[std::this_thread::get_id()];
    for (const LockStackItem& i : lock_stack) {
        if (i.first == mutex) return true;
    }

    return false;
}

template <typename MutexType>
void AssertLockHeldInternal(const char* pszName, const char* pszFile, int nLine, MutexType* cs)
{
    if (LockHeld(cs)) return;
    tfm::format(std::cerr, "Assertion failed: lock %s not held in %s:%i; locks held:\n%s", pszName, pszFile, nLine, LocksHeld());
    abort();
}
template void AssertLockHeldInternal(const char*, const char*, int, Mutex*);
template void AssertLockHeldInternal(const char*, const char*, int, RecursiveMutex*);

template <typename MutexType>
void AssertLockNotHeldInternal(const char* pszName, const char* pszFile, int nLine, MutexType* cs)
{
    if (!LockHeld(cs)) return;
    tfm::format(std::cerr, "Assertion failed: lock %s held in %s:%i; locks held:\n%s", pszName, pszFile, nLine, LocksHeld());
    abort();
}
template void AssertLockNotHeldInternal(const char*, const char*, int, Mutex*);
template void AssertLockNotHeldInternal(const char*, const char*, int, RecursiveMutex*);

//! Erase the lock-order pairs that name cs. dd_mutex must be held.
static void DeleteLockOrders(LockData& lockdata, void* cs)
{
    const LockPair item = std::make_pair(cs, nullptr);
    LockOrders::iterator it = lockdata.lockorders.lower_bound(item);
    while (it != lockdata.lockorders.end() && it->first.first == cs) {
        const LockPair invitem = std::make_pair(it->first.second, it->first.first);
        lockdata.invlockorders.erase(invitem);
        lockdata.lockorders.erase(it++);
    }
    InvLockOrders::iterator invit = lockdata.invlockorders.lower_bound(item);
    while (invit != lockdata.invlockorders.end() && invit->first == cs) {
        const LockPair invinvitem = std::make_pair(invit->second, invit->first);
        lockdata.lockorders.erase(invinvitem);
        lockdata.invlockorders.erase(invit++);
    }
}

void DeleteLock(void* cs)
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);
    DeleteLockOrders(lockdata, cs);
}

void ForgetLockAddress(void* cs)
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);
    DeleteLockOrders(lockdata, cs);
    for (auto it = lockdata.m_lock_stacks.begin(); it != lockdata.m_lock_stacks.end();) {
        LockStack& lock_stack = it->second;
        if (std::any_of(lock_stack.begin(), lock_stack.end(), [cs](const LockStackItem& i) { return i.first == cs; })) {
            // A CLockLocation cannot be assigned, so the stack is rebuilt
            // without the dead entries. The live ones keep their order:
            // pop_lock pops the top entry, so each live guard's entry has to
            // stay where its pop expects it.
            LockStack kept;
            for (const LockStackItem& i : lock_stack) {
                if (i.first != cs) kept.push_back(i);
            }
            lock_stack.swap(kept);
        }
        if (lock_stack.empty()) {
            it = lockdata.m_lock_stacks.erase(it);
        } else {
            ++it;
        }
    }
}

bool LockStackEmpty()
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);
    const auto it = lockdata.m_lock_stacks.find(std::this_thread::get_id());
    if (it == lockdata.m_lock_stacks.end()) {
        return true;
    }
    return it->second.empty();
}

bool GetLockOrderDebugAbort() { return g_debug_lockorder_abort; }
void SetLockOrderDebugAbort(bool enable) { g_debug_lockorder_abort = enable; }
void ResetLockOrderTracking()
{
    LockData& lockdata = GetLockData();
    std::lock_guard<std::mutex> lock(lockdata.dd_mutex);
    lockdata.lockorders.clear();
    lockdata.invlockorders.clear();
}

bool GetLockOrderDebugThrowException() { return g_debug_lockorder_throw_exception; }
void SetLockOrderDebugThrowException(bool enable) { g_debug_lockorder_throw_exception = enable; }

#endif /* DEBUG_LOCKORDER */

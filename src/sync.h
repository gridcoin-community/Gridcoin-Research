// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_SYNC_H
#define BITCOIN_SYNC_H

#include "threadsafety.h"
#include <util/check.h>

#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

/////////////////////////////////////////////////
//                                             //
// THE SIMPLE DEFINITION, EXCLUDING DEBUG CODE //
//                                             //
/////////////////////////////////////////////////

/*
RecursiveMutex mutex;
    std::recursive_mutex mutex;

CCriticalSection mutex;
    std::recursive_mutex mutex;

LOCK(mutex);
    std::unique_lock<std::recursive_mutex> criticalblock(mutex);

LOCK2(mutex1, mutex2);
    std::unique_lock<std::recursive_mutex> criticalblock1(mutex1);
    std::unique_lock<std::recursive_mutex> criticalblock2(mutex2);

TRY_LOCK(mutex, name);
    std::unique_lock<std::recursive_mutex> name(mutex, std::try_to_lock_t);
*/

///////////////////////////////
//                           //
// THE ACTUAL IMPLEMENTATION //
//                           //
///////////////////////////////

#ifdef DEBUG_LOCKORDER
template <typename MutexType>
void EnterCritical(const char* pszName, const char* pszFile, int nLine, MutexType* cs, bool fTry = false, bool fOrderExempt = false);
void LeaveCritical();
void CheckLastCritical(void* cs, std::string& lockname, const char* guardname, const char* file, int line);
std::string LocksHeld();
template <typename MutexType>
void AssertLockHeldInternal(const char* pszName, const char* pszFile, int nLine, MutexType* cs) EXCLUSIVE_LOCKS_REQUIRED(cs);
template <typename MutexType>
void AssertLockNotHeldInternal(const char* pszName, const char* pszFile, int nLine, MutexType* cs) EXCLUSIVE_LOCKS_REQUIRED(!(*cs));
void DeleteLock(void* cs);
//! Called by a mutex's constructor. A mutex being built at cs cannot be held,
//! so every lock-stack entry at cs belongs to a guard that never ran its
//! destructor, and every lock-order pair at cs to a dead mutex whose own
//! destructor never ran (as after an abort Boost catches). Erases them all,
//! the entries from every thread's lock stack.
void ForgetLockAddress(void* cs);
bool LockStackEmpty();

/**
 * Lock-order debugging flags (state lives in sync.cpp): the abort flag
 * (SetLockOrderDebugAbort) and the throw-exception flag
 * (SetLockOrderDebugThrowException). Both initialize to false.
 *
 * - A lock-order inversion (potential_deadlock_detected()) is logged; then the
 *   process aborts if the abort flag is set, else a std::logic_error is thrown
 *   if the throw flag is set, else the program goes on.
 * - A double lock, a thread locking a non-recursive mutex it already holds
 *   (double_lock_detected()), is logged; then the process aborts unless the
 *   throw flag is set and the abort flag is not, in which case a
 *   std::logic_error is thrown. It never goes on: a blocking lock would
 *   deadlock, and a try-lock of a std::mutex the thread holds is undefined
 *   behaviour.
 *
 * sync_tests and DoS_tests set throw on and abort off to exercise the checks
 * without aborting the process; the cases of the disabled sync_abort_tests
 * suite abort. Exposed as functions, not externs, so this header stays
 * stateless.
 */
bool GetLockOrderDebugAbort();
void SetLockOrderDebugAbort(bool enable);
bool GetLockOrderDebugThrowException();
void SetLockOrderDebugThrowException(bool enable);

//! Forget every lock-order edge recorded so far. The detector registers each
//! ordered pair once and short-circuits on repeats, so a pair whose conflict
//! was already reported (or merely registered) earlier in the process is
//! invisible to later tests. A test that wants to prove a specific inversion
//! fires must clear the table first, then drive both legs itself. Detection
//! for subsequently-run code re-registers pairs as they occur.
void ResetLockOrderTracking();

//! Count of acquisitions of cs_main (blocking or try) on a thread that carries
//! the GUI mark, since the process started. Diagnostic: lets a test assert that
//! a path never takes cs_main on the GUI thread.
uint64_t GuiThreadCsMainReports();
#else
template <typename MutexType>
inline void EnterCritical(const char* pszName, const char* pszFile, int nLine, MutexType* cs, bool fTry = false, bool fOrderExempt = false) {}
inline void LeaveCritical() {}
inline void CheckLastCritical(void* cs, std::string& lockname, const char* guardname, const char* file, int line) {}
template <typename MutexType>
inline void AssertLockHeldInternal(const char* pszName, const char* pszFile, int nLine, MutexType* cs) EXCLUSIVE_LOCKS_REQUIRED(cs) {}
template <typename MutexType>
void AssertLockNotHeldInternal(const char* pszName, const char* pszFile, int nLine, MutexType* cs) EXCLUSIVE_LOCKS_REQUIRED(!(*cs)) {}
inline void DeleteLock(void* cs) {}
inline void ForgetLockAddress(void* cs) {}
inline bool LockStackEmpty() { return true; }
#endif

/**
 * Mark the calling thread as the Qt GUI thread of a monolithic build. In a
 * DEBUG_LOCKORDER build, taking cs_main on a marked thread is reported (logged
 * with file:line and counted, never aborted): the GUI gets core state pushed to
 * it and does not take cs_main itself (doc/developer-notes.md, GUI). Without
 * DEBUG_LOCKORDER these do nothing.
 */
#ifdef DEBUG_LOCKORDER
void MarkGuiThread();
bool IsGuiThread();
#else
inline void MarkGuiThread() {}
inline bool IsGuiThread() { return false; }
#endif

#define AssertLockHeld(cs) AssertLockHeldInternal(#cs, __FILE__, __LINE__, &cs)
#define AssertLockNotHeld(cs) AssertLockNotHeldInternal(#cs, __FILE__, __LINE__, &cs)

/**
 * Template mixin that adds -Wthread-safety locking annotations and lock order
 * checking to a subset of the mutex API.
 */
template <typename PARENT>
class LOCKABLE AnnotatedMixin : public PARENT
{
public:
#ifdef DEBUG_LOCKORDER
    //! Drops what a dead mutex left at this address. The call is skipped
    //! during constant evaluation, so the constructor stays constexpr: built
    //! with libstdc++, cs_main is constant-initialised and makes no call.
    //! With libc++, std::recursive_mutex's constructor is not constexpr, so
    //! a namespace-scope RecursiveMutex is dynamically initialised and makes
    //! the call.
    constexpr AnnotatedMixin()
    {
        if (!__builtin_is_constant_evaluated()) ForgetLockAddress((void*)this);
    }
#endif

    ~AnnotatedMixin() {
        DeleteLock((void*)this);
    }

    void lock() EXCLUSIVE_LOCK_FUNCTION()
    {
        PARENT::lock();
    }

    void unlock() UNLOCK_FUNCTION()
    {
        PARENT::unlock();
    }

    bool try_lock() EXCLUSIVE_TRYLOCK_FUNCTION(true)
    {
        return PARENT::try_lock();
    }

    using UniqueLock = std::unique_lock<PARENT>;
#ifdef __clang__
    //! For negative capabilities in the Clang Thread Safety Analysis.
    //! A negative requirement uses the EXCLUSIVE_LOCKS_REQUIRED attribute, in conjunction
    //! with the ! operator, to indicate that a mutex should not be held.
    const AnnotatedMixin& operator!() const { return *this; }
#endif // __clang__
};

/**
 * Wrapped mutex (legacy): supports recursive locking, but no waiting
 * TODO: We should move away from using the recursive lock by default.
 */
using CCriticalSection = AnnotatedMixin<std::recursive_mutex>;
/**
 * Wrapped mutex: supports recursive locking, but no waiting
 * TODO: We should move away from using the recursive lock by default.
 */
using RecursiveMutex = AnnotatedMixin<std::recursive_mutex>;

/** Wrapped mutex: supports waiting but not recursive locking */
typedef AnnotatedMixin<std::mutex> Mutex;

/** Just a typedef for std::condition_variable, can be wrapped later if desired */
typedef std::condition_variable CConditionVariable;

#ifdef DEBUG_LOCKCONTENTION
void PrintLockContention(const char* pszName, const char* pszFile, int nLine);
#endif

/** Wrapper around std::unique_lock style lock for Mutex. */
template <typename Mutex, typename Base = typename Mutex::UniqueLock>
class SCOPED_LOCKABLE UniqueLock : public Base
{
private:
    void Enter(const char* pszName, const char* pszFile, int nLine)
    {
        EnterCritical(pszName, pszFile, nLine, Base::mutex());
#ifdef DEBUG_LOCKCONTENTION
        if (!Base::try_lock()) {
            PrintLockContention(pszName, pszFile, nLine);
#endif
            Base::lock();
#ifdef DEBUG_LOCKCONTENTION
        }
#endif
    }

    bool TryEnter(const char* pszName, const char* pszFile, int nLine, bool fOrderExempt)
    {
        EnterCritical(pszName, pszFile, nLine, Base::mutex(), true, fOrderExempt);
        if (Base::try_lock()) {
            return true;
        }
        LeaveCritical();
        return false;
    }

public:
    UniqueLock(Mutex& mutexIn, const char* pszName, const char* pszFile, int nLine, bool fTry = false, bool fOrderExempt = false) EXCLUSIVE_LOCK_FUNCTION(mutexIn) : Base(mutexIn, std::defer_lock)
    {
        if (fTry)
            TryEnter(pszName, pszFile, nLine, fOrderExempt);
        else
            Enter(pszName, pszFile, nLine);
    }

    UniqueLock(Mutex* pmutexIn, const char* pszName, const char* pszFile, int nLine, bool fTry = false, bool fOrderExempt = false) EXCLUSIVE_LOCK_FUNCTION(pmutexIn)
    {
        if (!pmutexIn) return;

        *static_cast<Base*>(this) = Base(*pmutexIn, std::defer_lock);
        if (fTry)
            TryEnter(pszName, pszFile, nLine, fOrderExempt);
        else
            Enter(pszName, pszFile, nLine);
    }

    ~UniqueLock() UNLOCK_FUNCTION()
    {
        if (Base::owns_lock())
            LeaveCritical();
    }

    operator bool()
    {
        return Base::owns_lock();
    }

protected:
    // needed for reverse_lock
    UniqueLock() { }

public:
    /**
     * An RAII-style reverse lock. Unlocks on construction and locks on destruction.
     */
    class SCOPED_LOCKABLE reverse_lock {
    public:
        explicit reverse_lock(UniqueLock& _lock, const Mutex& mutex, const char* _guardname, const char* _file, int _line) UNLOCK_FUNCTION(mutex) : lock(_lock), file(_file), line(_line) {
            // Ensure that mutex passed back for thread-safety analysis is indeed the original
            Assume(std::addressof(mutex) == lock.mutex());

            CheckLastCritical((void*)lock.mutex(), lockname, _guardname, _file, _line);
            lock.unlock();
            LeaveCritical();
            lock.swap(templock);
        }

        ~reverse_lock() UNLOCK_FUNCTION() {
            templock.swap(lock);
            EnterCritical(lockname.c_str(), file.c_str(), line, lock.mutex());
            lock.lock();
        }

     private:
        reverse_lock(reverse_lock const&);
        reverse_lock& operator=(reverse_lock const&);

        UniqueLock& lock;
        UniqueLock templock;
        std::string lockname;
        const std::string file;
        const int line;
     };
     friend class reverse_lock;
};

#define PASTE(x, y) x ## y
#define PASTE2(x, y) PASTE(x, y)

// clang's thread-safety analyzer is unable to deal with aliases of mutexes, so
// it is not possible to use the lock's copy of the mutex for that purpose.
// Instead, the original mutex needs to be passed back to the reverse_lock for
// the sake of thread-safety analysis; at run time it is only compared with the
// lock's own mutex, in an Assume (a Debug build aborts on a mismatch).
#define REVERSE_LOCK(g, cs) typename std::decay<decltype(g)>::type::reverse_lock PASTE2(revlock, __COUNTER__)(g, cs, #cs, __FILE__, __LINE__)

template<typename MutexArg>
using DebugLock = UniqueLock<typename std::remove_reference<typename std::remove_pointer<MutexArg>::type>::type>;

#define LOCK(cs) DebugLock<decltype(cs)> PASTE2(criticalblock, __COUNTER__)(cs, #cs, __FILE__, __LINE__)

// LOCK2 acquires two locks sequentially in ARGUMENT ORDER (cs1 first, then cs2).
// Bitcoin Core later reimplemented LOCK2 using std::lock() to provide deadlock
// avoidance regardless of argument order. This codebase does not use that approach;
// LOCK2 simply constructs two DebugLock objects in sequence. Callers must ensure a
// consistent ordering convention (e.g. cs_main before cs_wallet) across all call
// sites to avoid deadlocks.
#define LOCK2(cs1, cs2)                                               \
    DebugLock<decltype(cs1)> criticalblock1(cs1, #cs1, __FILE__, __LINE__); \
    DebugLock<decltype(cs2)> criticalblock2(cs2, #cs2, __FILE__, __LINE__);
#define TRY_LOCK(cs, name) DebugLock<decltype(cs)> name(cs, #cs, __FILE__, __LINE__, true)
//! A try-lock that DEBUG_LOCKORDER leaves out of the lock hierarchy: no order
//! is recorded into it and none is checked, while a blocking lock taken
//! while it is held is still ordered against it.
//!
//! TRY_LOCK is deliberately kept in the hierarchy. With the canonical order
//! applied throughout, a try-lock should never be needed to avoid a deadlock
//! (upstream's position, and the goal here), so a TRY_LOCK in the reverse
//! order is usually a lock-order inversion compensated by a try, and whether
//! its author knew that is exactly what the report exists to ask. This macro
//! is the reviewed exception: only for a try-lock that gives up on the spot
//! when it fails, never for one that retries until it succeeds, which waits
//! after all. Today that is the net layer's per-node probes under
//! m_nodes_mutex, which stay only until the net refactor replaces the
//! scanning loops. Say why at the site.
#define TRY_LOCK_ORDER_EXEMPT(cs, name) DebugLock<decltype(cs)> name(cs, #cs, __FILE__, __LINE__, true, true)
#define WAIT_LOCK(cs, name) DebugLock<decltype(cs)> name(cs, #cs, __FILE__, __LINE__)

//! Run code while locking a mutex.
//!
//! Examples:
//!
//!   WITH_LOCK(cs, shared_val = shared_val + 1);
//!
//!   int val = WITH_LOCK(cs, return shared_val);
//!
#define WITH_LOCK(cs, code) [&] { LOCK(cs); code; }()

class CSemaphore
{
private:
    std::condition_variable condition;
    std::mutex mutex;
    int value;

public:
    explicit CSemaphore(int init) : value(init) {}

    void wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        condition.wait(lock, [&]() { return value >= 1; });
        value--;
    }

    bool try_wait()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (value < 1)
            return false;
        value--;
        return true;
    }

    void post()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            value++;
        }
        condition.notify_one();
    }
};

/** RAII-style semaphore lock */
class CSemaphoreGrant
{
private:
    CSemaphore* sem;
    bool fHaveGrant;

public:
    void Acquire()
    {
        if (fHaveGrant)
            return;
        sem->wait();
        fHaveGrant = true;
    }

    void Release()
    {
        if (!fHaveGrant)
            return;
        sem->post();
        fHaveGrant = false;
    }

    bool TryAcquire()
    {
        if (!fHaveGrant && sem->try_wait())
            fHaveGrant = true;
        return fHaveGrant;
    }

    void MoveTo(CSemaphoreGrant& grant)
    {
        grant.Release();
        grant.sem = sem;
        grant.fHaveGrant = fHaveGrant;
        fHaveGrant = false;
    }

    CSemaphoreGrant() : sem(nullptr), fHaveGrant(false) {}

    explicit CSemaphoreGrant(CSemaphore& sema, bool fTry = false) : sem(&sema), fHaveGrant(false)
    {
        if (fTry)
            TryAcquire();
        else
            Acquire();
    }

    ~CSemaphoreGrant()
    {
        Release();
    }

    operator bool() const
    {
        return fHaveGrant;
    }
};

#endif // BITCOIN_SYNC_H

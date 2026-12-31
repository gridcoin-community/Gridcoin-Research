// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_MODALANSWER_H
#define BITCOIN_QT_QUICK_MODALANSWER_H

#include <sync.h>

#include <QMetaObject>

#include <atomic>
#include <exception>
#include <functional>
#include <utility>

//! What a job on the modal GuiIpcWorker shares with the object that posted it,
//! its owner. The job can outlive the owner's detach, and the owner itself, so
//! it reaches the owner only through this answer. `Owner` is a QObject that
//! lives on the GUI thread.
//!
//! The answer must never hold the wallet: the job does, and is destroyed as
//! soon as it ends, while the owner can keep the answer longer. In the split
//! build a wallet left behind keeps the connection, and the quit hangs.
template <typename Owner>
class ModalAnswer
{
public:
    explicit ModalAnswer(Owner& owner) : m_owner(&owner) {}
    ModalAnswer(const ModalAnswer&) = delete;
    ModalAnswer& operator=(const ModalAnswer&) = delete;

    //! Set by the GUI thread, read by the job while it waits.
    std::atomic<bool> cancel{false};

    //! What the job's call threw. Written by the job before Deliver(), read by
    //! the delivery.
    std::exception_ptr error;

    //! Any thread: has `fn` called with the owner on the GUI thread, queued.
    //! False, and nothing is queued, once the owner was disowned. The mutex is
    //! held while `fn` is queued, so the owner cannot go meanwhile; Qt drops
    //! the queued call if the owner goes before it runs.
    bool Deliver(std::function<void(Owner&)> fn) LOCKS_EXCLUDED(m_mutex)
    {
        LOCK(m_mutex);
        if (!m_owner) return false;
        Owner* const owner = m_owner;
        QMetaObject::invokeMethod(owner, [owner, fn = std::move(fn)] { fn(*owner); }, Qt::QueuedConnection);
        return true;
    }

    //! GUI thread: the owner wants no delivery from here on. It must have made
    //! this call before it is destroyed. It does not wait for the job.
    void Disown() LOCKS_EXCLUDED(m_mutex)
    {
        LOCK(m_mutex);
        m_owner = nullptr;
    }

private:
    //! A leaf: no wallet call is made under it.
    Mutex m_mutex;
    Owner* m_owner GUARDED_BY(m_mutex);
};

#endif // BITCOIN_QT_QUICK_MODALANSWER_H

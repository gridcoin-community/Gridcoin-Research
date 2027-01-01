// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SECURITYFAKES_H
#define BITCOIN_QT_QUICK_TEST_SECURITYFAKES_H

#include <interfaces/wallet.h>
#include <qt/test/modelfakes.h>
#include <support/allocators/secure.h>

#include <QCursor>
#include <QGuiApplication>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! A ScriptedWallet that also scripts the wallet security calls Security
//! makes: the encryption and its list of old backups, the passphrase change
//! and the autounlock status it reads after one. Each is counted and records
//! what it received (the bytes, the SecureString's capacity), under names
//! without the word for a passphrase. The unlock goes through ScriptedWallet's
//! own, so its log and counters still count; a true staking-only unlock then
//! leaves the wallet unlocked for staking only. Members a worker writes are
//! atomic or guarded.
class SecurityFakeWallet : public qt_test::ScriptedWallet
{
public:
    // The encryption, which runs on the GUI thread: no latch can hold it.
    std::atomic<int> encrypt_calls{0};
    std::atomic<std::thread::id> encrypt_thread{};
    //! Whether the application's override cursor was the wait cursor during
    //! the call.
    std::atomic<bool> encrypt_saw_wait_cursor{false};
    //! Run inside the call, before its result: stands in for an event that
    //! the GUI thread processed while the call ran.
    std::function<void()> during_encrypt;
    //! When set, the call throws std::runtime_error with this text.
    std::optional<std::string> encrypt_throw;
    //! When true, the call throws a non-standard exception (tested first).
    bool encrypt_throw_non_std{false};
    //! The result on an unencrypted wallet; an encrypted one always gives
    //! false, as CWallet::EncryptWallet does.
    bool encrypt_result{true};
    //! The capacity of the SecureString the last encryption received.
    std::atomic<std::size_t> last_encrypt_capacity{0};

    // The list of old backups, read after an encryption. Set before the call.
    std::vector<std::string> old_backups;
    //! When true, the read throws a lost connection's text.
    std::atomic<bool> old_backups_throw{false};
    //! When true, the read waits on call_latch.
    std::atomic<bool> hold_old_backups{false};
    std::atomic<int> old_backups_calls{0};
    std::atomic<std::thread::id> old_backups_thread{};

    // The autounlock status, read after a change. Set before the call.
    AutoUnlockStoreStatus autounlock_status;
    std::atomic<bool> autounlock_throw{false};
    std::atomic<int> autounlock_calls{0};

    //! When true, a scripted throw of the list, of the autounlock status or of
    //! the change is a non-standard exception.
    std::atomic<bool> throw_non_std{false};

    // The passphrase change and the unlock. The counter and the entry flag are
    // set first, before the call can be held, so a test can wait for the
    // worker to have entered the call; the return flag is set last.
    std::atomic<int> change_calls{0};
    std::atomic<bool> call_entered{false};
    std::atomic<bool> call_returned{false};
    std::atomic<std::thread::id> call_thread{};
    //! When true, the change or the unlock waits on call_latch.
    std::atomic<bool> hold_change{false};
    std::atomic<bool> hold_unlock{false};
    //! When true, a held change or unlock gives up when its caller cancels, as
    //! the wallet does in the single-process build. Otherwise it waits on, as
    //! in the split build or once the wallet has begun the check.
    std::atomic<bool> heed_cancel{false};
    qt_test::FakeLatch call_latch;

    //! Lets every held call go: a test's last step, whatever it checked.
    void releaseAll() { call_latch.open = true; }

    //! The last encryption's bytes.
    std::string encryptBytes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_encrypt_bytes;
    }
    //! The last change's two arguments and their capacities.
    std::string changeOld() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_change_old;
    }
    std::string changeNew() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_change_new;
    }
    std::size_t changeOldCapacity() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_change_old_capacity;
    }
    std::size_t changeNewCapacity() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_change_new_capacity;
    }
    //! When set, the change throws with this text, after any wait.
    void setChangeThrow(std::optional<std::string> text)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_change_throw = std::move(text);
    }

    bool encryptWallet(const SecureString& secret) override
    {
        ++encrypt_calls;
        encrypt_thread = std::this_thread::get_id();
        const QCursor* cursor = QGuiApplication::overrideCursor();
        encrypt_saw_wait_cursor = cursor && cursor->shape() == Qt::WaitCursor;
        last_encrypt_capacity = secret.capacity();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_encrypt_bytes.assign(secret.begin(), secret.end());
        }
        if (during_encrypt) during_encrypt();
        if (encrypt_throw_non_std) throw 42;
        if (encrypt_throw) throw std::runtime_error(*encrypt_throw);
        if (lockState().crypted || !encrypt_result) return false;
        setLockState(true, true, false);
        return true;
    }

    std::vector<std::string> getPreEncryptionBackups() override
    {
        ++old_backups_calls;
        old_backups_thread = std::this_thread::get_id();
        if (hold_old_backups) call_latch.wait();
        if (old_backups_throw) Throw("IPC client method call interrupted by disconnect.");
        return old_backups;
    }

    AutoUnlockStoreStatus getAutoUnlockStatus() override
    {
        ++autounlock_calls;
        if (autounlock_throw) Throw("no status");
        return autounlock_status;
    }

    //! True only when `old_secret` is the current one, which `new_secret`
    //! then replaces, as the core does. The lock state stays as it is, also
    //! after a refusal.
    bool changeWalletPassphrase(const SecureString& old_secret, const SecureString& new_secret) override
    {
        const CallEnd end(*this);
        ++change_calls;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_change_old.assign(old_secret.begin(), old_secret.end());
            m_change_new.assign(new_secret.begin(), new_secret.end());
            m_change_old_capacity = old_secret.capacity();
            m_change_new_capacity = new_secret.capacity();
        }
        if (hold_change && !Hold()) return false;
        std::optional<std::string> throw_text;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            throw_text = m_change_throw;
        }
        if (throw_text) Throw(*throw_text);
        if (std::string(old_secret.begin(), old_secret.end()) != passphrase()) return false;
        setPassphrase(std::string(new_secret.begin(), new_secret.end()));
        return true;
    }

    //! ScriptedWallet's unlock, which logs the call; a true staking-only
    //! unlock then leaves the wallet unlocked for staking only.
    bool unlockWallet(const SecureString& secret, bool staking_only) override
    {
        const CallEnd end(*this);
        if (hold_unlock && !Hold()) return false;
        const bool ok = qt_test::ScriptedWallet::unlockWallet(secret, staking_only);
        if (ok && staking_only) setLockState(true, false, true);
        return ok;
    }

private:
    //! Marks a change or an unlock entered, and returned however it ends.
    struct CallEnd {
        explicit CallEnd(SecurityFakeWallet& wallet_in) : wallet(wallet_in)
        {
            wallet.call_thread = std::this_thread::get_id();
            wallet.call_returned = false;
            wallet.call_entered = true;
        }
        ~CallEnd() { wallet.call_returned = true; }
        CallEnd(const CallEnd&) = delete;
        CallEnd& operator=(const CallEnd&) = delete;

        SecurityFakeWallet& wallet;
    };

    [[noreturn]] void Throw(const std::string& text) const
    {
        if (throw_non_std) throw 42;
        throw std::runtime_error(text);
    }

    //! Waits on call_latch, for at most a minute, which is longer than a test
    //! waits for the call to end; false when the caller cancelled and the
    //! wallet heeds it.
    bool Hold()
    {
        for (int i = 0; i < 60000 && !call_latch.open; ++i) {
            if (heed_cancel && PassphraseAttemptCancel::Requested()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    mutable std::mutex m_mutex;
    std::string m_encrypt_bytes;
    std::string m_change_old;
    std::string m_change_new;
    std::size_t m_change_old_capacity{0};
    std::size_t m_change_new_capacity{0};
    std::optional<std::string> m_change_throw;
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_SECURITYFAKES_H

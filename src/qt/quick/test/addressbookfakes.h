// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_ADDRESSBOOKFAKES_H
#define BITCOIN_QT_QUICK_TEST_ADDRESSBOOKFAKES_H

#include <interfaces/handler.h>
#include <interfaces/wallet.h>
#include <key_io.h>
#include <pubkey.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>
#include <uint256.h>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! A valid address of the selected chain, distinct for each `b`.
inline std::string BookAddress(unsigned char b)
{
    return EncodeDestination(CKeyID(uint160(std::vector<unsigned char>(20, b))));
}

//! A scripted wallet with an address book, a key pool and a list of addresses
//! that are not in the book. A change to the book calls the function that
//! handleAddressBookChanged was given, as the wallet does. The base's log is
//! private, so the address calls have a log of their own.
class AddressFakeWallet : public qt_test::ScriptedWallet
{
public:
    enum class Method { Draw, Set, Delete, Label, IsMine, Unbooked, Begin };

    //! One logged call.
    struct AddressCall {
        Method method;
        std::string address;
        std::string label;
        std::thread::id thread;
    };

    //! Address to label.
    using Book = std::map<std::string, std::string>;

    // Optional latches, waited on after logging when set.
    std::atomic<qt_test::FakeLatch*> m_draw_latch{nullptr};
    std::atomic<qt_test::FakeLatch*> m_set_latch{nullptr};
    std::atomic<qt_test::FakeLatch*> m_unbooked_latch{nullptr};

    //! While set, no draw gives an address, in any lock state.
    std::atomic<bool> failDraws{false};

    //! Puts an entry in the book without a notification. The address table
    //! reads the book when it is built, so a test fills it before the models.
    void fill(const std::string& address, const std::string& label, bool is_mine)
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_book[address] = label;
        if (is_mine) m_mine.insert(address);
    }
    //! An address of this wallet that is not in the book.
    void addUnbooked(const std::string& address)
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_mine.insert(address);
        m_unbooked.push_back(address);
    }
    //! A key the next draws take, in order.
    void addKey(const std::string& address)
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_pool.push_back(address);
    }

    //! Makes `method` throw a std::runtime_error with `text` after logging and
    //! before the book changes.
    void setAddressThrow(Method method, const std::string& text)
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_address_throws[method] = text;
    }

    //! Keeps the notifications back until releaseNotifications().
    void holdNotifications()
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_hold = true;
    }
    void releaseNotifications()
    {
        std::vector<std::function<void()>> held;
        {
            std::lock_guard<std::mutex> lock(m_book_mutex);
            m_hold = false;
            held.swap(m_held);
        }
        for (const auto& notify : held) notify();
    }

    Book book() const
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        return m_book;
    }
    //! The label of `address`, or nothing when it is not in the book.
    std::optional<std::string> booked(const std::string& address) const
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        const auto it = m_book.find(address);
        if (it == m_book.end()) return std::nullopt;
        return it->second;
    }
    //! Every address call so far, in order.
    std::vector<AddressCall> addressLog() const
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        return m_address_log;
    }
    int addressCalls(Method method) const
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        int count = 0;
        for (const AddressCall& call : m_address_log) {
            if (call.method == method) ++count;
        }
        return count;
    }
    //! How many changes were made to the book, each with one notification.
    int bookChanges() const
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        return m_changes;
    }

    std::vector<interfaces::WalletAddress> getAddresses() override
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        std::vector<interfaces::WalletAddress> addresses;
        for (const auto& entry : m_book) {
            interfaces::WalletAddress address;
            address.address = entry.first;
            address.label = entry.second;
            address.is_mine = m_mine.count(entry.first) > 0;
            addresses.push_back(address);
        }
        return addresses;
    }
    bool getAddressLabel(const std::string& address, std::string& label_out) override
    {
        Enter(Method::Label, address, {}, nullptr);
        std::lock_guard<std::mutex> lock(m_book_mutex);
        const auto it = m_book.find(address);
        if (it == m_book.end()) return false;
        label_out = it->second;
        return true;
    }
    bool isMine(const std::string& address) override
    {
        Enter(Method::IsMine, address, {}, nullptr);
        std::lock_guard<std::mutex> lock(m_book_mutex);
        return m_mine.count(address) > 0;
    }
    void setAddressBook(const std::string& address, const std::string& label) override
    {
        Enter(Method::Set, address, label, m_set_latch.load());
        WriteEntry(address, label);
    }
    bool delAddressBook(const std::string& address) override
    {
        Enter(Method::Delete, address, {}, nullptr);
        bool is_mine = false;
        {
            std::lock_guard<std::mutex> lock(m_book_mutex);
            m_book.erase(address);
            ++m_changes;
            is_mine = m_mine.count(address) > 0;
        }
        Notify(address, {}, is_mine, CT_DELETED);
        return true;
    }
    //! Takes from the pool. With an empty one the wallet must be able to make a
    //! key: unencrypted, fully unlocked, or with a live Send capability.
    bool getNewReceiveAddress(std::string& address_out) override
    {
        Enter(Method::Draw, {}, {}, m_draw_latch.load());
        const interfaces::WalletLockState state = lockState();
        return Take(address_out, !state.crypted || (!state.locked && !state.unlocked_for_staking_only) ||
                                     capability() == CapabilityKind::Send);
    }
    //! As the wallet: under a Contract capability it can make a key, and an
    //! empty label is not booked.
    bool getNewReceiveAddressWithLabel(const std::string& label, std::string& address_out) override
    {
        Enter(Method::Draw, {}, label, m_draw_latch.load());
        const interfaces::WalletLockState state = lockState();
        if (!Take(address_out, !state.crypted || (!state.locked && !state.unlocked_for_staking_only) ||
                                   capability() == CapabilityKind::Contract)) {
            return false;
        }
        if (!label.empty()) WriteEntry(address_out, label);
        return true;
    }
    std::vector<std::string> getUnbookedReceiveAddresses() override
    {
        Enter(Method::Unbooked, {}, {}, m_unbooked_latch.load());
        std::lock_guard<std::mutex> lock(m_book_mutex);
        return m_unbooked;
    }
    std::unique_ptr<interfaces::Handler> handleAddressBookChanged(AddressBookChangedFn fn) override
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_changed_fn = std::move(fn);
        return interfaces::MakeCleanupHandler([] {});
    }
    //! Logged among the address calls too, so a test sees the order.
    bool beginElevation(const SecureString& passphrase, CapabilityKind kind) override
    {
        Enter(Method::Begin, {}, {}, nullptr);
        return ScriptedWallet::beginElevation(passphrase, kind);
    }

private:
    //! Logs the call, waits on `latch`, and throws if the test asked for it.
    void Enter(Method method, const std::string& address, const std::string& label, qt_test::FakeLatch* latch)
    {
        {
            std::lock_guard<std::mutex> lock(m_book_mutex);
            m_address_log.push_back(AddressCall{method, address, label, std::this_thread::get_id()});
        }
        if (latch) latch->wait();
        std::string text;
        {
            std::lock_guard<std::mutex> lock(m_book_mutex);
            const auto it = m_address_throws.find(method);
            if (it == m_address_throws.end()) return;
            text = it->second;
        }
        throw std::runtime_error(text);
    }
    bool Take(std::string& address_out, bool can_make_key)
    {
        if (failDraws) return false;
        std::lock_guard<std::mutex> lock(m_book_mutex);
        if (m_pool.empty()) {
            if (!can_make_key) return false;
            // From the top, away from the addresses the tests number from 1.
            m_pool.push_back(BookAddress(m_next_made--));
        }
        address_out = m_pool.front();
        m_pool.pop_front();
        m_mine.insert(address_out);
        return true;
    }
    void WriteEntry(const std::string& address, const std::string& label)
    {
        bool is_new = false;
        bool is_mine = false;
        {
            std::lock_guard<std::mutex> lock(m_book_mutex);
            is_new = m_book.count(address) == 0;
            m_book[address] = label;
            ++m_changes;
            is_mine = m_mine.count(address) > 0;
        }
        Notify(address, label, is_mine, is_new ? CT_NEW : CT_UPDATED);
    }
    void Notify(const std::string& address, const std::string& label, bool is_mine, ChangeType status)
    {
        std::function<void()> notify;
        {
            std::lock_guard<std::mutex> lock(m_book_mutex);
            if (!m_changed_fn) return;
            notify = [fn = m_changed_fn, address, label, is_mine, status] { fn(address, label, is_mine, "", status); };
            if (m_hold) {
                m_held.push_back(std::move(notify));
                return;
            }
        }
        notify();
    }

    //! Guards everything below. Never held while the test's latch or the
    //! notification function runs.
    mutable std::mutex m_book_mutex;
    Book m_book;
    std::set<std::string> m_mine;
    std::deque<std::string> m_pool;
    std::vector<std::string> m_unbooked;
    std::vector<AddressCall> m_address_log;
    std::map<Method, std::string> m_address_throws;
    AddressBookChangedFn m_changed_fn;
    bool m_hold{false};
    std::vector<std::function<void()>> m_held;
    int m_changes{0};
    unsigned char m_next_made{0xf0};
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_ADDRESSBOOKFAKES_H

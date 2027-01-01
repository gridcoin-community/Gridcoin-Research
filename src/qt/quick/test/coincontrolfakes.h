// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_COINCONTROLFAKES_H
#define BITCOIN_QT_QUICK_TEST_COINCONTROLFAKES_H

#include <pubkey.h>
#include <qt/test/modelfakes.h>

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace qml_test {

//! A scripted wallet that also answers what the coin control section asks: the
//! label of an address and whether the wallet has its key. It counts both
//! calls, records the thread of the last one of each, and can hold the call for
//! the label.
class CoinWallet : public qt_test::ScriptedWallet
{
public:
    //! Waited on in getAddressLabel, after counting, when set.
    std::atomic<qt_test::FakeLatch*> m_label_latch{nullptr};
    //! What getPubKey returns.
    std::atomic<bool> m_has_key{false};

    std::atomic<int> m_label_calls{0};
    std::atomic<int> m_pub_key_calls{0};
    std::atomic<std::thread::id> m_label_thread{};
    std::atomic<std::thread::id> m_pub_key_thread{};

    //! Puts `address` in the address book, with `label`.
    void book(const std::string& address, std::string label)
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_book[address] = std::move(label);
    }

    //! Imports `address` with `label` between two calls: as soon as `calls` of
    //! them, of either kind, have been answered, the wallet has the key and the
    //! label.
    void importAfterCalls(int calls, const std::string& address, std::string label)
    {
        std::lock_guard<std::mutex> lock(m_book_mutex);
        m_import.emplace(address, std::move(label));
        m_calls_before_import = calls;
    }

    bool getAddressLabel(const std::string& address, std::string& label_out) override
    {
        m_label_thread = std::this_thread::get_id();
        ++m_label_calls;
        if (qt_test::FakeLatch* latch = m_label_latch.load()) latch->wait();
        std::lock_guard<std::mutex> lock(m_book_mutex);
        const auto it = m_book.find(address);
        const bool found = it != m_book.end();
        if (found) label_out = it->second;
        importLocked();
        return found;
    }
    bool getPubKey(const CKeyID& /*address*/, CPubKey& /*pub_key_out*/) override
    {
        m_pub_key_thread = std::this_thread::get_id();
        ++m_pub_key_calls;
        std::lock_guard<std::mutex> lock(m_book_mutex);
        const bool has_key = m_has_key;
        importLocked();
        return has_key;
    }
    //! Always true, unlike m_has_key: the change address is judged by the key.
    bool isMine(const std::string& /*address*/) override { return true; }

private:
    //! m_book_mutex held.
    void importLocked()
    {
        if (!m_import || --m_calls_before_import > 0) return;
        m_has_key = true;
        m_book[m_import->first] = m_import->second;
        m_import.reset();
    }

    std::mutex m_book_mutex;
    std::map<std::string, std::string> m_book;
    std::optional<std::pair<std::string, std::string>> m_import;
    int m_calls_before_import{0};
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_COINCONTROLFAKES_H

// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_HISTORYFAKES_H
#define BITCOIN_QT_QUICK_TEST_HISTORYFAKES_H

#include <arith_uint256.h>
#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <interfaces/wallet_tx_source.h>
#include <test/walletless_tx_store.h>
#include <uint256.h>

#include <QString>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! A distinct hash per integer; never the zero hash.
inline uint256 HashOf(int n)
{
    return ArithToUint256(arith_uint256(static_cast<uint64_t>(n) + 1));
}

//! A confirmed receive with address: the transaction `n`, whose address is
//! "addr<n>" and which has no label.
inline TransactionRecord MakeRecord(int n, int64_t time, int64_t amount)
{
    TransactionRecord record(HashOf(n), time);
    record.type = TransactionRecord::RecvWithAddress;
    record.address = (QStringLiteral("addr") + QString::number(n)).toStdString();
    if (amount < 0) {
        record.debit = amount;
    } else {
        record.credit = amount;
    }
    record.status.status = TransactionStatus::Confirmed;
    record.status.countsForBalance = true;
    return record;
}

//! A WalletTxSource over the core's store without a wallet, so a test gets the
//! store's own cursors, positions and events. It forwards every call but
//! two: prime() needs a wallet and is only recorded, and getRowDetail() gives an
//! empty detail. It records each sort, filter, key, row and prime() call with its thread.
class StoreTxSource : public interfaces::WalletTxSource
{
public:
    struct FilterCall {
        GRC::FilterSpec spec;
        std::thread::id thread;
    };
    struct SortCall {
        int column;
        int order;
        std::thread::id thread;
    };
    struct KeyCall {
        uint256 hash;
        int idx;
        std::thread::id thread;
    };
    struct PrimeCall {
        bool limit;
        int64_t from;
        std::thread::id thread;
    };
    struct RowsCall {
        int view;
        int first;
        int count;
        std::thread::id thread;
    };

    // Hooks, run when set on the thread that calls, outside every lock of this
    // class and of the store: a test holds a call in one or changes the store.
    // Set them only while no other thread is in a call.
    std::function<void()> before_setViewFilter;
    std::function<void()> after_setViewFilter;
    std::function<void()> before_setViewSort;
    std::function<void()> after_setViewSort;
    std::function<void()> before_rowForKey;
    std::function<void()> after_rowForKey;

    std::function<void()> before_prime;

    std::atomic<int> m_primes{0};
    std::atomic<int> m_unregistered_detailed{0};
    std::atomic<int> m_all_rows_calls{0};

    //! Stores one transaction, all of whose parts are `records`, and waits
    //! until the store has applied it. False after 20 s.
    bool insert(std::vector<TransactionRecord> records)
    {
        m_store->enqueueInsert(std::move(records));
        return waitIdle();
    }
    //! Replaces the stored records of one transaction.
    bool update(std::vector<TransactionRecord> records)
    {
        m_store->enqueueUpsert(std::move(records));
        return waitIdle();
    }
    bool remove(const uint256& hash)
    {
        m_store->enqueueRemove(hash);
        return waitIdle();
    }
    //! A new chain tip, as the core's tip signal queues it.
    bool pushTip(int height)
    {
        m_store->pushTip(height);
        return waitIdle();
    }
    //! The number of events not drained yet.
    std::size_t pending() const { return m_store->pending(); }

    std::vector<FilterCall> filterCalls() const { return copy(m_filter_calls); }
    std::vector<SortCall> sortCalls() const { return copy(m_sort_calls); }
    std::vector<KeyCall> keyCalls() const { return copy(m_key_calls); }
    std::vector<RowsCall> rowsCalls() const { return copy(m_rows_calls); }
    std::vector<PrimeCall> primeCalls() const { return copy(m_prime_calls); }
    void clearCalls()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_filter_calls.clear();
        m_sort_calls.clear();
        m_key_calls.clear();
        m_rows_calls.clear();
        m_prime_calls.clear();
        m_all_rows_calls = 0;
    }

    void registerView(int view_id, GRC::FilterSpec filter, int sort_column, int sort_order) override
    {
        m_store->registerView(view_id, std::move(filter), sort_column, sort_order);
    }
    void unregisterView(int view_id) override
    {
        if (view_id == GRC::VIEW_DETAILED) ++m_unregistered_detailed;
        m_store->unregisterView(view_id);
    }
    void setViewSort(int view_id, int sort_column, int sort_order) override
    {
        record(m_sort_calls, {sort_column, sort_order, std::this_thread::get_id()});
        if (before_setViewSort) before_setViewSort();
        m_store->setViewSort(view_id, sort_column, sort_order);
        if (after_setViewSort) after_setViewSort();
    }
    void setViewFilter(int view_id, GRC::FilterSpec filter) override
    {
        record(m_filter_calls, {filter, std::this_thread::get_id()});
        if (before_setViewFilter) before_setViewFilter();
        m_store->setViewFilter(view_id, std::move(filter));
        if (after_setViewFilter) after_setViewFilter();
    }
    void setViewLimit(int view_id, int limit) override { m_store->setViewLimit(view_id, limit); }
    GRC::RowsResult getRows(int view_id, int first, int count) override
    {
        record(m_rows_calls, {view_id, first, count, std::this_thread::get_id()});
        return m_store->getRows(view_id, first, count);
    }
    GRC::RowsResult getAllRows(int view_id) override
    {
        ++m_all_rows_calls;
        return m_store->getAllRows(view_id);
    }
    int rowForKey(int view_id, const uint256& hash, int idx) override
    {
        record(m_key_calls, {hash, idx, std::this_thread::get_id()});
        if (before_rowForKey) before_rowForKey();
        const int row = m_store->rowForKey(view_id, hash, idx);
        if (after_rowForKey) after_rowForKey();
        return row;
    }
    GRC::WalletTxDetail getRowDetail(const uint256&, int) override { return {}; }
    void prime(bool limit, int64_t from) override
    {
        record(m_prime_calls, {limit, from, std::this_thread::get_id()});
        ++m_primes;
        if (before_prime) before_prime();
    }
    std::vector<GRC::WalletEvent> drainEvents(std::size_t max_batch) override { return m_store->drainEvents(max_batch); }
    void noteAddressBookChanged(const std::string& address, const std::string& label) override
    {
        m_store->noteAddressBookChanged(address, label);
    }

private:
    bool waitIdle() const
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!m_store->idle()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
    template <typename Call>
    void record(std::vector<Call>& calls, Call call)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        calls.push_back(std::move(call));
    }
    template <typename Call>
    std::vector<Call> copy(const std::vector<Call>& calls) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return calls;
    }

    mutable std::mutex m_mutex;
    std::vector<FilterCall> m_filter_calls;
    std::vector<SortCall> m_sort_calls;
    std::vector<KeyCall> m_key_calls;
    std::vector<RowsCall> m_rows_calls;
    std::vector<PrimeCall> m_prime_calls;
    const std::unique_ptr<grc_test::WalletlessTxStore> m_store{grc_test::MakeWalletlessTxStore()};
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_HISTORYFAKES_H

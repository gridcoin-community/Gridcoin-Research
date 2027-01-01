// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <test/walletless_tx_store.h>

#include <interfaces/wallet_tx_channel.h>
#include <wallet/wallet_event_queue.h>
#include <wallet/wallettxstore.h>

#include <cstdint>
#include <string>
#include <utility>

namespace grc_test {
namespace {

class WalletlessTxStoreImpl : public WalletlessTxStore
{
public:
    WalletlessTxStoreImpl() { m_store.start(); }

    void enqueueInsert(std::vector<TransactionRecord> records) override { m_store.enqueueInsert(std::move(records)); }
    void enqueueUpsert(std::vector<TransactionRecord> records) override { m_store.enqueueUpsert(std::move(records)); }
    void enqueueRemove(const uint256& hash) override { m_store.enqueueRemove(hash); }
    void pushTip(int height) override { m_queue.push(GRC::ChainTipChangedPayload{height, 0}); }
    bool idle() const override { return m_store.IntakeIdleForTests(); }
    std::size_t pending() const override { return m_queue.size(); }

    void registerView(int view_id, GRC::FilterSpec filter, int sort_column, int sort_order) override
    {
        m_store.registerView(view_id, std::move(filter), sort_column, sort_order);
    }
    void unregisterView(int view_id) override { m_store.unregisterView(view_id); }
    void setViewSort(int view_id, int sort_column, int sort_order) override
    {
        m_store.setViewSort(view_id, sort_column, sort_order);
    }
    void setViewFilter(int view_id, GRC::FilterSpec filter) override
    {
        m_store.setViewFilter(view_id, std::move(filter));
    }
    void setViewLimit(int view_id, int limit) override { m_store.setViewLimit(view_id, limit); }
    GRC::RowsResult getRows(int view_id, int first, int count) override
    {
        return m_store.getRows(view_id, first, count);
    }
    GRC::RowsResult getAllRows(int view_id) override { return m_store.getAllRows(view_id); }
    int rowForKey(int view_id, const uint256& hash, int idx) override
    {
        return m_store.rowForKey(view_id, hash, idx);
    }
    GRC::WalletTxDetail getRowDetail(const uint256& hash, int idx) override { return m_store.getRowDetail(hash, idx); }
    void prime(bool, int64_t) override {}
    std::vector<GRC::WalletEvent> drainEvents(std::size_t max_batch) override { return m_queue.drain(max_batch); }
    void noteAddressBookChanged(const std::string& address, const std::string& label) override
    {
        m_store.enqueueAddressBookChange(address, label);
    }

private:
    GRC::WalletEventQueue m_queue;
    // Last: its destructor joins the worker, which pushes to the queue.
    GRC::WalletTxStore m_store{nullptr, m_queue};
};

} // namespace

std::unique_ptr<WalletlessTxStore> MakeWalletlessTxStore()
{
    return std::make_unique<WalletlessTxStoreImpl>();
}

} // namespace grc_test

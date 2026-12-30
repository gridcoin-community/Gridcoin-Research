// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_TEST_WALLETLESS_TX_STORE_H
#define GRIDCOIN_TEST_WALLETLESS_TX_STORE_H

#include <interfaces/wallet_tx_record.h>
#include <interfaces/wallet_tx_source.h>
#include <uint256.h>

#include <cstddef>
#include <memory>
#include <vector>

namespace grc_test {

//! A WalletTxSource over a real GRC::WalletTxStore that has no wallet, plus what
//! the core does to such a store. A GUI test gets the store's own cursors,
//! positions and events through it without including a wallet header, which
//! nothing under src/qt may. prime() needs a wallet and does nothing.
class WalletlessTxStore : public interfaces::WalletTxSource
{
public:
    //! Queue one transaction for the store's worker, all of whose parts are
    //! `records`: a new one, or one that replaces the stored records.
    virtual void enqueueInsert(std::vector<TransactionRecord> records) = 0;
    virtual void enqueueUpsert(std::vector<TransactionRecord> records) = 0;
    virtual void enqueueRemove(const uint256& hash) = 0;
    //! Queues a new chain tip's event, as the core's tip signal does.
    virtual void pushTip(int height) = 0;
    //! Whether the worker has applied everything queued.
    virtual bool idle() const = 0;
    //! The number of events not drained yet.
    virtual std::size_t pending() const = 0;
};

//! A store whose worker runs.
std::unique_ptr<WalletlessTxStore> MakeWalletlessTxStore();

} // namespace grc_test

#endif // GRIDCOIN_TEST_WALLETLESS_TX_STORE_H

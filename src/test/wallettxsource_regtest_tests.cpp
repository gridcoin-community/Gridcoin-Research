// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

//!
//! \file wallettxsource_regtest_tests.cpp
//! \brief The production transaction producer (interfaces::WalletTxSource) over
//! real block connections, on the regtest chain fixture.
//!
//! The wallet hears of a block's transactions from inside ConnectBlock, before
//! the transaction index is committed and before the tip moves. The first record
//! of a new stake is built then, and the GUI's notification shows that record
//! and no later one.
//!

#include "chain.h"
#include "interfaces/wallet_tx_channel.h"
#include "interfaces/wallet_tx_record.h"
#include "interfaces/wallet_tx_source.h"
#include "node/chainman.h"
#include "primitives/block.h"
#include "scheduler.h"
#include "sync.h"
#include "test/chain_setup.h"
#include "uint256.h"
#include "validation.h"
#include "validationinterface.h"
#include "wallet/generated_type.h"
#include "wallet/wallet.h"

#include <boost/test/unit_test.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <variant>
#include <vector>

extern CWallet* pwalletMain;

namespace {

//! Registers the wallet for the validation signals for the scope, as a node
//! does. ConnectBlock then tells it about the block. Without this the fixture
//! tells the wallet itself, once the block is the tip. Every signal used is
//! invoked synchronously; the scheduler never has to run.
struct SignalsForThisScope
{
    CScheduler m_scheduler;

    SignalsForThisScope()
    {
        GetMainSignals().RegisterBackgroundSignalScheduler(m_scheduler);
        RegisterValidationInterface(pwalletMain);
    }

    ~SignalsForThisScope()
    {
        UnregisterValidationInterface(pwalletMain);
        GetMainSignals().UnregisterBackgroundSignalScheduler();
    }
};

//! The records of the first VIEW_FULL insert for \p hash, which is what the
//! GUI's notification reads. Empty if none arrives within 30 seconds.
std::vector<TransactionRecord> FirstInsertedRecords(interfaces::WalletTxSource& source, const uint256& hash)
{
    for (int i = 0; i < 30000; ++i) {
        for (const GRC::WalletEvent& event : source.drainEvents(1000)) {
            const auto* inserted = std::get_if<GRC::RowsInsertedPayload>(&event.payload);

            if (inserted && inserted->viewId == GRC::VIEW_FULL && !inserted->records.empty()
                && inserted->records.front().hash == hash) {
                return inserted->records;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return {};
}

GRC::MinedType StoredType(const uint256& hash, unsigned int vout)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    return pwalletMain->mapWallet.at(hash).GetGeneratedType(vout);
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(wallettxsource_regtest_tests,
                      *boost::unit_test::fixture<grc_test::RegtestChainSetup>())

BOOST_AUTO_TEST_CASE(the_first_record_of_a_new_stake_carries_its_type)
{
    SignalsForThisScope signals;
    const uint256 parent_hash = WITH_LOCK(cs_main, return hashBestChain);

    std::shared_ptr<interfaces::WalletTxSource> source = interfaces::MakeWalletTxSource(pwalletMain);

    CBlock block;
    std::string err;
    BOOST_REQUIRE_MESSAGE(grc_test::CreateAndProcessBlock(block, err), err);

    const uint256 stake_hash = block.vtx[1].GetHash();
    const std::vector<TransactionRecord> records = FirstInsertedRecords(*source, stake_hash);
    BOOST_REQUIRE(!records.empty());

    // The record was built inside ConnectBlock, before the tip moved to the
    // block. A record built later would make this case prove nothing.
    BOOST_CHECK_EQUAL(records.front().status.depth, -1);

    // The fixture stakes without a CPID, so the stake carries no research reward.
    BOOST_CHECK_EQUAL(records.front().status.generated_type, GRC::MinedType::POS);

    // The same answer once the block is the tip.
    BOOST_CHECK_EQUAL(StoredType(stake_hash, records.front().vout), GRC::MinedType::POS);

    // A stake whose block the chain has left is orphaned.
    BOOST_REQUIRE(ForceReorganizeToHash(parent_hash));
    BOOST_CHECK_EQUAL(StoredType(stake_hash, records.front().vout), GRC::MinedType::ORPHANED);
}

BOOST_AUTO_TEST_SUITE_END()

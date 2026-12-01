// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_TEST_CHAIN_SETUP_H
#define GRIDCOIN_TEST_CHAIN_SETUP_H

#include "amount.h"
#include "key.h"
#include "keystore.h"
#include "gridcoin/contract/contract.h"
#include "primitives/transaction.h"

#include <set>
#include <string>
#include <vector>

class CBlock;
class CWallet;

namespace grc_test {

//!
//! \brief A real regtest chain, with spendable coins, inside the unit-test binary.
//!
//! The global TestingSetup (test_gridcoin.cpp) already supplies ECC, a mocked
//! Berkeley DB wallet and an in-memory LevelDB behind the process-global txdb
//! handle. What it does not supply is a chain: mapBlockIndex is empty, there is
//! no genesis, no block file, and no transaction index. Anything that resolves
//! an input through CTxDB is therefore untestable, which is why the mempool
//! selection loop in CreateRestOfTheBlock has never executed an iteration under
//! a unit test (see issue #3290).
//!
//! This fixture selects regtest, creates the datadir, and calls the production
//! LoadBlockIndex(), which writes the deterministic regtest genesis to a real
//! blk0001.dat and its coinbase to the transaction index. That coinbase pays ten
//! spendable outputs to the premine key, and regtest skips ConnectInputs'
//! coinbase maturity walk (validation.cpp), so those outputs are spendable at
//! height 1 with no mining at all.
//!
//! LIFETIME. Use it as a SUITE-level fixture:
//!
//!     BOOST_AUTO_TEST_SUITE(my_tests, *boost::unit_test::fixture<grc_test::RegtestChainSetup>())
//!
//! and NOT with BOOST_FIXTURE_TEST_SUITE, which constructs a fixture once per
//! test case. A per-case rebuild does not work here: the genesis block index,
//! hashBestChain and the transaction index all persist in the LevelDB memenv,
//! which is opened once for the whole binary and must never be closed (doing so
//! destroys the global fixture's handle), so a second LoadBlockIndex() takes the
//! disk-reload path instead of creating genesis. Constructing a second one while
//! the first is alive asserts.
//!
//! A LIGHT per-case fixture alongside the decorator is fine, and is how a suite
//! keeps its cases order-independent while sharing one chain:
//!
//!     BOOST_FIXTURE_TEST_SUITE(my_tests, grc_test::WalletTxScope,
//!                              *boost::unit_test::fixture<grc_test::RegtestChainSetup>())
//!
//! The chain is still built once per suite; only the per-case object is
//! constructed and destroyed around each case.
//!
//! Because it is not a base class under that decorator, the helpers below are
//! free functions. They are valid only while a RegtestChainSetup is alive.
//!
//! GLOBAL STATE. Construction flips the whole process to regtest and mutates
//! consensus globals shared with every other suite in this binary. Every
//! restore lives in an RAII sub-object constructed before the mutating work, so
//! a throw out of the constructor still unwinds it -- no destructor runs for a
//! partially constructed object. Residue that is irreversible and accepted:
//! the block-index records of genesis and of every block a fixture mined,
//! hashBestChain and the tx-index entries stay in the memenv LevelDB, and the
//! next fixture's LoadBlockIndex reloads the records into mapBlockIndex.
//! LoadBlockIndex also initializes g_chain_trust (which retains a pointer to
//! the fixture's leaked genesis index entry), and g_seen_stakes keeps the
//! stake proofs a fixture's AcceptBlock took until a later proof lands in the
//! same position in its 2048-entry table, because nothing in this binary clears
//! it; neither is set aside and restored. Suites without the fixture never
//! meet any of it (nothing else calls LoadBlockIndex or mines, lookups are by
//! hash, and each fixture construction re-initializes g_chain_trust), which is
//! precisely why the lifetime is once per suite. A later fixture does meet the
//! earlier blocks: ProcessBlock refuses a block it already has, and
//! AcceptBlock a stake proof it has seen. That is why a fixture's clock starts
//! at the latest stake slot an earlier one used, and mines only in later ones
//! (CLOCK, below).
//!
//! CLOCK. The fixture runs the process on the mock clock (SetMockTime) for its
//! whole lifetime and puts back the clock it found when it is destroyed. It
//! starts at a fixed time, or at the latest stake slot an earlier fixture in
//! the process mined in or tried to. No wall-clock time passes inside the
//! suite: the clock moves to the start of the next stake slot on each attempt
//! CreateAndProcessBlock() makes, and when a case moves it on purpose. A case
//! may move it forward, and must never move it back: blocks already mined
//! would then be stamped after the clock, which is the condition the fixture's
//! clock exists to rule out. That includes a StateGuard in a case that mines,
//! whose restore puts the clock back to where the case started. Setting it to
//! 0 turns the mock clock off, and the next attempt would step from time 0.
//! CreateAndProcessBlock() refuses to mine while the clock is behind the chain
//! tip, which covers both.
//!
struct RegtestChainSetup
{
    RegtestChainSetup();
    ~RegtestChainSetup();

    RegtestChainSetup(const RegtestChainSetup&) = delete;
    RegtestChainSetup& operator=(const RegtestChainSetup&) = delete;
};

//!
//! \brief Erases the unconfirmed wallet transactions added during its lifetime.
//!
//! Written for a suite that shares one RegtestChainSetup across its cases (see
//! the LIFETIME note above). accounting_tests/acc_orderupgrade also takes it as
//! its fixture with only the global test fixture behind it; there its
//! FixSpentCoins pass reads that fixture's in-memory transaction index.
//! Whatever the exit path -- a BOOST_REQUIRE that throws
//! mid-case unwinds this object too -- every unconfirmed entry the case ADDED is
//! gone again, so no case inherits a sibling's resend candidates, and a case's
//! preconditions on the wallet hold in any order.
//!
//! What it undoes: the entries added during its lifetime, each with its own
//! mapTxSpends rows (EraseFromWallet removes exactly those), and then the
//! vfSpent bits those entries set on their parents. The last part goes through
//! FixSpentCoins rather than releasing the bits directly, because the direct
//! release is wrong here: the coinstake draws from the same premine outputs the
//! fixtures spend, so a fixture conflicted out of the pool can share an input
//! with a confirmed spend. FixSpentCoins decides each bit from the transaction
//! index -- it frees what only an erased entry held, keeps what the chain spent,
//! and its mempool guard keeps anything a still-pooled transaction spends.
//! Without that step each such case left a premine output unselectable for every
//! case after it, and the stakeable set only shrank.
//!
//! What it does NOT undo: entries the case itself REMOVES. The snapshot holds
//! keys, not entries, so a pre-existing entry erased during the case stays
//! erased. The known instance is the forced ResendWalletTransactions in the
//! resend case, which erases every pre-existing entry that fails revalidation.
//! The scope does not restore such entries and should not be read as if it did.
//!
//! Entries in TxStateConfirmed are kept. They belong to the chain the suite-level
//! fixture still holds (a mined block's coinstake, delivered through
//! CWallet::BlockConnected), the wallet stakes their outputs in later cases
//! exactly as it does today, and the fixture's own teardown removes them once
//! the chain is rewound. Erasing them would take the coinstake outputs out of
//! the wallet's stakeable set while the chain still holds them.
//!
struct WalletTxScope
{
    WalletTxScope();
    ~WalletTxScope();

    WalletTxScope(const WalletTxScope&) = delete;
    WalletTxScope& operator=(const WalletTxScope&) = delete;

private:
    std::set<uint256> m_preexisting;
};

//! \brief The key the regtest genesis premine pays to.
const CKey& PremineKey();

//! \brief A keystore holding PremineKey(), for SignSignature().
const CBasicKeyStore& PremineKeystore();

//! \brief The regtest genesis coinbase. Its outputs are the fixture's coins.
const CTransaction& PremineCoinbase();

//! \brief Premine outputs the transaction index still records as unspent.
std::vector<COutPoint> SpendablePremineOutputs();

//! \brief A P2PKH scriptPubKey paying the premine key.
CScript PremineScript();

//! \brief Timestamp shared by every fixture-built transaction.
//!
//! Fixed rather than wall-clock so tests are reproducible. It is after the
//! genesis timestamp, which ConnectInputs requires (txPrev.nTime <= tx.nTime).
int64_t FixtureTxTime();

//!
//! \brief Sign a spend of \p txFrom output \p n, paying \p fee.
//!
//! \p n_outputs is the size knob: a 1-in/N-out P2PKH transaction is roughly
//! 163 + 34N bytes, which is how a test varies fee RATE independently of
//! absolute fee. The signature is real -- ConnectInputs verifies it on the
//! miner path.
//!
//!
//! \p tx_time overrides the transaction timestamp; 0 means FixtureTxTime().
//! ConnectInputs rejects a transaction older than the input it spends, so a
//! value below the genesis timestamp will not connect.
//!
CTransaction CreateSpend(const CTransaction& txFrom, uint32_t n, CAmount fee, int n_outputs = 1,
                         int64_t tx_time = 0);

//!
//! \brief As CreateSpend, but the transaction carries \p contract.
//!
//! The contract is attached BEFORE signing, which is the whole point of having a
//! separate helper: vContracts is serialized for nVersion >= 2
//! (primitives/transaction.h) and SignatureHash serializes the transaction, so a
//! contract bolted on after signing invalidates the signature. A candidate built
//! that way is dropped by ConnectInputs rather than by whatever contract rule a
//! test meant to exercise, and the test passes for the wrong reason.
//!
//! \p burn, when non-zero, adds a second OP_RETURN output carrying that amount.
//! CheckContracts sums OP_RETURN outputs and rejects a transaction supplying less
//! than the contract's RequiredBurnAmount(), so a contract-bearing fixture without
//! one is unminable -- a block containing it is rejected at ConnectBlock. Tests
//! that only inspect a TEMPLATE can leave it 0; any test that mines needs it.
CTransaction CreateSpendWithContract(const CTransaction& txFrom, uint32_t n, CAmount fee,
                                     const GRC::Contract& contract, int64_t tx_time = 0,
                                     CAmount burn = 0);

//! \brief As CreateSpend, but every output carries \p script_pub_key.
CTransaction CreateSpendToScript(const CTransaction& txFrom, uint32_t n, CAmount fee,
                                 const CScript& script_pub_key, int n_outputs = 1,
                                 int64_t tx_time = 0);

//!
//! \brief A signed transaction that satisfies CTransaction::IsCoinStake().
//!
//! Empty vout[0], a real signed input, and vout[1] paying the remainder, so the
//! transaction carries a POSITIVE fee. That matters: a realistic minting
//! coinstake pays a negative fee and is excluded by the nTxFees < nMinFee
//! handler whether or not the loop's IsCoinStake() guard is there, so it would
//! prove nothing about the guard.
//!
CTransaction CreateCoinstakeShaped(const CTransaction& txFrom, uint32_t n, CAmount fee);

//! \brief Put \p tx in the global mempool with \p fee, bypassing all validation.
void AddToMempool(const CTransaction& tx, CAmount fee);

//!
//! \brief Fill in CreateRestOfTheBlock's preconditions.
//!
//! Sets a block version that reaches the nBlockSize reserve arithmetic, sizes
//! block.vtx and the coinstake outputs (the prologue indexes vout[1]), and puts
//! block.nTime after FixtureTxTime() so the timestamp guard does not silently
//! drop every candidate.
//!
void MakeBlockAndCoinstake(CBlock& block, CMutableTransaction& coinbase,
                           CMutableTransaction& coinstake);

//!
//! \brief Mine one real regtest block, retrying across stake time slots.
//!
//! Each attempt first moves the fixture's clock to the start of the next stake
//! slot and mines there, so a block is stamped in a later slot than every block
//! before it in the process and is never stamped after the clock;
//! GetAdjustedTime() right after a mine is the block's own time. The kernel is
//! evaluated at that single timestamp, so the fresh slot is what rerolls it on
//! a retry, as the slot offset does in generatetoaddress (rpc/mining.cpp). The
//! block then goes to CWallet::BlockConnected directly --
//! RegisterValidationInterface is a silent no-op in this binary, so the signal
//! layer will not -- which records the block's own transactions and marks the
//! outputs they spent, the staked kernel included.
//!
//! Returns false and sets \p err on failure. It refuses to mine while the
//! fixture's clock is behind the chain tip (see CLOCK above), and while the
//! staking wallet offers an output of any age that the transaction index
//! records as spent or that a mempool transaction spends. One failure comes
//! after acceptance: if the accepted block is not the chain tip the wallet is
//! not told, and the chain has still advanced.
//!
//! Only tests that genuinely need a mined output (a confirmed P2SH funding
//! output, say) should call this; the premine alone needs no mining.
//!
bool CreateAndProcessBlock(CBlock& block_out, std::string& err);

//!
//! \brief As CreateAndProcessBlock() above, but staking with \p staking_wallet.
//!
//! For a case that stakes from a wallet of its own, such as an encrypted one
//! unlocked for staking only, rather than from pwalletMain. The block goes to
//! pwalletMain as above, which keeps the premine outputs it holds in step with
//! the chain for the cases after it, and to \p staking_wallet as well.
//!
bool CreateAndProcessBlock(CWallet& staking_wallet, CBlock& block_out, std::string& err);

} // namespace grc_test

#endif // GRIDCOIN_TEST_CHAIN_SETUP_H

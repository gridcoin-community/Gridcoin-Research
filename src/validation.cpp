// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "checkpoints.h"
#include "consensus/merkle.h"
#include "consensus/sigsection.h"
#include "consensus/tx_verify.h"
#include "dbwrapper.h"
#include "validationinterface.h"
#include "gridcoin/beacon.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/contract/registry.h"
#include "gridcoin/claim.h"
#include "gridcoin/consensus/block_rewards.h"
#include "gridcoin/mrc.h"
#include "gridcoin/quorum.h"
#include "gridcoin/researcher.h"
#include "gridcoin/sidestake.h"
#include "gridcoin/staking/chain_trust.h"
#include "gridcoin/staking/reward.h"
#include "gridcoin/voting/payloads.h"
#include "gridcoin/staking/difficulty.h"
#include "gridcoin/staking/exceptions.h"
#include "gridcoin/staking/kernel.h"
#include "gridcoin/staking/spam.h"
#include "gridcoin/tally.h"
#include "node/blockstorage.h"
#include "node/chainman.h"
#include "node/orphan_blocks.h"
#include "policy/fees.h"
#include "policy/policy.h"
#include "serialize.h"
#include "util.h"
#include "util/time.h"
#include "validation.h"
#include "wallet/wallet.h"
#include "txmempool.h"

#include <cstdlib>
#include <limits>
#include <set>
#include <stdexcept>

// Sync / chain-progress state moved out of main.cpp (issue #3125 C9);
// declarations live in validation.h.

CCriticalSection cs_tx_val_commit_to_disk;

int nCoinbaseMaturity = 100;

CMedianFilter<int> cPeerBlockCounts GUARDED_BY(cs_main) {5, 0}; // Amount of blocks that other nodes claim to have

//When syncing, we grandfather block rejection rules up to this block, as rules became stricter over time and fields changed
int nGrandfather = 1034700;

bool fEnforceCanonical = true;

// Temporary block version 11 transition helpers:
int64_t g_v11_timestamp = 0;

int GetNumBlocksOfPeers()
{
    LOCK(cs_main);
    return std::max(cPeerBlockCounts.median(), Params().Checkpoints().GetHeight());
}

bool IsInitialBlockDownload()
{
    LOCK(cs_main);
    if ((pindexBest == nullptr || nBestHeight < GetNumBlocksOfPeers()) && nBestHeight < 1185000)
        return true;
    static int64_t nLastUpdate;
    static CBlockIndex* pindexLastBest;
    if (pindexBest != pindexLastBest)
    {
        pindexLastBest = pindexBest;
        nLastUpdate =  GetAdjustedTime();
    }
    return ( GetAdjustedTime() - nLastUpdate < 15 &&
            pindexBest->GetBlockTime() <  GetAdjustedTime() - 8 * 60 * 60);
}

bool OutOfSyncByAge()
{
    // Assume we are out of sync if the current block age is 10
    // times older than the target spacing. This is the same
    // rules that Bitcoin uses.
    constexpr int64_t maxAge = 90 * 10;

    return GetAdjustedTime() - g_previous_block_time >= maxAge;
}

bool EvaluateScraperSync()
{
    // The age at which OutOfSyncByAge() changes.
    constexpr int64_t enter_age = 90 * 10;

    constexpr int64_t leave_age = 60 * 60;

    const int64_t age = GetAdjustedTime() - g_previous_block_time;

    if (age >= leave_age) {
        g_scraper_sync_latched = true;

        return true;
    }

    if (age < enter_age) {
        g_scraper_sync_latched = false;

        return false;
    }

    return g_scraper_sync_latched;
}

bool ScraperOutOfSync(const int height)
{
    // The state is kept on both sides of block version 15. Only its use begins there.
    const bool out_of_sync = EvaluateScraperSync();

    return IsV15Enabled(height) ? out_of_sync : OutOfSyncByAge();
}

bool ScraperOutOfSync()
{
    const bool out_of_sync = EvaluateScraperSync();

    return g_scraper_sync_in_force ? out_of_sync : OutOfSyncByAge();
}

static constexpr CAmount nGenesisSupply = 340569880;
bool fColdBoot = true;

bool ReadTxFromDisk(CTransaction& tx, CDiskTxPos pos, FILE** pfileRet)
{
    CAutoFile filein(OpenBlockFile(pos.nFile, 0, pfileRet ? "rb+" : "rb"), SER_DISK, CLIENT_VERSION);
    if (filein.IsNull())
        return error("ReadTxFromDisk() : OpenBlockFile failed");

    // Read transaction
    if (fseek(filein.Get(), pos.nTxPos, SEEK_SET) != 0)
        return error("ReadTxFromDisk() : fseek failed");

    try {
        filein >> tx;
    }
    catch (std::exception &e) {
        return error("%s() : deserialize or I/O error", __PRETTY_FUNCTION__);
    }

    // Return file pointer
    if (pfileRet)
    {
        if (fseek(filein.Get(), pos.nTxPos, SEEK_SET) != 0)
            return error("ReadTxFromDisk() : second fseek failed");
        *pfileRet = filein.release();
    }
    return true;
}

bool ReadTxFromDisk(CTransaction& tx, CTxDB& txdb, COutPoint prevout, CTxIndex& txindexRet)
{
    if (!txdb.ReadTxIndex(prevout.hash, txindexRet))
        return false;
    if (!ReadTxFromDisk(tx, txindexRet.pos))
        return false;
    if (prevout.n >= tx.vout.size())
    {
        return false;
    }
    return true;
}

bool ReadTxFromDisk(CTransaction& tx, CTxDB& txdb, COutPoint prevout)
{
    CTxIndex txindex;
    return ReadTxFromDisk(tx, txdb, prevout, txindex);
}

bool ReadTxFromDisk(CTransaction& tx, COutPoint prevout)
{
    CTxDB txdb("r");
    CTxIndex txindex;
    return ReadTxFromDisk(tx, txdb, prevout, txindex);
}

bool CheckTransaction(const CTransaction& tx, CValidationState& state, bool v15_rules)
{
    // Basic checks that don't depend on any context
    if (tx.vin.empty())
        return state.DoS(10, error("CheckTransaction() : vin empty"));
    if (tx.vout.empty())
        return state.DoS(10, error("CheckTransaction() : vout empty"));
    // Size limits. Under v15 rules a coinbase or coinstake carrying a superblock
    // is measured without it: the block-level check bounds the whole block, and
    // bounds the superblock separately.
    //
    // Takes the caller's determination rather than a height, for the reason
    // spelled out in CheckBlock(): the height available there is the tip's next
    // height, not necessarily this block's. Defaults to false, so the callers
    // with no block context are unaffected -- only CheckBlock() passes it.
    //
    // A signature section is measured apart from the rest: the transaction's base part is held to the
    // bound a whole transaction always was, and the section to its own. A transaction with no section
    // is its base part, so nothing changes for it.
    const int serialize_type = v15_rules ? (SER_NETWORK | SER_SKIPSUPERBLOCK) : 0;
    const size_t base_size = GetSerializeSize(tx, serialize_type | SER_SKIPSIGSECTION, PROTOCOL_VERSION);

    if (base_size > MAX_BLOCK_SIZE)
        return state.DoS(100, error("CheckTransaction() : size limits failed"));

    if (GetSigSectionSize(tx) > MAX_BLOCK_SIGSECTION_SIZE)
    {
        return state.DoS(100, error("CheckTransaction() : signature section size limit failed"),
                         "bad-txns-sigsection-size");
    }

    // Check for negative or overflow output values (see CVE-2010-5139)
    CAmount nValueOut = 0;
    for (unsigned int i = 0; i < tx.vout.size(); i++)
    {
        const CTxOut& txout = tx.vout[i];
        if (txout.IsEmpty() && !tx.IsCoinBase() && !tx.IsCoinStake())
            return state.DoS(100, error("CheckTransaction() : txout empty for user transaction"));
        if (txout.nValue < 0)
            return state.DoS(100, error("CheckTransaction() : txout.nValue negative"));
        if (txout.nValue > MAX_MONEY)
            return state.DoS(100, error("CheckTransaction() : txout.nValue too high"));
        nValueOut += txout.nValue;
        if (!MoneyRange(nValueOut))
            return state.DoS(100, error("CheckTransaction() : txout total out of range"));
    }
    // Check for duplicate inputs
    std::set<COutPoint> vInOutPoints;
    for (auto const& txin : tx.vin)
    {
        if (vInOutPoints.count(txin.prevout))
            return state.DoS(100, error("CheckTransaction() : duplicate inputs"));
        vInOutPoints.insert(txin.prevout);
    }

    if (tx.IsCoinBase())
    {
        if (tx.vin[0].scriptSig.size() < 2 || tx.vin[0].scriptSig.size() > 100)
            return state.DoS(100, error("CheckTransaction() : coinbase script size is invalid"));
    }
    else
    {
        for (auto const& txin : tx.vin)
            if (txin.prevout.IsNull())
                return state.DoS(10, error("CheckTransaction() : prevout is null"));
    }

    return true;
}

bool CheckTransactionForm(const CTransaction& tx, CValidationState& state, const bool v16_rules)
{
    if (!v16_rules) {
        // The score is the one a release that does not know the marker gives the same bytes where it reads
        // them: without the marker they are a transaction with no inputs.
        if (tx.sig_section.has_value()) {
            return state.DoS(10, error("%s: a signature section below block version 16", __func__),
                             "bad-txns-sigsection-early");
        }

        return true;
    }

    if (tx.nVersion < 1 || tx.nVersion > TX_SIGSECTION_VERSION) {
        return state.DoS(100, error("%s: transaction version %d", __func__, tx.nVersion), "bad-txns-version");
    }

    // A coinbase spends no coin, so nothing would ever judge a section it held: it holds none.
    if (tx.IsCoinBase() && tx.sig_section.has_value()) {
        return state.DoS(100, error("%s: a coinbase with a signature section", __func__), "bad-cb-sigsection");
    }

    // A section in a transaction of another version cannot be read or written, so what is left to
    // refuse is a version 3 transaction written without one.
    if ((tx.nVersion == TX_SIGSECTION_VERSION) != tx.sig_section.has_value()) {
        return state.DoS(100, error("%s: a version 3 transaction with no signature section", __func__),
                         "bad-txns-sigsection-missing");
    }

    return true;
}

bool CheckContracts(const CTransaction& tx, CValidationState& state, const MapPrevTx& inputs, int block_height)
{
    if (tx.nVersion <= 1) {
        return true;
    }

    // Although v2 transactions support multiple contracts, we just allow one
    // for now to mitigate spam:
    if (tx.GetContracts().size() > 1) {
        return state.DoS(100, error("%s: only one contract allowed in tx", __func__));
    }

    if ((tx.IsCoinBase() || tx.IsCoinStake())) {
        return state.DoS(100, error("%s: contract in non-standard tx", __func__));
    }

    CAmount required_burn_fee = 0;

    for (const auto& contract : tx.GetContracts()) {
        if (contract.m_version <= 1) {
            return state.DoS(100, error("%s: legacy contract", __func__));
        }

        if (!contract.WellFormed()) {
            return state.DoS(100, error("%s: malformed contract", __func__));
        }

        // MESSAGE contracts carry a free-form, uncapped string and are not
        // accepted once the disable height is reached.
        //
        // Gated on the contract TYPE, not on the ADD action. TxMessage::WellFormed()
        // ignores the action it is handed and returns true for any non-empty
        // message, and MESSAGE has no registry handler to constrain the action
        // either -- it falls through in both switches in contract/registry.h. An
        // ADD-only gate would therefore be sidestepped by sending the same payload
        // under any other action. There is no legitimate MESSAGE contract of any
        // action past the gate, so the type is the honest thing to reject.
        if (contract.m_type == GRC::ContractType::MESSAGE
                && !IsMessageContractEnabled(block_height)) {
            return state.DoS(100, error("%s: message contract disabled at height %d",
                                        __func__, block_height));
        }

        // Reject any transactions with administrative contracts sent from a
        // wallet that does not hold the master key:
        if (contract.RequiresMasterKey() && !HasMasterKeyInput(tx, inputs, block_height)) {
            return state.DoS(100, error("%s: contract requires master key", __func__));
        }

        required_burn_fee += contract.RequiredBurnAmount();
    }

    CAmount supplied_burn_fee = 0;

    for (const auto& output : tx.vout) {
        if (output.scriptPubKey[0] == OP_RETURN) {
            supplied_burn_fee += output.nValue;
        }
    }

    if (supplied_burn_fee < required_burn_fee) {
        return state.DoS(100, error(
            "%s: insufficient burn output. Required: %s, supplied: %s",
            __func__,
            FormatMoney(required_burn_fee),
            FormatMoney(supplied_burn_fee)));
    }

    return true;
}

const CTxOut& GetOutputFor(const CTxIn& input, const MapPrevTx& inputs)
{
    MapPrevTx::const_iterator mi = inputs.find(input.prevout.hash);
    if (mi == inputs.end())
        throw std::runtime_error("CTransaction::GetOutputFor() : prevout.hash not found");

    const CTransaction& txPrev = (mi->second).second;
    if (input.prevout.n >= txPrev.vout.size())
        throw std::runtime_error("CTransaction::GetOutputFor() : prevout.n out of range");

    return txPrev.vout[input.prevout.n];
}

CAmount GetValueIn(const CTransaction& tx, const MapPrevTx& inputs)
{
    if (tx.IsCoinBase())
        return 0;

    CAmount nResult = 0;
    for (unsigned int i = 0; i < tx.vin.size(); i++)
    {
        nResult += GetOutputFor(tx.vin[i], inputs).nValue;
    }
    return nResult;

}

bool HasMasterKeyInput(const CTransaction& tx, const MapPrevTx& inputs, int block_height)
{
    const CTxDestination master_address = CWallet::MasterAddress(block_height);

    for (const auto& input : tx.vin) {
        const CTxOut& prev_out = GetOutputFor(input, inputs);
        CTxDestination dest;

        if (!ExtractDestination(prev_out.scriptPubKey, dest)) {
            continue;
        }

        if (dest == master_address) {
            return true;
        }
    }

    return false;
}

bool DisconnectInputs(const CTransaction& tx, CTxDB& txdb) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Relinquish previous transactions' spent pointers
    if (!tx.IsCoinBase())
    {
        for (auto const& txin : tx.vin)
        {
            COutPoint prevout = txin.prevout;
            // Get prev txindex from disk
            CTxIndex txindex;
            if (!txdb.ReadTxIndex(prevout.hash, txindex))
                return error("DisconnectInputs() : ReadTxIndex failed");

            if (prevout.n >= txindex.vSpent.size())
                return error("DisconnectInputs() : prevout.n out of range");

            // Mark outpoint as not spent
            txindex.vSpent[prevout.n].SetNull();

            // Write back
            if (!txdb.UpdateTxIndex(prevout.hash, txindex))
                return error("DisconnectInputs() : UpdateTxIndex failed");
        }
    }

    // Remove transaction from index
    // This can fail if a duplicate of this transaction was in a chain that got
    // reorganized away. This is only possible if this transaction was completely
    // spent, so erasing it would be a no-op anyway.
    txdb.EraseTxIndex(tx);

    return true;
}


bool FetchInputs(const CTransaction& tx, CValidationState& state, CTxDB& txdb, const std::map<uint256, CTxIndex>& mapTestPool,
                 bool fBlock, bool fMiner, MapPrevTx& inputsRet, bool& fInvalid)
{
    // FetchInputs can return false either because we just haven't seen some inputs
    // (in which case the transaction should be stored as an orphan)
    // or because the transaction is malformed (in which case the transaction should
    // be dropped).  If tx is definitely invalid, fInvalid will be set to true.
    fInvalid = false;

    if (tx.IsCoinBase())
        return true; // Coinbase transactions have no inputs to fetch.

    for (unsigned int i = 0; i < tx.vin.size(); i++)
    {
        COutPoint prevout = tx.vin[i].prevout;
        if (inputsRet.count(prevout.hash))
            continue; // Got it already

        // Read txindex
        CTxIndex& txindex = inputsRet[prevout.hash].first;
        bool fFound = true;
        if ((fBlock || fMiner) && mapTestPool.count(prevout.hash))
        {
            // Get txindex from current proposed changes
            txindex = mapTestPool.find(prevout.hash)->second;
        }
        else
        {
            // Read txindex from txdb
            fFound = txdb.ReadTxIndex(prevout.hash, txindex);
        }
        if (!fFound && (fBlock || fMiner))
            return fMiner ? false : error("FetchInputs() : %s prev tx %s index entry not found", tx.GetHash().ToString().substr(0,10).c_str(),  prevout.hash.ToString().substr(0,10).c_str());

        // Read txPrev
        CTransaction& txPrev = inputsRet[prevout.hash].second;
        if (!fFound || txindex.pos == CDiskTxPos(1,1,1))
        {
            // Get prev tx from single transactions in memory
            if (!mempool.lookup(prevout.hash, txPrev))
            {
                LogPrint(BCLog::LogFlags::VERBOSE, "FetchInputs() : %s mempool Tx prev not found %s", tx.GetHash().ToString().substr(0,10),  prevout.hash.ToString().substr(0,10));
                return false;
            }
            if (!fFound)
                txindex.vSpent.resize(txPrev.vout.size());
        }
        else
        {
            // Get prev tx from disk
            if (!ReadTxFromDisk(txPrev, txindex.pos))
                return error("FetchInputs() : %s ReadFromDisk prev tx %s failed", tx.GetHash().ToString().substr(0,10).c_str(),  prevout.hash.ToString().substr(0,10).c_str());
        }
    }

    // Make sure all prevout.n indexes are valid:
    for (unsigned int i = 0; i < tx.vin.size(); i++)
    {
        const COutPoint prevout = tx.vin[i].prevout;
        assert(inputsRet.count(prevout.hash) != 0);
        const CTxIndex& txindex = inputsRet[prevout.hash].first;
        const CTransaction& txPrev = inputsRet[prevout.hash].second;
        if (prevout.n >= txPrev.vout.size() || prevout.n >= txindex.vSpent.size())
        {
            // Revisit this if/when transaction replacement is implemented and allows
            // adding inputs:
            fInvalid = true;
            return state.DoS(100, error("FetchInputs() : %s prevout.n out of range %d %" PRIszu " %" PRIszu " prev tx %s\n%s", tx.GetHash().ToString().substr(0,10).c_str(), prevout.n, txPrev.vout.size(), txindex.vSpent.size(), prevout.hash.ToString().substr(0,10).c_str(), txPrev.ToString().c_str()));
        }
    }

    return true;
}

std::atomic<uint64_t> g_connectinputs_signature_checks{0};

//! The double-spend rejection carries no DoS score on purpose, and for a block
//! nothing downstream names the reason either: ConnectBlock returns false and
//! ReorganizeChain reports only that the connect failed. So a block is always
//! told why. The mempool path keeps the VERBOSE gate it has carried since 2020
//! (1dc615ca0): a relayed transaction whose input a block has since consumed
//! lands here too, and that is not worth an ERROR line on every node that
//! hears it.
static bool RejectSpentInput(const CTransaction& tx, const CDiskTxPos& spent_at, bool fBlock)
{
    if (fBlock || LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE)) {
        return error("ConnectInputs() : %s prev tx already used at %s",
                     tx.GetHash().ToString(), spent_at.ToString());
    }

    return false;
}

bool ConnectInputs(const CTransaction& tx, CValidationState& state, CTxDB& txdb, MapPrevTx inputs, std::map<uint256, CTxIndex>& mapTestPool, const CDiskTxPos& posThisTx,
    const CBlockIndex* pindexBlock, bool fBlock, bool fMiner)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Take over previous transactions' spent pointers
    // fBlock is true when this is called from AcceptBlock when a new best-block is added to the blockchain
    // fMiner is true when called from the internal bitcoin miner
    // ... both are false when called from CTransaction::AcceptToMemoryPool
    if (!tx.IsCoinBase())
    {
        // Height of the block these inputs will be validated IN, which is not
        // always pindexBlock's own height.
        //
        // Connecting a block, pindexBlock IS that block. On the mempool and
        // miner paths it is the PREVIOUS block -- pindexBest and pindexPrev
        // respectively -- and the transaction is destined for the next one, so
        // both were evaluating script flags one height low.
        //
        // No effect today: the only height at which the flag set differs from
        // its successor is exactly BlockV14Height - 1, which is behind the tip
        // and behind the checkpoints, and BlockV15Height is unscheduled. It
        // matters at the NEXT activation, where a staker computing pre-fork
        // flags for a block validators judge with post-fork flags would build a
        // block the network rejects and lose the stake -- and being upgraded
        // would not save it, since the error is the height, not the software.
        const int script_flag_height = fBlock ? pindexBlock->nHeight : pindexBlock->nHeight + 1;

        // Consensus flags decide validity and apply on every path.
        const unsigned int consensus_flags = GetBlockScriptFlags(script_flag_height);

        // Local policy flags, applied to mempool acceptance only. Zero today.
        //
        // This tier exists so that a flag can ever be tightened for RELAY
        // without banning honest peers, and that is why it lands even while
        // empty: until a node can tell "consensus-invalid" from "non-standard
        // to me", every ConnectInputs failure is DoS(100) and any future
        // tightening scores peers for relaying transactions that are perfectly
        // valid. The split is the prerequisite; the flags are a separate
        // decision each time.
        //
        // The v15 malleability flags are NOT here. They activate as consensus
        // in GetBlockScriptFlags() above, which turns them on for relay and for
        // block validity at the same height -- a coordinated change rather than
        // a staggered one, and no window where a staker builds from its own
        // mempool a block its peers reject.
        // The set itself. Empty today; adding to it is a separate decision each
        // time, and the comment above is the standard that decision has to meet.
        static constexpr unsigned int POLICY_SCRIPT_VERIFY_FLAGS = 0;

        // The scoping, in code rather than in a comment: policy applies to mempool
        // acceptance ONLY. fBlock is connecting a block, where a local flag would
        // change which chain this node follows; fMiner is assembling one, which must
        // judge by validity alone. Written as a branch while the set is still empty
        // precisely so that whoever adds the first flag cannot reach either path by
        // forgetting to -- which a comment saying "it belongs behind (!fBlock &&
        // !fMiner)" could not prevent.
        //
        // The blame branch below is scoped through this same value rather than
        // repeating the condition: it runs only when policy_flags != 0, which is
        // already false on both paths.
        const unsigned int policy_flags = (!fBlock && !fMiner) ? POLICY_SCRIPT_VERIFY_FLAGS : 0;

        int64_t nValueIn = 0;
        int64_t nFees = 0;

        // Index of the first input whose outpoint is already spent, or -1.
        // Recorded here rather than acted on immediately so that every DoS(100)
        // this loop can raise still wins, exactly as before.
        int conflict_input = -1;

        for (unsigned int i = 0; i < tx.vin.size(); i++)
        {
            COutPoint prevout = tx.vin[i].prevout;
            assert(inputs.count(prevout.hash) > 0);
            CTxIndex& txindex = inputs[prevout.hash].first;
            CTransaction& txPrev = inputs[prevout.hash].second;

            if (prevout.n >= txPrev.vout.size() || prevout.n >= txindex.vSpent.size())
                return state.DoS(100, error("ConnectInputs() : %s prevout.n out of range %d %" PRIszu " %" PRIszu " prev tx %s\n%s", tx.GetHash().ToString().substr(0,10).c_str(), prevout.n, txPrev.vout.size(), txindex.vSpent.size(), prevout.hash.ToString().substr(0,10).c_str(), txPrev.ToString().c_str()));

            // If prev is coinbase or coinstake, check that it's matured. Skipped
            // under -regtest so the genesis premine coinbase outputs can be
            // staked at height 1; matches the GetBlocksToMaturity() and
            // AvailableCoinsForStaking() regtest shortcuts.
            if ((txPrev.IsCoinBase() || txPrev.IsCoinStake()) && !Params().IsMockableChain())
                for (const CBlockIndex* pindex = pindexBlock; pindex && pindexBlock->nHeight - pindex->nHeight < nCoinbaseMaturity; pindex = pindex->pprev)
                    if (pindex->nBlockPos == txindex.pos.nBlockPos && pindex->nFile == txindex.pos.nFile)
                        return error("ConnectInputs() : tried to spend %s at depth %d", txPrev.IsCoinBase() ? "coinbase" : "coinstake", pindexBlock->nHeight - pindex->nHeight);

            // ppcoin: check transaction timestamp
            if (txPrev.nTime > tx.nTime)
                return state.DoS(100, error("ConnectInputs() : transaction timestamp earlier than input transaction"));

            // Check for negative or overflow input values
            nValueIn += txPrev.vout[prevout.n].nValue;
            if (!MoneyRange(txPrev.vout[prevout.n].nValue) || !MoneyRange(nValueIn))
                return state.DoS(100, error("ConnectInputs() : txin values out of range"));

            // Cheap: one array lookup. See the rejection below for why the
            // result is remembered rather than returned on.
            if (conflict_input < 0 && !txindex.vSpent[prevout.n].IsNull())
                conflict_input = static_cast<int>(i);
        }
        // The first loop above does all the inexpensive per-input checks, and
        // only if ALL inputs pass do we perform the expensive ECDSA signature
        // checks below. That is what prevents CPU exhaustion, and until this
        // was added it was not actually true: the conflict check lived in the
        // loop below, interleaved with VerifySignature. A transaction whose
        // only defect was an already-spent outpoint in its LAST input cost a
        // full signature verification for every input before it, and was then
        // rejected with no DoS score -- deliberately, see below -- so the
        // sender was neither disconnected nor banned and could send the next
        // one immediately. At MAX_STANDARD_TX_SIZE that is roughly 675
        // verifications, held under cs_main, for free and on demand.
        //
        // Reject here, between the loops, rather than returning from the loop
        // itself: letting it run to completion keeps every DoS(100) it can
        // raise -- including the cumulative MoneyRange check, which depends on
        // inputs after the conflicting one -- winning exactly as it did before.
        //
        // Below nGrandfather the conflict branch in the loop below returns TRUE
        // for non-miners, i.e. it accepts the transaction. That era is left
        // entirely to that branch so nothing changes for it.
        //
        // The one behavioural difference: a transaction carrying BOTH a bad
        // signature and a conflict used to be rejected by the signature check
        // with DoS(100) and is now rejected here without a score. That is peer
        // scoring, not validity, so it cannot affect which chain a node
        // follows, and it only ever fired on an attack shape strictly worse
        // for the attacker than simply omitting the bad signature.
        if (conflict_input >= 0 && pindexBlock->nHeight >= nGrandfather)
        {
            if (fMiner) return false;

            const COutPoint prevout = tx.vin[conflict_input].prevout;
            const CTxIndex& txindex = inputs[prevout.hash].first;

            return RejectSpentInput(tx, txindex.vSpent[prevout.n], fBlock);
        }

        // Signature verification is skipped when connecting blocks (fBlock=true) before the last
        // blockchain checkpoint: block merkle hashes are still computed and checked, and any change
        // will be caught at the next checkpoint.
        const bool verify_signatures = !(fBlock && (nBestHeight < Params().Checkpoints().GetHeight()));

        // From block version 16 a coin at an address of one of the two post-quantum forms is spent by
        // an input with an empty script, and what satisfies it is the transaction's signature
        // section. The section is judged here against the coins the transaction spends, after the
        // inexpensive checks above. Below the gate a coin of such a shape is what it always was, and
        // its spend is judged by the scripts below like any other.
        sigsection::InputsResult section_result;
        const bool v16_rules = IsV16Enabled(script_flag_height);

        if (v16_rules)
        {
            std::vector<CTxOut> coins;
            coins.reserve(tx.vin.size());

            for (const CTxIn& txin : tx.vin)
            {
                coins.push_back(inputs[txin.prevout.hash].second.vout[txin.prevout.n]);
            }

            std::string reason;

            if (!sigsection::CheckInputs(tx, coins, script_flag_height, consensus_flags, SignatureSchemes(),
                                         section_result, reason))
            {
                return state.DoS(100, error("ConnectInputs() : %s signature section refused: %s",
                                            tx.GetHash().ToString().substr(0,10), reason), reason);
            }

            // One verification for each entry, however many inputs the entry signs for.
            if (verify_signatures)
            {
                for (const sigsection::EntryCheck& check : section_result.to_verify)
                {
                    g_connectinputs_signature_checks.fetch_add(1, std::memory_order_relaxed);

                    if (!sigsection::VerifyEntry(check, script_flag_height, SignatureSchemes()))
                    {
                        return state.DoS(100, error("ConnectInputs() : %s signature entry does not verify",
                                                    tx.GetHash().ToString().substr(0,10)),
                                         "bad-txns-sigsection-signature");
                    }
                }
            }
        }

        for (unsigned int i = 0; i < tx.vin.size(); i++)
        {
            COutPoint prevout = tx.vin[i].prevout;
            assert(inputs.count(prevout.hash) > 0);
            CTxIndex& txindex = inputs[prevout.hash].first;
            CTransaction& txPrev = inputs[prevout.hash].second;

            // Check for conflicts (double-spend)
            // This doesn't trigger the DoS code on purpose; if it did, it would make it easier
            // for an attacker to attempt to split the network.
            if (!txindex.vSpent[prevout.n].IsNull())
            {
                if (fMiner)
                {
                    return false;
                }
                if (!txindex.vSpent[prevout.n].IsNull())
                {
                    const bool on_testnet = OnTestnet();
                    if (on_testnet && pindexBlock->nHeight < nGrandfather)
                    {
                        return fMiner ? false : true;
                    }
                    if (!on_testnet && pindexBlock->nHeight < nGrandfather)
                    {
                        return fMiner ? false : true;
                    }

                    if (fMiner) return false;
                    return RejectSpentInput(tx, txindex.vSpent[prevout.n], fBlock);
                }

            }

            // Skip ECDSA signature verification when connecting blocks (fBlock=true)
            // before the last blockchain checkpoint. This is safe because block merkle hashes are
            // still computed and checked, and any change will be caught at the next checkpoint.
            //
            // An input that the signature section satisfied has no script to run here.
            const bool satisfied_by_section = v16_rules && section_result.new_form[i];

            if (verify_signatures && !satisfied_by_section)
            {
                // Counted so the ordering above can be asserted rather than
                // just asserted about. The whole point of the conflict pre-scan
                // is that this is not reached for a transaction that has an
                // already-spent input, and nothing else makes that observable
                // from outside. One relaxed atomic increment against an ECDSA
                // verification is not measurable.
                g_connectinputs_signature_checks.fetch_add(1, std::memory_order_relaxed);

                // Verify signature.
                //
                // Two tiers, and the distinction is the whole point. The
                // consensus flags decide VALIDITY: failing them means the
                // transaction could never be in a block, so the peer that
                // relayed it is relaying garbage and earns a ban. The policy
                // flags are this node's local standard, applied on the mempool
                // path only. Failing those means the transaction is merely
                // non-standard to US -- it may be perfectly valid, and other
                // nodes may relay it quite legitimately -- so it is dropped
                // quietly and the relayer is NOT scored.
                //
                // Before this, every failure was DoS(100) with no way to tell
                // the two apart, which meant no mempool flag could be tightened
                // without banning honest peers for relaying transactions that
                // are consensus-valid. That is why the split has to land before
                // the flags do, not alongside them.
                if (!VerifySignature(txPrev, tx, consensus_flags | policy_flags, i, 0))
                {
                    // Re-verify with consensus flags alone to place the blame.
                    // Only worth doing when policy actually added something.
                    if (policy_flags != 0
                        && VerifySignature(txPrev, tx, consensus_flags, i, 0))
                    {
                        return state.Invalid(
                            error("ConnectInputs() : %s non-mandatory script verify failure",
                                  tx.GetHash().ToString().substr(0,10).c_str()),
                            "non-mandatory-script-verify-flag");
                    }

                    return state.DoS(100,error("ConnectInputs() : %s VerifySignature failed", tx.GetHash().ToString().substr(0,10).c_str()));
                }
            }

            // Mark outpoints as spent
            txindex.vSpent[prevout.n] = posThisTx;

            // Write back
            if (fBlock || fMiner)
            {
                mapTestPool[prevout.hash] = txindex;
            }
        }

        if (!tx.IsCoinStake())
        {
            if (nValueIn < tx.GetValueOut())
            {
                LogPrintf("ConnectInputs(): VALUE IN < VALUEOUT ");
                return state.DoS(100, error("ConnectInputs() : %s value in < value out", tx.GetHash().ToString().substr(0,10).c_str()));
            }

            // Tally transaction fees
            CAmount nTxFee = nValueIn - tx.GetValueOut();
            if (nTxFee < 0)
                return state.DoS(100, error("ConnectInputs() : %s nTxFee < 0", tx.GetHash().ToString().substr(0,10).c_str()));

            // enforce transaction fees for every block
            if (nTxFee < GetMinFee(tx))
                return fBlock? state.DoS(100, error("ConnectInputs() : %s not paying required fee=%s, paid=%s", tx.GetHash().ToString().substr(0,10).c_str(), FormatMoney(GetMinFee(tx)).c_str(), FormatMoney(nTxFee).c_str())) : false;

            nFees += nTxFee;
            if (!MoneyRange(nFees))
                return state.DoS(100, error("ConnectInputs() : nFees out of range"));
        }
    }

    return true;
}

// ppcoin: total coin age spent in transaction, in the unit of coin-days.
// Only those coins meeting minimum age requirement counts. As those
// transactions not in main chain are not currently indexed so we
// might not find out about their coin age. Older transactions are
// guaranteed to be in main chain by sync-checkpoint. This rule is
// introduced to help nodes establish a consistent view of the coin
// age (trust score) of competing branches.
bool GetCoinAge(const CTransaction& tx, CTxDB& txdb, uint64_t& nCoinAge) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    arith_uint256 bnCentSecond = 0;  // coin age in the unit of cent-seconds
    nCoinAge = 0;

    if (tx.IsCoinBase())
        return true;

    for (auto const& txin : tx.vin)
    {
        // First try finding the previous transaction in database
        CBlockHeader header;
        CTransaction txPrev;

        if (!GRC::ReadStakedInput(txdb, txin.prevout.hash, header, txPrev))
        {
            return false;
        }

        if (tx.nTime < txPrev.nTime)
        {
            return false; // Transaction timestamp violation
        }

        if (header.GetBlockTime() + nStakeMinAge > tx.nTime)
        {
            continue; // only count coins meeting min age requirement
        }

        CAmount nValueIn = txPrev.vout[txin.prevout.n].nValue;
        bnCentSecond += arith_uint256(nValueIn) * (tx.nTime - txPrev.nTime) / CENT;

        if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE) && gArgs.GetBoolArg("-printcoinage"))
            LogPrintf("coin age nValueIn=%" PRId64 " nTimeDiff=%d bnCentSecond=%s", nValueIn, tx.nTime - txPrev.nTime, bnCentSecond.ToString());
    }

    arith_uint256 bnCoinDay = bnCentSecond * CENT / COIN / (24 * 60 * 60);
    if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE) && gArgs.GetBoolArg("-printcoinage"))
        LogPrintf("coin age bnCoinDay=%s", bnCoinDay.ToString());
    nCoinAge = bnCoinDay.GetLow64();
    return true;
}


int GetDepthInMainChain(const CTxIndex& txi) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Read block header
    CBlock block;
    if (!ReadBlockFromDisk(block, txi.pos.nFile, txi.pos.nBlockPos, Params().GetConsensus(), false))
        return 0;
    // Find the block in the index
    BlockMap::iterator mi = mapBlockIndex.find(block.GetHash(true));
    if (mi == mapBlockIndex.end())
        return 0;
    CBlockIndex* pindex = mi->second;
    if (!pindex || !pindex->IsInMainChain())
        return 0;
    return 1 + nBestHeight - pindex->nHeight;
}


bool CheckProofOfWork(uint256 hash, unsigned int nBits, const Consensus::Params& params)
{
    bool fNegative;
    bool fOverflow;
    arith_uint256 bnTarget;

    bnTarget.SetCompact(nBits, &fNegative, &fOverflow);

    // Check range
    if (fNegative || bnTarget == 0 || fOverflow || bnTarget > UintToArith256(params.powLimit))
        return error("%s: nBits below minimum work", __func__);

    // Check proof of work matches claimed amount
    if (UintToArith256(hash) > bnTarget)
        return error("%s: hash doesn't match nBits", __func__);

    return true;
}

bool DisconnectBlock(CBlock& block, CTxDB& txdb, CBlockIndex* pindex)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Disconnect in reverse order
    bool bDiscTxFailed = false;
    for (int i = block.vtx.size() - 1; i >= 0; i--)
    {
        if (!DisconnectInputs(block.vtx[i], txdb))
        {
            bDiscTxFailed = true;
        }
    }

    // Update block index on disk without changing it in memory.
    // The memory index structure will be changed after the db commits.
    // Brod: I do not like this...
    if (pindex->pprev)
    {
        CDiskBlockIndex blockindexPrev(pindex->pprev);
        blockindexPrev.hashNext.SetNull();
        if (!txdb.WriteBlockIndex(blockindexPrev))
            return error("%s: WriteBlockIndex failed", __func__);
    }

    // Notify the validation-signal layer that the block was disconnected.
    // Emitted synchronously under cs_main (held by DisconnectBlock), preserving
    // the cs_main -> signals -> cs_wallet order.
    GetMainSignals().BlockDisconnected(block, pindex->nHeight);

    if (bDiscTxFailed) return error("%s: DisconnectInputs failed", __func__);
    return true;
}

unsigned int GetCoinstakeOutputLimit(const int& block_version)
{
    // This is the coinstake output size limit for block versions up through v9 (i.e. prior to the implementation of
    // splitting and sidestaking).
    unsigned int output_limit = 3;

    // This is the coinstake output size limit for block versions 10 and 11.
    if (block_version >= 10 && block_version < 12) {
        output_limit = 8;
    } else if (block_version >= 12) {
        // For v12 blocks and above, this is increased by two for the non-MRC part to accommodate anticipated mandatory
        // non-MRC foundation sidestakes, and further increased by the GetMRCOutputLimit.
        output_limit = 10 + GetMRCOutputLimit(block_version, true);
    }

    return output_limit;
}

unsigned int GetMandatorySideStakeOutputLimit(const int& block_version)
{
    // For block version 13+ mandatory sidestake output limit is 4, otherwise 0.
    return (block_version >= 13) ? 4 : 0;
}

Fraction FoundationSideStakeAllocation()
{
    // Note that the 4/5 (80%) for mainnet was approved by a validated poll,
    // id 651a3d7cbb797ee06bd8c2b17c415223d77bb296434866ddf437a42b6d1e9d89.
    return Fraction(4, 5);
}

CTxDestination FoundationSideStakeAddress() {
    CTxDestination foundation_address;

    // If on testnet set foundation destination address to test wallet address. Regtest uses it
    // too: OnTestnet() is false there, and the mainnet address below would be decoded under
    // regtest's base58 prefixes -- which match testnet's (111/196), not mainnet's (62/85) -- so
    // it would fail to decode and yield CNoDestination. The testnet address decodes on both.
    if (OnTestnet() || Params().IsMockableChain()) {
        foundation_address = DecodeDestination("mfiy9sc2QEZZCK3WMUMZjNfrdRA6gXzRhr");

        return foundation_address;
    }

    // Will get here if not on testnet. The below address is the current multisignature address for the foundation
    foundation_address = DecodeDestination("bc3NA8e8E3EoTL1qhRmeprbjWcmuoZ26A2");

    return foundation_address;
}

unsigned int GetMRCOutputLimit(const int& block_version, bool include_foundation_sidestake)
{
    // For block versions below v12 no MRC outputs are allowed.
    unsigned int output_limit = 0;

    // We have decided for the limit to be 10 rather than 5 for v12+ blocks to provide for more reward slots. This
    // should reduce the pressure for slots in the initial stages of MRC.
    // For testnet is it set to a much lower number 3 to facilitate easier overflow testing.
    if (block_version >= 12) {
        output_limit = OnTestnet() ? 3 : 10;
    }

    // If the include_foundation_sidestake is false (meaning that the foundation sidestake should not be counted
    // in the returned limit) AND the foundation sidestake allocation is greater than zero, then reduce the reported
    // output limit by 1. If the foundation sidestake allocation is zero, then there will be no foundation sidestake
    // output, so the output_limit should be as above. If the output limit was already zero then it remains zero.
    if (!include_foundation_sidestake && FoundationSideStakeAllocation().IsNonZero() && output_limit) {
        --output_limit;
    }

    return output_limit;
}

//
// Gridcoin-specific ConnectBlock() routines:
//
namespace {
int64_t ReturnCurrentMoneySupply(CBlockIndex* pindexcurrent) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (pindexcurrent->pprev)
    {
        // If previous exists, and previous money supply > Genesis, OK to use it:
        if (pindexcurrent->pprev->nHeight > 11 && pindexcurrent->pprev->nMoneySupply > nGenesisSupply)
        {
            return pindexcurrent->pprev->nMoneySupply;
        }
    }
    // Special case where block height < 12, use standard old logic:
    if (pindexcurrent->nHeight < 12)
    {
        return (pindexcurrent->pprev? pindexcurrent->pprev->nMoneySupply : 0);
    }
    // At this point, either the last block pointer was nullptr, or the client erased the money supply previously, fix it:
    CBlockIndex* pblockIndex = pindexcurrent;
    CBlockIndex* pblockMemory = pindexcurrent;
    int nMinDepth = (pindexcurrent->nHeight)-140000;
    if (nMinDepth < 12) nMinDepth=12;
    while (pblockIndex->nHeight > nMinDepth)
    {
        pblockIndex = pblockIndex->pprev;
        LogPrintf("Money Supply height %d", pblockIndex->nHeight);

        if (pblockIndex == nullptr || !pblockIndex->IsInMainChain()) continue;
        if (pblockIndex == pindexGenesisBlock)
        {
            return nGenesisSupply;
        }
        if (pblockIndex->nMoneySupply > nGenesisSupply)
        {
            //Set index back to original pointer
            pindexcurrent = pblockMemory;
            //Return last valid money supply
            return pblockIndex->nMoneySupply;
        }
    }
    // At this point, we fall back to the old logic with a minimum of the genesis supply (should never happen - if it did, blockchain will need rebuilt anyway due to other fields being invalid):
    pindexcurrent = pblockMemory;
    return (pindexcurrent->pprev? pindexcurrent->pprev->nMoneySupply : nGenesisSupply);
}

bool GetCoinstakeAge(CTxDB& txdb, const CBlock& block, uint64_t& out_coin_age) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    out_coin_age = 0;

    // ppcoin: coin stake tx earns reward instead of paying fee
    //
    // With block version 10, Gridcoin switched to constant block rewards
    // that do not depend on coin age, so we can avoid reading the blocks
    // and transactions from the disk. The CheckProofOfStake*() functions
    // of the kernel verify the transaction timestamp and that the staked
    // inputs exist in the main chain.
    //
    if (block.nVersion <= 9 && !GetCoinAge(block.vtx[1], txdb, out_coin_age)) {
        return error("ConnectBlock[] : %s unable to get coin age for coinstake",
            block.vtx[1].GetHash().ToString().substr(0,10));
    }

    return true;
}



bool TryLoadSuperblock(
    CBlock& block,
    CValidationState& state,
    const CBlockIndex* const pindex,
    const GRC::Claim& claim) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    GRC::SuperblockPtr superblock = block.GetSuperblock(pindex);

    // TODO: find the invalid historical superblocks so we can remove
    // the fColdBoot condition that skips this check when syncing the
    // initial chain:
    //
    if ((!fColdBoot || block.nVersion >= 11)
        && !GRC::Quorum::ValidateSuperblockClaim(claim, superblock, pindex))
    {
        return state.DoS(25, error("ConnectBlock: Rejected invalid superblock."));
    }

    // Block versions 11+ calculate research rewards from snapshots of
    // accrual taken at each superblock:
    //
    if (block.nVersion >= 11) {
        if (!GRC::Tally::ApplySuperblock(superblock, pindex)) {
            return false;
        }

        GRC::GetBeaconRegistry().ActivatePending(
                    superblock->m_verified_beacons.m_verified,
                    superblock.m_timestamp,
                    block.GetHash(),
                    pindex->nHeight);

        // A beacon activation may change the researcher's eligibility status,
        // so mark the context dirty to refresh the cached status on the next
        // Researcher::Refresh() call.
        GRC::Researcher::MarkDirty();

        // Notify the GUI if present that beacons have changed.
        uiInterface.BeaconChanged();
    }

    GRC::Quorum::PushSuperblock(std::move(superblock));

    return true;
}

bool GridcoinConnectBlock(
    CBlock& block,
    CValidationState& state,
    CBlockIndex* const pindex,
    CTxDB& txdb,
    const int64_t stake_value_in,
    const int64_t total_claimed,
    const int64_t fees) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const GRC::Claim& claim = block.GetClaim();

    if (pindex->nHeight > nGrandfather) {
        uint64_t out_coin_age;
        if (!GetCoinstakeAge(txdb, block, out_coin_age)) {
            return false;
        }

        // Claim validation via BlockRewardRules.
        {
            std::string check_error;

            GRC::BlockRewardRules rules(block, pindex, stake_value_in, total_claimed, fees, out_coin_age);

            if (!rules.Check(check_error)) {
                return state.DoS(10, error("%s: BlockRewardRules::Check FAILED at height %d: %s",
                                           __func__, pindex->nHeight, check_error));
            }

            // Signal MRCChanged after the check passes so the GUI can refresh.
            if (!claim.m_mrc_tx_map.empty()) {
                uiInterface.MRCChanged();
            }
        }

        if (claim.ContainsSuperblock()) {
            if (!TryLoadSuperblock(block, state, pindex, claim)) {
                return false;
            }

            pindex->MarkAsSuperblock();
        } else if (block.nVersion <= 10) {
            // Block versions 11+ validate superblocks from scraper convergence
            // instead of the legacy quorum system so we only record votes from
            // version 10 blocks and below:
            //
            GRC::Quorum::RecordVote(claim.m_quorum_hash, claim.m_quorum_address, pindex);
        }
    }

    bool found_contract;

    GRC::RegistryBookmarks db_heights;

    // Note this does NOT handle mrc's. The recording of MRC's is a block level event controlled by the claim.
    // See below.
    GRC::ApplyContracts(block, pindex, db_heights, found_contract);

    if (found_contract) {
        pindex->MarkAsContract();
    }

    double magnitude = 0;

    if (block.nVersion >= 11
        && claim.m_mining_id.Which() == GRC::MiningId::Kind::CPID)
    {
        magnitude = GRC::Quorum::GetMagnitude(claim.m_mining_id).Floating();
    } else {
        magnitude = claim.m_magnitude;
    }

    pindex->SetResearcherContext(claim.m_mining_id, claim.m_research_subsidy, magnitude);

    // This populates the MRC researcher context(s) if there are MRC recipients in the block.
    // We start at 2, because the MRC request transactions themselves cannot be in the coinbase
    // or coinstake.
    for (unsigned int i = 2; i < block.vtx.size(); ++i) {
        //For convenience
        auto& tx = block.vtx[i];

        for (const auto& mrc : claim.m_mrc_tx_map) {
            if (mrc.second == tx.GetHash()) {

                for (const auto& contract : tx.GetContracts()) {
                    if (contract.m_type != GRC::ContractType::MRC) continue;

                    GRC::MRC mrc_payload = contract.CopyPayloadAs<GRC::MRC>();

                    pindex->AddMRCResearcherContext(mrc_payload.m_mining_id,
                                                    mrc_payload.m_research_subsidy,
                                                    mrc_payload.m_magnitude);
                }

                // There cannot be more than one hash in the mrc_tx_map that matches the iterator tx hash
                break;
            }
        }
    }

    GRC::Tally::RecordRewardBlock(pindex);
    GRC::Researcher::Refresh();

    return true;
}
} // Anonymous namespace

unsigned int GetBlockScriptFlags(int nHeight)
{
    unsigned int flags{SCRIPT_VERIFY_P2SH};

    // BIP65 (CLTV) and BIP112 (CSV) are enforced starting with block version 14.
    if (IsV14Enabled(nHeight)) {
        flags |= SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
        flags |= SCRIPT_VERIFY_CHECKSEQUENCEVERIFY;
    }

    // Signature malleability closes at block version 15, the same shape v14
    // used for CLTV/CSV.
    //
    // Consensus flags, and the only tier these use. There is no separate
    // standardness constant applying them for relay first -- the policy tier in
    // ConnectInputs() is empty, deliberately, and this is what both paths read.
    //
    // Which is the point: mempool acceptance asks for the flags at the tip's
    // next height and block connection asks for the flags at the block's own
    // height, so a node stops RELAYING these transactions and stops ACCEPTING
    // blocks containing them at the same height. No window opens in which a
    // staker builds a block from its own mempool that its peers then reject.
    //
    // Inert until v15 is scheduled -- BlockV15Height is
    // numeric_limits<int>::max() -- so landing this early costs nothing and
    // means the activation itself is a chainparams change rather than a code
    // change made under fork pressure.
    //
    // What this fixes: pubkey.cpp normalizes high-S on verification and
    // documents that enforcement belongs to SCRIPT_VERIFY_LOW_S. Nothing set
    // it, so the other half of that division of responsibility was never
    // wired up and third-party malleation of an otherwise-canonical signature
    // stayed possible.
    if (IsV15Enabled(nHeight)) {
        flags |= V15_SCRIPT_VERIFY_FLAGS;
    }

    return flags;
}

bool ConnectBlock(CBlock& block, CValidationState& state, CTxDB& txdb, CBlockIndex* pindex, bool fJustCheck)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Check it again in case a previous version let a bad block in, but skip BlockSig checking
    if (!CheckBlock(block, state, pindex->nHeight, !fJustCheck, !fJustCheck, false, false))
    {
        return error("%s: CheckBlock failed", __func__);
    }

    unsigned int nTxPos;
    if (fJustCheck) {
        // FetchInputs treats CDiskTxPos(1,1,1) as a special "refer to memorypool" indicator
        // Since we're just checking the block and not actually connecting it, it might not (and probably shouldn't) be on the disk to get the transaction from
        nTxPos = 1;
    } else {
        nTxPos = pindex->nBlockPos
            + ::GetSerializeSize<CBlockHeader>(block, SER_DISK, CLIENT_VERSION)
            + GetSizeOfCompactSize(block.vtx.size());
    }

    std::map<uint256, CTxIndex> mapQueuedChanges;
    int64_t nFees = 0;
    int64_t nValueIn = 0;
    int64_t nValueOut = 0;
    int64_t nStakeReward = 0;
    int64_t stake_value_in = 0;
    unsigned int nSigOps = 0;

    bool bIsDPOR = false;

    if (block.nVersion >= 8 && pindex->nStakeModifier == 0)
    {
        uint256 tmp_hashProof;
        if (!GRC::CheckProofOfStakeV8(txdb, pindex->pprev, block, /*generated_by_me*/ false, state, tmp_hashProof))
            return error("%s: check proof-of-stake failed", __func__);
    }

    for (auto &tx : block.vtx)
    {
        uint256 hashTx = tx.GetHash();

        // Do not allow blocks that contain transactions which 'overwrite' older transactions,
        // unless those are already completely spent.
        // If such overwrites are allowed, coinbases and transactions depending upon those
        // can be duplicated to remove the ability to spend the first instance -- even after
        // being sent to another address.
        // See BIP30, CVE-2012-1909, and http://r6.ca/blog/20120206T005236Z.html for more information.
        // This logic is not necessary for memory pool transactions, as AcceptToMemoryPool
        // already refuses previously-known transaction ids entirely.
        // This rule was originally applied all blocks whose timestamp was after March 15, 2012, 0:00 UTC.
        // Now that the whole chain is irreversibly beyond that time it is applied to all blocks except the
        // two in the chain that violate it. This prevents exploiting the issue against nodes in their
        // initial block download.
        CTxIndex txindexOld;
        if (txdb.ReadTxIndex(hashTx, txindexOld)) {
            for (auto const& pos : txindexOld.vSpent) {
                if (pos.IsNull()) {
                    return error("%s: tx %s in block %s is already in the transaction index with an unspent output",
                                 __func__, hashTx.ToString(), pindex->GetBlockHash().ToString());
                }
            }
        }

        nSigOps += GetLegacySigOpCount(tx);
        if (nSigOps > MAX_BLOCK_SIGOPS)
            return state.DoS(100, error("%s: too many sigops", __func__));

        CDiskTxPos posThisTx(pindex->nFile, pindex->nBlockPos, nTxPos);
        if (!fJustCheck)
            nTxPos += ::GetSerializeSize(tx, SER_DISK, CLIENT_VERSION);

        MapPrevTx mapInputs;
        if (tx.IsCoinBase())
        {
            nValueOut += tx.GetValueOut();
        }
        else
        {
            bool fInvalid;
            if (!FetchInputs(tx, state, txdb, mapQueuedChanges, true, false, mapInputs, fInvalid))
                return false;

            // Add in sigops done by pay-to-script-hash inputs;
            // this is to prevent a "rogue miner" from creating
            // an incredibly-expensive-to-validate block.
            nSigOps += GetP2SHSigOpCount(tx, mapInputs);
            if (nSigOps > MAX_BLOCK_SIGOPS)
                return state.DoS(100, error("%s: too many sigops", __func__));

            CAmount nTxValueIn = GetValueIn(tx, mapInputs);
            CAmount nTxValueOut = tx.GetValueOut();
            nValueIn += nTxValueIn;
            nValueOut += nTxValueOut;
            if (!tx.IsCoinStake())
                nFees += nTxValueIn - nTxValueOut;
            if (tx.IsCoinStake())
            {
                // Notice that "sidestaking" comes OUT of the research stakers rewards, so the split outputs back to the
                // staker + the sidestake outputs add up to the original unsplit reward + fees from the other transactions.
                //
                // With the addition of MRC, the nStakeReward will also include the MRC outputs, which are additional
                // generated coins on top of the generated coins directly due to the staker. Note that the total mrc fees
                // are split between the staker and a foundation output, but this is added back together by
                // nTxValueOut - nTxValueIn. So... the total claimed is
                // staker outputs + sidestake outputs + foundation output (if present) + MRC outputs.
                // The staker outputs + sidestake outputs + foundation output
                // = staker reward + transaction fees + staker mrc fees + foundation mrc fees
                // = staker reward + transaction fees +  total mrc fees.
                nStakeReward = nTxValueOut - nTxValueIn;
                stake_value_in = nTxValueIn;
                if (tx.vout.size() > 3 && pindex->nHeight > nGrandfather) bIsDPOR = true;

                if (LogInstance().WillLogCategory(BCLog::LogFlags::NOISY))
                {
                    int64_t nTotalCoinstake = 0;
                    for (unsigned int i = 0; i < tx.vout.size(); i++)
                    {
                        nTotalCoinstake += tx.vout[i].nValue;
                    }
                    LogPrint(BCLog::LogFlags::NOISY, " nHeight %d; nTCS %f; nTxValueOut %f",
                                              pindex->nHeight,CoinToDouble(nTotalCoinstake),CoinToDouble(nTxValueOut));
                }

                if (pindex->nVersion >= 10)
                {
                    if (tx.vout.size() > GetCoinstakeOutputLimit(pindex->nVersion))
                        return state.DoS(100, error("%s: too many coinstake outputs", __func__));
                }
                else if (bIsDPOR && pindex->nHeight > nGrandfather && pindex->nVersion < 10)
                {
                    // Old rules, does not make sense
                    // Verify no recipients exist after coinstake
                    // (Recipients start at output position 3 (0=Coinstake flag, 1=coinstake amount, 2=splitstake amount)
                    for (unsigned int i = 3; i < tx.vout.size(); i++)
                    {
                        if (CoinToDouble(tx.vout[i].nValue) > 0)
                        {
                            return state.DoS(50, error("%s: coinstake output %u forbidden", __func__, i));
                        }
                    }
                }
            }

            // Validate any contracts published in the transaction:
            if (!tx.GetContracts().empty()) {
                if (!CheckContracts(tx, state, mapInputs, pindex->nHeight)) {
                    return false;
                }

                int DoS = 0;
                if (block.nVersion >= 11 && !GRC::BlockValidateContracts(pindex, tx, DoS)) {
                    return state.DoS(DoS, error("%s: invalid contract in tx %s, assigning DoS misbehavior of %i",
                                             __func__,
                                             tx.GetHash().ToString(),
                                             DoS));
                }
            }

            if (!ConnectInputs(tx, state, txdb, mapInputs, mapQueuedChanges, posThisTx, pindex, true, false))
                return false;
        }

        mapQueuedChanges[hashTx] = CTxIndex(posThisTx, tx.vout.size());
    }

    if (IsResearchAgeEnabled(pindex->nHeight)
        && !GridcoinConnectBlock(block, state, pindex, txdb, stake_value_in, nStakeReward, nFees))
    {
        return false;
    }

    pindex->nMoneySupply = ReturnCurrentMoneySupply(pindex) + nValueOut - nValueIn;

    if (!txdb.WriteBlockIndex(CDiskBlockIndex(pindex)))
        return error("%s: WriteBlockIndex for pindex failed", __func__);

    if (!OutOfSyncByAge())
    {
        fColdBoot = false;
    }

    if (fJustCheck)
        return true;

    // Write queued txindex changes
    for (const auto& [hash, index] : mapQueuedChanges)
    {
        if (!txdb.UpdateTxIndex(hash, index))
            return error("%s: UpdateTxIndex failed", __func__);
    }

    // Update block index on disk without changing it in memory.
    // The memory index structure will be changed after the db commits.
    if (pindex->pprev)
    {
        CDiskBlockIndex blockindexPrev(pindex->pprev);
        blockindexPrev.hashNext = pindex->GetBlockHash();
        if (!txdb.WriteBlockIndex(blockindexPrev))
            return error("%s: WriteBlockIndex failed", __func__);
    }

    // Notify the validation-signal layer that the block was connected; this
    // updates transactions from mempool to confirmed state. Emitted
    // synchronously under cs_main (held by ConnectBlock), preserving the
    // cs_main -> signals -> cs_wallet order.
    GetMainSignals().BlockConnected(block, pindex->nHeight);

    return true;
}

bool AddToBlockIndex(CBlock& block, unsigned int nFile, unsigned int nBlockPos, const uint256& hashProof)
{
    // Check for duplicate
    uint256 hash = block.GetHash(true);
    if (mapBlockIndex.count(hash))
        return error("%s: %s already exists", __func__, hash.ToString().substr(0,20));

    // Construct new block index object
    CBlockIndex* pindexNew = GRC::BlockIndexPool::GetNextBlockIndex();
    *pindexNew = CBlockIndex(nFile, nBlockPos, block);

    if (!pindexNew)
        return error("%s: new CBlockIndex failed", __func__);
    pindexNew->phashBlock = &hash;
    BlockMap::iterator miPrev = mapBlockIndex.find(block.hashPrevBlock);
    if (miPrev != mapBlockIndex.end())
    {
        pindexNew->pprev = miPrev->second;
        pindexNew->nHeight = pindexNew->pprev->nHeight + 1;
        pindexNew->BuildSkip();
    }

    // ppcoin: compute stake entropy bit for stake modifier
    if (!pindexNew->SetStakeEntropyBit(block.GetStakeEntropyBit()))
        return error("%s: SetStakeEntropyBit failed", __func__);

    // Record proof hash value
    pindexNew->hashProof = hashProof;

    // ppcoin: compute stake modifier
    uint64_t nStakeModifier = 0;
    bool fGeneratedStakeModifier = false;
    if (!GRC::ComputeNextStakeModifier(pindexNew->pprev, nStakeModifier, fGeneratedStakeModifier))
    {
        LogPrintf("%s: ComputeNextStakeModifier failed", __func__);  // div72: Do we really need to log here?
    }
    pindexNew->SetStakeModifier(nStakeModifier, fGeneratedStakeModifier);

    // Add to mapBlockIndex
    BlockMap::iterator mi = mapBlockIndex.insert(std::make_pair(hash, pindexNew)).first;
    pindexNew->phashBlock = &(mi->first);

    // Write to disk block index
    //
    // The block is in mapBlockIndex already, so a failed write stops the node at once, as a failed commit of a
    // block's connect does in ReorganizeChain(). Returning false would leave a block in the in-memory index that the
    // database does not record, and a block import would go on past it and delete its source files. The reindex
    // that the message asks for rebuilds the index from the block files.
    CTxDB txdb;
    if (!txdb.TxnBegin()) {
        error("%s: txdb.TxnBegin failed. This is a fatal error. The block index may be inconsistent. Aborting. "
              "Please reindex the chain and restart.", __func__);
        std::_Exit(EXIT_FAILURE);
    }
    txdb.WriteBlockIndex(CDiskBlockIndex(pindexNew));
    if (!txdb.TxnCommit()) {
        error("%s: txdb.TxnCommit failed. This is a fatal error. The block index may be inconsistent. Aborting. "
              "Please reindex the chain and restart.", __func__);
        std::_Exit(EXIT_FAILURE);
    }

    // cs_main is required on entry (declared EXCLUSIVE_LOCKS_REQUIRED in
    // validation.h). The previous explicit LOCK(cs_main) here was redundant on
    // a recursive mutex and confused the thread-safety analyzer about exit-path
    // hold state.

    // New best
    if (g_chain_trust.Favors(pindexNew))
        if (!SetBestChain(txdb, block, pindexNew))
            return error("%s: SetBestChain failed", __func__);

    // The previous-best coinbase's confirmation display is refreshed by the
    // per-tip Qt refresh (UpdatedBlockTip -> NotifyBlocksChanged ->
    // applyChainTipRefresh, which re-scans all height-volatile records), so the
    // legacy UpdatedTransaction(hashPrevBestCoinBase) wallet-registry notify is
    // redundant and has been dropped (issue #3030 setpwalletRegistered retirement).

    return true;
}

// The three bounds CheckBlock() holds a block to, together, are the largest block a reader with no height at
// hand has to take.
static_assert(MAX_BLOCK_SERIALIZED_SIZE == MAX_BLOCK_SIZE + GRC::Superblock::MAX_SIZE + MAX_BLOCK_SIGSECTION_SIZE,
              "MAX_BLOCK_SERIALIZED_SIZE is the body's, the superblock's and the signature sections' bounds together");

bool CheckBlock(const CBlock& block, CValidationState& state, int height1, bool fCheckPOW, bool fCheckMerkleRoot, bool fCheckSig, bool fLoadingIndex)
        EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Allow the genesis block to pass.
    if(block.hashPrevBlock.IsNull() &&
       block.GetHash(true) == (Params().IsMockableChain() ? hashGenesisBlockRegTest : OnTestnet() ? hashGenesisBlockTestNet : hashGenesisBlock))
        return true;

    if (block.fChecked)
        return true;

    // These are checks that are independent of context
    // that can be verified before saving an orphan block.

    // Size limits. From v15 the two bounds are independent and both bind:
    //
    //   block excluding the superblock <= MAX_BLOCK_SIZE
    //   the superblock itself          <= GRC::Superblock::MAX_SIZE
    //
    // Deliberately additive rather than one combined ceiling. A single total
    // would make each side's headroom depend on the other: a large superblock
    // would eat the space available to ordinary transactions, and a full block
    // of transactions would cap the superblock. Measuring them separately means
    // neither crowds the other out, and the superblock's limit no longer
    // depends implicitly on how much else the block happens to carry.
    //
    // SER_SKIPSUPERBLOCK is what excludes the superblock's bytes from the first
    // measurement; the claim's serializer honours it (see claim.h).
    // Emptiness FIRST, and on its own. Everything below reaches GetSuperblock(),
    // which goes through CBlock::GetClaim() and indexes vtx[0] unconditionally,
    // so it must not run against a block with no transactions. A peer supplies
    // this object straight off the wire -- ProcessMessage deserializes it and
    // ProcessBlock calls straight through to here -- so an empty vtx is
    // attacker-supplied input, not an internal impossibility.
    if (block.vtx.empty())
    {
        return state.DoS(100, error("%s: block has no transactions", __func__));
    }

    // Keyed on the BLOCK'S OWN VERSION, not on a height.
    //
    // CheckBlock() does not reliably know the height of the block in front of
    // it: ProcessBlock() passes pindexBest->nHeight + 1, the tip's next height,
    // which is not this block's height for an orphan, a block arriving out of
    // order, or a node catching up. ConnectBlock() passes the real height, but
    // fChecked short-circuits that second call, so the approximate verdict is
    // the only one that ever runs.
    //
    // Getting that wrong around an activation is a consensus split, not a
    // nuisance: a node whose tip sits below the activation height would judge a
    // valid post-activation block by the older rule, reject it, and score the
    // honest peer that relayed it.
    //
    // The block's version does not have that problem -- it travels with the
    // block. AcceptBlock() enforces version against the authoritative height
    // (pindexPrev->nHeight + 1) and rejects a v15 block below the activation
    // height as well as a pre-v15 block at or above it, so a block cannot claim
    // this envelope and also be accepted at a height that does not permit it.
    // The coinbase claim is established BEFORE anything reads it.
    //
    // These are the same checks that have always run, moved ahead of the size
    // accounting below, which resolves the block's superblock through
    // CBlock::GetClaim(). Running them first means the claim is known to be
    // present, singular and of the right type by the time it is read, rather
    // than after.
    //
    // A move, not a new rule: every one of these already refused these blocks,
    // so the set of acceptable blocks is unchanged and only the order in which
    // a bad one is reported differs. Deliberately kept that way -- a rule that
    // does not exist on the current network cannot be added here without an
    // activation to carry it.
    //
    // Version 11+ blocks store the Gridcoin claim context as a contract in the
    // coinbase transaction instead of the hashBoinc field.
    //
    if (block.nVersion >= 11) {
        if (block.vtx[0].vContracts.empty()) {
            return state.DoS(100, error("%s: missing claim contract", __func__));
        }

        if (block.vtx[0].vContracts.size() > 1) {
            return state.DoS(100, error("%s: too many coinbase contracts", __func__));
        }

        if (block.vtx[0].vContracts[0].m_type != GRC::ContractType::CLAIM) {
            return state.DoS(100, error("%s: unexpected coinbase contract", __func__));
        }

        if (!block.vtx[0].vContracts[0].WellFormed()) {
            return state.DoS(100, error("%s: malformed claim contract", __func__));
        }

        if (block.vtx[0].vContracts[0].m_version <= 1 || block.GetClaim().m_version <= 1) {
            return state.DoS(100, error("%s: legacy claim", __func__));
        }

        if (!OnTestnet() && block.GetClaim().m_version == 2) {
            return state.DoS(100, error("%s: testnet-only claim", __func__));
        }
    }

    const bool v15_rules = block.nVersion >= 15;

    // As for v15_rules: the block's own version says which rules it is under. AcceptBlock() holds the
    // version to the height.
    const bool v16_rules = block.nVersion >= 16;

    // A claim rides in the coinbase, and only there.
    //
    // The accounting below takes that as given. It measures the block with
    // SER_SKIPSUPERBLOCK, which drops the superblock from every claim the
    // serializer walks, and then measures the superblock separately through
    // GetSuperblock() -- which resolves via CBlock::GetClaim() and reads vtx[0].
    // The two line up only while vtx[0] holds the block's one claim: a claim
    // anywhere else is subtracted by the first measurement and invisible to the
    // second, so nothing bounds what it carries.
    //
    // Nothing legitimate produces one. The miner puts the claim in the coinbase,
    // and the checks further down already require it to be there and to be the
    // only contract in it. This says the rest of the block may not hold one, so
    // the skip flag means what the accounting assumes it means.
    if (v15_rules)
    {
        for (unsigned int i = 1; i < block.vtx.size(); i++)
        {
            for (const auto& contract : block.vtx[i].vContracts)
            {
                if (contract.m_type == GRC::ContractType::CLAIM)
                {
                    return state.DoS(100, error("%s: claim contract outside the coinbase (tx %u)",
                                                __func__, i));
                }
            }
        }
    }

    const int block_size_type = (block.GetSuperblock()->WellFormed() && v15_rules)
        ? (SER_NETWORK | SER_SKIPSUPERBLOCK)
        : 0;

    // The body is the block without its transactions' signature sections, which have a bound of their
    // own. A block that holds no section is its body, so this is the measure it always had.
    const size_t body_size = ::GetSerializeSize(block, block_size_type | SER_SKIPSIGSECTION, PROTOCOL_VERSION);

    if (block.vtx.size() > MAX_BLOCK_SIZE
        || body_size > MAX_BLOCK_SIZE
        || ::GetSerializeSize(block.GetSuperblock(), SER_NETWORK, PROTOCOL_VERSION) > GRC::Superblock::MAX_SIZE)
    {
        return state.DoS(100, error("%s: size limits failed", __func__));
    }

    // The sections of all the block's transactions together, each with the two bytes of its marker.
    if (::GetSerializeSize(block, block_size_type, PROTOCOL_VERSION) - body_size > MAX_BLOCK_SIGSECTION_SIZE)
    {
        return state.DoS(100, error("%s: signature sections size limit failed", __func__), "bad-blk-sigsection-size");
    }

    // Check proof of work matches claimed amount
    if (fCheckPOW && block.IsProofOfWork() && !CheckProofOfWork(block.GetHash(true), block.nBits, Params().GetConsensus()))
        return state.DoS(50, error("%s: proof of work failed", __func__));

    //Reject blocks with diff that has grown to an extraordinary level (should never happen)
    double blockdiff = GRC::GetBlockDifficulty(block.nBits);
    if (height1 > nGrandfather && blockdiff > 10000000000000000)
    {
       return state.DoS(1, error("%s: Block Bits larger than 10000000000000000.", __func__));
    }

    // First transaction must be coinbase, the rest must not be
    if (block.vtx.empty() || !block.vtx[0].IsCoinBase())
        return state.DoS(100, error("%s: first tx is not coinbase", __func__));
    for (unsigned int i = 1; i < block.vtx.size(); i++)
        if (block.vtx[i].IsCoinBase())
            return state.DoS(100, error("%s: more than one coinbase", __func__));

    // End of Proof Of Research
    if (block.IsProofOfStake())
    {
        // Gridcoin: check proof-of-stake block signature
        if (height1 > nGrandfather)
        {
            if (fCheckSig && !CheckBlockSignature(block))
                return state.DoS(100, error("%s: bad proof-of-stake block signature", __func__));
        }

        // Coinbase output should be empty if proof-of-stake block
        if (block.vtx[0].vout.size() != 1 || !block.vtx[0].vout[0].IsEmpty())
            return state.DoS(100, error("%s: coinbase output not empty for proof-of-stake block", __func__));

        // Second transaction must be coinstake, the rest must not be
        if (block.vtx.empty() || !block.vtx[1].IsCoinStake())
            return state.DoS(100, error("%s: second tx is not coinstake", __func__));

        for (unsigned int i = 2; i < block.vtx.size(); i++)
        {
            if (block.vtx[i].IsCoinStake())
            {
                return state.DoS(100, error("%s: more than one coinstake (at %d)", __func__, i));
            }
        }
    }

    // Check transactions
    for (auto const& tx : block.vtx)
    {
        if (!CheckTransaction(tx, state, v15_rules))
            return error("%s: CheckTransaction failed", __func__);

        if (!CheckTransactionForm(tx, state, v16_rules))
            return error("%s: CheckTransactionForm failed", __func__);

        // ppcoin: check transaction timestamp
        if (block.GetBlockTime() < (int64_t)tx.nTime)
            return state.DoS(50, error("%s: block timestamp earlier than transaction timestamp", __func__));
    }

    // Check for duplicate txids. This is caught by ConnectInputs(),
    // but catching it earlier avoids a potential DoS attack:
    std::set<uint256> uniqueTx;
    for (auto const& tx : block.vtx)
    {
        uniqueTx.insert(tx.GetHash());
    }
    if (uniqueTx.size() != block.vtx.size())
        return state.DoS(100, error("%s: duplicate transaction", __func__));

    unsigned int nSigOps = 0;
    for (auto const& tx : block.vtx)
    {
        nSigOps += GetLegacySigOpCount(tx);
    }
    if (nSigOps > MAX_BLOCK_SIGOPS)
        return state.DoS(100, error("%s: out-of-bounds SigOpCount", __func__));

    // Check merkle root
    if (fCheckMerkleRoot) {
        bool mutated;
        uint256 hashMerkleRoot = BlockMerkleRoot(block, &mutated);
        if (block.hashMerkleRoot != hashMerkleRoot)
            return state.DoS(100, error("%s: hashMerkleRoot mismatch", __func__));

        // Check for merkle tree malleability (CVE-2012-2459): repeating sequences
        // of transactions in a block without affecting the merkle root of a block,
        // while still invalidating it.
        if (mutated)
            return state.DoS(100, error("%s: duplicate transaction", __func__));
    }

    if (fCheckPOW && fCheckMerkleRoot && fCheckSig)
        block.fChecked = true;

    return true;
}

BlockTimeCheck CheckBlockTime(int64_t block_time, int64_t parent_time, int64_t adjusted_now, bool v15)
{
    // The past bound depends only on the parent, so it is deterministic consensus. The future bound depends on the
    // receiver's clock. From v15 a block up to 128 s ahead is rejected without penalty and accepted once the
    // receiver's clock catches up, so nodes whose clocks differ only delay each other.
    constexpr int64_t max_lead = 128;
    const int64_t past_bound = v15 ? GRC::V15_PAST_TIME_BOUND : 128;
    const int64_t future_bound = v15 ? GRC::V15_FUTURE_TIME_BOUND : max_lead;

    if (parent_time - block_time > past_bound) return BlockTimeCheck::TOO_EARLY;

    const int64_t lead = block_time - adjusted_now;
    if (lead > max_lead) return BlockTimeCheck::TOO_FAR_AHEAD;
    if (lead > future_bound) return BlockTimeCheck::AHEAD_UNPENALIZED;

    return BlockTimeCheck::OK;
}

bool AcceptBlock(CBlock& block, CValidationState& state, bool generated_by_me, bool imported) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (block.nVersion > CBlock::CURRENT_VERSION)
        return state.DoS(100, error("%s: reject unknown block version %d", __func__, block.nVersion));

    // Check for duplicate
    uint256 hash = block.GetHash(true);
    if (mapBlockIndex.count(hash))
        return error("%s: block already in mapBlockIndex", __func__);

    // Get prev block index
    BlockMap::iterator mi = mapBlockIndex.find(block.hashPrevBlock);
    if (mi == mapBlockIndex.end())
        return state.DoS(10, error("%s: prev block not found", __func__));
    CBlockIndex* pindexPrev = mi->second;
    const int nHeight = pindexPrev->nHeight + 1;
    const int checkpoint_height = Params().Checkpoints().GetHeight();

    // Ignore blocks that connect at a height below the hardened checkpoint. We
    // use a cheaper condition than IsInitialBlockDownload() to skip the checks
    // during initial sync:
    if (nBestHeight > checkpoint_height && nHeight <= checkpoint_height) {
        return state.DoS(25, error("%s: rejected height below checkpoint", __func__));
    }

    // The block height at which point we start rejecting v7 blocks and
    // start accepting v8 blocks.
    if ((IsProtocolV2(nHeight) && block.nVersion < 7)
            || (IsV8Enabled(nHeight) && block.nVersion < 8)
            || (IsV9Enabled(nHeight) && block.nVersion < 9)
            || (IsV10Enabled(nHeight) && block.nVersion < 10)
            || (IsV11Enabled(nHeight) && block.nVersion < 11)
            || (IsV12Enabled(nHeight) && block.nVersion < 12)
            || (IsV13Enabled(nHeight) && block.nVersion < 13)
            || (IsV14Enabled(nHeight) && block.nVersion < 14)
            || (IsV15Enabled(nHeight) && block.nVersion < 15)
            || (IsV16Enabled(nHeight) && block.nVersion < 16)
            ) {
        return state.DoS(20, error("%s: reject too old nVersion = %d", __func__, block.nVersion));
    } else if ((!IsProtocolV2(nHeight) && block.nVersion >= 7)
               || (!IsV8Enabled(nHeight) && block.nVersion >= 8)
               || (!IsV9Enabled(nHeight) && block.nVersion >= 9)
               || (!IsV10Enabled(nHeight) && block.nVersion >= 10)
               || (!IsV11Enabled(nHeight) && block.nVersion >= 11)
               || (!IsV12Enabled(nHeight) && block.nVersion >= 12)
               || (!IsV13Enabled(nHeight) && block.nVersion >= 13)
               || (!IsV14Enabled(nHeight) && block.nVersion >= 14)
               || (!IsV15Enabled(nHeight) && block.nVersion >= 15)
               || (!IsV16Enabled(nHeight) && block.nVersion >= 16)
               ) {
        return state.DoS(100, error("%s: reject too new nVersion = %d", __func__, block.nVersion));
    }

    if (block.IsProofOfWork() && nHeight > LAST_POW_BLOCK)
        return state.DoS(100, error("%s: reject proof-of-work at height %d", __func__, nHeight));

    if (nHeight > nGrandfather)
    {
        // Check coinbase timestamp
        if (block.GetBlockTime() > FutureDrift((int64_t)block.vtx[0].nTime, nHeight))
        {
            return state.DoS(80, error("%s: coinbase timestamp is too early", __func__));
        }
        // Check timestamp against prev
        if (block.nVersion < 12 && (block.GetBlockTime() <= pindexPrev->GetPastTimeLimit() || FutureDrift(block.GetBlockTime(), nHeight) < pindexPrev->GetBlockTime()))
            return state.DoS(60, error("%s: block's timestamp is too early", __func__));
        // Check proof-of-work or proof-of-stake
        if (block.nBits != GRC::GetNextTargetRequired(pindexPrev))
            return state.DoS(100, error("%s: incorrect target", __func__));
    }

    if (block.nVersion >= 12) {
        if (!generated_by_me) {
            RecordBlockLead(block.GetBlockTime() - GetAdjustedTime());
        }

        // Check timestamp
        switch (CheckBlockTime(block.GetBlockTime(), pindexPrev->GetBlockTime(), GetAdjustedTime(),
                               IsV15Enabled(nHeight))) {
        case BlockTimeCheck::TOO_EARLY:
            return state.DoS(50, error("%s: block timestamp too early", __func__));
        case BlockTimeCheck::TOO_FAR_AHEAD:
            return state.DoS(25, error("%s: block timestamp too far in future", __func__));
        case BlockTimeCheck::AHEAD_UNPENALIZED:
            return state.Invalid(error("%s: block timestamp ahead of the acceptance window", __func__),
                                 REJECT_TIME_TOO_NEW);
        case BlockTimeCheck::OK:
            break;
        }

        if (block.vtx[1].nTime != block.GetBlockTime()) {
            return state.DoS(50, error("%s: block coinstake time mismatch", __func__));
        }
    }


    for (auto const& tx : block.vtx)
    {
        // Mandatory switch to binary contracts (tx version 2):
        if (block.nVersion >= 11 && tx.nVersion < 2) {
            // Disallow tx version 1 after the mandatory block to prohibit the
            // use of legacy string contracts:
            return state.DoS(100, error("%s: legacy transaction", __func__));
        }

        // Check that all transactions are finalized
        if (!IsFinalTx(tx, nHeight, block.GetBlockTime()))
            return state.DoS(10, error("%s: contains a non-final transaction", __func__));
    }

    // Check that the block chain matches the known block chain up to a checkpoint
    if (!Checkpoints::CheckHardened(nHeight, hash))
        return state.DoS(100, error("%s: rejected by hardened checkpoint lock-in at %d", __func__, nHeight));

    uint256 hashProof;

    if (block.nVersion >= 8)
    {
        //must be proof of stake
        //no grandfather exceptions
        //if (IsProofOfStake())
        CTxDB txdb("r");
        if(!GRC::CheckProofOfStakeV8(txdb, pindexPrev, block, generated_by_me, state, hashProof))
        {
            return error("%s: invalid proof-of-stake for block %s, prev %s",
                         __func__,
                         hash.ToString(),
                         pindexPrev->GetBlockHash().ToString());
        }

        // A block from a peer is refused for a stake proof that another block used, unless blocks that build on it
        // are already waiting as orphans, in which case the node asked for it. An imported block has no peer to ask
        // and the import keeps no orphans, so the check would refuse the block for good, and every block after it in
        // the file would be left without a parent. A node's own block data files hold such pairs: a block that lost
        // to a block with the same proof stays in the file ahead of it. The import takes both, and chain trust
        // decides between them as it did when they arrived.
        if (!imported
            && g_seen_stakes.ContainsProof(hashProof)
            && !g_orphan_blocks.HasChildrenOf(hash))
        {
            return error(
                "%s: ignored duplicate proof-of-stake (%s) for block %s",
                __func__,
                hashProof.ToString(),
                hash.ToString());
        }

        // BIP68: Check sequence locks for v14+ blocks (skip coinbase and coinstake). This follows the checks of
        // the block's own stake and comes before the stake proof is remembered. Block version 14 is at least
        // version 8, so every block the rule applies to passes through this branch.
        if (IsV14Enabled(nHeight)) {
            for (auto const& tx : block.vtx) {
                if (tx.IsCoinBase() || tx.IsCoinStake()) continue;

                if (!CheckSequenceLocks(tx, 0, pindexPrev)) {
                    return state.DoS(10, error("%s: contains a transaction with unsatisfied sequence locks", __func__));
                }
            }
        }

        g_seen_stakes.Remember(hashProof);
    }
    else if (block.nVersion == 7 && (nHeight >= 999000 || nHeight > nGrandfather))
    {
        // Calculate a proof hash for these version 7 blocks for the block index
        // so we can carry the stake modifier into version 8+:
        //
        // mainnet: block 999000 to version 8 (1010000)
        // testnet: nGrandfather (196551) to version 8 (311999)
        //
        CTxDB txdb("r");
        if (!GRC::CalculateLegacyV3HashProof(txdb, block, block.nNonce, state, hashProof)) {
            return error("%s: Failed to carry v7 proof hash.", __func__);
        }
    }

    // PoW is checked in CheckBlock[]
    if (block.IsProofOfWork())
    {
        hashProof = block.GetHash(true);
    }

    //Grandfather
    if (nHeight > nGrandfather)
    {
        // Enforce rule that the coinbase starts with serialized block height
        CScript expect = CScript() << nHeight;
        if (block.vtx[0].vin[0].scriptSig.size() < expect.size() ||
                !std::equal(expect.begin(), expect.end(), block.vtx[0].vin[0].scriptSig.begin()))
            return state.DoS(100, error("%s: block height mismatch in coinbase", __func__));
    }

    // Write block to history file
    if (!CheckDiskSpace(::GetSerializeSize(block, SER_DISK, CLIENT_VERSION)))
        return error("%s: out of disk space", __func__);
    unsigned int nFile = std::numeric_limits<unsigned int>::max();
    unsigned int nBlockPos = 0;
    // A block that cannot be written is a local fault, not a fault of the block, so it is marked as an error rather
    // than as invalid. A block import stops on it, rather than going on without the block.
    if (!WriteBlockToDisk(block, nFile, nBlockPos, Params().MessageStart())) {
        state.Error("block-write-failed");
        return error("%s: WriteToDisk failed", __func__);
    }
    if (!AddToBlockIndex(block, nFile, nBlockPos, hashProof))
        return error("%s: AddToBlockIndex failed", __func__);

    // The new-tip inventory relay that lived here moved to
    // PeerManagerImpl::UpdatedBlockTip, driven by the signal SetBestChain
    // emits under the same cs_main hold (issue #3125 C8) -- including its
    // best-chain gate, which suppressed relay when SetBestChain reorganized
    // back to the previous tip.

    return true;
}

bool GetBlockSigningKey(const CBlock& block, CPubKey& public_key)
{
    std::vector<valtype> vSolutions;
    txnouttype whichType;

    const CTxOut& txout = block.vtx[1].vout[1];

    if (!Solver(txout.scriptPubKey, whichType, vSolutions))
        return false;

    if (whichType != TX_PUBKEY)
        return false;

    public_key = CPubKey(vSolutions[0]);

    return true;
}

bool CheckBlockSignature(const CBlock& block)
{
    if (block.IsProofOfWork())
        return block.vchBlockSig.empty();

    CPubKey public_key;

    if (!GetBlockSigningKey(block, public_key))
        return false;

    if (block.vchBlockSig.empty())
        return false;

    return public_key.Verify(block.GetHash(true), block.vchBlockSig);
}

//!
//! \brief Used in GRC::MRCContractHandler::Validate (essentially AcceptToMemoryPool)
//! \param contract The contract that contains the MRC
//! \param tx The transaction that contains the contract
//! \return true if successfully validated
//!
bool ValidateMRC(const GRC::Contract& contract, const CTransaction& tx, int& DoS) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // The MRC transaction should only have one contract on it, and the contract type should be MRC (which we already
    // know to arrive at this virtual method implementation).
    if (tx.GetContracts().size() != 1) {
        DoS = 25;
        return error("%s: Validation failed: The transaction, hash %s, that contains the MRC has more than one contract.",
                     __func__,
                     tx.GetHash().GetHex());
    }

    // Check that the burn in the contract is equal or greater than the required burn.
    CAmount burn_amount = 0;

    for (const auto& output : tx.vout) {
        if (output.scriptPubKey == (CScript() << OP_RETURN)) {
            burn_amount += output.nValue;
        }
    }

    GRC::MRC mrc = contract.CopyPayloadAs<GRC::MRC>();

    LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: mrc m_client_version = %s, m_fee = %s, m_last_block_hash = %s, "
                                       "m_magnitude = %u, m_magnitude_unit = %f, m_mining_id = %s, m_organization = %s, "
                                       "m_research_subsidy = %s, m_version = %s",
              __func__,
              mrc.m_client_version,
              FormatMoney(mrc.m_fee),
              mrc.m_last_block_hash.GetHex(),
              mrc.m_magnitude,
              mrc.m_magnitude_unit,
              mrc.m_mining_id.ToString(),
              mrc.m_organization,
              FormatMoney(mrc.m_research_subsidy),
              mrc.m_version);

    if (burn_amount < mrc.RequiredBurnAmount()) {
        DoS = 25;
        return error("%s: Burn amount of %s in mrc contract is less than the required %s.",
                     __func__,
                     FormatMoney(mrc.m_fee),
                     FormatMoney(mrc.RequiredBurnAmount())
                     );
    }

    const GRC::CpidOption cpid = mrc.m_mining_id.TryCpid();

    // No Cpid, the MRC must be invalid.
    if (!cpid) {
        DoS = 25;
        return error("%s: Validation failed: MRC has no CPID.");
    }

    // If the mrc last block hash is not pindexBest's block hash return false, because MRC requests can only be valid
    // in the mempool if they refer to the head of the current chain. Note that this can happen even if the MRC is valid
    // if the receiving node is out-of-sync or there is a "crossing in the mail" situation. Therefore we assign a very low
    // DoS of 1 for this, and only if the wallet is in sync. (The DoS parameter is initialized to 0 by the caller.)
    // Note that a flag is set here, and the DoS assignment and return error is delayed until AFTER the payment interval
    // reject code, because the payment_interval_by_tx_time_reject can still be calculated even if the last_block_hash is
    // not matched, and the payment_interval_by_tx_time_reject is a more severe error.
    int64_t mrc_time = 0;
    bool last_block_hash_matched = true;

    if (pindexBest->GetBlockHash() != mrc.m_last_block_hash) {
        last_block_hash_matched = false;
    } else {
        mrc_time = pindexBest->nTime;
    }

    // We are not going to even accept MRC transactions to the memory pool that have a payment interval less than
    // MRCZeroPaymentInterval / 2. This is to prevent a rogue actor from trying to fill slots in a DoS to rightful
    // MRC recipients.
    const int64_t reject_payment_interval = Params().GetConsensus().MRCZeroPaymentInterval / 2;

    const GRC::ResearchAccount& account = GRC::Tally::GetAccount(*cpid);
    const int64_t last_reward_time = account.LastRewardTime();

    const int64_t payment_interval_by_mrc = mrc_time - last_reward_time;
    const int64_t payment_interval_by_tx_time = tx.nTime - last_reward_time;

    // If last_block_hash_matched is false then payment_interval_by_mrc_reject is forced false as it cannot be evaluated.
    bool payment_interval_by_mrc_reject = (last_block_hash_matched && payment_interval_by_mrc < reject_payment_interval);
    bool payment_interval_by_tx_time_reject = (payment_interval_by_tx_time < reject_payment_interval);

    // For mainnet, if either the payment_interval_by_mrc_reject OR the payment_interval_by_tx_time_reject is true,
    // then return false. This is stricter than testnet below. See the commentary below on why.
    if (!OnTestnet() && (payment_interval_by_mrc_reject || payment_interval_by_tx_time_reject)) {
        DoS = 25;

        return error("%s: Validation failed: MRC payment interval by mrc time, %" PRId64 " sec, is less than 1/2 of the MRC "
                     "Zero Payment Interval of %" PRId64 " sec.",
                     __func__,
                     last_block_hash_matched ?
                         std::min(payment_interval_by_mrc, payment_interval_by_tx_time) : payment_interval_by_tx_time,
                     reject_payment_interval);
    }

    // For testnet, both rejection conditions must be true (i.e. the payment interval by both mrc and tx time is less
    // than 1/2 of MRCZeroPaymentInterval) for the transaction to be rejected. This difference from mainnet is to
    // accommodate a post testnet v12 change in this function that originally shifted from tx time to mrc time for MRC
    // payment interval rejection, after some mrc tests were already done post mandatory, which broke syncing from zero.
    // Note this has the effect of rendering the payment interval check on testnet inoperative if the
    // last_block_hash_matched is false due to the AND instead of OR condition.
    //
    // TODO: On the next mandatory align the restriction to mainnet from that point forward.
    if (OnTestnet() && payment_interval_by_mrc_reject && payment_interval_by_tx_time_reject) {
        DoS = 25;

        return error("%s: Validation failed: MRC payment interval on testnet by both mrc time, %" PRId64 " sec, "
                     "and tx time, %" PRId64 " is less than 1/2 of the MRC Zero Payment Interval of %" PRId64 " sec.",
                     __func__,
                     payment_interval_by_mrc,
                     payment_interval_by_tx_time,
                     reject_payment_interval);
    }

    // This is the second part of the m_last_block_hash match validation. If the payment interval section above passed,
    // but the last_block_hash did not match, then return false. Assign a DoS of 1 for this if in sync.
    if (!last_block_hash_matched) {
        if (!OutOfSyncByAge()) {
            DoS = 1;
        }

        return error("%s: Validation failed: MRC m_last_block_hash %s cannot be found in the chain.",
                     __func__,
                     mrc.m_last_block_hash.GetHex());
    }

    // Note that the below overload of ValidateMRC repeats the check for a valid Cpid. It is low overhead and worth not
    // repeating a bunch of what would be common code to eliminate.
    if (!ValidateMRC(pindexBest, mrc)) {
        DoS = 25;
        return false;
    }

    // If we get here, return true.
    return true;
}


//!
//! \brief Used in ConnectBlock and CreateRestOfTheBlock for the binding to the claim
//! \param mrc_last_pindex The pindex of the head of the chain when the mrc was created
//! \param mrc The MRC contract
//! \return true if successfully validated
//!
bool ValidateMRC(const CBlockIndex* mrc_last_pindex, const GRC::MRC &mrc) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    int64_t research_owed = 0;
    const int64_t& mrc_time = mrc_last_pindex->nTime;

    const GRC::CpidOption cpid = mrc.m_mining_id.TryCpid();

    // No Cpid, the MRC must be invalid.
    if (!cpid) return error("%s: Validation failed: MRC has no CPID.");

    // A block pays MRCs of one version, which fixes what the MRC's signature covers: version 2 from block version 15
    // and version 1 below it. Every caller checks the MRC for the block after mrc_last_pindex.
    if (mrc.m_version != GRC::MRC::VersionForBlock(mrc_last_pindex->nHeight + 1)) {
        return error("%s: Validation failed: MRC version %u for CPID %s is not the version for a block at height %i.",
                     __func__,
                     mrc.m_version,
                     cpid->ToString(),
                     mrc_last_pindex->nHeight + 1);
    }

    // Check to ensure the beacon was active at the mrc_last_pindex time of the MRC and the MRC signature. This also
    // via the signature checks whether the supplied last block pindex hash matches that recorded in the MRC contract.
    // Note that the TryActive for the beacon at the mrc_time specified using the mrc_last_index is actually slightly
    // MORE lenient than the above in the normal case where the tx time is after mrc_last_index time, but the validation
    // of the signature using mrc_last_pindex here, which is effectively pindexBest, is far stricter and is used in the
    // miner and the block validations.
    // If this fails, no point in going further.
    if (const GRC::BeaconOption beacon = GRC::GetBeaconRegistry().TryActive(*cpid, mrc_time)) {
        if (!mrc.VerifySignature(
            beacon->m_public_key,
            mrc_last_pindex->GetBlockHash())) {
            return error("%s: Validation failed: MRC signature validation failed for MRC for CPID %s.",
                         __func__,
                         cpid->ToString()
                         );
        }
    } else {
        return error("%s: Validation failed: The beacon for the cpid %s referred to in the MRC is not active.",
                     __func__,
                     cpid->ToString()
                     );
    }

    // The GetAccrual remains valid here because of the mrc_last_pindex limitation imposed in the block binding (and
    // ConnectBlock checking where mrc_last_pindex must be the same as the block previous to the just staked block, i.e.
    // one block lower than the head).
    research_owed = GRC::Tally::GetAccrual(*cpid, mrc_time, mrc_last_pindex);

    // Every caller checks the MRC for the block after mrc_last_pindex. Block validation passes the block's parent, the
    // miner the block it builds on, and the mempool the tip. From block version 15, which that block has when v15 is
    // enabled at its height, the MRC's research reward is checked against the CPID's accrual.
    if (!IsV15Enabled(mrc_last_pindex->nHeight + 1) && mrc_last_pindex->nHeight >= GetOrigNewbieSnapshotFixHeight()) {
        // The below is required to deal with a conditional application in historical rewards for
        // research newbies after the original newbie fix height that already made it into the chain.
        // Please see the extensive commentary in the below function.
        CAmount newbie_correction = GRC::Tally::GetNewbieSuperblockAccrualCorrection(*cpid,
                                                                                     GRC::Quorum::CurrentSuperblock());
        research_owed += newbie_correction;
    }

    // If claimed research subsidy is greater than computed research_owed, MRC must be invalid.
    if (mrc.m_research_subsidy > research_owed) {
        return error("%s: Validation failed: The research reward, %s, specified in the MRC for CPID %s exceeds the "
                     "calculated research owed of %s",
                     __func__,
                     FormatMoney(mrc.m_research_subsidy),
                     cpid->ToString(),
                     FormatMoney(research_owed)
                     );
    }

    // Now that we have confirmed the research rewards match, recompute fees using the MRC ComputeMRCFees() method. This
    // needs to match the fees recorded by the sending node in mrc.m_fee.
    if (mrc.m_fee < mrc.ComputeMRCFee()) {
        return error("%s: Validation failed: The MRC fee, %s, specified in the MRC for CPID %s, does not satisfy the "
                     "computed MRC fee %s.",
                     __func__,
                     FormatMoney(mrc.m_fee),
                     cpid->ToString(),
                     FormatMoney(mrc.ComputeMRCFee())
                     );
    }

    if (mrc.m_fee > mrc.m_research_subsidy) {
        return error("%s: Validation failed: MRC fee higher than research subsidy for cpid %s. (%s > %s)",
                     __func__, cpid->ToString(), FormatMoney(mrc.m_fee), FormatMoney(mrc.m_research_subsidy));
    }

    // If we get here, everything succeeded so the MRC is valid.

    return true;
}

// Moved here from main.cpp (issue #3125, workstream C3): a chain/mempool
// lookup with no wallet dependency.
// Return transaction in tx, and if it was found inside a block, its hash is placed in hashBlock
bool GetTransaction(const uint256 &hash, CTransaction &tx, uint256 &hashBlock)
{
    {
        LOCK(cs_main);
        {
            if (mempool.lookup(hash, tx))
            {
                return true;
            }
        }
        CTxDB txdb("r");
        CTxIndex txindex;
        if (ReadTxFromDisk(tx, txdb, COutPoint(hash, 0), txindex))
        {
            CBlock block;
            if (ReadBlockFromDisk(block, txindex.pos.nFile, txindex.pos.nBlockPos, Params().GetConsensus(), false))
                hashBlock = block.GetHash(true);
            return true;
        }
    }
    return false;
}

// Mempool acceptance moved here from main.cpp (issue #3125, workstream C2);
// the natural next phase of the mempool modernization tracked in #3029.
bool AcceptToMemoryPool(CTxMemPool& pool, CTransaction &tx, CValidationState& state, bool* pfMissingInputs, int64_t entry_time, bool test_only, CAmount* fee_out, size_t* vsize_out) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (pfMissingInputs)
        *pfMissingInputs = false;

    // Mandatory switch to binary contracts (tx version 2):
    if (tx.nVersion < 2) {
        return state.DoS(100, error("AcceptToMemoryPool : legacy transaction"), "bad-txns-version");
    }

    if (!CheckTransaction(tx, state))
        return error("AcceptToMemoryPool : CheckTransaction failed");

    // The form is judged by the next block's version. While that is below 16 the one refusal is of a transaction
    // written with a signature section. That refusal depends on this node's height and carries no misbehaviour
    // score. In a block it keeps its score: there the block's own version decides.
    const bool v16_form = IsV16Enabled(nBestHeight + 1);
    CValidationState form_state;

    if (!CheckTransactionForm(tx, form_state, v16_form)) {
        // The form check has written its own line for this refusal: no second one here.
        if (!v16_form) {
            return state.Invalid(false, form_state.GetRejectReason());
        }

        return state.DoS(form_state.GetDoS(), error("AcceptToMemoryPool : CheckTransactionForm failed"),
                         form_state.GetRejectReason());
    }

    // Coinbase is only valid in a block, not as a loose transaction
    if (tx.IsCoinBase())
        return state.DoS(100, error("AcceptToMemoryPool : coinbase as individual tx"), "coinbase");

    // ppcoin: coinstake is also only valid in a block, not as a loose transaction
    if (tx.IsCoinStake())
        return state.DoS(100, error("AcceptToMemoryPool : coinstake as individual tx"), "coinstake");

    // Rather not work on nonstandard transactions
    if (!IsStandardTx(tx))
        return state.Invalid(error("AcceptToMemoryPool : nonstandard transaction type"), "tx-nonstandard");

    // Refuse a version 1 contract before contract validation.
    for (const auto& contract : tx.GetContracts()) {
        if (contract.m_version <= 1) {
            return state.DoS(100, error("%s: legacy contract", __func__));
        }
    }

    // A beacon payload is of the version that the block it would be mined in carries: version 4 from block version
    // 15, a lower version below it. BeaconRegistry::BlockValidate requires this of a block. The refusal depends on
    // this node's height and carries no misbehaviour score.
    for (const auto& contract : tx.GetContracts()) {
        if (!GRC::BeaconRegistry::PayloadVersionFitsHeight(contract, nBestHeight + 1)) {
            return state.Invalid(error("%s: beacon payload of a version the next block does not carry", __func__),
                                 "bad-beacon-version");
        }
    }

    // A sidestake entry names an address of a post-quantum form from block version 16, by the rules of the block
    // it would be mined in. SideStakeRegistry::BlockValidate requires this of a block. The refusal depends on this
    // node's height and carries no misbehaviour score.
    for (const auto& contract : tx.GetContracts()) {
        if (!GRC::SideStakeRegistry::DestinationFitsHeight(contract, nBestHeight + 1)) {
            return state.Invalid(error("%s: sidestake entry names an address of a post-quantum form before block "
                                       "version 16", __func__),
                                 "bad-sidestake-destination");
        }
    }

    // A claim belongs in a coinbase, so it can never belong in a loose one.
    //
    // Contract dispatch will not catch this: CLAIM has no handler and falls to
    // the permissive one, which accepts anything. Without this the transaction
    // sits in the mempool, gets selected into a block, and CheckBlock() then
    // refuses the block -- costing the staker the block rather than the sender
    // the transaction.
    //
    // Gated to activate with the block rule it mirrors, so a node stops
    // RELAYING these and stops ACCEPTING blocks containing them at the same
    // height. Judged at the height the transaction would be mined at, which is
    // the next one, for the same reason the script flags are.
    //
    // The three refusals here depend on this node's height, and carry no
    // misbehaviour score.
    if (IsV15Enabled(nBestHeight + 1)) {
        for (const auto& contract : tx.GetContracts()) {
            if (contract.m_type == GRC::ContractType::CLAIM) {
                return state.Invalid(error("%s: claim contract in a non-coinbase transaction", __func__),
                                     "claim-outside-coinbase");
            }

            // PollRegistry::BlockValidate requires this from the same height.
            if (contract.m_type == GRC::ContractType::POLL && contract.m_version >= 2
                && !contract.SharePayloadAs<GRC::PollPayload>()->m_claim.EntriesDistinct()) {
                return state.Invalid(error("%s: poll claim keys or outputs are not distinct", __func__),
                                     "bad-poll-claim");
            }

            // BeaconRegistry::BlockValidate requires this from the same height.
            if (contract.m_type == GRC::ContractType::BEACON
                && !GRC::GetBeaconRegistry().RemoveCarriesCurrentKey(contract)) {
                return state.Invalid(error("%s: beacon removal without the current beacon's key", __func__),
                                     "bad-beacon-remove");
            }
        }
    }

    // Refuse a second MRC for a CPID that already has one in the mempool. This
    // is an O(log n) lookup against the m_mrc_by_cpid index (it replaced a full
    // mempool scan + bloom filter). It comes before the contracts are
    // validated. The refusal depends on what this node's pool holds, and
    // carries no misbehaviour score. The transaction the pool already holds is
    // not a second one; it is dealt with below as any transaction offered again.
    for (const auto& contract : tx.GetContracts()) {
        if (contract.m_type == GRC::ContractType::MRC) {
            const GRC::CpidOption cpid = contract.SharePayloadAs<GRC::MRC>()->m_mining_id.TryCpid();

            uint256 existing;
            if (cpid && pool.HasMRCForCpid(*cpid, &existing) && existing != tx.GetHash()) {
                return state.Invalid(error("%s: MRC contract in tx %s has the same CPID as an existing transaction "
                                           "in the memory pool, %s.",
                                           __func__,
                                           tx.GetHash().ToString(),
                                           existing.ToString()),
                                     "mrc-duplicate-cpid");
            }
        }
    }

    // Perform contextual validation for any contracts:

    int DoS = 0;
    if (!tx.GetContracts().empty() && !GRC::ValidateContracts(tx, DoS)) {
        return state.DoS(DoS, error("%s: invalid contract in tx %s, assigning DoS misbehavior of %i",
                                 __func__,
                                 tx.GetHash().ToString(),
                                 DoS),
                         "invalid-contract");
    }

    // From v15 an advertisement may not take a key that another CPID holds; BeaconRegistry::BlockValidate requires
    // this from the same height. It comes after the contracts are validated, so the advertisement's signature is
    // verified before the registry's beacons are walked, and it carries no misbehaviour score: it depends on what
    // this node's registry holds.
    if (IsV15Enabled(nBestHeight + 1)) {
        for (const auto& contract : tx.GetContracts()) {
            // Judged at the time of the tip, as BeaconRegistry::Validate judges a beacon contract from this height.
            if (!GRC::GetBeaconRegistry().AdvertisedKeyIsFree(contract, pindexBest->nTime)) {
                return state.Invalid(error("%s: beacon advertisement of a key that another CPID holds", __func__),
                                     "bad-beacon-key");
            }
        }
    }

    // is it already in the memory pool?
    uint256 hash = tx.GetHash();
    if (pool.exists(hash))
        return false;

    // A second MRC for a CPID that already has one in the mempool was refused
    // above, before the contracts were validated.
    bool tx_contains_valid_mrc = false;

    for (const auto& contract : tx.GetContracts()) {
        if (contract.m_type == GRC::ContractType::MRC) {
            tx_contains_valid_mrc = true;
        }
    }

    // One poll per title key in the pool. A second is refused without a penalty: two users can choose one title
    // within seconds, and a peer that relays the other poll is not at fault. From v15 a poll whose title the registry
    // holds is refused too, without a penalty: the next block would mine it, spend its burn and register nothing,
    // and a peer that has not yet connected the block that took the title holds and relays it. Below v15 such
    // a poll registers by its txid, and the pool admits it. A legacy contract never reaches here; it is
    // refused above.
    for (const auto& contract : tx.GetContracts()) {
        if (contract.m_type == GRC::ContractType::POLL && contract.m_version >= 2
            && contract.m_action == GRC::ContractAction::ADD) {
            const std::string title_key =
                GRC::PollTitleKey(contract.SharePayloadAs<GRC::PollPayload>()->m_poll.m_title);

            uint256 existing;
            if (pool.HasPollForTitle(title_key, &existing)) {
                return state.DoS(0, error("%s: poll in tx %s has the title of poll %s in the memory pool",
                                          __func__,
                                          tx.GetHash().ToString(),
                                          existing.ToString()),
                                 "poll-duplicate-title");
            }

            if (GRC::GetPollRegistry().TitleTakenAt(contract, nBestHeight + 1)) {
                return state.DoS(0, error("%s: poll in tx %s has a title the poll registry holds",
                                          __func__,
                                          tx.GetHash().ToString()),
                                 "poll-title-taken");
            }
        }
    }

    // Check for conflicts with in-memory transactions.
    //
    // Replacement is disabled, so an outpoint already spent by a pooled
    // transaction is simply a conflict and there is nothing to weigh.
    //
    // Name the rejection. A bare false leaves the state valid, so every
    // caller that reports a reason had nothing to print: the reorg re-offer
    // loops in DisconnectBlocksBatch logged a bare line on their most common
    // outcome, and testmempoolaccept fell back to "rejected". The score stays
    // at zero, as it was with no state at all -- a conflict is not
    // misbehaviour, and net_processing only punishes when the DoS level is
    // above zero -- so peer handling is unchanged.
    {
        LOCK(pool.cs); // protect pool.mapNextTx
        for (unsigned int i = 0; i < tx.vin.size(); i++)
        {
            COutPoint outpoint = tx.vin[i].prevout;
            if (pool.mapNextTx.count(outpoint))
            {
                return state.Invalid(false, "txn-mempool-conflict");
            }
        }
    }

    // Computed inside the CTxDB scope below and reused when building the
    // mempool entry after acceptance.
    CAmount nFees = 0;
    unsigned int nSize = 0;

    {
        CTxDB txdb("r");

        // do we already have it?
        if (txdb.ContainsTx(hash))
            return false;

        MapPrevTx mapInputs;
        std::map<uint256, CTxIndex> mapUnused;
        bool fInvalid = false;
        if (!FetchInputs(tx, state, txdb, mapUnused, false, false, mapInputs, fInvalid))
        {
            if (fInvalid)
                return error("AcceptToMemoryPool : FetchInputs found invalid tx %s", hash.ToString().substr(0,10).c_str());
            if (pfMissingInputs)
                *pfMissingInputs = true;
            return false;
        }

        // Check for non-standard pay-to-script-hash in inputs. Every network applies the check.
        if (!AreInputsStandard(tx, mapInputs, IsV16Enabled(nBestHeight + 1)))
            return state.Invalid(error("AcceptToMemoryPool : nonstandard transaction input"),
                                 "bad-txns-nonstandard-inputs");

        // Note: if you modify this code to accept non-standard transactions, then
        // you should add code here to check that the transaction does a
        // reasonable number of ECDSA signature verifications.

        nFees = GetValueIn(tx, mapInputs) - tx.GetValueOut();
        nSize = ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);

        // Expose the computed fee/size for callers like testmempoolaccept.
        if (fee_out) *fee_out = nFees;
        if (vsize_out) *vsize_out = nSize;

        // Don't accept it if it can't get into a block
        CAmount txMinFee = GetMinFee(tx, 1000, GMF_RELAY, nSize);
        if (nFees < txMinFee)
            return state.Invalid(error("AcceptToMemoryPool : not enough fees %s, %" PRId64 " < %" PRId64 ", nSize %" PRId64,
                                       hash.ToString().c_str(),
                                       nFees, txMinFee, nSize),
                                 "insufficient-fee");

        // Validate any contracts published in the transaction:
        // The next block is the earliest one this transaction can be in, and the
        // contract rules reached from here withdraw permission at their height
        // (see CheckContracts in validation.h). Asking about the tip would admit
        // a transaction the next block rejects, which then sits in the pool with
        // its inputs locked, unmineable and unrelayable, until a restart.
        if (!tx.GetContracts().empty()
                && !CheckContracts(tx, state, mapInputs, pindexBest->nHeight + 1)) {
            return false;
        }

        // Check against previous transactions
        // This is done last to help prevent CPU exhaustion denial-of-service attacks.
        if (!ConnectInputs(tx, state, txdb, mapInputs, mapUnused, CDiskTxPos(1,1,1), pindexBest, false, false))
        {
            LogPrint(BCLog::LogFlags::MEMPOOL, "WARNING: %s: Unable to Connect Inputs %s.",
                     __func__,
                     hash.ToString().c_str());

            return false;
        }

        // BIP68: Check relative lock-time (sequence locks) when v14 is active, after the inputs, as the miner does.
        if (IsV14Enabled(nBestHeight + 1)) {
            if (!CheckSequenceLocks(tx, 0, pindexBest)) {
                return state.Invalid(error("AcceptToMemoryPool : sequence locks not satisfied for tx %s",
                                           hash.ToString().substr(0, 10).c_str()),
                                     "non-BIP68-final");
            }
        }

        // If we accepted a transaction with a valid mrc contract, then signal MRC changed.
        if (tx_contains_valid_mrc && !test_only) {
            uiInterface.MRCChanged();
        }
    }

    // testmempoolaccept: all checks have passed; report acceptance without
    // mutating the pool or notifying wallets.
    if (test_only) {
        return true;
    }

    // Store transaction in memory
    std::vector<CTransaction> evicted; // what TrimToSize removed to make room, signalled below
    {
        LOCK(pool.cs);
        // entry_time is non-zero only when reloading from unbroadcast.dat: preserve
        // the original pool-entry time so tx age and eviction ordering survive a
        // restart. In practice this only affects the node's non-wallet reloaded txs;
        // a wallet tx is re-pooled with a fresh time during the startup re-accept
        // pass (ReacceptWalletTransactions resolves the reloaded state through a
        // re-accept that reaches this function with entry_time 0), which init runs
        // before LoadUnbroadcast, so its persisted time is not applied.
        CTxMemPoolEntry entry(tx, nFees, entry_time != 0 ? entry_time : GetAdjustedTime(),
                              nBestHeight, nSize);
        pool.addUnchecked(hash, entry);

        // Enforce the -maxmempool cap. Protect the transaction we just accepted so
        // it is not immediately self-evicted: given Gridcoin's flat feerate and the
        // newest-first tie-break it would otherwise always be the first victim,
        // failing the node's own sends. Room is made by evicting other, lower-
        // priority entries instead. If the pool is still over the cap afterwards,
        // this transaction alone exceeds it -- only possible with an unreasonably
        // small -maxmempool, which the init-time floor already rejects; treat that
        // as a "mempool full" rejection.
        pool.TrimToSize(pool.GetMaxSize(), &evicted, /*protect=*/&hash);
        if (!pool.exists(hash)) {
            return state.Invalid(error("AcceptToMemoryPool : transaction %s rejected, mempool full",
                                       hash.ToString()),
                                 "mempool-full");
        }
    }

    // Notify the validation-signal layer that the transaction was added to
    // mempool, so subscribers (e.g. the wallet) can show it immediately with
    // 0 confirmations. Emitted synchronously under cs_main (held on entry),
    // preserving the cs_main -> signals -> cs_wallet order.
    GetMainSignals().TransactionAddedToMempool(MakeTransactionRef(tx));

    // Then the transactions TrimToSize evicted to make room for it. Emitted from
    // here, like the add above, rather than from CTxMemPool::remove(): the pool
    // lock is released, so the wallet slot can take cs_wallet in the usual
    // cs_main -> signals -> cs_wallet order, and remove()'s other callers (block
    // connection, conflicts) keep their own, narrower notifications.
    for (const CTransaction& victim : evicted) {
        GetMainSignals().TransactionRemovedFromMempool(MakeTransactionRef(victim),
                                                       MemPoolRemovalReason::SIZELIMIT);
    }

    LogPrint(BCLog::LogFlags::MEMPOOL, "AcceptToMemoryPool : accepted %s (poolsz %" PRIszu ")", hash.ToString(), pool.mapTx.size());

    return true;
}

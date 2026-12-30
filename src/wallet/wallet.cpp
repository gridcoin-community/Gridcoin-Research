// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chainparams.h"
#include "txmempool.h"
#include <key_io.h>
#include "txdb.h"
#include "wallet/wallet.h"
#include "scheduler.h"
#include "miner.h" // For GetDevbuildCripple() (staking cripple gate).
#include "wallet/walletdb.h"
#include "crypter.h"
#include "node/ui_interface.h"
#include "wallet/coincontrol.h"
#include <boost/thread.hpp>
#include "random.h"
#include "rpc/server.h"
#include "rpc/client.h"
#include "rpc/protocol.h"
#include <script.h>
#include <sigscheme_node.h>
#include "net_processing.h"
#include "util.h"
#include <util/string.h>
#include "gridcoin/contract/message.h"
#include "gridcoin/mnemonics.h"
#include "gridcoin/mrc.h"
#include "gridcoin/researcher.h"
#include "gridcoin/staking/kernel.h"
#include "gridcoin/support/block_finder.h"
#include "policy/fees.h"
#include "node/blockstorage.h"
#include "node/shutdown.h"
#include "wallet/autounlock_store.h"
#include "wallet/capability.h"
#include "wallet/staking_signer.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

using namespace std;

extern bool fQtActive;
extern MilliTimer g_timer;

bool fConfChange;
unsigned int nDerivationMethodIndex;
extern std::atomic<int64_t> g_nTimeBestReceived;

// Moved from main.cpp (issue #3125 C9); declared in wallet.h.
// This is changed to MIN_TX_FEE * 10 for block version 11 (CTransaction::CURRENT_VERSION 2).
// Note that this is an early init value and will result in overpayment of the fee per kbyte
// if this code is run on a wallet prior to the v11 mandatory switchover unless a manual value
// of -paytxfee is specified as an argument.
int64_t nTransactionFee = MIN_TX_FEE * 10;
int64_t nReserveBalance = 0;
int64_t nMinimumInputValue = 0;

const uint32_t BIP32_HARDENED_KEY_LIMIT = 0x80000000;

namespace {
struct CompareValueOnly
{
    bool operator()(const pair<int64_t, pair<const CWalletTx*, unsigned int> >& t1,
                    const pair<int64_t, pair<const CWalletTx*, unsigned int> >& t2) const
    {
        return t1.first < t2.first;
    }
};

//! Returns false if the confirmed state references a block we don't know
//! about, or has a negative position. Routes the block-lookup through the
//! GetConfirmedHeight() helper so the validation logic shares a single
//! definition of "is this block known" with consumers that want a height.
bool ValidateTxStateConfirmed(const TxStateConfirmed& state, const uint256& txid) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // -1 here means "block hash not in mapBlockIndex", i.e. we don't know
    // about the block this state claims confirmation in. That's the
    // "unknown block" failure mode this function exists to catch.
    if (GetConfirmedHeight(state) < 0) {
        LogPrintf("ValidateTxStateConfirmed: Block %s not found in index for tx %s",
                  state.m_confirmed_block_hash.ToString().substr(0,10),
                  txid.ToString().substr(0,10));
        return false;
    }

    if (state.m_position_in_block < 0) {
        LogPrintf("ValidateTxStateConfirmed: Negative position %d for tx %s in block %s",
                  state.m_position_in_block,
                  txid.ToString().substr(0,10),
                  state.m_confirmed_block_hash.ToString().substr(0,10));
        return false;
    }

    // NOTE: We don't validate position < block.vtx.size() here because we don't
    // want to read the block from disk unless absolutely necessary. This validation
    // is only done when needed during state setup in AddToWallet().

    return true;
}

//! Logs suspicious-but-valid state transitions for debugging.
void LogStateTransition(const TxState& from_state, const TxState& to_state)
{
    if (std::holds_alternative<TxStateConfirmed>(from_state) &&
        std::holds_alternative<TxStateConfirmed>(to_state)) {
        const auto& from_conf = std::get<TxStateConfirmed>(from_state);
        const auto& to_conf = std::get<TxStateConfirmed>(to_state);
        if (from_conf.m_confirmed_block_hash != to_conf.m_confirmed_block_hash) {
            LogPrint(BCLog::LogFlags::VERBOSE,
                     "LogStateTransition: Confirmed block changed (likely reorg)");
        }
    }
    if (std::holds_alternative<TxStateInactive>(from_state) &&
        std::holds_alternative<TxStateConfirmed>(to_state)) {
        LogPrint(BCLog::LogFlags::VERBOSE,
                 "LogStateTransition: Inactive -> Confirmed (unusual but possible)");
    }
}

//! Find transaction position within a block's vtx array. Returns -1 if not found.
int FindTxInBlock(const CBlock& block, const uint256& txHash)
{
    for (size_t i = 0; i < block.vtx.size(); i++) {
        if (block.vtx[i].GetHash() == txHash) return static_cast<int>(i);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// ReacceptWalletTransactions helpers
// ---------------------------------------------------------------------------

//! Try to confirm a wallet tx from its CTxIndex (txindex → block → confirmed state).
//! Returns true if the tx was successfully confirmed.
bool TryConfirmFromTxIndex(CWalletTx& wtx, const CTxIndex& txindex) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CBlock block;
    if (!ReadBlockFromDisk(block, txindex.pos.nFile, txindex.pos.nBlockPos,
                           Params().GetConsensus(), false))
        return false;

    uint256 hashBlock = block.GetHash();
    auto it = mapBlockIndex.find(hashBlock);
    if (it == mapBlockIndex.end() || !it->second->IsInMainChain())
        return false;

    int vtx_index = FindTxInBlock(block, wtx.GetHash());
    if (vtx_index < 0) {
        LogPrintf("WARNING: TryConfirmFromTxIndex: tx %s not found in block vtx despite valid txindex",
                  wtx.GetHash().ToString());
        return false;
    }

    wtx.SetTxState(TxStateConfirmed(hashBlock, vtx_index));
    return true;
}

//! True when one of wtx's inputs is recorded in the tx index as already spent.
//! The caller has established that wtx itself is not in the index, so the
//! spender is a different, chain-confirmed transaction: wtx is genuinely
//! conflicted, not merely absent from the mempool.
bool HasChainSpentInput(const CWalletTx& wtx, CTxDB& txdb)
{
    for (const CTxIn& txin : wtx.vin) {
        CTxIndex prev;
        if (!txdb.ReadTxIndex(txin.prevout.hash, prev)) continue;
        if (txin.prevout.n < prev.vSpent.size() && !prev.vSpent[txin.prevout.n].IsNull()) {
            return true;
        }
    }
    return false;
}

//! Resolve an unrecognized tx to a proper state.
//!
//! Priority: hashBlock, then CTxDB, then the mempool, then the last-resort
//! branch for a transaction found in none of them. That last branch does NOT
//! always end at inactive: it re-pools the transaction and resolves it to
//! in-mempool unless the transaction is generated, is indexed in a block this
//! node could not place on the active chain, or has an input already spent by a
//! confirmed transaction. "Not found anywhere" is the ordinary state of a
//! healthy restarted unconfirmed send, and in-mempool is what keeps it
//! relayable.
//!
//! Returns {updated, repeat}.
std::pair<bool, bool> ResolveUnrecognizedTx(CWalletTx& wtx, const CTxIndex& txindex,
                                             bool fTxIndexFound, CTxDB& txdb) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    bool fUpdated = false;
    bool fRepeat = false;
    bool fResolved = false;

    // FIRST: trust deserialized block hash if present in unrecognized state
    const auto* unrec = wtx.state<TxStateUnrecognized>();
    const uint256 legacy_hash = unrec ? unrec->m_block_hash : uint256{};

    if (!legacy_hash.IsNull()) {
        auto it = mapBlockIndex.find(legacy_hash);
        if (it != mapBlockIndex.end() && it->second->IsInMainChain()) {
            CBlock block;
            if (ReadBlockFromDisk(block, it->second, Params().GetConsensus())) {
                int vtx_index = FindTxInBlock(block, wtx.GetHash());
                if (vtx_index >= 0) {
                    LogPrint(BCLog::LogFlags::VERBOSE,
                            "ReacceptWalletTransactions: migrating unrecognized tx %s to confirmed "
                            "(using deserialized hashBlock, vtx index %d, height=%d)",
                            wtx.GetHash().ToString(), vtx_index, it->second->nHeight);
                    wtx.SetTxState(TxStateConfirmed(legacy_hash, vtx_index));
                } else {
                    LogPrintf("WARNING: ReacceptWalletTransactions: tx %s not found in block vtx "
                             "despite valid hashBlock %s, marking inactive",
                             wtx.GetHash().ToString(), legacy_hash.ToString().substr(0,10));
                    wtx.SetTxState(TxStateInactive{false});
                }
            } else {
                LogPrintf("WARNING: ReacceptWalletTransactions: Failed to read block %s for tx %s, "
                         "marking inactive",
                         legacy_hash.ToString().substr(0,10), wtx.GetHash().ToString());
                wtx.SetTxState(TxStateInactive{false});
            }
        } else {
            if (it == mapBlockIndex.end()) {
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "ReacceptWalletTransactions: tx %s hashBlock %s not in mapBlockIndex, marking inactive",
                        wtx.GetHash().ToString(), legacy_hash.ToString().substr(0,10));
            } else {
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "ReacceptWalletTransactions: tx %s block orphaned, marking inactive",
                        wtx.GetHash().ToString());
            }
            wtx.SetTxState(TxStateInactive{false});
        }
        fUpdated = true;
        fResolved = true;
    }

    // SECOND: try CTxDB if hashBlock was empty
    if (!fResolved && fTxIndexFound) {
        if (TryConfirmFromTxIndex(wtx, txindex)) {
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "ReacceptWalletTransactions: migrating unrecognized tx %s to confirmed (from CTxDB, vtx index %d)",
                    wtx.GetHash().ToString(), wtx.nIndex);
            fUpdated = true;
            fRepeat = true;
            fResolved = true;
        }
    }

    // THIRD: check mempool
    if (!fResolved && mempool.exists(wtx.GetHash())) {
        LogPrint(BCLog::LogFlags::VERBOSE,
                "ReacceptWalletTransactions: migrating unrecognized tx %s to mempool",
                wtx.GetHash().ToString());
        wtx.SetTxState(TxStateInMempool{});
        fUpdated = true;
        fResolved = true;
    }

    // FOURTH: not in a block and not in the pool.
    //
    // Every restarted own unconfirmed transaction lands here. The in-mempool tag
    // does not survive the wallet.dat round trip -- it serializes as the null
    // block-hash sentinel and reloads as unrecognized -- and nothing has put the
    // transaction back in the pool this early. So "not found anywhere" is the
    // ordinary state of a healthy unconfirmed send at startup, not a conflict,
    // and resolving it to inactive ends its rebroadcast for good:
    // RelayWalletTransaction() refuses inactive transactions.
    if (!fResolved) {
        // A coinbase or coinstake is only valid inside a block. AcceptToMemoryPool
        // rejects one outright and RelayWalletTransaction skips it, so there is
        // nothing to re-pool and nothing to rebroadcast: inactive is the honest
        // answer for a generated transaction that resolved to nothing.
        if (wtx.IsCoinBase() || wtx.IsCoinStake()) {
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "ReacceptWalletTransactions: migrating unrecognized generated tx %s to inactive "
                    "(not found anywhere)",
                    wtx.GetHash().ToString());
            wtx.SetTxState(TxStateInactive{false});
        } else {
            // Re-pool first, then read the answer off the pool rather than assume
            // it. AcceptWalletTransaction discards the CValidationState it
            // validates through, so its bool is all it reports; mempool.exists()
            // is the same answer without depending on that.
            wtx.AcceptWalletTransaction(txdb);

            const bool pooled = mempool.exists(wtx.GetHash());

            // fTxIndexFound here means the index says the transaction IS in a
            // block, but the branches above could not place it on the active
            // chain: the block would not read, is absent from mapBlockIndex, is
            // off the main chain, or does not list the transaction. That is also
            // the one case where HasChainSpentInput cannot be asked, since an
            // indexed transaction is its own inputs' recorded spender.
            if (!pooled && (fTxIndexFound || HasChainSpentInput(wtx, txdb))) {
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "ReacceptWalletTransactions: migrating unrecognized tx %s to inactive (%s)",
                        wtx.GetHash().ToString(),
                        fTxIndexFound ? "indexed in a block this node could not place on the active chain"
                                      : "an input is spent by a confirmed transaction");
                wtx.SetTxState(TxStateInactive{false});
            } else {
                // Either the pool took it back, or it is simply in neither the pool
                // nor the chain -- depth -1, which is what ResendWalletTransactions()
                // exists to rebroadcast. In this wallet the in-mempool tag means
                // "unconfirmed and relayable" rather than "presently pooled":
                // TransactionRemovedFromMempool deliberately keeps it through an
                // EXPIRY or SIZELIMIT eviction, and depth is derived live from
                // mempool.exists() either way. Same rule the import/rescan half
                // applies in ValidateMempoolTx().
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "ReacceptWalletTransactions: migrating unrecognized tx %s to mempool (%s)",
                        wtx.GetHash().ToString(),
                        pooled ? "re-accepted" : "left unconfirmed for rebroadcast");
                wtx.SetTxState(TxStateInMempool{});
            }
        }
        fUpdated = true;
    }

    return {fUpdated, fRepeat};
}

//! Validate a confirmed tx: check that its block is still on the active chain.
//! If the block was orphaned out (either while the wallet was running or
//! while it was offline), transition the tx to TxStateInactive so consumers
//! that rely on the variant tag (e.g. AbandonTransaction, RPC state labels)
//! see honest state. Block height is NOT carried in m_state; consumers that
//! need it call GetConfirmedHeight() on demand.
//! Returns {updated, repeat}.
std::pair<bool, bool> ValidateConfirmedTx(CWalletTx& wtx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto* conf = wtx.state<TxStateConfirmed>();
    if (!conf) return {false, false};

    auto it = mapBlockIndex.find(conf->m_confirmed_block_hash);
    if (it == mapBlockIndex.end() || !it->second->IsInMainChain()) {
        LogPrint(BCLog::LogFlags::VERBOSE,
                "ReacceptWalletTransactions: tx %s block orphaned, marking inactive",
                wtx.GetHash().ToString());
        wtx.SetTxState(TxStateInactive{false});
        return {true, true};
    }

    return {false, false};
}

//! Validate a mempool tx: verify still in mempool, try to confirm from index if not.
//! Returns {updated, repeat}.
std::pair<bool, bool> ValidateMempoolTx(CWalletTx& wtx, const CTxIndex& txindex, bool fTxIndexFound, CTxDB& txdb) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (mempool.exists(wtx.GetHash()))
        return {false, false}; // Still in mempool, nothing to do

    // No longer in mempool — try to confirm from txindex
    if (fTxIndexFound && TryConfirmFromTxIndex(wtx, txindex)) {
        LogPrint(BCLog::LogFlags::VERBOSE,
                "ReacceptWalletTransactions: tx %s now confirmed, updating state (vtx index %d)",
                wtx.GetHash().ToString(), wtx.nIndex);
        return {true, true};
    }

    if (!fTxIndexFound) {
        // Reached for a transaction still tagged in-mempool that the pool no
        // longer holds: an EXPIRY or SIZELIMIT eviction keeps the tag, and the
        // import/rescan RPCs (importprivkey, importwallet, restoreseedphrase)
        // run this pass afterwards. A restarted wallet's own transactions reach
        // it too, on the same pass: the in-mempool tag does not survive the
        // wallet.dat round trip, so they reload as unrecognized, and the tag
        // ResolveUnrecognizedTx writes is what the dispatch below it reads. That
        // second look repeats this function's index reads and logging for those
        // transactions, and arrives at the same answer, so it is wasteful rather
        // than harmful. Not in the mempool and not in the
        // chain is depth -1, the state ResendWalletTransactions() exists to
        // rebroadcast. Only an input that another confirmed transaction has
        // already spent makes it conflicted; RelayWalletTransaction() refuses
        // inactive transactions, so marking it inactive here would end its
        // rebroadcast for good.
        if (HasChainSpentInput(wtx, txdb)) {
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "ReacceptWalletTransactions: tx %s not in mempool or chain and an input is "
                    "spent by a confirmed transaction, marking inactive",
                    wtx.GetHash().ToString());
            wtx.SetTxState(TxStateInactive{false});
            return {true, false};
        }
        LogPrint(BCLog::LogFlags::VERBOSE,
                "ReacceptWalletTransactions: tx %s not in mempool or chain, left unconfirmed "
                "for rebroadcast",
                wtx.GetHash().ToString());
        return {false, false};
    }

    return {false, false};
}

//! Try to recover an inactive tx by checking if it got confirmed (reorg recovery).
//! Returns {updated, repeat}.
std::pair<bool, bool> RecoverInactiveTx(CWalletTx& wtx, const CTxIndex& txindex, bool fTxIndexFound) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (!fTxIndexFound)
        return {false, false};

    if (TryConfirmFromTxIndex(wtx, txindex)) {
        LogPrint(BCLog::LogFlags::VERBOSE,
                "ReacceptWalletTransactions: inactive tx %s now confirmed, updating state (vtx index %d)",
                wtx.GetHash().ToString(), wtx.nIndex);
        return {true, true};
    }

    return {false, false};
}

} // anonymous namespace

// -----------------------------------------------------------------------------
// Class: CWallet
// -----------------------------------------------------------------------------

const CTxDestination CWallet::MasterAddress(int height)
{
    return CPubKey(Params().MasterKey(height)).GetID();
}

//! The extended key at m/0'/0' of an HD seed. Its hardened children m/0'/0'/<n>' are the keys of
//! the seed: GenerateNewKey() derives new ones from it, and RepairFromSeeds() makes lost ones again.
static CExtKey HDExternalChain(const CKey& seed)
{
    CExtKey master;
    CExtKey account;
    CExtKey chain;

    master.SetSeed(seed);
    // Hardened derivation: child numbers from BIP32_HARDENED_KEY_LIMIT up.
    master.Derive(account, BIP32_HARDENED_KEY_LIMIT);
    account.Derive(chain, BIP32_HARDENED_KEY_LIMIT);

    return chain;
}

CPubKey CWallet::GenerateNewKey() EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    // Every caller asks CanCreateKeys() first and fails cleanly when it is
    // false, which is the case while the wallet is locked or unlocked for
    // staking only. The throws below are for a wallet that may create keys and
    // still cannot, such as one whose HD seed is missing.
    bool fCompressed = CanSupportFeature(wallet::FEATURE_COMPRPUBKEY); // default to compressed public keys if we want 0.6.0 wallets

    // Before a key is made, the keys that the HD seeds cover are made again, once a session, as a
    // full unlock does. A staking-only unlock does not, and the first key made under an elevation of
    // it is the first chance. A wallet that does not hold its seed makes it again from the seed
    // phrase record where it can, and gets a new one otherwise.
    if (!m_seeds_repaired || (IsHDEnabled() && !HaveKey(hdChain.masterKeyID))) {
        if (RepairFromSeeds().needs_scan) RescanAtNextStart();
        if (const std::optional<std::string> warning = ReplaceUnheldHDSeed()) {
            AddMiscWarning(*warning);
        }
    }

    CKey secret;

    // Create new metadata
    int64_t nCreationTime = GetAdjustedTime();
    CKeyMetadata metadata(nCreationTime);

    // use HD key derivation if HD was enabled during wallet creation
    if (IsHDEnabled()) {
        // for now we use a fixed keypath scheme of m/0'/0'/k
        CKey key;                      //master key seed (256bit)
        CExtKey childKey;              //key at m/0'/0'/<n>'

        // try to get the master key
        if (!GetKey(hdChain.masterKeyID, key))
            throw std::runtime_error("CWallet::GenerateNewKey(): Master key not found");

        // derive m/0'/0'
        const CExtKey externalChainChildKey = HDExternalChain(key);

        // derive child key at next index, skip keys already known to the wallet
        do
        {
            // always derive hardened keys
            // childIndex | BIP32_HARDENED_KEY_LIMIT = derive childIndex in hardened child-index-range
            // example: 1 | BIP32_HARDENED_KEY_LIMIT == 0x80000001 == 2147483649
            externalChainChildKey.Derive(childKey, hdChain.nExternalChainCounter | BIP32_HARDENED_KEY_LIMIT);
            metadata.hdKeypath     = "m/0'/0'/" + ToString(hdChain.nExternalChainCounter) + "'";
            metadata.hdMasterKeyID = hdChain.masterKeyID;
            // increment childkey index
            hdChain.nExternalChainCounter++;
        } while(HaveKey(childKey.key.GetPubKey().GetID()));
        secret = childKey.key;

        // update the chain model in the database
        if (!CWalletDB(strWalletFile).WriteHDChain(hdChain))
            throw std::runtime_error("CWallet::GenerateNewKey(): Writing HD chain model failed");
    } else {
        secret.MakeNewKey(fCompressed);
    }

    // Compressed public keys were introduced in version 0.6.0
    if (fCompressed)
        SetMinVersion(wallet::FEATURE_COMPRPUBKEY);

    CPubKey pubkey = secret.GetPubKey();

    mapKeyMetadata[pubkey.GetID()] = metadata;
    if (!nTimeFirstKey || nCreationTime < nTimeFirstKey)
        nTimeFirstKey = nCreationTime;

    if (!AddKey(secret))
        throw std::runtime_error("CWallet::GenerateNewKey() : AddKey failed");
    return pubkey;
}

bool CWallet::AddKey(const CKey& key) EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    CPubKey pubkey = key.GetPubKey();

    if (!CCryptoKeyStore::AddKey(key))
        return false;
    // A key the user acknowledged as lost is lost no more.
    ForgetLostKeyAcknowledgement(pubkey.GetID());
    if (!fFileBacked)
        return true;
    if (!IsCrypted()) {
        // The record of a key the load could not read is replaced by the key added now, and is
        // forgotten once the new record is written.
        const bool replaces = m_unreadable_keys.count(pubkey) > 0;
        CWalletDB walletdb(strWalletFile);
        if (!walletdb.WriteKey(pubkey, key.GetPrivKey(), mapKeyMetadata[pubkey.GetID()], replaces)) return false;
        if (replaces) {
            m_unreadable_keys.erase(pubkey);
            LogPrintf("%s: the record of %s, which could not be read, is replaced by the key added now", __func__,
                      EncodeDestination(pubkey.GetID()));
            // The record that could not be read can be an old-style one, or an encrypted one that
            // an encryption which never finished left in this wallet. Either would be read, and
            // fail, again at every load.
            walletdb.EraseWalletKey(pubkey);
            walletdb.EraseCryptedKey(pubkey);
            MarkDirty();
        }
        return true;
    }
    return true;
}

bool CWallet::AddCryptedKey(const CPubKey &vchPubKey, const vector<unsigned char> &vchCryptedSecret)
{
    // The record of a key that was set aside does not open, and this one replaces it.
    const bool replaces = IsUnopenedKey(vchPubKey.GetID());

    if (!CCryptoKeyStore::AddCryptedKey(vchPubKey, vchCryptedSecret))
        return false;
    if (!fFileBacked)
        return true;
    {
        LOCK(cs_wallet);
        if (pwalletdbEncryption)
            return pwalletdbEncryption->WriteCryptedKey(vchPubKey, vchCryptedSecret, mapKeyMetadata[vchPubKey.GetID()]);

        if (replaces) {
            LogPrintf("%s: the record of %s, which was set aside because it did not open, is replaced by the key "
                      "added now", __func__, EncodeDestination(vchPubKey.GetID()));
            // What was paid to it is the wallet's again.
            MarkDirty();
        }

        // So is the record of a key the load could not read, which is forgotten once the new record
        // is written.
        const bool replaces_unreadable = m_unreadable_keys.count(vchPubKey) > 0;
        if (!CWalletDB(strWalletFile).WriteCryptedKey(vchPubKey, vchCryptedSecret, mapKeyMetadata[vchPubKey.GetID()],
                                                      replaces || replaces_unreadable)) {
            return false;
        }
        if (replaces_unreadable) {
            m_unreadable_keys.erase(vchPubKey);
            LogPrintf("%s: the record of %s, which could not be read, is replaced by the key added now", __func__,
                      EncodeDestination(vchPubKey.GetID()));
            MarkDirty();
        }
        return true;
    }
    return false;
}

bool CWallet::LoadKeyMetadata(const CPubKey &pubkey, const CKeyMetadata &meta) EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    if (meta.nCreateTime && (!nTimeFirstKey || meta.nCreateTime < nTimeFirstKey))
        nTimeFirstKey = meta.nCreateTime;

    mapKeyMetadata[pubkey.GetID()] = meta;
    if (pubkey.IsFullyValid()) m_key_data_ids.insert(pubkey.GetID());
    return true;
}

bool CWallet::LoadCryptedKey(const CPubKey &vchPubKey, const std::vector<unsigned char> &vchCryptedSecret)
{
    return CCryptoKeyStore::AddCryptedKey(vchPubKey, vchCryptedSecret);
}

bool CWallet::AddCScript(const CScript& redeemScript)
{
    if (!CCryptoKeyStore::AddCScript(redeemScript))
        return false;
    if (!fFileBacked)
        return true;
    return CWalletDB(strWalletFile).WriteCScript(Hash160(redeemScript), redeemScript);
}

bool CWallet::LoadCScript(const CScript& redeemScript)
{
    /* A sanity check was added in pull #3843 to avoid adding redeemScripts
     * that never can be redeemed. However, old wallets may still contain
     * these. Do not add them to the wallet and warn. */
    if (redeemScript.size() > MAX_SCRIPT_ELEMENT_SIZE)
    {
        std::string strAddr = EncodeDestination(redeemScript.GetID());
        LogPrintf("%s: Warning: This wallet contains a redeemScript of size %" PRIszu " which exceeds maximum size %i thus can never be redeemed. Do not use address %s.",
            __func__, redeemScript.size(), MAX_SCRIPT_ELEMENT_SIZE, strAddr);
        return true;
    }

    return CCryptoKeyStore::AddCScript(redeemScript);
}

//! Whether a relock armed now would be accepted.
//!
//! Advisory only, for a caller that wants to refuse early with a good message.
//! It cannot be relied on: the scheduler can stop between this answering yes and
//! the task being enqueued, and the key derivation in between takes a calibrated
//! few hundred milliseconds. ArmRelock is what actually decides.
static bool SchedulerCanRelock()
{
    return g_scheduler_handle.load(std::memory_order_acquire) != nullptr;
}

//! Arm a one-shot relock for the unlock identified by \p epoch, reporting
//! whether the scheduler took it.
//!
//! CScheduler cannot cancel a task, so an armed relock always arrives. It
//! carries the epoch it was armed with and does nothing unless that is still
//! the current unlock, which makes every superseded relock a no-op.
//!
//! The check and the enqueue happen together, inside the scheduler. Reading a
//! readiness flag here and scheduling afterwards would leave a window in which
//! shutdown lands between the two, and the relock -- the only thing that will
//! end a timed unlock -- would be dropped silently.
//!
//! Returns false when there is no scheduler to take it, or it is stopping. A
//! caller must not leave the wallet unlocked on a false.
[[nodiscard]] static bool ArmRelock(CWallet* wallet, uint64_t epoch, std::chrono::seconds delay)
{
    CScheduler* const scheduler = g_scheduler_handle.load(std::memory_order_acquire);

    if (!scheduler) return false;

    return scheduler->scheduleFromNowIfRunning(CatchAndLogJob("LockIfCurrent", [wallet, epoch] {
        wallet->LockIfCurrent(epoch);
    }), delay);
}

bool CWallet::Unlock(const SecureString& strWalletPassphrase, UnlockScope scope)
{
    return Unlock(strWalletPassphrase, scope, /*relock_after=*/std::nullopt);
}

bool CWallet::HasNoMasterKeyRecord() const
{
    LOCK(cs_wallet);
    return IsCrypted() && mapMasterKeys.empty();
}

bool CWallet::Unlock(const SecureString& strWalletPassphrase, UnlockScope scope,
                     std::optional<std::chrono::seconds> relock_after,
                     UnlockFailure* failure_out)
{
    // No passphrase opens encrypted keys whose master key record is gone. Nothing is checked,
    // so nothing is counted or delayed.
    if (HasNoMasterKeyRecord()) {
        if (failure_out) *failure_out = UnlockFailure::NoMasterKey;

        return false;
    }

    PassphraseTurn turn = AwaitPassphraseTurn();

    // Given up while it waited, by a shutdown or by its caller. The passphrase
    // was never checked, so nothing is counted.
    if (!turn.Held()) {
        if (failure_out) *failure_out = UnlockFailure::Abandoned;

        return false;
    }

    UnlockFailure failure = UnlockFailure::None;

    const bool unlocked = UnlockWithoutDelay(strWalletPassphrase, scope, relock_after, &failure,
                                             /*epoch_out=*/nullptr);

    if (failure_out) *failure_out = failure;

    // Only a wrong passphrase is counted. A wallet that was already unlocked,
    // or a right passphrase whose relock could not be armed, says nothing
    // about whether the caller knows the passphrase, and the turn is handed
    // on unused when it goes out of scope.
    if (unlocked) {
        turn.Accepted();
    } else if (failure == UnlockFailure::Passphrase) {
        turn.Refused();
    }

    return unlocked;
}

//! How often a passphrase attempt that is waiting looks again at whether a
//! shutdown was requested or it was cancelled. Neither wakes it, so this
//! bounds how long either takes to end the wait.
static constexpr std::chrono::milliseconds PASSPHRASE_WAIT_POLL{100};

//! Whether the passphrase attempt the calling thread makes is given up.
static bool PassphraseAttemptGivenUp()
{
    return ShutdownRequested() || PassphraseAttemptCancel::Requested();
}

CWallet::PassphraseTurn CWallet::AwaitPassphraseTurn()
{
    // Never under cs_wallet (the declaration excludes it): the wait can last
    // as long as the attempts ahead take, each up to the longest delay.
    WAIT_LOCK(m_passphrase_turn_mutex, lock);

    const uint64_t ticket = m_next_passphrase_ticket++;

    while (true) {
        // Its place passes to the attempt behind it, which then does not wait
        // for an attempt that will never come.
        if (PassphraseAttemptGivenUp()) {
            EndPassphraseTicket(ticket);
            m_passphrase_turn_ended.notify_all();

            return PassphraseTurn(*this, std::nullopt);
        }

        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

        if (ticket != m_served_passphrase_ticket) {
            m_passphrase_turn_ended.wait_until(lock, now + PASSPHRASE_WAIT_POLL);
            continue;
        }

        // Served. The check waits out the delay the last refusal earned, which
        // a later refusal cannot move: no attempt is checked meanwhile.
        if (now >= m_next_passphrase_check) {
            return PassphraseTurn(*this, ticket);
        }

        m_passphrase_turn_ended.wait_until(lock, std::min(m_next_passphrase_check, now + PASSPHRASE_WAIT_POLL));
    }
}

void CWallet::EndPassphraseTicket(uint64_t ticket)
{
    if (ticket != m_served_passphrase_ticket) {
        m_abandoned_passphrase_tickets.insert(ticket);
        return;
    }

    ++m_served_passphrase_ticket;

    while (m_abandoned_passphrase_tickets.erase(m_served_passphrase_ticket)) {
        ++m_served_passphrase_ticket;
    }
}

void CWallet::PassphraseTurn::End()
{
    {
        LOCK(m_wallet.m_passphrase_turn_mutex);
        m_wallet.EndPassphraseTicket(*m_ticket);
    }

    m_ticket.reset();
    m_wallet.m_passphrase_turn_ended.notify_all();
}

CWallet::PassphraseTurn::~PassphraseTurn()
{
    // Handed on unused: the delay the last refusal earned still stands for
    // the attempt served next.
    if (m_ticket) End();
}

void CWallet::PassphraseTurn::Accepted()
{
    if (!m_ticket) return;

    {
        LOCK(m_wallet.m_passphrase_turn_mutex);
        m_wallet.m_failed_unlocks = 0;
        m_wallet.m_next_passphrase_check = std::chrono::steady_clock::now();
    }

    End();
}

void CWallet::PassphraseTurn::Refused()
{
    if (!m_ticket) return;

    std::chrono::steady_clock::time_point until;
    {
        LOCK(m_wallet.m_passphrase_turn_mutex);

        const unsigned int failures = ++m_wallet.m_failed_unlocks;

        // Every later check, from any caller, waits at least as long.
        until = std::chrono::steady_clock::now() + FailedPassphraseDelay(failures);
        m_wallet.m_next_passphrase_check = std::max(m_wallet.m_next_passphrase_check, until);
    }

    End();

    // The refusal itself returns once its delay is over. Never under
    // cs_wallet: a sleep of up to 30 s there would stall every wallet
    // operation, the staking miner's included. A shutdown, or the caller
    // giving the attempt up, ends this wait early; the next check waits the
    // whole delay regardless.
    while (!PassphraseAttemptGivenUp()) {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();

        if (now >= until) break;

        UninterruptibleSleep(std::chrono::duration_cast<std::chrono::microseconds>(
            std::min<std::chrono::steady_clock::duration>(until - now, PASSPHRASE_WAIT_POLL)));
    }
}

//! Whether two sets of master key records are the same records.
static bool SameMasterKeyRecords(const CWallet::MasterKeyMap& a, const CWallet::MasterKeyMap& b)
{
    if (a.size() != b.size()) return false;

    for (auto ai = a.begin(), bi = b.begin(); ai != a.end(); ++ai, ++bi) {
        if (ai->first != bi->first
            || ai->second.vchCryptedKey != bi->second.vchCryptedKey
            || ai->second.vchSalt != bi->second.vchSalt
            || ai->second.nDerivationMethod != bi->second.nDerivationMethod
            || ai->second.nDeriveIterations != bi->second.nDeriveIterations
            || ai->second.vchOtherDerivationParameters != bi->second.vchOtherDerivationParameters) {
            return false;
        }
    }

    return true;
}

bool CWallet::UnlockWithoutDelay(const SecureString& strWalletPassphrase, UnlockScope scope,
                                 std::optional<std::chrono::seconds> relock_after,
                                 UnlockFailure* failure_out, uint64_t* epoch_out)
{
    // Default to the passphrase, so every early return that IS about the
    // passphrase needs no ceremony; the two that are not say so explicitly.
    if (failure_out) *failure_out = UnlockFailure::Passphrase;

    // Refuse rather than unlock without the timer the caller asked for. See
    // the declaration: silently granting forever is the shape this removes.
    //
    // An advisory early refusal, so the common case gets a message that names
    // the cause instead of "the passphrase was incorrect". AppInit2 builds the
    // scheduler before the RPC server, so this no longer fires during startup;
    // what is left is shutdown, where the handle is cleared before the scheduler
    // stops. ArmRelock re-decides atomically, because the key derivation between
    // here and there takes a calibrated few hundred milliseconds.
    if (relock_after && !SchedulerCanRelock()) {
        if (failure_out) *failure_out = UnlockFailure::RelockUnavailable;

        return error("%s: a timed unlock was requested but no scheduler is running", __func__);
    }

    // GetTimeSeconds, not GetTime: this deadline is published as getinfo's
    // unlocked_until, and the scheduler that enforces it runs on the real system
    // clock. GetTime is mockable, so under setmocktime the reported expiry and
    // the actual relock would be on different clocks -- and a mock time that
    // moved between the unlock and a later passphrase change would recompute the
    // remaining delay from a number that never meant wall time.
    //
    // Fixed here, before the key derivation, so the derivation counts against
    // the unlock's time rather than extending it.
    const std::optional<int64_t> deadline = relock_after
        ? std::optional<int64_t>(GetTimeSeconds() + relock_after->count())
        : std::nullopt;

    // Not a passphrase problem, and the passphrase here may well be right, so
    // say which it was. The RPC has its own guard for this, but the GUI and IPC
    // paths reach here directly.
    if (!IsLocked()) {
        if (failure_out) *failure_out = UnlockFailure::AlreadyUnlocked;

        return false;
    }

    // The records are copied under cs_wallet and the key is derived from them
    // outside it. The derivation is calibrated to take a few hundred
    // milliseconds, and block and transaction processing take cs_wallet, so
    // they must not wait behind it.
    MasterKeyMap master_keys;
    {
        LOCK(cs_wallet);
        master_keys = mapMasterKeys;
    }

    // In record order, stopping at the first record the passphrase does not
    // open, as when the derivation ran under the lock.
    std::vector<CKeyingMaterial> derived_keys;
    {
        CCrypter crypter;

        for (const auto& entry : master_keys) {
            CKeyingMaterial derived;

            if (!crypter.SetKeyFromPassphrase(strWalletPassphrase, entry.second.vchSalt,
                                              entry.second.nDeriveIterations, entry.second.nDerivationMethod)
                || !crypter.Decrypt(entry.second.vchCryptedKey, derived)) {
                break;
            }

            derived_keys.push_back(std::move(derived));
        }
    }

    if (derived_keys.empty()) return false;

    bool unlocked = false;
    bool installed = false;
    UnlockOutcome outcome;

    {
        LOCK(cs_wallet);

        // Again, under the lock this time. The test above is outside it, so two
        // callers can both pass it; whichever installs second would replace the
        // first unlock's scope, deadline and epoch, retire the relock armed for
        // it, and leave the first caller holding a success for an unlock with a
        // lifetime it never asked for.
        if (!IsLocked()) {
            if (failure_out) *failure_out = UnlockFailure::AlreadyUnlocked;

            return false;
        }

        // The records were rewritten while the key was derived, by a passphrase
        // change. The key came from records the wallet no longer has, so the
        // passphrase is not taken as proved: it may be the one just replaced.
        if (!SameMasterKeyRecords(master_keys, mapMasterKeys)) {
            return error("%s: the wallet passphrase changed while the key was being derived", __func__);
        }

        for (const CKeyingMaterial& vMasterKey : derived_keys)
        {
            uint64_t epoch = 0;

            if (CCryptoKeyStore::Unlock(vMasterKey, scope, deadline, &epoch))
            {
                installed = true;

                // Arm the relock against THIS unlock, named by the call that
                // installed it. Reading the epoch back would be a second
                // acquisition, and the unlock it names need not still be this
                // one by the time the relock is armed against it.
                //
                // The delay comes from the deadline, not from relock_after.
                // The deadline was fixed before the key derivation above, which
                // takes a calibrated ~100ms per round, so arming for the full
                // interval here would fire that much LATER than the deadline
                // getinfo reports -- the key would outlive its stated expiry.
                if (relock_after) {
                    const int64_t remaining = *deadline - GetTimeSeconds();

                    // The derivation ate the whole timeout. Lock now rather than
                    // enqueue a zero-delay task: that would still return with the
                    // key installed until the scheduler thread picked it up, so a
                    // caller could act after the deadline it was given. A one
                    // second timeout is enough to reach this.
                    if (remaining <= 0) {
                        Lock();
                        if (failure_out) *failure_out = UnlockFailure::RelockUnavailable;

                        error("%s: the unlock expired while its key was being derived", __func__);
                        break;
                    }

                    // Fail CLOSED. Nothing else will end this unlock, so a wallet
                    // left open here is the exact outcome the design refuses.
                    if (!ArmRelock(this, epoch, std::chrono::seconds(remaining))) {
                        Lock();
                        if (failure_out) *failure_out = UnlockFailure::RelockUnavailable;

                        error("%s: the relock could not be scheduled, so the wallet was "
                              "left locked rather than unlocked without one", __func__);
                        break;
                    }
                }

                if (failure_out) *failure_out = UnlockFailure::None;
                if (epoch_out) *epoch_out = epoch;

                unlocked = true;
                break;
            }
        }

        // The keys that did not open are set aside from the moment the key was installed, and
        // stay aside where the wallet was locked again above for its relock. The work after the
        // unlock runs either way, in this hold of the lock: a caller between would pass over
        // their key pool entries and leave the records in the file. Its parts that need the key
        // pass over a locked wallet. What follows must not undo the unlock or its relock, so it
        // throws nothing.
        if (installed) outcome = AfterUnlock();
    }

    NotifyUnlockOutcome(outcome);

    return unlocked;
}

void CWallet::AddMiscWarning(const std::string& warning)
{
    if (strMiscWarning.find(warning) != std::string::npos) return;

    strMiscWarning = strMiscWarning.empty() ? warning : strMiscWarning + " " + warning;
}

void CWallet::RemoveMiscWarning(const std::string& warning)
{
    const std::string::size_type at = strMiscWarning.find(warning);
    if (at == std::string::npos) return;

    // With the space that joined it to what came before it, or else to what follows it.
    std::string::size_type from = at;
    std::string::size_type length = warning.size();
    if (from > 0 && strMiscWarning[from - 1] == ' ') {
        --from;
        ++length;
    } else if (from + length < strMiscWarning.size() && strMiscWarning[from + length] == ' ') {
        ++length;
    }
    strMiscWarning.erase(from, length);
}

std::string CWallet::LostKeysWarning()
{
    return _("Some wallet keys are lost: the wallet file holds no record of them that it can use. getwalletinfo "
             "lists their addresses under keys_lost. A backup, or the file as it was before a salvage, may hold "
             "them. Once a rescan has rebuilt the balance, acknowledgelostkeys stops this warning.");
}

std::string CWallet::NoHDChainWarning(const std::string& wallet_file)
{
    return strprintf(_("%s holds keys made from an HD seed, but its HD chain record is missing or cannot be read. "
                       "New keys are random, not made from the seed or the seed phrase, so only a backup of the "
                       "wallet file holds them."),
                     wallet_file);
}

CWallet::UnlockOutcome CWallet::AfterUnlock() EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    UnlockOutcome outcome;

    // Keys are made again from their seeds before the keys that do not open are noted, so
    // that a key made again is not reported as set aside. It needs a full unlock. A key made
    // again that may have been paid unseen needs the chain scanned, which the next start does.
    outcome.repair = RepairFromSeeds();
    if (outcome.repair.needs_scan) RescanAtNextStart();

    // The key records the load could not read and the repair did not replace. The start of
    // an encrypted wallet warned of them once; the warning stands from here.
    if (UnreadableKeyRecords() > 0) {
        AddMiscWarning(_("Some wallet key records cannot be read, and their keys are set aside. getwalletinfo "
                         "lists their addresses."));
    }

    outcome.set_aside = NoteUnopenedKeys(outcome.new_default_key);

    // An encrypted wallet learns only now whether it holds the seed its HD chain names.
    try {
        if (const std::optional<std::string> warning = ReplaceUnheldHDSeed()) {
            AddMiscWarning(*warning);
        }
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: no new HD seed: %s", __func__, e.what());
    }

    // The keys the wallet knows of and cannot use, once the repair has made again what it
    // could. A staking-only unlock makes nothing again, and names nothing.
    if (CanCreateKeys()) {
        NoteLostKeys();
    }

    return outcome;
}

void CWallet::NotifyUnlockOutcome(const UnlockOutcome& outcome)
{
    // A key that is set aside is not the wallet's own any more, and a key made again from its
    // seed is, and an address book row for either says so.
    try {
        const auto notify = [this](const CTxDestination& address, bool mine) {
            std::string name;
            std::string purpose;
            {
                LOCK(cs_wallet);
                const auto entry = mapAddressBook.find(address);
                if (entry == mapAddressBook.end()) return;
                name = entry->second.name;
                purpose = entry->second.purpose;
            }
            NotifyAddressBookChanged(this, address, name, mine, purpose, CT_UPDATED);
        };
        for (const CTxDestination& address : outcome.set_aside) {
            notify(address, false);
        }
        for (const std::vector<CPubKey>* made : {&outcome.repair.repaired, &outcome.repair.added}) {
            for (const CPubKey& pubkey : *made) {
                notify(pubkey.GetID(), true);
            }
        }

        if (outcome.new_default_key) {
            SetAddressBookName(outcome.new_default_key->GetID(), "");
        }

        // Coin control lists the outputs the wallet owns, and reads them again.
        if (!outcome.set_aside.empty()) {
            NotifyTransactionsBulkChanged();
        }
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: %s", __func__, e.what());
    }
}

bool CWallet::RestrictToStakingOnly()
{
    // cs_wallet, then cs_KeyStore inside: the canonical order, and the reason
    // this wrapper exists. The spend chokepoint reads the scope while holding
    // cs_wallet for the whole build, and every path that commits holds it
    // through the commit as well (SendMoney and SendContractTx since #3389), so
    // narrowing waits for an in-flight send to finish rather than slipping in
    // behind its check.
    LOCK(cs_wallet);

    return CCryptoKeyStore::RestrictToStakingOnly();
}

bool CWallet::CanCreateKeys() const
{
    // One read of the scope. An unencrypted wallet reads Full.
    switch (GetUnlockScope()) {
    case UnlockScope::Locked:
        return false;
    case UnlockScope::StakingOnly:
        return ElevationGrant::IsActiveFor(this);
    case UnlockScope::Full:
        return true;
    }

    return false;
}

bool CWallet::CanUseKeys() const
{
    // The standing unlock, or a capability scope open on this thread. An
    // unencrypted wallet reads Full.
    return GetUnlockScope() == UnlockScope::Full || ElevationGrant::IsActiveFor(this);
}

bool CWallet::DecryptMasterKey(const SecureString& passphrase, CKeyingMaterial& master_key_out) const
{
    // Copied under cs_wallet and derived outside it. The derivation is
    // calibrated to take a few hundred milliseconds, and nothing that needs
    // the wallet should wait behind it. The records hold the master key only
    // encrypted.
    MasterKeyMap master_keys;
    {
        LOCK(cs_wallet);
        master_keys = mapMasterKeys;
    }

    CCrypter crypter;

    for (const auto& entry : master_keys) {
        const CMasterKey& master_key = entry.second;

        if (crypter.SetKeyFromPassphrase(passphrase, master_key.vchSalt, master_key.nDeriveIterations,
                                         master_key.nDerivationMethod)
            && crypter.Decrypt(master_key.vchCryptedKey, master_key_out)) {
            return true;
        }
    }

    return false;
}

std::optional<CapabilityId> CWallet::BeginElevation(const SecureString& passphrase, CapabilityKind kind,
                                                    UnlockFailure* failure_out)
{
    if (failure_out) *failure_out = UnlockFailure::None;

    // The key derivation and the failed-passphrase delay both run without
    // cs_wallet, which they can only if the caller does not hold it either
    // (the declaration excludes it).
    const std::chrono::seconds ttl = CapabilityTtl(kind);

    // The unlock this capability made, when it found the wallet locked.
    std::optional<uint64_t> made_epoch;

    // The unlock in progress when the passphrase matched its key.
    std::optional<uint64_t> matched_epoch;

    if (IsCrypted()) {
        // As Unlock() refuses it.
        if (HasNoMasterKeyRecord()) {
            if (failure_out) *failure_out = UnlockFailure::NoMasterKey;

            return std::nullopt;
        }

        PassphraseTurn turn = AwaitPassphraseTurn();

        // Given up while it waited, with the passphrase never checked.
        if (!turn.Held()) {
            if (failure_out) *failure_out = UnlockFailure::Abandoned;

            return std::nullopt;
        }

        bool accepted = false;

        // At most two passes. The unlock can change while the key is derived:
        // another unlock can reach a locked wallet first, or a timed relock can
        // lock an unlocked one. The second pass takes the path for the state
        // the first one found.
        for (int pass = 0; pass < 2; ++pass) {
            if (IsLocked()) {
                UnlockFailure failure = UnlockFailure::None;
                uint64_t epoch = 0;

                // Staking only, and timed to the capability, so that the wallet
                // is never left open wider or longer than the operation needs.
                if (UnlockWithoutDelay(passphrase, UnlockScope::StakingOnly, ttl, &failure, &epoch)) {
                    accepted = true;
                    made_epoch = epoch;
                    break;
                }

                // Another unlock got there first. The next pass checks the
                // passphrase against the key it installed.
                if (failure == UnlockFailure::AlreadyUnlocked) continue;

                // The passphrase was right, but the unlock could not be timed
                // and was not kept. It is no passphrase failure, so there is no
                // delay and nothing is counted: the turn is handed on unused.
                if (failure == UnlockFailure::RelockUnavailable) {
                    LogPrintf("WARNING: %s: no capability was issued, because the wallet's relock could not "
                              "be scheduled", __func__);
                    if (failure_out) *failure_out = UnlockFailure::RelockUnavailable;

                    return std::nullopt;
                }

                break;
            }

            CKeyingMaterial master_key;

            if (!DecryptMasterKey(passphrase, master_key)) break;

            const uint64_t epoch = GetUnlockEpoch();

            if (MatchesMasterKey(master_key)) {
                accepted = true;
                matched_epoch = epoch;
                break;
            }

            // A key that decrypts a record but is not the one installed comes
            // from a wrong passphrase, unless the wallet locked meanwhile.
            if (!IsLocked()) break;
        }

        if (!accepted) {
            if (failure_out) *failure_out = UnlockFailure::Passphrase;

            turn.Refused();
            return std::nullopt;
        }

        // Stored before the turn is handed on. A passphrase change holds its
        // turn through the change and the ending of every capability, so this
        // one, proved with the passphrase as it is now, is stored before any
        // change, which then ends it, and never after one.
        const CapabilityId id = StoreCapability(kind, ttl, made_epoch, matched_epoch);
        turn.Accepted();
        return id;
    }

    return StoreCapability(kind, ttl, made_epoch, matched_epoch);
}

CapabilityId CWallet::StoreCapability(CapabilityKind kind, std::chrono::seconds ttl,
                                      std::optional<uint64_t> made_epoch, std::optional<uint64_t> matched_epoch)
{
    // Drawn and timed before the mutex is taken: it is a leaf, and the
    // generator takes a lock of its own. Never 0.
    CapabilityId id = GetRand(std::numeric_limits<uint64_t>::max() - 1) + 1;
    const std::chrono::seconds now = GetTime<std::chrono::seconds>();

    CapabilityRecord record;
    record.kind = kind;
    record.deadline = now + ttl;
    record.relock_epoch = made_epoch;

    LOCK(m_capability_mutex);

    // Capabilities past their deadline are dropped here, so that ones never
    // ended do not accumulate.
    for (auto it = m_capabilities.begin(); it != m_capabilities.end();) {
        if (it->second.deadline <= now) {
            it = m_capabilities.erase(it);
        } else {
            ++it;
        }
    }

    // A draw that collides with an issued id takes the next free one, never 0.
    // Random draws collide with negligible odds, but the generator is
    // deterministic under the unit tests and repeats every draw there.
    while (m_capabilities.count(id)) {
        id = (id == std::numeric_limits<uint64_t>::max()) ? 1 : id + 1;
    }

    // An unlock a capability made for itself serves every capability issued
    // while it lasts, and the last of them to end locks it.
    if (!record.relock_epoch && matched_epoch) {
        for (const auto& entry : m_capabilities) {
            if (entry.second.relock_epoch == matched_epoch) {
                record.relock_epoch = matched_epoch;
                break;
            }
        }
    }

    m_capabilities.emplace(id, record);

    return id;
}

void CWallet::EndElevation(CapabilityId id)
{
    // Read before the mutex is taken; nothing is called out to while it is
    // held.
    const std::chrono::seconds now = GetTime<std::chrono::seconds>();

    std::optional<uint64_t> relock_epoch;

    {
        LOCK(m_capability_mutex);

        const auto it = m_capabilities.find(id);

        if (it == m_capabilities.end()) return;

        relock_epoch = it->second.relock_epoch;
        m_capabilities.erase(it);

        // Another live capability still relies on the same unlock, and the last
        // of them to end locks it.
        if (relock_epoch) {
            for (const auto& entry : m_capabilities) {
                if (entry.second.relock_epoch == relock_epoch && now < entry.second.deadline) {
                    relock_epoch.reset();
                    break;
                }
            }
        }
    }

    // With the mutex released, and under cs_KeyStore alone. A no-op when that
    // unlock has already ended, by its timer, a manual lock or a passphrase
    // change.
    if (relock_epoch) LockIfCurrent(*relock_epoch);
}

bool CWallet::BeginIpcElevation(const SecureString& passphrase, CapabilityKind kind,
                                const std::function<bool()>& connection_closed)
{
    const std::optional<CapabilityId> id = BeginElevation(passphrase, kind);

    // The slot takes the new capability, or is emptied when none was issued,
    // and whatever it held is ended once the mutex is released. A closed
    // connection is seen in this same section, so nothing can see the slot hold
    // a capability whose client has gone away, and the slot is left alone.
    std::optional<CapabilityId> displaced;
    bool installed = false;
    {
        LOCK(m_capability_mutex);
        if (!connection_closed || !connection_closed()) {
            displaced = std::exchange(m_ipc_capability, id);
            installed = true;
        }
    }

    if (!installed) {
        if (id) {
            LogPrintf("WARNING: %s: the IPC connection closed while the capability was being begun; "
                      "it was not kept", __func__);
            EndElevation(*id);
        }
        return false;
    }

    // Ids are 64-bit random, so a new id equals the displaced one with
    // negligible odds; operations that end their capability while connected
    // also empty the slot.
    if (displaced) EndElevation(*displaced);

    return id.has_value();
}

void CWallet::EndIpcElevation(const std::function<bool()>& connection_closed)
{
    std::optional<CapabilityId> id;
    {
        LOCK(m_capability_mutex);
        if (connection_closed && connection_closed()) return;
        id = std::exchange(m_ipc_capability, std::nullopt);
    }

    if (id) EndElevation(*id);
}

void CWallet::EndIpcElevationIf(CapabilityId id, const std::function<bool()>& connection_closed)
{
    {
        LOCK(m_capability_mutex);
        if ((!connection_closed || !connection_closed()) && m_ipc_capability == id) {
            m_ipc_capability.reset();
        }
    }

    // With the mutex released, as EndIpcElevation() ends what it took. A no-op
    // for a capability that has ended already.
    EndElevation(id);
}

std::optional<CapabilityId> CWallet::IpcCapability(const std::function<bool()>& connection_closed) const
{
    LOCK(m_capability_mutex);
    if (connection_closed && connection_closed()) return std::nullopt;
    return m_ipc_capability;
}

bool CWallet::IsCapabilityLive(CapabilityId id, CapabilityKind kind) const
{
    const std::chrono::seconds now = GetTime<std::chrono::seconds>();

    LOCK(m_capability_mutex);

    const auto it = m_capabilities.find(id);

    return it != m_capabilities.end() && it->second.kind == kind && now < it->second.deadline;
}

CWallet::CapabilityRun CWallet::RunUnderLiveCapability(CapabilityId id, CapabilityKind kind,
                                                       const std::function<void()>& action)
{
    // Never under cs_wallet or cs_main (the declaration excludes both): the wait for the
    // turn can last as long as the attempts ahead take, and the action does file I/O.
    PassphraseTurn turn = AwaitPassphraseTurn();

    if (!turn.Held()) return CapabilityRun::Abandoned;

    // Looked up inside the turn, where no passphrase change can run: a change that ran
    // before has ended the capability, and one that comes after waits for the action.
    const CapabilityScope scope(*this, id, kind);

    if (!scope.Active()) return CapabilityRun::NotLive;

    action();

    // No passphrase was checked, so the turn is handed on unused as it goes out of scope.
    return CapabilityRun::Ran;
}

bool CWallet::ChangeWalletPassphrase(const SecureString& strOldWalletPassphrase, const SecureString& strNewWalletPassphrase,
                                     UnlockFailure* failure_out)
{
    if (failure_out) *failure_out = UnlockFailure::None;

    // As Unlock() refuses it.
    if (HasNoMasterKeyRecord()) {
        if (failure_out) *failure_out = UnlockFailure::NoMasterKey;

        return false;
    }

    // The old passphrase is a passphrase attempt like any other: it waits for
    // its turn, and a wrong one is counted and delayed.
    PassphraseTurn turn = AwaitPassphraseTurn();

    // Given up while it waited, with nothing checked or changed.
    if (!turn.Held()) {
        if (failure_out) *failure_out = UnlockFailure::Abandoned;

        return false;
    }

    std::optional<bool> passphrase_accepted;
    std::set<uint64_t> relock_epochs;

    const bool changed = ChangeWalletPassphraseWithoutDelay(strOldWalletPassphrase, strNewWalletPassphrase,
                                                            passphrase_accepted, relock_epochs);

    // The capabilities the change ended leave no unlock of theirs behind. Each
    // is locked as EndElevation() would lock it, under cs_KeyStore alone and
    // with cs_wallet released; one that has ended already, by its timer or a
    // manual lock, is left alone.
    for (const uint64_t epoch : relock_epochs) {
        LockIfCurrent(epoch);
    }

    // An attempt that never checked the old passphrase hands its turn on
    // unused when the turn goes out of scope.
    if (passphrase_accepted) {
        if (*passphrase_accepted) {
            // A stored autounlock passphrase follows the change. Every change
            // that succeeds comes through here, cs_wallet is released by now,
            // and the store's file I/O and encryption must not run under it.
            // The turn is still held, so changes made one after another reach
            // the store in the order they were made.
            if (changed) OnWalletPassphraseChanged(strNewWalletPassphrase);

            turn.Accepted();
        } else {
            if (failure_out) *failure_out = UnlockFailure::Passphrase;

            turn.Refused();
        }
    }

    return changed;
}

bool CWallet::ChangeWalletPassphraseWithoutDelay(const SecureString& strOldWalletPassphrase,
                                                 const SecureString& strNewWalletPassphrase,
                                                 std::optional<bool>& passphrase_accepted,
                                                 std::set<uint64_t>& relock_epochs)
{
    if (!IsCrypted()) {
        return false;
    }

    // The unlock is left as it is throughout. The master key the old
    // passphrase opens is proved against the keys without being installed,
    // and the rewrite needs only that key, not an open wallet. So a wallet
    // unlocked for staking only goes on staking whatever the outcome, with
    // its deadline and its relock untouched, a full unlock stays full, and a
    // locked wallet is never opened.
    //
    // The records are copied under cs_wallet and every key is derived from
    // them outside it: once from the old passphrase, and three times from the
    // new one, twice to time the derivation and once at the iteration count
    // that sets. Block and transaction processing take cs_wallet, and must not
    // wait behind the derivations.
    MasterKeyMap master_keys;
    {
        LOCK(cs_wallet);
        master_keys = mapMasterKeys;
    }

    // Refused until a master key record opens with the old passphrase and the
    // keys open with that master key. Records are tried in order, and one the
    // passphrase does not open ends the search.
    passphrase_accepted = false;

    CKeyingMaterial master_key;
    std::optional<unsigned int> opened;

    for (const auto& [record_id, record] : master_keys) {
        CCrypter crypter;

        if (!crypter.SetKeyFromPassphrase(strOldWalletPassphrase, record.vchSalt, record.nDeriveIterations,
                                          record.nDerivationMethod)
            || !crypter.Decrypt(record.vchCryptedKey, master_key)) {
            return false;
        }

        if (MasterKeyOpensKeys(master_key)) {
            opened = record_id;
            break;
        }
    }

    if (!opened) {
        return false;
    }

    passphrase_accepted = true;

    // Build the new record in a copy and replace the one in memory only once
    // the copy is written. A step that fails part way then leaves the record
    // as it was, still matching the wallet file and the old passphrase.
    CMasterKey new_master_key = master_keys.at(*opened);
    CCrypter crypter;

    int64_t nStartTime = GetTimeMillis();
    crypter.SetKeyFromPassphrase(strNewWalletPassphrase, new_master_key.vchSalt, new_master_key.nDeriveIterations, new_master_key.nDerivationMethod);
    new_master_key.nDeriveIterations = new_master_key.nDeriveIterations * (100 / ((double)(GetTimeMillis() - nStartTime)));

    nStartTime = GetTimeMillis();
    crypter.SetKeyFromPassphrase(strNewWalletPassphrase, new_master_key.vchSalt, new_master_key.nDeriveIterations, new_master_key.nDerivationMethod);
    new_master_key.nDeriveIterations = (new_master_key.nDeriveIterations + new_master_key.nDeriveIterations * 100 / ((double)(GetTimeMillis() - nStartTime))) / 2;

    if (new_master_key.nDeriveIterations < 25000)
        new_master_key.nDeriveIterations = 25000;

    if (!crypter.SetKeyFromPassphrase(strNewWalletPassphrase, new_master_key.vchSalt, new_master_key.nDeriveIterations, new_master_key.nDerivationMethod))
        return false;
    if (!crypter.Encrypt(master_key, new_master_key.vchCryptedKey))
        return false;

    LOCK(cs_wallet);

    // The records changed while the keys were derived. Passphrase changes
    // take turns, so no other change can have run meanwhile; should the
    // records differ all the same, the old passphrase was proved against
    // records the wallet no longer has, and it is not taken as proved.
    if (!SameMasterKeyRecords(master_keys, mapMasterKeys)) {
        passphrase_accepted = false;

        return error("%s: the wallet passphrase changed while the new key was being derived", __func__);
    }

    if (fFileBacked && !CWalletDB(strWalletFile).WriteMasterKey(*opened, new_master_key)) {
        LogPrintf("ERROR: %s: could not write the new master key to the wallet file", __func__);
        return false;
    }

    mapMasterKeys[*opened] = new_master_key;

    // Every capability was proved with the old passphrase, so none outlives
    // the change, nor any unlock one of them made: the caller locks those once
    // cs_wallet is released. They are swapped out, which cannot throw, so they
    // are gone however the rest goes; their epochs are read from the swapped-out
    // map afterwards. The capability mutex is a leaf, so taking it under
    // cs_wallet keeps the lock order.
    std::map<CapabilityId, CapabilityRecord> ended;
    {
        LOCK(m_capability_mutex);
        ended.swap(m_capabilities);
        m_ipc_capability.reset();
    }

    for (const auto& entry : ended) {
        if (entry.second.relock_epoch) relock_epochs.insert(*entry.second.relock_epoch);
    }

    LogPrintf("Wallet passphrase changed to an nDeriveIterations of %i", new_master_key.nDeriveIterations);

    return true;
}

void CWallet::ChainStateFlushed(const CBlockLocator& loc)
{
    // A repair of keys from the HD seeds erases the locator before the first key it writes, and
    // asks for the rescan after the last, under cs_wallet. A locator written between the two would
    // have a node stopped there start from it, and miss what was paid to those keys.
    LOCK(cs_wallet);

    // Once RescanAtNextStart() has erased the locator, it stays erased until the restart.
    if (m_rescan_at_next_start) return;

    CWalletDB(strWalletFile).WriteBestBlock(loc);
}

void CWallet::RescanAtNextStart()
{
    if (m_rescan_at_next_start.exchange(true)) return;

    bool erased = !fFileBacked;
    try {
        erased = erased || CWalletDB(strWalletFile).EraseBestBlock();
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: %s", __func__, e.what());
    }

    // Records that could not be erased would have the next start scan from where they say, and
    // miss what was paid to the keys before it. The restart must then ask for the scan.
    if (!erased) {
        LogPrintf("WARNING: %s: keys were made again that may have been paid while the wallet could not see them, "
                  "and the best block records could not be erased. Restart the wallet with -rescan.", __func__);
        AddMiscWarning(_("Keys were made again from the HD seed. Restart the wallet with -rescan to find what was "
                         "paid to them."));
        return;
    }
    LogPrintf("%s: keys were made again that may have been paid while the wallet could not see them. The best "
              "block records are erased, and the next start scans the chain.", __func__);
    AddMiscWarning(_("Keys were made again from the HD seed. Restart the wallet: the next start scans the chain "
                     "for what was paid to them."));
}

bool CWallet::SetMinVersion(enum wallet::WalletFeature nVersion, CWalletDB* pwalletdbIn)
{
    LOCK(cs_wallet); // nWalletVersion
    if (nWalletVersion >= nVersion)
        return true;

    nWalletVersion = nVersion;

    if (fFileBacked)
    {
        CWalletDB* pwalletdb = pwalletdbIn ? pwalletdbIn : new CWalletDB(strWalletFile);
        if (nWalletVersion > 40000)
            pwalletdb->WriteMinVersion(nWalletVersion);
        if (!pwalletdbIn)
            delete pwalletdb;
    }

    return true;
}

bool CWallet::EncryptWallet(const SecureString& strWalletPassphrase)
{
    if (IsCrypted())
        return false;

    // A key record the load could not read stays in the file as it is, and the encryption, which
    // encrypts the keys the wallet holds, would leave it there unencrypted.
    {
        LOCK(cs_wallet);
        if (UnreadableKeyRecords() > 0) {
            LogPrintf("%s: %u key records cannot be read, and the wallet is not encrypted", __func__,
                      UnreadableKeyRecords());
            return false;
        }
    }

    CKeyingMaterial vMasterKey;

    vMasterKey.resize(WALLET_CRYPTO_KEY_SIZE);
    GetStrongRandBytes(vMasterKey);

    CMasterKey kMasterKey(nDerivationMethodIndex);

    kMasterKey.vchSalt.resize(WALLET_CRYPTO_SALT_SIZE);
    GetStrongRandBytes(kMasterKey.vchSalt);

    CCrypter crypter;
    int64_t nStartTime = GetTimeMillis();
    crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, 25000, kMasterKey.nDerivationMethod);
    kMasterKey.nDeriveIterations = 2500000 / ((double)(GetTimeMillis() - nStartTime));

    nStartTime = GetTimeMillis();
    crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, kMasterKey.nDeriveIterations, kMasterKey.nDerivationMethod);
    kMasterKey.nDeriveIterations = (kMasterKey.nDeriveIterations + kMasterKey.nDeriveIterations * 100 / ((double)(GetTimeMillis() - nStartTime))) / 2;

    if (kMasterKey.nDeriveIterations < 25000)
        kMasterKey.nDeriveIterations = 25000;

    LogPrintf("Encrypting Wallet with an nDeriveIterations of %i", kMasterKey.nDeriveIterations);

    if (!crypter.SetKeyFromPassphrase(strWalletPassphrase, kMasterKey.vchSalt, kMasterKey.nDeriveIterations, kMasterKey.nDerivationMethod))
        return false;
    if (!crypter.Encrypt(vMasterKey, kMasterKey.vchCryptedKey))
        return false;

    {
        LOCK(cs_wallet);
        mapMasterKeys[++nMasterKeyMaxID] = kMasterKey;
        if (fFileBacked)
        {
            pwalletdbEncryption = new CWalletDB(strWalletFile);

            // Nothing is encrypted yet, so a failure here leaves the wallet as
            // it was: no transaction, no batch, and no master key in the map
            // for an encryption that did not happen. The master key record is
            // what unlocks every key encrypted below, so a wallet file must
            // never be committed without it.
            const bool began = pwalletdbEncryption->TxnBegin();

            if (!began || !pwalletdbEncryption->WriteMasterKey(nMasterKeyMaxID, kMasterKey)) {
                if (began) {
                    pwalletdbEncryption->TxnAbort();
                }

                delete pwalletdbEncryption;
                pwalletdbEncryption = nullptr;
                mapMasterKeys.erase(nMasterKeyMaxID--);

                return false;
            }
        }

        // Convert the seed phrase record (if any) to its crypted form inside
        // the same transaction that encrypts the keys: like the key records,
        // the plaintext blob must never survive in an encrypted wallet.dat,
        // even across a crash or write failure. Failure here aborts before
        // anything is committed, leaving the wallet unencrypted and intact.
        CSeedPhraseData crypted_seed_phrase;
        const bool convert_seed_phrase = HasSeedPhrase() && !m_seed_phrase_blob_crypted;

        if (convert_seed_phrase)
        {
            crypted_seed_phrase = m_seed_phrase_data;

            const CKeyingMaterial plaintext(m_seed_phrase_data.vchBlob.begin(),
                                            m_seed_phrase_data.vchBlob.end());

            if (!EncryptSecret(vMasterKey, plaintext, Hash(crypted_seed_phrase.masterKeyID),
                               crypted_seed_phrase.vchBlob)
                || (fFileBacked && !pwalletdbEncryption->WriteCryptedSeedPhrase(crypted_seed_phrase)))
            {
                if (fFileBacked)
                {
                    pwalletdbEncryption->TxnAbort();
                    delete pwalletdbEncryption;
                    pwalletdbEncryption = nullptr;
                }
                return false;
            }
        }

        if (!EncryptKeys(vMasterKey))
        {
            if (fFileBacked)
                pwalletdbEncryption->TxnAbort();
            exit(1); //We now probably have half of our keys encrypted in memory, and half not...die and let the user reload their unencrypted wallet.
        }

        // Encryption was introduced in version 0.4.0
        SetMinVersion(wallet::FEATURE_WALLETCRYPT, pwalletdbEncryption);

        if (fFileBacked)
        {
            if (!pwalletdbEncryption->TxnCommit())
                exit(1); //We now have keys encrypted in memory, but no on disk...die to avoid confusion and let the user reload their unencrypted wallet.

            delete pwalletdbEncryption;
            pwalletdbEncryption = nullptr;
        }

        if (convert_seed_phrase)
        {
            m_seed_phrase_data = crypted_seed_phrase;
            m_seed_phrase_blob_crypted = true;
        }

        // A capability issued before now had no passphrase to check, so none
        // outlives the encryption. The capability mutex is a leaf, so taking it
        // under cs_wallet keeps the lock order.
        {
            LOCK(m_capability_mutex);
            m_capabilities.clear();
            m_ipc_capability.reset();
        }

        // Without the failed-passphrase delay, which must not be slept under
        // cs_wallet. The passphrase is the one the keys were just encrypted
        // with.
        Lock();
        UnlockWithoutDelay(strWalletPassphrase, UnlockScope::Full, /*relock_after=*/std::nullopt,
                           /*failure_out=*/nullptr, /*epoch_out=*/nullptr);

        // If we are using HD, replace the HD master key (seed) with a new
        // one -- unless the ACTIVE master is the phrase-derived one, in
        // which case rotating it would silently detach the wallet from the
        // phrase the user recorded. (Record presence alone is not enough:
        // sethdseed can have moved the active master off the phrase, and a
        // detached master must still rotate on encryption.)
        const bool phrase_master_active =
            HasSeedPhrase() && hdChain.masterKeyID == m_seed_phrase_data.masterKeyID;

        if (IsHDEnabled() && !phrase_master_active) {
            CKey key;
            CPubKey masterPubKey = GenerateNewHDMasterKey();
            if (!SetHDMasterKey(masterPubKey))
                return false;
        }

        NewKeyPool();
        Lock();

        // Need to completely rewrite the wallet file; if we don't, bdb might keep
        // bits of the unencrypted private key in slack space in the database file.
        // An in-memory wallet has no file: rewriting an empty name would create
        // a stray ".rewrite" in the working directory instead.
        if (fFileBacked) CDB::Rewrite(strWalletFile);

    }
    NotifyStatusChanged(this);

    return true;
}

int64_t CWallet::IncOrderPosNext(CWalletDB *pwalletdb) EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    int64_t nRet = nOrderPosNext++;
    if (pwalletdb) {
        pwalletdb->WriteOrderPosNext(nOrderPosNext);
    } else {
        // flush_on_close=false: the default would run a full Berkeley DB
        // checkpoint per call, which is prohibitive when this is reached per
        // new transaction during a rescan. A crash loses the counter bump
        // together with the same-session transaction writes; the load-time
        // ReorderTransactions repair covers that, matching the legacy
        // AddToWalletIfInvolvingMe flush-off contract.
        CWalletDB(strWalletFile, "r+", /*flush_on_close=*/false).WriteOrderPosNext(nOrderPosNext);
    }
    return nRet;
}

CWallet::TxItems CWallet::OrderedTxItems(std::list<CAccountingEntry>& acentries, std::string strAccount) EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    CWalletDB walletdb(strWalletFile);

    // Store tx hashes (not pointers) to avoid dangling refs on mapWallet realloc.
    TxItems txOrdered;

    // Note: maintaining indices in the database of (account,time) --> txid and (account, time) --> acentry
    // would make this much faster for applications that do this a lot.
    for (map<uint256, CWalletTx>::iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
    {
        const uint256& txid = it->first;
        const CWalletTx& wtx = it->second;
        txOrdered.insert(make_pair(wtx.nOrderPos, TxPair(txid, std::nullopt)));
    }
    acentries.clear();
    walletdb.ListAccountCreditDebit(strAccount, acentries);
    for (auto &entry : acentries)
    {
        // Copy the entry (local list goes out of scope)
        txOrdered.insert(make_pair(entry.nOrderPos, TxPair(uint256(), entry)));
    }

    return txOrdered;
}

void CWallet::WalletUpdateSpent(const CTransaction &tx, bool fBlock, CWalletDB* pwalletdb)
{
    // Anytime a signature is successfully verified, it's proof the outpoint is spent.
    // Update the wallet spent flag if it doesn't know due to wallet.dat being
    // restored from backup or the user making copies of wallet.dat.
    {
        LOCK(cs_wallet);

        // Transactions whose spent flags this call actually changed, in
        // first-touch order. The flag updates below are in-memory only
        // (MarkSpent / MarkUnspent just flip vfSpent and drop the credit
        // cache); the disk write and the UI notification are deferred to one
        // per DISTINCT transaction at the end.
        //
        // Doing them per OUTPUT instead, as this did, is quadratic in exactly
        // the case that matters. Every input spending the same parent rewrote
        // that whole parent record and emitted another identical CT_UPDATED
        // for it, and the fBlock loop below repeated both for a single hash
        // once per owned output. Measured on an isolated-testnet consolidation
        // of 600 inputs (issue #3183's coin control makes these a few clicks):
        // 549 WriteToDisk calls and 1152 NotifyTransactionChanged for THREE
        // distinct transactions -- a 384x notification amplification that
        // backlogged the GUI transaction queue badly enough to leave the table
        // sluggish and a just-sent transaction showing as unconfirmed long
        // after it had confirmed.
        std::vector<uint256> updated;
        std::set<uint256> updated_seen;

        auto mark_updated = [&updated, &updated_seen](const uint256& hash) {
            if (updated_seen.insert(hash).second) updated.push_back(hash);
        };

        // The fBlock branch below changes THIS transaction's own vfSpent, which
        // must be persisted -- but it must not be notified here. The sole caller
        // is AddToWallet, which unconditionally fires CT_NEW/CT_UPDATED for this
        // same hash on the statement after the one that called us, and nothing
        // can return in between. Notifying here too would hand every subscriber
        // a duplicate for the transaction being added.
        bool self_spent_changed = false;

        for (auto const& txin : tx.vin)
        {
            auto mi = mapWallet.find(txin.prevout.hash);
            if (mi != mapWallet.end())
            {
                CWalletTx& wtx = mi->second;
                if (txin.prevout.n >= wtx.vout.size()) {
                    LogPrintf("WalletUpdateSpent: bad wtx %s", wtx.GetHash().ToString());
                } else if (!wtx.IsSpent(txin.prevout.n) && (IsMine(wtx.vout[txin.prevout.n]) != ISMINE_NO)) {
                    LogPrint(BCLog::LogFlags::VERBOSE, "WalletUpdateSpent found spent coin %s gC %s", FormatMoney(wtx.GetCredit()), wtx.GetHash().ToString());
                    wtx.MarkSpent(txin.prevout.n);
                    mark_updated(txin.prevout.hash);
                }
            }
        }

        if (fBlock)
        {
            uint256 hash = tx.GetHash();
            auto mi = mapWallet.find(hash);

            // Guard the lookup. Callers reach this only for transactions
            // already added to the wallet, so the miss is not known to be
            // reachable -- but the previous code dereferenced the iterator
            // unconditionally, which is undefined behaviour the moment that
            // assumption stops holding.
            if (mi != mapWallet.end())
            {
                CWalletTx& wtx = mi->second;

                for (auto const& txout : tx.vout)
                {
                    if (IsMine(txout) != ISMINE_NO)
                    {
                        // Only a real transition counts. MarkUnspent is a no-op on
                        // an already-unspent output, so flagging every owned output
                        // would force a redundant write on the common path -- and
                        // AddToWallet has already persisted this transaction by the
                        // time it calls us. Mirrors the !IsSpent() guard the input
                        // loop above applies for the same reason.
                        const unsigned int n = &txout - &tx.vout[0];
                        if (wtx.IsSpent(n))
                        {
                            wtx.MarkUnspent(n);
                            self_spent_changed = true;
                        }
                    }
                }

                // Write once if anything moved; deliberately no notification
                // (see self_spent_changed above).
                if (self_spent_changed) {
                    wtx.WriteToDisk(pwalletdb);
                }
            }
        }

        // One write and one notification per affected PARENT transaction (the
        // transaction being added is handled above, write-only). mapWallet is
        // neither inserted into nor erased from above, so every hash collected
        // is still present.
        for (const uint256& hash : updated)
        {
            auto mi = mapWallet.find(hash);
            if (mi == mapWallet.end()) continue;

            mi->second.WriteToDisk(pwalletdb);
            NotifyTransactionChanged(this, hash, CT_UPDATED);
        }
    }
}

void CWallet::MarkDirty()
{
    {
        LOCK(cs_wallet);
        for (auto &item : mapWallet)
            item.second.MarkDirty();
    }
}

void CWallet::AddToSpends(const CTransaction& tx, const uint256& hash)
{
    // Coinbases don't spend anything: the null prevout is not an output.
    if (tx.IsCoinBase()) return;

    // Guard against duplicate mapTxSpends entries (multimap allows duplicates)
    for (const auto& txin : tx.vin) {
        bool already_tracked = false;
        auto range = mapTxSpends.equal_range(txin.prevout);
        for (auto iter = range.first; iter != range.second; ++iter) {
            if (iter->second == hash) {
                already_tracked = true;
                break;
            }
        }
        if (!already_tracked) {
            mapTxSpends.insert(std::make_pair(txin.prevout, hash));
        }
    }
}

bool CWallet::AddToWallet(const CWalletTx& wtxIn, CWalletDB* pwalletdb) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    uint256 hash = wtxIn.GetHash();
    {
        LOCK(cs_wallet);
        // Inserts only if not already there, returns tx inserted or tx found
        pair<map<uint256, CWalletTx>::iterator, bool> ret = mapWallet.insert(make_pair(hash, wtxIn));
        CWalletTx& wtx = ret.first->second;
        wtx.BindWallet(this);
        bool fInsertedNew = ret.second;
        bool fUpdated = false;

        if (fInsertedNew)
        {
            wtx.nTimeReceived = GetAdjustedTime();
            wtx.nOrderPos = IncOrderPosNext(pwalletdb);

            wtx.nTimeSmart = wtx.nTimeReceived;
            if (const auto* conf = wtxIn.state<TxStateConfirmed>()) {
                auto mapItem = mapBlockIndex.find(conf->m_confirmed_block_hash);
                if (mapItem != mapBlockIndex.end())
                {
                    wtx.nTimeSmart = mapItem->second->nTime;
                }
                else
                {
                    LogPrint(BCLog::LogFlags::VERBOSE, "AddToWallet() : found %s in block %s not in index",
                           hash.ToString().substr(0,10),
                           conf->m_confirmed_block_hash.ToString());
                }
            }
        } else {
            // Merge: update m_state from incoming transaction if it has newer info
            if (const auto* conf_in = wtxIn.state<TxStateConfirmed>()) {
                if (!wtx.isConfirmed() ||
                    wtx.state<TxStateConfirmed>()->m_confirmed_block_hash != conf_in->m_confirmed_block_hash) {
                    wtx.SetTxState(wtxIn.GetState());
                    fUpdated = true;
                }
                if (conf_in->m_position_in_block != -1) {
                    if (const auto* conf_wtx = wtx.state<TxStateConfirmed>()) {
                        if (conf_wtx->m_position_in_block != conf_in->m_position_in_block) {
                            TxStateConfirmed updated_conf = *conf_wtx;
                            updated_conf.m_position_in_block = conf_in->m_position_in_block;
                            wtx.SetTxState(updated_conf);
                            fUpdated = true;
                        }
                    }
                }
            }
            if (wtxIn.fFromMe && wtxIn.fFromMe != wtx.fFromMe)
            {
                wtx.fFromMe = wtxIn.fFromMe;
                fUpdated = true;
            }
            fUpdated |= wtx.UpdateSpent(wtxIn.vfSpent);
        }

        // Self-originated transactions come through here, not AddToWalletIfInvolvingMe.
        AddToSpends(wtx, hash);

        // Only resolve unrecognized state for NEW transactions to avoid
        // expensive CTxDB lookups during rescan. Existing transactions get
        // their state resolved by ReacceptWalletTransactions() after load.
        if (fInsertedNew && wtx.isUnrecognized()) {
            const auto* unrec = wtx.state<TxStateUnrecognized>();
            if (unrec && !unrec->m_block_hash.IsNull()) {
                auto it = mapBlockIndex.find(unrec->m_block_hash);
                if (it != mapBlockIndex.end()) {
                    wtx.SetTxState(TxStateConfirmed(
                        unrec->m_block_hash,
                        unrec->m_index
                    ));
                } else {
                    wtx.SetTxState(TxStateUnrecognized{});
                }
            } else {
                // hashBlock is null — check CTxDB for confirmed status
                CTxDB txdb("r");
                CTxIndex txindex;
                if (txdb.ReadTxIndex(wtx.GetHash(), txindex)) {
                    CBlock block;
                    if (ReadBlockFromDisk(block, txindex.pos.nFile, txindex.pos.nBlockPos,
                                          Params().GetConsensus(), false)) {
                        uint256 block_hash = block.GetHash();
                        auto it = mapBlockIndex.find(block_hash);
                        if (it != mapBlockIndex.end() && it->second->IsInMainChain()) {
                            int vtx_index = FindTxInBlock(block, wtx.GetHash());

                            if (vtx_index >= 0) {
                                wtx.SetTxState(TxStateConfirmed(
                                    block_hash,
                                    vtx_index
                                ));
                            } else {
                                LogPrintf("WARNING: AddToWallet: tx %s not found in block vtx despite valid txindex",
                                         wtx.GetHash().ToString());
                                wtx.SetTxState(TxStateInactive{false});
                            }

                            LogPrint(BCLog::LogFlags::VERBOSE,
                                    "AddToWallet: Updated unrecognized tx %s to confirmed state (height %d)",
                                    wtx.GetHash().ToString(), it->second->nHeight);
                        } else {
                            wtx.SetTxState(TxStateInactive{false});
                        }
                    } else {
                        wtx.SetTxState(TxStateInactive{false});
                    }
                } else if (mempool.exists(wtx.GetHash())) {
                    wtx.SetTxState(TxStateInMempool{});
                } else {
                    wtx.SetTxState(TxStateInactive{false});
                }
            }
        }
        // else: State was properly deserialized from disk, preserve it!

        // Write to disk
        if (fInsertedNew || fUpdated)
            if (!wtx.WriteToDisk(pwalletdb))
                return false;
        if(!fQtActive)
        {
            // If default receiving address gets used, replace it with a new one
            if (vchDefaultKey.IsValid()) {
                CScript scriptDefaultKey;
                scriptDefaultKey.SetDestination(vchDefaultKey.GetID());
                for (auto const& txout : wtx.vout)
                {
                    if (txout.scriptPubKey == scriptDefaultKey)
                    {
                        CPubKey newDefaultKey;
                        if (GetKeyFromPool(newDefaultKey, false))
                        {
                            SetDefaultKey(newDefaultKey);
                            SetAddressBookName(vchDefaultKey.GetID(), "");
                        }
                    }
                }
            }
        }
        // since AddToWallet is called directly for self-originating transactions, check for consumption of own coins
        WalletUpdateSpent(wtx, wtxIn.isConfirmed(), pwalletdb);

        // Notify UI of new or updated transaction
        NotifyTransactionChanged(this, hash, fInsertedNew ? CT_NEW : CT_UPDATED);

        // notify an external script when a wallet transaction comes in or is updated
        #if HAVE_SYSTEM
        std::string strCmd = gArgs.GetArg("-walletnotify", "");
        if (!strCmd.empty())
        {
            ReplaceAll(strCmd, "%s", hash.GetHex());
            boost::thread t(runCommand, strCmd); // thread runs free
        }
        #endif

    }
    return true;
}

bool CWallet::EraseFromWallet(uint256 hash)
{
    LOCK(cs_wallet);

    auto it = mapWallet.find(hash);
    if (it != mapWallet.end()) {
        const CWalletTx& wtx = it->second;
        for (const auto& txin : wtx.vin) {
            auto range = mapTxSpends.equal_range(txin.prevout);
            for (auto iter = range.first; iter != range.second; ) {
                if (iter->second == hash) {
                    iter = mapTxSpends.erase(iter);
                } else {
                    ++iter;
                }
            }
        }
    }

    bool erased = mapWallet.erase(hash) > 0;

    if (fFileBacked && erased) {
        erased = CWalletDB(strWalletFile).EraseTx(hash);
    }

    return erased;
}

// cs_main is required because the producer-side NotifyTransactionChanged handler
// (walletmodel.cpp) reads mapBlockIndex / pindexBest under this lock.
bool CWallet::SyncTransaction(const CTransactionRef& ptx,
                             const TxState& state,
                             bool update_tx,
                             bool rescanning_old_block)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Note: cs_wallet may already be held by blockConnected/blockDisconnected.
    // CCriticalSection supports recursive locking, so the LOCK here is safe
    // whether called from a callback (cs_wallet already held) or from the
    // legacy SyncTransaction(const CTransaction&, ...) overload (not held).
    LOCK(cs_wallet);

    const uint256& hash = ptx->GetHash();

    // Track whether this is the wallet's first sighting of the tx so the UI
    // notification below can distinguish a new entry (CT_NEW) from an update.
    const bool fInsertedNew = !mapWallet.count(hash);

    LogPrint(BCLog::LogFlags::VERBOSE, "CWallet::SyncTransaction: tx=%s, state type=%d",
             hash.ToString(), state.index());

    if (!AddToWalletIfInvolvingMe(ptx, state, update_tx)) {
        return false;
    }

    std::vector<CWalletTx*> txns_to_write;

    // Parents whose spent flags this call actually changed, in first-touch
    // order. A consolidation consumes many outputs of the same parent, and
    // MarkSpent/MarkDirty are in-memory only -- so the parent needs ONE write
    // and ONE notification however many of its outputs this transaction spends.
    std::vector<uint256> spent_parents;
    std::set<uint256> spent_parents_seen;

    // Mark consumed inputs as spent. Legacy parity: WalletUpdateSpent ran on
    // every AddToWallet sighting, so a spend already observed in the mempool
    // marks our parent outputs (repairing stale flags from wallet copies and
    // keeping unconfirmed balances honest). blockDisconnected reverses the
    // marks on reorg; inactive/unrecognized states do not mark.
    if (std::holds_alternative<TxStateConfirmed>(state)
        || std::holds_alternative<TxStateInMempool>(state))
    {
        for (const auto& txin : ptx->vin) {
            auto mi = mapWallet.find(txin.prevout.hash);
            if (mi != mapWallet.end()) {
                CWalletTx& parent_wtx = mi->second;

                if (txin.prevout.n >= parent_wtx.vout.size()) {
                    LogPrintf("WARNING: SyncTransaction: Invalid prevout.n %d for tx %s",
                             txin.prevout.n, txin.prevout.hash.ToString());
                    continue;
                }

                if (!parent_wtx.IsSpent(txin.prevout.n) &&
                    (IsMine(parent_wtx.vout[txin.prevout.n]) != ISMINE_NO)) {

                    LogPrint(BCLog::LogFlags::VERBOSE,
                            "SyncTransaction: Marking output %s:%d as spent by %s",
                            txin.prevout.hash.ToString(), txin.prevout.n, hash.ToString());

                    parent_wtx.MarkSpent(txin.prevout.n);
                    parent_wtx.MarkDirty();

                    // First touch of this parent only. Pushing it per input
                    // wrote the same record once per consumed output, and
                    // notifying per input emitted the same CT_UPDATED just as
                    // often. Measured on a 427-input consolidation drawing 7
                    // outputs from each of 61 parents: 427 writes and 427
                    // notifications where 61 of each is the whole content.
                    if (spent_parents_seen.insert(txin.prevout.hash).second) {
                        spent_parents.push_back(txin.prevout.hash);
                        txns_to_write.push_back(&parent_wtx);
                    }
                }
            }
        }
    }

    if (std::holds_alternative<TxStateConfirmed>(state)) {
        // Ensure legacy fields are in sync after state update
        auto it = mapWallet.find(hash);
        if (it != mapWallet.end()) {
            it->second.SyncLegacyFromState();
        }
    }

    // If the default receiving address was paid, rotate it to a fresh key
    // (legacy AddToWallet parity; the Qt GUI manages its own receiving
    // addresses). The rotation is naturally idempotent across the
    // mempool-then-confirmed resync of the same transaction: after the first
    // rotation the transaction no longer pays the current default key.
    if (!fQtActive && vchDefaultKey.IsValid()) {
        CScript scriptDefaultKey;
        scriptDefaultKey.SetDestination(vchDefaultKey.GetID());

        for (auto const& txout : ptx->vout) {
            if (txout.scriptPubKey == scriptDefaultKey) {
                // Book the fresh default only if it was fully activated;
                // one rotation retires the paid key, so further outputs to
                // it need no additional rotations (unlike the legacy loop,
                // which drew one pool key per matching output).
                CPubKey newDefaultKey;
                if (GetKeyFromPool(newDefaultKey, false) && SetDefaultKey(newDefaultKey)) {
                    SetAddressBookName(vchDefaultKey.GetID(), "");
                }
                break;
            }
        }
    }

    // Batch-write all modified transactions to disk
    if (fFileBacked) {
        auto it = mapWallet.find(hash);
        if (it != mapWallet.end()) {
            // Add the main transaction to the write list
            txns_to_write.push_back(&it->second);
        }

        // Write all modified transactions in a single database session
        if (!txns_to_write.empty()) {
            CWalletDB walletdb(strWalletFile);
            for (CWalletTx* wtx : txns_to_write) {
                wtx->WriteToDisk(&walletdb);
            }

            LogPrint(BCLog::LogFlags::VERBOSE,
                    "SyncTransaction: Persisted %d transaction(s) for tx %s (state type %d)",
                    txns_to_write.size(), hash.ToString(), state.index());
        }
    }

    // Legacy WalletUpdateSpent parity: surface each affected parent's changed
    // spent state to the UI -- once per parent, after the batch write above, so
    // a consumer observes the completed state rather than an intermediate one.
    for (const uint256& parent_hash : spent_parents) {
        NotifyTransactionChanged(this, parent_hash, CT_UPDATED);
    }

    // Notify UI of transaction change
    NotifyTransactionChanged(this, hash, fInsertedNew ? CT_NEW : CT_UPDATED);

    // Notify an external script of network-observed transactions, which the
    // state machine rewrite had dropped. Fire on the wallet's first sighting
    // and on confirmation, not on every state resync: for sends this matches
    // the legacy cadence (commit via AddToWallet, then confirm); for
    // receives it matches upstream Core (legacy Gridcoin never synced
    // wallets on mempool accept, so it only fired at confirmation).
#if HAVE_SYSTEM
    if (fInsertedNew || std::holds_alternative<TxStateConfirmed>(state)) {
        std::string strCmd = gArgs.GetArg("-walletnotify", "");
        if (!strCmd.empty())
        {
            ReplaceAll(strCmd, "%s", hash.GetHex());
            boost::thread t(runCommand, strCmd);
            t.detach(); // run free; never let t's destructor join/terminate
        }
    }
#endif

    return true;
}

// Deprecated public compatibility wrapper with legacy signature.
bool CWallet::AddToWalletIfInvolvingMe(const CTransaction& tx, const CBlock* pblock,
                                       bool fUpdate, bool /*fFindBlock*/)
{
    LOCK(cs_wallet);

    TxState state;
    if (pblock && !pblock->GetHash(true).IsNull()) {
        uint256 block_hash = pblock->GetHash(true);
        int position = -1;

        // Only the hash and the position are needed: TxStateConfirmed stores no
        // height, so there is no mapBlockIndex lookup here.
        for (size_t i = 0; i < pblock->vtx.size(); i++) {
            if (pblock->vtx[i].GetHash() == tx.GetHash()) {
                position = static_cast<int>(i);
                break;
            }
        }

        state = TxStateConfirmed{block_hash, position};
    } else {
        state = TxStateInMempool{};
    }

    return AddToWalletIfInvolvingMe(MakeTransactionRef(tx), state, fUpdate);
}

// Add transaction to wallet if it involves our addresses
bool CWallet::AddToWalletIfInvolvingMe(const CTransactionRef& ptx,
                                       const TxState& state,
                                       bool fUpdate)
{
    const CTransaction& tx = *ptx;
    const uint256& hash = tx.GetHash();

    bool fIsFromMe = false;
    bool fIsMine = false;

    for (const auto& txin : tx.vin) {
        if (IsMine(txin) != ISMINE_NO) {
            fIsFromMe = true;
            break;
        }
    }

    for (const auto& txout : tx.vout) {
        if (IsMine(txout) != ISMINE_NO) {
            fIsMine = true;
            break;
        }
    }

    if (tx.IsCoinStake()) {
        // Check if we own the stake output (output 1)
        // Only mark as "from me" if we actually own the coinstake output
        if (tx.vout.size() > 1) {
            bool fIsCoinStakeMine = (IsMine(tx.vout[1]) != ISMINE_NO);
            if (fIsCoinStakeMine) {
                fIsFromMe = true;  // Only mark as fIsFromMe if we own output[1]
                fIsMine = true;    // For coinstake, fIsMine means we own the stake output
            }
        }
    }

    if (!fIsFromMe && !fIsMine) {
        return false;
    }

    auto it = mapWallet.find(hash);
    bool fInsertedNew = (it == mapWallet.end());

    if (fInsertedNew) {
        CWalletTx wtx(this, *ptx);
        wtx.SetTxState(state);
        wtx.nTimeReceived = GetTime();
        wtx.fFromMe = fIsFromMe;

        // Assign the wallet ordering position. Without this the entry keeps
        // the -1 sentinel, sorts before every existing transaction in
        // OrderedTxItems (listtransactions shows it as the oldest entry),
        // and is only repaired by ReorderTransactions at the next wallet
        // load. The pre-state-machine path went through AddToWallet, which
        // assigns it; this insert path must do the same.
        wtx.nOrderPos = IncOrderPosNext();

        wtx.nTimeSmart = wtx.nTimeReceived;
        if (const auto* conf = std::get_if<TxStateConfirmed>(&state)) {
            auto mapItem = mapBlockIndex.find(conf->m_confirmed_block_hash);
            if (mapItem != mapBlockIndex.end()) {
                wtx.nTimeSmart = mapItem->second->nTime;
            }
        }

        // A freshly constructed CWalletTx already has an empty vfSpent
        // (cleared by Init()), so only the resize to the output count is needed.
        wtx.vfSpent.resize(tx.vout.size(), false);

        if (const auto* conf = wtx.state<TxStateConfirmed>()) {
            if (!ValidateTxStateConfirmed(*conf, hash)) {
                LogPrintf("WARNING: AddToWalletIfInvolvingMe: Invalid confirmed state for new tx %s, falling back to unrecognized",
                         hash.ToString());
                wtx.SetTxState(TxStateUnrecognized{});
            }
        }

        auto ret = mapWallet.emplace(hash, std::move(wtx));
        if (!ret.second) {
            return false; // Insert failed
        }
        it = ret.first;

        LogPrint(BCLog::LogFlags::VERBOSE, "AddToWalletIfInvolvingMe: New transaction %s (state type: %d)",
                 hash.ToString(), state.index());
    } else {
        CWalletTx& wtx = it->second;

        LogPrint(BCLog::LogFlags::VERBOSE, "AddToWalletIfInvolvingMe: %s transaction %s (state type: %d%s)",
                 fUpdate ? "Updating" : "Processing",
                 hash.ToString(),
                 wtx.GetState().index(),
                 fUpdate ? " -> " + ToString(state.index()) : "");

        if (fUpdate) {
            LogStateTransition(wtx.GetState(), state);
            wtx.SetTxState(state);

            if (const auto* conf = std::get_if<TxStateConfirmed>(&state)) {
                if (!ValidateTxStateConfirmed(*conf, hash)) {
                    LogPrintf("WARNING: AddToWalletIfInvolvingMe: Invalid confirmed state for tx %s",
                             hash.ToString());
                }
            }

            // Derive legacy hashBlock/nIndex from m_state for backward compatibility
            wtx.SyncLegacyFromState();

        }

        // Ensure vfSpent vector matches output count
        if (wtx.vfSpent.size() != tx.vout.size()) {
            LogPrint(BCLog::LogFlags::VERBOSE,
                     "AddToWalletIfInvolvingMe: Resizing vfSpent for tx %s from %d to %d",
                     hash.ToString(), wtx.vfSpent.size(), tx.vout.size());
            wtx.vfSpent.resize(tx.vout.size(), false);
        }
    }

    AddToSpends(tx, hash);

    return true;
}

// Validation Interface Implementation

void CWallet::TransactionAddedToMempool(const CTransactionRef& tx)
{
    LOCK(cs_wallet);

    LogPrint(BCLog::LogFlags::VERBOSE, "CWallet::TransactionAddedToMempool: %s",
             tx->GetHash().ToString());

    // Sync with mempool state
    SyncTransaction(tx, TxStateInMempool{});
}

void CWallet::TransactionReplacedInMempool(const CTransactionRef& tx)
{
    // The transaction was superseded by a conflicting one accepted to the
    // mempool. Preserve the legacy EraseFromWallets behavior: drop the defunct
    // copy entirely (EraseFromWallet takes cs_wallet internally). This replaces
    // the setpwalletRegistered EraseFromWallets wrapper (issue #3030).
    const uint256 hash = tx->GetHash();

    if (EraseFromWallet(hash)) {
        // Without this the erased tx lingers in derived views (tx tables,
        // coin lists) until restart. CT_DELETED handlers touch only the hash
        // and need no wallet lock. The declaration requires cs_main, which is
        // what WalletTxStore::prime's producer exclusion needs from every
        // CT_DELETED site.
        NotifyTransactionChanged(this, hash, CT_DELETED);
    }
}

void CWallet::BlockConnected(const CBlock& block, int height)
{
    LOCK(cs_wallet);

    const uint256& block_hash = block.GetHash();

    LogPrint(BCLog::LogFlags::VERBOSE, "CWallet::BlockConnected: %s at height %d",
             block_hash.ToString(), height);

    // Sync each transaction in the block that involves this wallet.
    // Pre-check IsMine/IsFromMe to avoid allocating a shared_ptr for
    // every transaction in every block (the vast majority don't involve us).
    for (size_t index = 0; index < block.vtx.size(); index++) {
        const CTransaction& tx = block.vtx[index];
        if (IsMine(tx) == ISMINE_NO && !IsFromMe(tx) &&
            mapWallet.find(tx.GetHash()) == mapWallet.end()) {
            continue;
        }
        SyncTransaction(
            MakeTransactionRef(tx),
            TxStateConfirmed{block_hash, static_cast<int>(index)},
            /*update_tx=*/true,
            /*rescanning_old_block=*/false
        );
    }

    // Update last block processed
    m_last_block_processed = block_hash;
    m_last_block_processed_height = height;
}

void CWallet::TransactionRemovedFromMempool(const CTransactionRef& tx,
                                            MemPoolRemovalReason reason)
{
    LOCK(cs_wallet);

    const uint256& hash = tx->GetHash();

    LogPrint(BCLog::LogFlags::VERBOSE, "CWallet::TransactionRemovedFromMempool: %s (reason: %d)",
             hash.ToString(), static_cast<int>(reason));

    // If removed because it was included in a block, blockConnected handles it
    if (reason == MemPoolRemovalReason::BLOCK) {
        return;
    }

    // Check if transaction is in wallet
    auto it = mapWallet.find(hash);
    if (it == mapWallet.end()) {
        return; // Not in wallet
    }

    // Handle removal based on the reason
    // Only mark as inactive/conflicted for genuine conflicts and replacements.
    // Transactions evicted for size limits or expiry are still valid and keep
    // their in-mempool tag, which makes them resend candidates (depth reads -1
    // live once the pool no longer holds them).
    switch (reason) {
        case MemPoolRemovalReason::CONFLICT:
        case MemPoolRemovalReason::REPLACED:
        {
            // Genuine conflict or replacement — mark as inactive (conflicted)
            // Note: "abandoned" flag should only be true for user-initiated
            // abandonment via AbandonTransaction RPC.
            bool abandoned = false;
            SyncTransaction(tx, TxStateInactive{abandoned});
            break;
        }

        case MemPoolRemovalReason::EXPIRY:
        case MemPoolRemovalReason::SIZELIMIT:
            // Still valid, just evicted: the state stays TxStateInMempool. Depth
            // is derived live from mempool.exists(), so it already reads -1, and
            // that is exactly the state the scheduled ResendWalletTransactions()
            // re-announces. Only the GUI needs telling now rather than at the
            // next tip refresh: a row that has aged into Offline is a terminal
            // status in WalletTxStore and is not re-derived on its own.
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "CWallet::TransactionRemovedFromMempool: tx %s evicted (reason: %d), "
                    "not marking conflicted; in-mempool state kept",
                    hash.ToString(), static_cast<int>(reason));
            NotifyTransactionChanged(this, hash, CT_UPDATED);
            break;

        case MemPoolRemovalReason::REORG:
            // Reorganization — blockDisconnected should handle state transitions
            // for reorged transactions. Don't duplicate the state change here.
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "CWallet::TransactionRemovedFromMempool: tx %s removed due to reorg, "
                    "deferring to blockDisconnected",
                    hash.ToString());
            break;

        case MemPoolRemovalReason::UNKNOWN:
        default:
            // Unknown or manual removal — conservatively mark as inactive
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "CWallet::TransactionRemovedFromMempool: tx %s removed for unknown reason (%d), "
                    "marking inactive",
                    hash.ToString(), static_cast<int>(reason));
            SyncTransaction(tx, TxStateInactive{false});
            break;
    }
}

void CWallet::RecordConflictedBy(const std::vector<uint256>& hashes, const uint256& block_hash)
{
    LOCK(cs_wallet);

    for (const uint256& hash : hashes) {
        if (mapWallet.count(hash)) {
            m_conflicting_block[hash] = block_hash;
        }
    }
}

std::vector<CTransaction> CWallet::TakeConflictedBy(const uint256& block_hash)
{
    LOCK(cs_wallet);

    std::vector<CTransaction> displaced;

    for (auto it = m_conflicting_block.begin(); it != m_conflicting_block.end();) {
        if (it->second != block_hash) {
            ++it;
            continue;
        }

        auto wtx = mapWallet.find(it->first);

        // A transaction that has since confirmed, been abandoned, or found its
        // way back into the pool was resolved by another path; only one the
        // wallet still holds unconfirmed and out of the mempool is the
        // disconnect's business. The state is read rather than the depth
        // because the depth needs cs_main, which the caller holds but this
        // does not require.
        if (wtx != mapWallet.end() && !wtx->second.isConfirmed() && !mempool.exists(it->first)) {
            const TxStateInactive* inactive = wtx->second.state<TxStateInactive>();

            if (inactive == nullptr || !inactive->m_abandoned) {
                displaced.push_back(static_cast<CTransaction>(wtx->second));
            }
        }

        it = m_conflicting_block.erase(it);
    }

    return displaced;
}

void CWallet::BlockDisconnected(const CBlock& block, int height)
{
    LOCK(cs_wallet);

    const uint256& block_hash = block.GetHash();

    LogPrint(BCLog::LogFlags::VERBOSE, "CWallet::BlockDisconnected: %s at height %d",
             block_hash.ToString(), height);

    /**
     * Complete reorg handling:
     * 1. For each tx in block, determine if it should return to mempool
     * 2. Validate state transitions are consistent
     * 3. Update parent tx spent tracking (reverse the marks)
     * 4. Update m_last_block_processed safely
     *
     * Lock order: cs_main (held by caller) -> cs_wallet (acquired above)
     * -> mempool.cs (acquired below for state transition checks). This
     * follows the canonical ordering documented in developer-notes.md.
     */

    // Single CWalletDB instance batches all writes into one database session
    std::unique_ptr<CWalletDB> pwalletdb;
    if (fFileBacked) {
        pwalletdb = std::make_unique<CWalletDB>(strWalletFile);
    }

    // Parents whose outputs are unmarked spent below; notified once each after
    // the loop so subscribers see the restored coins.
    std::set<uint256> parents_unspent;

    for (const auto& tx : block.vtx) {
        const uint256& hash = tx.GetHash();
        auto it = mapWallet.find(hash);

        if (it == mapWallet.end()) {
            continue; // Not in wallet
        }

        CWalletTx& wtx = it->second;

        // Validate current state is confirmed
        if (!wtx.isConfirmed()) {
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "CWallet::blockDisconnected: tx %s not in confirmed state, skipping",
                    hash.ToString());
            continue;
        }

        // Hold mempool lock while checking & updating state to prevent TOCTOU race
        {
            LOCK(mempool.cs);
            bool in_mempool = mempool.exists(hash);

            if (in_mempool) {
                // Back to mempool - tx is still valid but unconfirmed
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "CWallet::blockDisconnected: tx %s returned to mempool",
                        hash.ToString());
                SyncTransaction(MakeTransactionRef(tx), TxStateInMempool{});
            } else {
                // Not in mempool: the connect removed it, and the resurrect loop
                // has not yet offered it back. A resurrection marks it in-mempool
                // again; one that is refused is retried by
                // ResendWalletTransactions (#3382).
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "CWallet::blockDisconnected: tx %s removed from mempool, marking inactive",
                        hash.ToString());
                SyncTransaction(MakeTransactionRef(tx), TxStateInactive{false});
            }
        }

        // Reverse spent marks: unmark PARENT outputs that this tx consumed as inputs
        for (const auto& txin : tx.vin) {
            auto parent_it = mapWallet.find(txin.prevout.hash);
            if (parent_it != mapWallet.end()) {
                CWalletTx& parent_wtx = parent_it->second;

                // Validate output index
                if (txin.prevout.n >= parent_wtx.vout.size()) {
                    LogPrintf("WARNING: blockDisconnected: Invalid prevout.n %d for parent tx %s",
                             txin.prevout.n, txin.prevout.hash.ToString());
                    continue;
                }

                // If this output is ours and was marked spent (by this now-disconnected tx),
                // mark it as unspent again
                if (IsMine(parent_wtx.vout[txin.prevout.n]) != ISMINE_NO) {
                    LogPrint(BCLog::LogFlags::VERBOSE,
                            "CWallet::blockDisconnected: unmarking spent parent output %s:%d "
                            "(was consumed by disconnected tx %s)",
                            txin.prevout.hash.ToString(), txin.prevout.n, hash.ToString());
                    parent_wtx.MarkUnspent(txin.prevout.n);
                    parent_wtx.MarkDirty();

                    // Persist the change to disk using shared database session
                    parent_wtx.WriteToDisk(pwalletdb.get());

                    parents_unspent.insert(txin.prevout.hash);
                }
            }
        }

        wtx.MarkDirty();
        wtx.WriteToDisk(pwalletdb.get());
    }

    // Notify once per parent whose outputs were unmarked above. Deduplicated
    // across the whole block: a disconnected consolidation tx can consume
    // hundreds of outputs of the same parent, and per-input signals would fan
    // out to subscribers as repeated synchronous re-decompositions mid-reorg.
    // cs_main (held by caller) and cs_wallet (held above) satisfy the
    // CT_UPDATED handler contract.
    for (const uint256& parent_hash : parents_unspent) {
        NotifyTransactionChanged(this, parent_hash, CT_UPDATED);
    }

    // Update last block processed marker
    // When disconnecting block at height H, set to height H-1
    if (height > 0) {
        m_last_block_processed_height = height - 1;

        // Look up the hash for the previous block
        auto it = mapBlockIndex.find(block.hashPrevBlock);
        if (it != mapBlockIndex.end()) {
            m_last_block_processed = it->second->GetBlockHash();
            LogPrint(BCLog::LogFlags::VERBOSE,
                    "CWallet::blockDisconnected: updated m_last_block_processed to %s (height %d)",
                    m_last_block_processed.ToString(), m_last_block_processed_height);
        } else {
            LogPrintf("WARNING: CWallet::blockDisconnected: Could not find previous block %s",
                     block.hashPrevBlock.ToString());
        }
    } else {
        m_last_block_processed.SetNull();
        m_last_block_processed_height = 0;
    }
}


isminetype CWallet::IsMine(const CTxIn &txin) const
{
    {
        LOCK(cs_wallet);
        const auto mi = mapWallet.find(txin.prevout.hash);
        if (mi != mapWallet.end())
        {
            const CWalletTx& prev = mi->second;
            if (txin.prevout.n < prev.vout.size()) {
                return IsMine(prev.vout[txin.prevout.n]);
            }
        }
    }
    return ISMINE_NO;
}

int64_t CWallet::GetDebit(const CTxIn &txin,const isminefilter& filter) const
{
    {
        LOCK(cs_wallet);
        map<uint256, CWalletTx>::const_iterator mi = mapWallet.find(txin.prevout.hash);
        if (mi != mapWallet.end())
        {
            const CWalletTx& prev = mi->second;
            if (txin.prevout.n < prev.vout.size())
                 if (IsMine(prev.vout[txin.prevout.n]) & filter)
                    return prev.vout[txin.prevout.n].nValue;
        }
    }
    return 0;
}

bool CWallet::IsChange(const CTxOut& txout) const
{
    CTxDestination address;

    // TODO : fix handling of 'change' outputs. The assumption is that any
    // payment to a TX_PUBKEYHASH that is mine but isn't in the address book
    // is change. That assumption is likely to break when we implement multisignature
    // wallets that return change back into a multi-signature-protected address;
    // a better way of identifying which outputs are 'the send' and which are
    // 'the change' will need to be implemented (maybe extend CWalletTx to remember
    // which output, if any, was change).
    if (ExtractDestination(txout.scriptPubKey, address) && (::IsMine(*this, address) != ISMINE_NO))
    {
        LOCK(cs_wallet);
        if (!mapAddressBook.count(address))
            return true;
    }
    return false;
}

CPubKey CWallet::GenerateNewHDMasterKey()
{
    CKey key;
    key.MakeNewKey(true);
    return DeriveNewMasterHDKey(key);
}

CPubKey CWallet::DeriveNewMasterHDKey(const CKey& key)
{
    int64_t nCreationTime = GetTime();
    CKeyMetadata metadata(nCreationTime);

    // calculate the pubkey
    CPubKey pubkey = key.GetPubKey();
    assert(key.VerifyPubKey(pubkey));

    // set the hd keypath to "m" -> Master, refers the masterkeyid to itself
    metadata.hdKeypath     = "m";
    metadata.hdMasterKeyID = pubkey.GetID();

    {
        LOCK(cs_wallet);

        // mem store the metadata
        mapKeyMetadata[pubkey.GetID()] = metadata;

        // write the key&metadata to the database
        if (!AddKey(key))
            throw std::runtime_error(std::string(__func__)+": AddKeyPubKey failed");
    }

    return pubkey;
}

bool CWallet::SetHDMasterKey(const CPubKey& pubkey)
{
    LOCK(cs_wallet);

    // ensure this wallet.dat can only be opened by clients supporting HD
    SetMinVersion(wallet::FEATURE_HD);

    // store the keyid (hash160) together with
    // the child index counter in the database
    // as a hdchain object
    CHDChain newHdChain;
    newHdChain.masterKeyID = pubkey.GetID();
    SetHDChain(newHdChain, false);

    // With an HD chain the wallet makes its new keys from the seed again, so the standing warning
    // that it has none goes now, as the next start would not give it.
    RemoveMiscWarning(NoHDChainWarning(strWalletFile));

    return true;
}

bool CWallet::SetHDChain(const CHDChain& chain, bool memonly)
{
    LOCK(cs_wallet);
    if (!memonly && !CWalletDB(strWalletFile).WriteHDChain(chain))
        throw runtime_error("SetHDChain(): writing chain failed");

    hdChain = chain;
    return true;
}

bool CWallet::IsHDEnabled() const
{
    return !hdChain.masterKeyID.IsNull();
}

bool CWallet::LoadSeedPhraseData(const CSeedPhraseData& data, bool crypted)
{
    LOCK(cs_wallet);

    // Defense in depth: a correctly functioning wallet never has both a
    // plaintext and a crypted record, but if one does (e.g. an interrupted
    // conversion by an older build), the crypted record wins regardless of
    // database cursor order.
    if (!crypted && m_seed_phrase_blob_crypted && !m_seed_phrase_data.IsNull()) {
        LogPrintf("WARNING: %s: ignoring plaintext seed phrase record shadowed by an encrypted one.",
                  __func__);
        return true;
    }

    m_seed_phrase_data = data;
    m_seed_phrase_blob_crypted = crypted;

    // The phrase birthday bounds restore rescans. The phrase master's key
    // metadata is stamped at restore time, which can be long after the
    // birthday, so make sure the first-key time the scanner consults never
    // excludes blocks after the birthday.
    if (data.nBirthday > 0 && (!nTimeFirstKey || data.nBirthday < nTimeFirstKey)) {
        nTimeFirstKey = data.nBirthday;
    }

    return true;
}

bool CWallet::SetSeedPhraseData(const CSeedPhraseData& data)
{
    LOCK(cs_wallet);

    if (!IsCrypted()) {
        if (fFileBacked && !CWalletDB(strWalletFile).WriteSeedPhrase(data)) {
            return false;
        }

        m_seed_phrase_data = data;
        m_seed_phrase_blob_crypted = false;

        // Keep the scanner's first-key bound at or before the phrase
        // birthday (see LoadSeedPhraseData).
        if (data.nBirthday > 0 && (!nTimeFirstKey || data.nBirthday < nTimeFirstKey)) {
            nTimeFirstKey = data.nBirthday;
        }

        return true;
    }

    // Encrypted wallet: store the blob under the wallet's master keying
    // material, mirroring the treatment of private keys, so that a phrase
    // protected only by a weak (or empty) phrase password is not exposed
    // to anyone holding the encrypted wallet.dat. Requires unlock.
    CSeedPhraseData crypted_data = data;
    const CKeyingMaterial plaintext(data.vchBlob.begin(), data.vchBlob.end());

    if (!EncryptSecretWithMasterKey(plaintext, Hash(data.masterKeyID), crypted_data.vchBlob)) {
        return false;
    }

    if (fFileBacked && !CWalletDB(strWalletFile).WriteCryptedSeedPhrase(crypted_data)) {
        return false;
    }

    m_seed_phrase_data = crypted_data;
    m_seed_phrase_blob_crypted = true;

    // Keep the scanner's first-key bound at or before the phrase birthday
    // (see LoadSeedPhraseData).
    if (data.nBirthday > 0 && (!nTimeFirstKey || data.nBirthday < nTimeFirstKey)) {
        nTimeFirstKey = data.nBirthday;
    }

    return true;
}

bool CWallet::GetSeedPhraseBlob(CKeyingMaterial& blob_out) const
{
    LOCK(cs_wallet);

    if (m_seed_phrase_data.IsNull()) {
        return false;
    }

    if (!m_seed_phrase_blob_crypted) {
        blob_out.assign(m_seed_phrase_data.vchBlob.begin(), m_seed_phrase_data.vchBlob.end());
    } else if (!DecryptSecretWithMasterKey(m_seed_phrase_data.vchBlob,
                                           Hash(m_seed_phrase_data.masterKeyID), blob_out)) {
        return false;
    }

    // The record comes from wallet.dat, and loading it does not check the blob's
    // length (a decrypted blob is as long as the stored ciphertext allows). Refuse
    // a blob that is not one whole enciphered seed rather than hand it on:
    if (blob_out.size() != GRC::Mnemonics::ENCIPHERED_LENGTH) {
        LogPrintf("ERROR: %s: the seed phrase record holds %u bytes, not %u",
                  __func__, blob_out.size(), GRC::Mnemonics::ENCIPHERED_LENGTH);
        blob_out.clear();
        return false;
    }

    return true;
}

std::size_t SweepSwapCount(const std::vector<int64_t>& values, std::size_t select_count,
                           int64_t fee_ceiling)
{
    const std::size_t total = values.size();
    select_count = std::min(select_count, total);

    const auto batch_value = [&](std::size_t swap_count) {
        int64_t value = 0;
        for (std::size_t i = swap_count; i < select_count; ++i) {
            value += values[i];
        }
        for (std::size_t i = total - swap_count; i < total; ++i) {
            value += values[i];
        }
        return value;
    };

    std::size_t swaps = 0;

    while (select_count > 0 && swaps < select_count && select_count + swaps < total
           && batch_value(swaps) <= fee_ceiling)
    {
        ++swaps;
    }

    return swaps;
}

CWallet::SeedPhraseKeyClass CWallet::ClassifySeedPhraseKey(const CKeyID& key_id) const
{
    if (key_id == m_seed_phrase_data.masterKeyID) return SeedPhraseKeyClass::COVERED;

    const auto meta_iter = mapKeyMetadata.find(key_id);

    if (meta_iter == mapKeyMetadata.end() || meta_iter->second.hdKeypath.empty()) {
        return SeedPhraseKeyClass::LEGACY;
    }

    return meta_iter->second.hdMasterKeyID == m_seed_phrase_data.masterKeyID
        ? SeedPhraseKeyClass::COVERED
        : SeedPhraseKeyClass::PRIOR_HD;
}

int64_t CWalletTx::GetTxTime() const
{
    int64_t n = nTimeSmart;
    return n ? n : nTimeReceived;
}

int CWalletTx::GetRequestCount() const
{
    // Returns -1 if it wasn't being tracked
    int nRequests = -1;
    {
        LOCK(pwallet->cs_wallet);
        if (IsCoinBase() || IsCoinStake())
        {
            // Generated block
            if (!hashBlock.IsNull())
            {
                const auto mi = pwallet->mapRequestCount.find(hashBlock);
                if (mi != pwallet->mapRequestCount.end()) {
                    nRequests = mi->second;
                }
            }
        }
        else
        {
            // Did anyone request this transaction?
            const auto mi = pwallet->mapRequestCount.find(GetHash());
            if (mi != pwallet->mapRequestCount.end())
            {
                nRequests = mi->second;

                // How about the block it's in?
                if (nRequests == 0 && !hashBlock.IsNull())
                {
                    const auto mi = pwallet->mapRequestCount.find(hashBlock);
                    if (mi != pwallet->mapRequestCount.end()) {
                        nRequests = mi->second;
                    } else {
                        nRequests = 1; // If it's in someone else's block it must have got out
                    }
                }
            }
        }
    }
    return nRequests;
}


CTxDestination GetCoinstakeDestination(const CWalletTx* wtx,CTxDB& txdb)
{
   // For Coinstakes, extract the address from the input
   for (auto const& txin : wtx->vin)
   {
            COutPoint prevout = txin.prevout;
            CTransaction prev;
            if(txdb.ReadDiskTx(prevout.hash, prev))
            {
                if (prevout.n < prev.vout.size())
                {
                    //Inputs:
                    const CTxOut &vout = prev.vout[prevout.n];
                    CTxDestination address;
                    if (ExtractDestination(vout.scriptPubKey, address))
                    {
                        return address;
                    }
                }
            }
    }
    return CNoDestination();
}


void CWalletTx::GetAmounts(list<COutputEntry>& listReceived, list<COutputEntry>& listSent,
                           int64_t& nFee, string& strSentAccount,
                           const isminefilter& filter) const
{
    nFee = 0;

    listReceived.clear();
    listSent.clear();

    strSentAccount = strFromAccount;

    // This is the same as nDebit > 0, i.e. we sent the transaction.
    bool fIsFromMe = IsFromMe();

    // This will be true if this is a self-transaction.
    bool fIsAllToMe = true;
    for (auto const& txout : vout)
    {
        fIsAllToMe = fIsAllToMe && (pwallet->IsMine(txout) != ISMINE_NO);

        // Once false, no point in continuing.
        if (!fIsAllToMe) break;
    }

    // Used for coinstake rollup.
    int64_t amount = 0;

    bool fIsCoinStake = IsCoinStake();

    // The first output of the coinstake has the same owner as the input.
    bool fIsCoinStakeMine = (fIsCoinStake && pwallet->IsMine(vout[1]) != ISMINE_NO) ? true : false;

    // Compute fee:
    int64_t nDebit = GetDebit(filter);
    // fIsFromMe true means we signed/sent this transaction, we do not record a fee for
    // coinstakes. The fees collected from other transactions in the block are added
    // to the staker's output(s) that are the staker's. Therefore fees only need
    // to be shown for non-coinstake send transactions.
    if (fIsFromMe && !fIsCoinStake)
    {
        int64_t nValueOut = GetValueOut();
        nFee = nDebit - nValueOut;
    }

    // Sent/received.
    for (unsigned int i = 0; i < vout.size(); ++i)
    {
        const CTxOut& txout = vout[i];
        isminetype fIsMine = pwallet->IsMine(txout);
        // Only need to handle txouts if AT LEAST one of these is true:
        //   1) they debit from us (sent)
        //   2) the output is to us (received)
        if (fIsFromMe)
        {
            // If not a coinstake, don't report 'change' txouts. Txouts on change addresses for coinstakes
            // must be reported because a change address itself can stake, and there is no "change" on a
            // coinstake.
            if (!fIsCoinStake && pwallet->IsChange(txout)) continue;
        }
        else
        {
            if (fIsMine == ISMINE_NO) continue;
        }

        CTxDestination address;
        COutputEntry output;

        // Send...

        // If the output is not mine and ((output > 1 and a coinstake and the coinstake input, i.e. output 1, is mine)
        // OR (not a coinstake and nDebit > 0, i.e. a normal send transaction)), add the output as a "sent" entry.
        // We exclude coinstake outputs 0 and 1 from sends, because output 0 is empty and output 1 MUST go back to
        // the staker (i.e. is not a send by definition). Notice that for a normal self-transaction, the send and
        // receive details will be suppressed in this block. There is a separate section to deal with self-transactions
        // below.
        if (fIsMine == ISMINE_NO && ((i > 1 && fIsCoinStakeMine) || (!fIsCoinStake && fIsFromMe)))
        {
            if (!ExtractDestination(txout.scriptPubKey, address))
            {
                if (!txout.scriptPubKey.IsUnspendable())
                {
                    LogPrintf("CWalletTx::GetAmounts: Unknown transaction type found, txid %s",
                              this->GetHash().ToString().c_str());
                }

                address = CNoDestination();
            }

            output = {address, txout.nValue, (int) i};
            listSent.push_back(output);
        }

        // Receive...

        // This first section is for rolling up the entire coinstake into one entry.
        // If a coinstake and the coinstake is mine, add all of the outputs and treat as
        // a received entry, regardless of whether they are mine or not, because sidestakes
        // to addresses not mine will be treated separately.
        if (fIsCoinStakeMine)
        {
            // You can't simply use nCredit here, because we specifically are counting ALL outputs,
            // regardless of whether they are mine or not. This is because instead of doing the coinstake
            // as a single "net" entry, we show the whole coinstake AS IF the entire coinstake were back
            // to the staker, and then create separate "send" entries for the sidestakes out to another
            // address that is not mine.
            amount += txout.nValue;

            // If we are on the last output of the coinstake, then push the net amount.
            if (i == vout.size() - 1)
            {
                // nDebit is the staked principal, resolved through mapWallet by
                // CWallet::GetDebit(const CTxIn&). If the funding transaction is not there -- a
                // wallet restored without a full rescan, or a key imported after the fact -- it
                // reports 0 while IsMine(vout[1]) stays true, and the principal becomes
                // indistinguishable from the reward. Rolling up anyway would report the WHOLE
                // staked principal as a received amount, so omit the entry instead. Only the
                // rollup is suppressed; the per-output branches below are left alone.
                if (nDebit > 0)
                {
                    // We want the destination for the overall coinstake to come from output one,
                    // which also matches the input.
                    ExtractDestination(vout[1].scriptPubKey, address);

                    // For the rolled up coinstake entry, the first output is indicated in the pushed output
                    output = {address, amount - nDebit, 1};
                    listReceived.push_back(output);
                }
                else
                {
                    LogPrint(BCLog::LogFlags::VERBOSE, "%s: coinstake %s: staked input not in the "
                             "wallet; omitting the rolled-up coinstake entry", __func__,
                             this->GetHash().ToString());
                }
            }
        }

        // If this is my output AND the transaction is not from me, then record the output as received.
        //
        // Not for a coinstake we staked: the rollup above owns that accounting, and reporting the
        // outputs here as well would double count. Normally fIsFromMe is true for our own
        // coinstake so this branch is already skipped, but it goes false exactly when the staked
        // input is missing from mapWallet -- the case the rollup guard above declines to net --
        // and then the untouched output value IS the staked principal.
        if (fIsMine != ISMINE_NO && !fIsFromMe && !fIsCoinStakeMine)
        {
            if (!ExtractDestination(txout.scriptPubKey, address) && !txout.scriptPubKey.IsUnspendable())
            {
                LogPrintf("CWalletTx::GetAmounts: Unknown transaction type found, txid %s",
                          this->GetHash().ToString().c_str());
                address = CNoDestination();
            }

            output = {address, txout.nValue, (int) i};
            listReceived.push_back(output);
        }

        // Self-transactions...

        if (fIsFromMe && fIsAllToMe)
        {
            if (!ExtractDestination(txout.scriptPubKey, address))
            {
                if (!txout.scriptPubKey.IsUnspendable())
                {
                    LogPrintf("CWalletTx::GetAmounts: Unknown transaction type found, txid %s",
                              this->GetHash().ToString().c_str());
                }

                address = CNoDestination();
            }

            // For a self-transaction, the output has to be both a send and a receive. Note that an
            // unfortunate side-effect of this solution for self-transaction listing is that the fee
            // will be reported on both the send and receive transactions in the ListTransactions that
            // normally calls this function, but that is better than simply reporting the receive side only
            // of a self-transaction, which is typically what is done.
            //
            // Also, a mixed transaction where some of the outputs are back to oneself, and others are to
            // other addressees, does not qualify here. Those only the output sends will be reported.
            output = {address, txout.nValue, (int) i};
            listSent.push_back(output);
            listReceived.push_back(output);
        }
    }
}

void CWalletTx::GetAccountAmounts(const string& strAccount, int64_t& nReceived,
                                  int64_t& nSent, int64_t& nFee, const isminefilter& filter) const
{
    nReceived = nSent = nFee = 0;

    int64_t allFee;
    string strSentAccount;
    list<COutputEntry> listReceived;
    list<COutputEntry> listSent;
    GetAmounts(listReceived, listSent, allFee, strSentAccount, filter);
    if (strAccount == strSentAccount)
    {
        for (auto const& s : listSent)
            nSent += s.amount;
        nFee = allFee;
    }
    {
        LOCK(pwallet->cs_wallet);
        for (auto const& r : listReceived)
        {
            if (pwallet->mapAddressBook.count(r.destination))
            {
                const auto mi = pwallet->mapAddressBook.find(r.destination);
                if (mi != pwallet->mapAddressBook.end() && mi->second.name == strAccount) {
                    nReceived += r.amount;
                }
            }
            else if (strAccount.empty())
            {
                nReceived += r.amount;
            }
        }
    }
}

void CWalletTx::AddSupportingTransactions(CTxDB& txdb)
{
    vtxPrev.clear();

    const int COPY_DEPTH = 3;
    if (SetMerkleBranch() < COPY_DEPTH)
    {
        vector<uint256> vWorkQueue;
        for (auto const& txin : vin) {
            vWorkQueue.push_back(txin.prevout.hash);
        }

        // This critsect is OK because txdb is already open
        {
            LOCK(pwallet->cs_wallet);
            map<uint256, const CMerkleTx*> mapWalletPrev;
            set<uint256> setAlreadyDone;
            for (unsigned int i = 0; i < vWorkQueue.size(); i++)
            {
                uint256 hash = vWorkQueue[i];
                if (setAlreadyDone.count(hash))
                    continue;
                setAlreadyDone.insert(hash);

                CMerkleTx tx;
                map<uint256, CWalletTx>::const_iterator mi = pwallet->mapWallet.find(hash);
                if (mi != pwallet->mapWallet.end())
                {
                    tx = mi->second;
                    for (auto const& txWalletPrev : mi->second.vtxPrev)
                        mapWalletPrev[txWalletPrev.GetHash()] = &txWalletPrev;
                }
                else if (mapWalletPrev.count(hash))
                {
                    tx = *mapWalletPrev[hash];
                }
                else if (txdb.ReadDiskTx(hash, tx))
                {
                    ;
                }
                else
                {
                    LogPrintf("ERROR: AddSupportingTransactions() : unsupported transaction");
                    continue;
                }

                int nDepth = tx.SetMerkleBranch();
                vtxPrev.push_back(tx);

                if (nDepth < COPY_DEPTH)
                {
                    for (auto const& txin : tx.vin)
                        vWorkQueue.push_back(txin.prevout.hash);
                }
            }
        }
    }

    reverse(vtxPrev.begin(), vtxPrev.end());
}

bool CWalletTx::WriteToDisk(CWalletDB *pwalletdb)
{
    return pwalletdb->WriteTx(GetHash(), *this);
}

// Scan the block chain (starting in pindexStart) for transactions
// from or to us. If fUpdate is true, found transactions that already
// exist in the wallet will be updated.
//
// When -rescan runs, it properly initializes transaction states
// with confirmed block information. We MUST persist these state changes to
// wallet.dat so they survive wallet restarts. Without this, transactions that
// appear during -rescan get lost on the next normal load.
int CWallet::ScanForWalletTransactions(CBlockIndex* pindexStart, bool fUpdate, std::atomic<int>* progress_height)
{
    int ret = 0;

    CBlockIndex* pindex = pindexStart;
    {
        LOCK2(cs_main, cs_wallet);
        CWalletDB walletdb(strWalletFile);

        while (pindex)
        {
            if (progress_height) progress_height->store(pindex->nHeight, std::memory_order_relaxed);

            // no need to read and scan block, if block was created before
            // our wallet birthday (as adjusted for block time variability)
            if (nTimeFirstKey && (pindex->nTime < (nTimeFirstKey - 7200))) {
                pindex = pindex->pnext;
                continue;
            }

            CBlock block;
            ReadBlockFromDisk(block, pindex, Params().GetConsensus());

            // Use TxState-aware version with proper confirmed state
            uint256 block_hash = pindex->GetBlockHash();
            int block_height = pindex->nHeight;

            for (size_t i = 0; i < block.vtx.size(); i++)
            {
                const auto& tx = block.vtx[i];
                CTransactionRef ptx = MakeTransactionRef(tx);
                TxState state = TxStateConfirmed{block_hash, static_cast<int>(i)};

                if (AddToWalletIfInvolvingMe(ptx, state, fUpdate)) {
                    ret++;

                    // Persist confirmed state so it survives restart without -rescan
                    auto it = mapWallet.find(ptx->GetHash());
                    if (it != mapWallet.end()) {
                        CWalletTx& wtx = it->second;
                        wtx.WriteToDisk(&walletdb);
                        LogPrint(BCLog::LogFlags::VERBOSE,
                                "ScanForWalletTransactions: Persisted tx %s with confirmed state (height %d) to wallet.dat",
                                ptx->GetHash().ToString(), block_height);
                    }
                }
            }
            pindex = pindex->pnext;
        }
    }

    if (ret > 0) {
        // AddToWalletIfInvolvingMe was called directly (not via the
        // SyncTransaction path), so no per-tx NotifyTransactionChanged fired
        // for anything found here. Let derived views resynchronize once.
        NotifyTransactionsBulkChanged();
    }

    return ret;
}

// Scan the block chain (starting in pindexStart) for MRC request transactions.
// If fUpdate is true, found transactions that already exist in the wallet will be updated.
// This restores MRC request transactions to the wallet that may have been removed
// do to an overly aggressive ResendWalletTransactions in 5.4.1.0. Note the MRC
// payment transactions were not affected. The change in effective balance due to this
// is very small, since a successful MRC request costs 0.011 GRC.
int CWallet::ScanForMRCRequests(CBlockIndex* pindexStart, CBlockIndex* pindexEnd, bool fUpdate,
                                std::atomic<int>* progress_height)
{
    int ret = 0;

    {
        LOCK2(cs_main, cs_wallet);
        for(CBlockIndex* pindex = pindexStart; pindex && pindex->nHeight < pindexEnd->nHeight;)
        {
            if (progress_height) progress_height->store(pindex->nHeight, std::memory_order_relaxed);

            // no need to read and scan block, if block was created before
            // our wallet birthday (as adjusted for block time variability)
            if (nTimeFirstKey && (pindex->nTime < (nTimeFirstKey - 7200))) {
                pindex = pindex->pnext;
                continue;
            }

            if (pindex->ResearchMRCSubsidy() > 0) {
                // If at pindex there were MRC payment(s), then pindex->pprev there
                // were MRC requests.
                CBlock block;
                ReadBlockFromDisk(block, pindex->pprev, Params().GetConsensus());

                // Use TxState-aware version with proper confirmed state
                uint256 block_hash = pindex->pprev->GetBlockHash();

                for (size_t i = 0; i < block.vtx.size(); i++)
                {
                    const auto& tx = block.vtx[i];
                    if (!tx.GetContracts().empty()
                            && tx.GetContracts()[0].m_type == GRC::ContractType::MRC)
                    {
                        CTransactionRef ptx = MakeTransactionRef(tx);
                        TxState state = TxStateConfirmed{block_hash, static_cast<int>(i)};

                        if (AddToWalletIfInvolvingMe(ptx, state, fUpdate))
                            ret++;
                    }
                }
            }

            pindex = pindex->pnext;
        }
    }
    return ret;
}


void CWallet::ReacceptWalletTransactions()
{
    CTxDB txdb("r");
    bool fRepeat = true;
    bool fAnyUpdated = false;
    while (fRepeat)
    {
        LOCK2(cs_main, cs_wallet);
        fRepeat = false;
        vector<CDiskTxPos> vMissingTx;
        for (auto &item : mapWallet)
        {
            CWalletTx& wtx = item.second;

            CTxIndex txindex;
            bool fTxIndexFound = txdb.ReadTxIndex(wtx.GetHash(), txindex);
            bool fUpdated = false;

            // Resolve unrecognized states first (even spent coinbase/coinstake need migration).
            if (wtx.isUnrecognized()) {
                auto [updated, repeat] = ResolveUnrecognizedTx(wtx, txindex, fTxIndexFound, txdb);
                fUpdated |= updated;
                fRepeat |= repeat;
            }

            // Now we can safely skip spent coinbase/coinstake after their state has been initialized
            if ((wtx.IsCoinBase() && wtx.IsSpent(0)) || (wtx.IsCoinStake() && wtx.IsSpent(1)))
            {
                if (fUpdated) {
                    // But write if we updated the state
                    LogPrint(BCLog::LogFlags::VERBOSE,
                            "ReacceptWalletTransactions: updated tx %s (state type: %d)",
                            wtx.GetHash().ToString(), wtx.GetState().index());
                    wtx.MarkDirty();
                    CWalletDB walletdb(strWalletFile);
                    wtx.WriteToDisk(&walletdb);
                    fAnyUpdated = true;
                }
                continue;
            }

            // Handle transaction based on its current state
            if (wtx.isConfirmed()) {
                auto [updated, repeat] = ValidateConfirmedTx(wtx);
                fUpdated |= updated;
                fRepeat |= repeat;
            }
            else if (wtx.isInMempool()) {
                auto [updated, repeat] = ValidateMempoolTx(wtx, txindex, fTxIndexFound, txdb);
                fUpdated |= updated;
                fRepeat |= repeat;
            }
            else if (wtx.isInactive()) {
                auto [updated, repeat] = RecoverInactiveTx(wtx, txindex, fTxIndexFound);
                fUpdated |= updated;
                fRepeat |= repeat;
            }

            // Update spent tracking from txindex regardless of state
            if (fTxIndexFound) {
                if (txindex.vSpent.size() != wtx.vout.size()) {
                    LogPrintf("ERROR: ReacceptWalletTransactions() : txindex.vSpent.size() %" PRIszu " != wtx.vout.size() %" PRIszu,
                             txindex.vSpent.size(), wtx.vout.size());
                } else {
                    for (unsigned int i = 0; i < txindex.vSpent.size(); i++) {
                        if (wtx.IsSpent(i))
                            continue;
                        if (!txindex.vSpent[i].IsNull() && (IsMine(wtx.vout[i]) != ISMINE_NO)) {
                            wtx.MarkSpent(i);
                            fUpdated = true;
                            vMissingTx.push_back(txindex.vSpent[i]);
                        }
                    }
                }
            }

            if (fUpdated) {
                LogPrint(BCLog::LogFlags::VERBOSE,
                        "ReacceptWalletTransactions: updated tx %s (state type: %d)",
                        wtx.GetHash().ToString(), wtx.GetState().index());
                wtx.MarkDirty();
                CWalletDB walletdb(strWalletFile);
                wtx.WriteToDisk(&walletdb);
                fAnyUpdated = true;
            }
        }
        if (!vMissingTx.empty()) {
            // TODO : optimize this to scan just part of the block chain?
            if (ScanForWalletTransactions(pindexGenesisBlock))
                fRepeat = true;  // Found missing transactions: re-do re-accept.
        }
    }

    if (fAnyUpdated) {
        // The state migrations and MarkSpent calls above bypass the per-tx
        // notification path; let derived views resynchronize once.
        NotifyTransactionsBulkChanged();
    }
}


bool CWalletTx::QueueRelay(CTxDB& txdb, DeferredRelay& relay) const
{
    // Don't relay inactive (abandoned/conflicted) transactions
    if (isInactive()) {
        LogPrint(BCLog::LogFlags::VERBOSE, "RelayWalletTransaction: skipping inactive tx %s",
                 GetHash().ToString().substr(0,10));
        return false;
    }

    for (auto const& tx : vtxPrev)
    {
        if (!(tx.IsCoinBase() || tx.IsCoinStake()))
        {
            uint256 hash = tx.GetHash();
            if (!txdb.ContainsTx(hash))
                relay.AddTransaction((CTransaction)tx, hash);
        }
    }

    if (!(IsCoinBase() || IsCoinStake()))
    {
        uint256 hash = GetHash();
        if (!txdb.ContainsTx(hash))
        {
            LogPrint(BCLog::LogFlags::NOISY, "Relaying wtx %s", hash.ToString().substr(0,10));
            relay.AddTransaction((CTransaction)*this, hash);
        }
    }

    return true;
}

bool CWalletTx::RelayWalletTransaction(CTxDB& txdb)
{
    // Announces when this goes out of scope, which is why the caller must not
    // hold cs_wallet -- see QueueRelay.
    DeferredRelay relay;
    return QueueRelay(txdb, relay);
}

bool CWalletTx::RelayWalletTransaction()
{
    CTxDB txdb("r");
    return RelayWalletTransaction(txdb);
}

unsigned int CWallet::ResendWalletTransactions(bool fForce) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (!fForce)
    {
        // Do this infrequently and randomly to avoid giving away
        // that these are our transactions. Also only do if the wallet
        // is in sync. During initial block loads, etc. using a transferred
        // wallet.dat file, the unconfirmed status of the transactions may not be correct.
        if (IsInitialBlockDownload() || OutOfSyncByAge()) {
            return 0;
        }

        static int64_t nNextTime;
        if ( GetAdjustedTime() < nNextTime)
            return 0;
        bool fFirst = (nNextTime == 0);

        // Choose a random time up to about 10 blocks at target spacing.
        nNextTime =  GetAdjustedTime() + GetRand(GetTargetSpacing(nBestHeight) * 10);
        if (fFirst)
            return 0;

        // Only do it if there's been a new block since last time
        static int64_t nLastTime;
        if (g_nTimeBestReceived < nLastTime)
            return 0;
        nLastTime =  GetAdjustedTime();
    }

    std::map<uint256, CTransaction> to_be_erased;

    unsigned int txns_relayed = 0;
    unsigned int txns_inputs_unavailable = 0;
    unsigned int txns_failed_validation = 0;
    unsigned int txns_erased_from_wallet = 0;
    unsigned int txns_reoffer_refused = 0;
    unsigned int txns_inactive_generated = 0;

    // Inactive transactions to offer back to the mempool, in the chronological
    // order below so a parent goes before its child. Offered once cs_wallet is
    // released: the mempool-added signal takes it again.
    std::vector<CTransaction> to_reoffer;

    CTxDB txdb("r");

    // Declared outside the cs_wallet scope below so the announcements happen
    // once it has unlocked: the relay path takes a peer's cs_inventory, and
    // SendMessages takes cs_inventory and then cs_wallet (#3391). cs_main, which
    // the caller holds throughout, is not part of that cycle -- nothing acquires
    // it under cs_inventory.
    DeferredRelay relay;

    {
        LOCK(cs_wallet);
        // Sort them in chronological order.
        multimap<unsigned int, CWalletTx*> mapSorted;

        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: mapWallet.size() = %u.",
                 __func__,
                 mapWallet.size());

        for (auto &item : mapWallet)
        {
            CWalletTx& wtx = item.second;

            // Resend only if not confirmed AND not in the mainchain AND not in the mempool (this is depth = -1).
            if (!wtx.isConfirmed() && wtx.GetDepthInMainChain() == -1) {
                // An inactive coinbase or coinstake is valid only in its own block, which a reorganization back to it
                // checks again. Nothing below relays one or offers it back to the mempool, and a verdict on it as a
                // loose transaction says nothing about its block, so it is not revalidated: it is counted and passed
                // over.
                if (wtx.state<TxStateInactive>() && (wtx.IsCoinBase() || wtx.IsCoinStake())) {
                    ++txns_inactive_generated;
                    continue;
                }

                // Don't rebroadcast until it's had plenty of time that it should have gotten in already by now.
                // Here we are using time of approximately 5 blocks at target spacing.
                if (fForce || g_nTimeBestReceived - (int64_t)wtx.nTimeReceived > GetTargetSpacing(nBestHeight) * 5)
                    mapSorted.insert(make_pair(wtx.nTimeReceived, &wtx));
            }
        }

        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: Candidate transactions for sending: mapSorted.size() = %u",
                 __func__,
                 mapSorted.size());

        for (auto const &item : mapSorted)
        {
            CWalletTx& wtx = *item.second;

            switch (wtx.RevalidateTransaction(txdb)) {
            case CWalletTx::RevalidateResult::VALID:
                // An inactive transaction is not relayed as it stands (QueueRelay
                // refuses it), but one that is not abandoned is offered back to
                // the mempool below (#3382). Nothing else ever does: the
                // disconnect handler marks every wallet transaction of a
                // disconnected block inactive before the resurrect loop offers
                // it back, and a resurrection refused for a reason that later
                // clears -- an nLockTime the shorter chain has not reached, as
                // an HTLC refund has -- would otherwise stay inactive for good.
                //
                // The mempool decides, so a conflict that is still real keeps it
                // inactive: the input is spent on chain or by a pooled
                // transaction, and replacement is disabled. Abandoned stays
                // terminal, and a coinbase or coinstake is only valid in its
                // block.
                if (const auto* inactive = wtx.state<TxStateInactive>()) {
                    if (!inactive->m_abandoned && !wtx.IsCoinBase() && !wtx.IsCoinStake()) {
                        to_reoffer.push_back(static_cast<const CTransaction&>(wtx));
                    }
                    break;
                }

                if (wtx.QueueRelay(txdb, relay)) {
                    ++txns_relayed;
                }
                break;

            case CWalletTx::RevalidateResult::INPUTS_UNAVAILABLE:
                // Left for a later pass. The transaction is still valid; what is
                // missing is a parent, and relaying that parent here does not
                // bring it back -- QueueRelay only queues an announcement, so the
                // parent is not in the local pool until it is re-accepted or
                // confirms. Erasing would turn that temporary pool condition into
                // a lasting wallet change, and would release the transaction's
                // inputs while peers may still hold it.
                ++txns_inputs_unavailable;
                break;

            case CWalletTx::RevalidateResult::INVALID:
                LogPrintf("WARNING: %s: revalidation failed for transaction %s. Transaction will be "
                          "erased.",
                          __func__,
                          wtx.GetHash().ToString());

                to_be_erased.insert(std::make_pair(wtx.GetHash(), wtx));

                ++txns_failed_validation;
                break;
            }
        }
    }

    // cs_wallet is released. On acceptance the mempool-added signal moves the
    // transaction out of inactive and marks its inputs spent again. Peers saw
    // it in a block, so the unbroadcast entry is Reannounce, as the resurrect
    // loop registers it, and must not open the cancel gate. A refusal leaves
    // it inactive for the next pass; one whose input is a parent re-pooled in
    // this same pass waits for that next pass too, since its revalidation ran
    // before the parent was back.
    for (CTransaction& tx : to_reoffer) {
        CValidationState reoffer_state;
        bool missing_inputs = false;

        if (::AcceptToMemoryPool(mempool, tx, reoffer_state, &missing_inputs)) {
            mempool.AddUnbroadcast(tx.GetHash(), UnbroadcastReason::Reannounce);
            relay.AddTransaction(tx, tx.GetHash());

            LogPrintf("%s: inactive transaction %s re-offered to the mempool and relayed.",
                      __func__, tx.GetHash().ToString());

            ++txns_relayed;
        } else {
            LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: inactive transaction %s not re-offered%s%s",
                     __func__, tx.GetHash().ToString(),
                     missing_inputs ? ": missing inputs" : "",
                     reoffer_state.GetRejectReason().empty() ? "" : ": " + reoffer_state.GetRejectReason());

            ++txns_reoffer_refused;
        }
    }

    // Announce before the erase pass below takes cs_wallet again.
    relay.Flush();

    if (to_be_erased.size()) {
        LogPrint(BCLog::LogFlags::VERBOSE, "WARNING: %s: to_be_erased.size() = %u", __func__, to_be_erased.size());
    }

    // cs_main is held by the caller (see the annotation on this function), so
    // taking cs_wallet here is the canonical order; ReleaseTransactionInputs
    // asserts it, and EraseFromWallet's own LOCK is recursive.
    {
        LOCK(cs_wallet);

        // An own transaction spending an output of one being erased goes with
        // it. It can never confirm once its parent is gone for good, and
        // revalidation cannot say so: its input is simply unresolvable, which
        // is INPUTS_UNAVAILABLE and would keep it -- and any other input it
        // spent, which is still marked spent -- in the wallet indefinitely.
        //
        // The walk reads the spenders from mapWallet, not from mapTxSpends:
        // AbandonTransaction erases an abandoned transaction's rows and the
        // load does not restore them, yet an abandoned transaction can still
        // spend an output of one being erased. The
        // predicate is AbandonTransaction's: unconfirmed and not pooled. The
        // closure is taken before anything is erased.
        std::vector<uint256> todo;
        for (const auto& item : to_be_erased) todo.push_back(item.first);

        while (!todo.empty()) {
            const uint256 erased = todo.back();
            todo.pop_back();

            for (const auto& item : mapWallet) {
                const CWalletTx& spender = item.second;

                if (to_be_erased.count(item.first)
                    || spender.isConfirmed()
                    || mempool.exists(item.first)) {
                    continue;
                }

                const bool spends_erased = std::any_of(spender.vin.begin(), spender.vin.end(),
                    [&](const CTxIn& txin) { return txin.prevout.hash == erased; });

                if (!spends_erased) continue;

                LogPrintf("WARNING: %s: transaction %s spends an output of %s, which is being erased. "
                          "Erasing it too.",
                          __func__,
                          item.first.ToString(),
                          erased.ToString());

                to_be_erased.insert(std::make_pair(item.first, spender));
                todo.push_back(item.first);
            }
        }

        std::unique_ptr<CWalletDB> pwalletdb;
        if (fFileBacked) pwalletdb = std::make_unique<CWalletDB>(strWalletFile);

        for (const auto& wtx : to_be_erased) {

            const CTransaction& tx = wtx.second;

            // Release the inputs BEFORE erasing. EraseFromWallet drops the
            // mapTxSpends rows but leaves the parents' vfSpent bits set, and it is
            // vfSpent -- not mapTxSpends -- that gates coin selection in
            // AvailableCoins. Erasing alone therefore takes the transaction away
            // while keeping the coins it spent locked, until FixSpentCoins runs at
            // startup or via repairwallet.
            //
            // That was survivable while this path only saw transactions that were
            // malformed to begin with. The contract height gates now also send it
            // ones that were perfectly valid when signed and became permanently
            // unmineable afterwards: the ReorganizeChain sweeps abandon those while
            // they are still pooled, but one that has left the pool -- size
            // eviction, or a restart, which reloads through AcceptToMemoryPool and
            // is refused -- arrives here instead. Its owner did nothing to earn
            // locked coins.
            const unsigned int released = ReleaseTransactionInputs(tx, pwalletdb.get());

            if (EraseFromWallet(wtx.first)) {
                LogPrintf("WARNING %s: Erased invalid transaction %s from the wallet, releasing %u input(s).",
                          __func__, wtx.first.ToString(), released);

                ++txns_erased_from_wallet;
            } else {
                LogPrintf("WARNING %s: Unable to erase invalid transaction %s from the wallet.",
                          __func__, wtx.first.ToString());
            }

            NotifyTransactionChanged(this, tx.GetHash(), CT_DELETED);
        }
    }

    LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: %u transactions relayed, %u transactions left for a later pass "
                                       "with inputs not resolvable, %u inactive transactions refused by the "
                                       "mempool, %u inactive coinbase or coinstake transactions passed over, "
                                       "%u transactions failed validation, %u transactions erased from wallet.",
             __func__,
             txns_relayed,
             txns_inputs_unavailable,
             txns_reoffer_refused,
             txns_inactive_generated,
             txns_failed_validation,
             txns_erased_from_wallet);

    return txns_relayed;
}

CWalletTx::RevalidateResult CWalletTx::RevalidateTransaction(CTxDB& txdb) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CTransaction tx = (CTransaction) *this;

    // The checks that never read the inputs run first, as in AcceptToMemoryPool.
    // What they reject is invalid whatever the inputs turn out to be, so
    // an input that cannot be resolved right now must not hide that verdict
    // behind INPUTS_UNAVAILABLE and keep the transaction in the wallet.

    // Redo basic transaction check
    CValidationState check_state;
    if (!CheckTransaction(tx, check_state)) return RevalidateResult::INVALID;

    // At this point we should not be relaying any version 1 transactions, since we are WAY
    // past the block v11 transition, which was also the transition from tx version 1 to 2.
    // Further any version 1 transactions in the wallet that have not been sent MUST be invalid
    // and should be deleted from both the wallet and the mempool.
    if (nVersion == 1 && !(IsCoinBase() || IsCoinStake()) && !txdb.ContainsTx(GetHash())) {
        LogPrintf("WARNING: %s: Invalid unsent version 1 tx %s will be erased from wallet.",
                  __func__,
                  GetHash().ToString()
                  );

        return RevalidateResult::INVALID;
    }

    // As in AcceptToMemoryPool: from V15, judged at the next height, a claim in a
    // transaction that is not a coinbase can never be accepted.
    if (IsV15Enabled(nBestHeight + 1)) {
        for (const auto& contract : tx.GetContracts()) {
            if (contract.m_type == GRC::ContractType::CLAIM) {
                error("%s: claim contract in non-coinbase tx %s", __func__, tx.GetHash().ToString());
                return RevalidateResult::INVALID;
            }
        }
    }

    if (!tx.GetContracts().empty()) {
        int DoS = 0;
        if (!GRC::ValidateContracts(tx, DoS)) {
            error("%s: GRC::ValidateContracts found invalid contract in tx %s", __func__, tx.GetHash().ToString());
            return RevalidateResult::INVALID;
        }
    }

    // Do a subset of the AcceptToMemoryPool transaction checks. Here we are going to check and see if the inputs exist
    // and also do the vanilla contract checks, which need them.
    MapPrevTx mapInputs;
    map<uint256, CTxIndex> mapUnused;
    bool fInvalid = false;
    CValidationState wallet_state;
    if (!FetchInputs(tx, wallet_state, txdb, mapUnused, false, false, mapInputs, fInvalid))
    {
        if (fInvalid) {
            error("%s: FetchInputs found invalid tx %s", __func__, tx.GetHash().ToString());
            return RevalidateResult::INVALID;
        }

        // Not a verdict on this transaction: an input is in neither the
        // transaction index nor the mempool. The usual cause is a parent that
        // left the pool with it -- a size eviction takes the descendants too --
        // and that resolves again once the parent is re-pooled or confirmed.
        // FetchInputs' disk-read failure lands here as well, and says nothing
        // about this transaction either.
        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: inputs of tx %s are not resolvable right now",
                 __func__,
                 tx.GetHash().ToString());

        return RevalidateResult::INPUTS_UNAVAILABLE;
    }

    if (!tx.GetContracts().empty()) {
        // As in AcceptToMemoryPool: this asks whether the transaction is still
        // relayable, so the height that matters is the block it would enter, not
        // the one already connected.
        if (!CheckContracts(tx, wallet_state, mapInputs, pindexBest->nHeight + 1)) {
            error("%s: CheckContracts found invalid contract in tx %s", __func__, tx.GetHash().ToString());
            return RevalidateResult::INVALID;
        }
    }

    return RevalidateResult::VALID;
}




//////////////////////////////////////////////////////////////////////////////
//
// Actions
//

// Override to use m_state instead of legacy hashBlock/nIndex.
// Falls back to CMerkleTx for TxStateUnrecognized (backward compat during migration).
int CWalletTx::GetDepthInMainChainINTERNAL(CBlockIndex* &pindexRet) const
{
    if (const auto* conf = std::get_if<TxStateConfirmed>(&m_state)) {
        // Confirmed: look up block by hash from m_state
        auto mi = mapBlockIndex.find(conf->m_confirmed_block_hash);
        if (mi == mapBlockIndex.end())
            return 0;

        CBlockIndex* pindex = mi->second;
        if (!pindex || !pindex->IsInMainChain())
            return 0;

        pindexRet = pindex;
        return pindexBest->nHeight - pindex->nHeight + 1;
    }

    if (std::holds_alternative<TxStateInMempool>(m_state)) {
        // In mempool: depth 0 (GetDepthInMainChain will keep it as 0
        // since mempool.exists() will return true)
        return 0;
    }

    if (std::holds_alternative<TxStateInactive>(m_state)) {
        // Inactive (abandoned/conflicted): depth 0 here, which
        // GetDepthInMainChain will convert to -1 (not in mempool either)
        return 0;
    }

    // TxStateUnrecognized: fall back to legacy hashBlock/nIndex behavior
    // for backward compatibility during wallet migration
    return CMerkleTx::GetDepthInMainChainINTERNAL(pindexRet);
}

int64_t CWallet::GetBalance() const
{
    int64_t nTotal = 0;
    {
        LOCK2(cs_main, cs_wallet);
        for (map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
        {
            const CWalletTx* pcoin = &it->second;
            if (pcoin->IsTrusted() && (pcoin->IsConfirmed() || pcoin->fFromMe))
                nTotal += pcoin->GetAvailableCredit();
        }
    }

    return nTotal;
}

int64_t CWallet::GetUnconfirmedBalance() const
{
    int64_t nTotal = 0;
    {
        LOCK2(cs_main, cs_wallet);
        for (map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
        {
            const CWalletTx* pcoin = &it->second;
            if (!IsFinalTx(*pcoin) || (!pcoin->IsConfirmed() && !pcoin->fFromMe && pcoin->IsInMainChain())) {
                nTotal += pcoin->GetAvailableCredit();
            }
        }
    }
    return nTotal;
}

int64_t CWallet::GetImmatureBalance() const
{
    int64_t nTotal = 0;
    {
        LOCK2(cs_main, cs_wallet);
        for (map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
        {
            const CWalletTx& pcoin = it->second;
            if (pcoin.IsCoinBase() && pcoin.GetBlocksToMaturity() > 0 && pcoin.IsInMainChain()) {
                nTotal += GetCredit(pcoin);
            }
        }
    }
    return nTotal;
}

CWallet::Balances CWallet::GetBalances() const
{
    // GetBalance(), GetStake(), GetUnconfirmedBalance() and GetImmatureBalance()
    // each walk the whole of mapWallet, and look the depth up again inside
    // IsTrusted(), IsConfirmed(), IsInMainChain() and GetBlocksToMaturity():
    // three or four lookups for an ordinary transaction and five to seven for a
    // coinstake, over four walks. This is one walk and one lookup, the same approach
    // AvailableCoinsForStaking() takes. (A transaction of ours less than three
    // blocks deep still pays for the dependency walk in IsTrusted(), which looks
    // the depth up again for itself and each parent it reaches; there are
    // normally only a few such transactions.) The conditions below are those four
    // functions' conditions with the depth substituted, and must be kept in step
    // with them; the wallet tests compare the two on every kind of transaction.
    Balances totals;

    LOCK2(cs_main, cs_wallet);
    for (const auto& entry : mapWallet)
    {
        const CWalletTx& wtx = entry.second;

        // An ordinary transaction counts only through its available credit (the
        // stake and immature totals take generated transactions only), so one
        // with none -- every output of ours spent, which is most of an old
        // wallet, or none of them ours, as in a send -- adds nothing and need
        // not pay for the depth lookup.
        if (!wtx.IsCoinBase() && !wtx.IsCoinStake() && wtx.GetAvailableCredit() == 0) continue;

        const int depth = wtx.GetDepthInMainChain();
        const int blocks_to_maturity = wtx.GetBlocksToMaturity(depth);
        const bool in_main_chain = depth > 0; // IsInMainChain()
        const bool confirmed = depth >= 10;   // IsConfirmed()

        if (wtx.IsTrusted(depth) && (confirmed || wtx.fFromMe)) {
            totals.balance += wtx.GetAvailableCredit(blocks_to_maturity, true);
        }

        if (!IsFinalTx(wtx) || (!confirmed && !wtx.fFromMe && in_main_chain)) {
            totals.unconfirmed += wtx.GetAvailableCredit(blocks_to_maturity, true);
        }

        // Nonzero only for a coinbase or coinstake, so these two are exclusive.
        if (blocks_to_maturity > 0 && in_main_chain) {
            if (wtx.IsCoinStake()) totals.stake += GetCredit(wtx);
            if (wtx.IsCoinBase()) totals.immature += GetCredit(wtx);
        }
    }

    return totals;
}

// populate vCoins with vector of spendable COutputs
void CWallet::AvailableCoins(vector<COutput>& vCoins, bool fOnlyConfirmed, const CCoinControl *coinControl, bool fIncludeStakedCoins) const
{
    vCoins.clear();

    {
        LOCK2(cs_main, cs_wallet);
        for (map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
        {
            const CWalletTx* pcoin = &it->second;
            int nDepth = pcoin->GetDepthInMainChain();

            if (!fIncludeStakedCoins) {
                if (!IsFinalTx(*pcoin)) {
                    continue;
                }

                if (fOnlyConfirmed && !pcoin->IsTrusted()) {
                    continue;
                }

                if ((pcoin->IsCoinBase() || pcoin->IsCoinStake()) && pcoin->GetBlocksToMaturity() > 0) {
                    continue;
                }

                if (nDepth < 0) {
                    continue;
                }
            }
            else
            {
				if (nDepth < 1) {
                    continue;
                }
            }

            for (unsigned int i = 0; i < pcoin->vout.size(); i++)
			{
                isminetype mine = IsMine(pcoin->vout[i]);
                // Preserve historical behavior when no coinControl is supplied
                // (include anything we have any interest in). When coinControl
                // is supplied, restrict to spendable unless the caller opts in
                // to watch-only via fAllowWatchOnly.
                bool mine_ok = coinControl
                    ? ((mine & ISMINE_SPENDABLE)
                        || ((mine & ISMINE_WATCH_ONLY) && coinControl->fAllowWatchOnly))
                    : (mine != ISMINE_NO);
                if ((!(pcoin->IsSpent(i)) && mine_ok && pcoin->vout[i].nValue >= nMinimumInputValue &&
                     (!coinControl || !coinControl->HasSelected() || coinControl->IsSelected(it->first, i))) ||
                    (fIncludeStakedCoins && pcoin->IsCoinStake() && pcoin->GetBlocksToMaturity() > 0 && pcoin->GetDepthInMainChain() > 0)) {
                    vCoins.push_back(COutput(pcoin, i, nDepth));
                }
            }
        }
    }
}

// A lock must be taken on cs_main before calling this function.
void CWallet::AvailableCoinsForStaking(vector<StakeCandidate>& vCoins, unsigned int nSpendTime, int64_t& balance_out,
                                       bool fMiner) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{

    vCoins.clear();
    {
        LOCK(cs_wallet);

        std::string function = __func__;
        function += ": ";

        unsigned int transactions = 0;
        unsigned int txns_w_avail_outputs = 0;

        for (const auto& it : mapWallet)
        {
            const CWalletTx* pcoin = &it.second;

            // Track number of transactions processed for instrumentation purposes.
            ++transactions;

            // Unspent outputs of ours first. The check is cheap, and most transactions in an old wallet have none, so
            // they never pay for the depth lookup below.
            std::vector<unsigned int> possible_outputs;
            for (unsigned int i = 0; i < pcoin->vout.size(); ++i)
            {
                if (!(pcoin->IsSpent(i))
                        && (IsMine(pcoin->vout[i]) != ISMINE_NO)
                        && pcoin->vout[i].nValue > 0)
                {
                    possible_outputs.push_back(i);
                }
            }

            if (possible_outputs.empty()) continue;

            // The depth lookup also yields the confirming block, whose time the kernel hash commits to.
            CBlockIndex* pindex_confirmed = nullptr;
            const int nDepth = pcoin->GetDepthInMainChain(pindex_confirmed);

            // Do the balance computation here after the GetDepthInMainChain() call.
            // This avoids the expensive IsTrusted() and IsConfirmed() calls in the GetBalance() function, which each
            // have a call to GetDepthInMainChain(). We also want to use a slightly different standard for the balance
            // calculation here, to include recently staked amounts. The number here should be equal or very close to
            // the "Total" field on the GUI overview screen. This is the proper number to use to be able to do the
            // efficiency calculations.
            //
            // A transaction outside the main chain counts only from the mempool: AreDependenciesConfirmed() refuses
            // one at depth -1. AcceptToMemoryPool refuses a coinstake, so one at depth -1 is outside the main chain,
            // normally because its block was orphaned. Its outputs cannot be spent unless a reorganization connects
            // that block again, and once the block is disconnected the output it staked counts through its own
            // transaction.
            if (!(nDepth > 0 || (pcoin->fFromMe && pcoin->AreDependenciesConfirmed()))) continue;

            for (const unsigned int i : possible_outputs)
            {
                balance_out += pcoin->vout[i].nValue;
            }

            // The minimum stake age runs from the time of the block that confirmed the output, as CheckProofOfStakeV8
            // checks it. An output with no main-chain confirming block cannot stake and is dropped by the depth checks
            // below.
            if (pindex_confirmed && pindex_confirmed->GetBlockTime() + nStakeMinAge > nSpendTime) continue;

            // We avoid GetBlocksToMaturity(), because that also calls GetDepthInMainChain(), so the older code,
            // to get nDepth, still had to call GetDepthInMainChain(), so that meant it was called twice for EVERY
            // every transaction in the wallet. Wasteful.
            int blocks_to_maturity = 0;

            // If coinbase or coinstake, blocks_to_maturity must be 0. (This means a minimum depth of
            // nCoinbaseMaturity + 10. Skipped under -regtest so the genesis premine can be staked
            // at height 1 without bootstrap blocks; the same shortcut lives in
            // CMerkleTx::GetBlocksToMaturity().
            if ((pcoin->IsCoinBase() || pcoin->IsCoinStake()) && !Params().IsMockableChain())
            {
                blocks_to_maturity = std::max(0, (nCoinbaseMaturity + 10) - nDepth);

                if (blocks_to_maturity > 0) continue;
            }
            // If regular transaction, then must be at depth of 1 or more.
            else
            {
                if (nDepth < 1) continue;
            }

            // Both paths above require a depth of 1 or more, which always sets pindex_confirmed. This only guards the
            // dereference below.
            if (!pindex_confirmed) continue;

            bool available_output = false;

            for (const unsigned int i : possible_outputs)
            {
                // We need to respect the nMinimumInputValue parameter and include only those outputs that pass.
                if (pcoin->vout[i].nValue >= nMinimumInputValue)
                {
                    vCoins.push_back({pcoin, i, pindex_confirmed->nTime});
                    available_output = true;
                }
            }

            // If the transaction has one or more available outputs that have passed the requirements,
            // increment the counter.
            if (available_output) ++txns_w_avail_outputs;
        }

        // Only the staking thread owns the "miner" timer label -- it is created by
        // StakeMiner's loop (miner.cpp) and does not exist otherwise. This function
        // is also reached from the estimated-time-to-stake / net-weight path
        // (gridcoin/staking/difficulty.cpp), which the GUI polls, and there the
        // lookup misses and MilliTimer warns on every call.
        if (fMiner) g_timer.GetElapsedTime(function
                               + "transactions = "
                               + ToString(transactions)
                               + ", txns_w_avail_outputs = "
                               + ToString(txns_w_avail_outputs)
                               + ", balance = "
                               + ToString(balance_out)
                               , "miner");
    }
}

static void ApproximateBestSubset(vector<pair<int64_t, pair<const CWalletTx*,unsigned int> > >vValue, int64_t nTotalLower, int64_t nTargetValue,
                                  vector<char>& vfBest, int64_t& nBest, int iterations = 1000)
{
    vector<char> vfIncluded;

    vfBest.assign(vValue.size(), true);
    nBest = nTotalLower;

    FastRandomContext rng;

    for (int nRep = 0; nRep < iterations && nBest != nTargetValue; nRep++)
    {
        vfIncluded.assign(vValue.size(), false);
        int64_t nTotal = 0;
        bool fReachedTarget = false;
        for (int nPass = 0; nPass < 2 && !fReachedTarget; nPass++)
        {
            for (unsigned int i = 0; i < vValue.size(); i++)
            {
                //The solver here uses a randomized algorithm,
                //the randomness serves no real security purpose but is just
                //needed to prevent degenerate behavior and it is important
                //that the rng fast. We do not use a constant random sequence,
                //because there may be some privacy improvement by making
                //the selection random.
                if (nPass == 0 ? rng.randbool() : !vfIncluded[i])
                {
                    nTotal += vValue[i].first;
                    vfIncluded[i] = true;
                    if (nTotal >= nTargetValue)
                    {
                        fReachedTarget = true;
                        if (nTotal < nBest)
                        {
                            nBest = nTotal;
                            vfBest = vfIncluded;
                        }
                        nTotal -= vValue[i].first;
                        vfIncluded[i] = false;
                    }
                }
            }
        }
    }
}

// ppcoin: total coins staked (non-spendable until maturity)
int64_t CWallet::GetStake() const
{
    int64_t nTotal = 0;
    LOCK2(cs_main, cs_wallet);
    for (map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
    {
        const CWalletTx* pcoin = &it->second;
        if (pcoin->IsCoinStake() && pcoin->GetBlocksToMaturity() > 0 && pcoin->GetDepthInMainChain() > 0) {
            nTotal += CWallet::GetCredit(*pcoin);
        }
    }
    return nTotal;
}

int64_t CWallet::GetNewMint() const
{
    int64_t nTotal = 0;
    LOCK2(cs_main, cs_wallet);
    for (map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); ++it)
    {
        const CWalletTx* pcoin = &it->second;
        if (pcoin->IsCoinStake() && pcoin->GetBlocksToMaturity() > 0 && pcoin->GetDepthInMainChain() > 0) {
            nTotal += CWallet::GetCredit(*pcoin);
        }
    }
    return nTotal;
}

// This comparator is needed since std::sort alone cannot sort COutput
struct smallestcoincomp
{
    bool operator() (const COutput a, const COutput b)
    {
        const CWalletTx* acoin = a.tx;
        const CWalletTx* bcoin = b.tx;

        return (acoin->vout[a.i].nValue < bcoin->vout[b.i].nValue);
    }
};

bool CWallet::SelectCoinsMinConf(int64_t nTargetValue, unsigned int nSpendTime, int nConfMine, int nConfTheirs, vector<COutput> vCoins, set<pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64_t& nValueRet) const
{
    setCoinsRet.clear();
    nValueRet = 0;

    // List of values less than target
    pair<int64_t, pair<const CWalletTx*,unsigned int> > coinLowestLarger;
    coinLowestLarger.first = std::numeric_limits<int64_t>::max();
    coinLowestLarger.second.first = nullptr;
    vector<pair<int64_t, pair<const CWalletTx*,unsigned int> > > vValue;
    int64_t nTotalLower = 0;

    Shuffle(vCoins.begin(), vCoins.end(), FastRandomContext());

    for (auto output : vCoins)
    {
        const CWalletTx *pcoin = output.tx;

        if (output.nDepth < (pcoin->IsFromMe() ? nConfMine : nConfTheirs))
            continue;

        int i = output.i;

        // Follow the timestamp rules
        if (pcoin->nTime > nSpendTime)
            continue;

        int64_t n = pcoin->vout[i].nValue;

        pair<int64_t,pair<const CWalletTx*,unsigned int> > coin = make_pair(n,make_pair(pcoin, i));

        if (n == nTargetValue)
        {
            setCoinsRet.insert(coin.second);
            nValueRet += coin.first;
            return true;
        }
        else if (n < nTargetValue + CENT)
        {
            vValue.push_back(coin);
            nTotalLower += n;
        }
        else if (n < coinLowestLarger.first)
        {
            coinLowestLarger = coin;
        }
    }

    if (nTotalLower == nTargetValue)
    {
        for (unsigned int i = 0; i < vValue.size(); ++i)
        {
            setCoinsRet.insert(vValue[i].second);
            nValueRet += vValue[i].first;
        }
        return true;
    }

    if (nTotalLower < nTargetValue)
    {
        if (coinLowestLarger.second.first == nullptr) {
            return false;
        }
        setCoinsRet.insert(coinLowestLarger.second);
        nValueRet += coinLowestLarger.first;
        return true;
    }

    // Solve subset sum by stochastic approximation
    sort(vValue.rbegin(), vValue.rend(), CompareValueOnly());
    vector<char> vfBest;
    int64_t nBest;

    ApproximateBestSubset(vValue, nTotalLower, nTargetValue, vfBest, nBest, 1000);
    if (nBest != nTargetValue && nTotalLower >= nTargetValue + CENT)
        ApproximateBestSubset(vValue, nTotalLower, nTargetValue + CENT, vfBest, nBest, 1000);

    // If we have a bigger coin and (either the stochastic approximation didn't find a good solution,
    //                                   or the next bigger coin is closer), return the bigger coin
    if (coinLowestLarger.second.first &&
        ((nBest != nTargetValue && nBest < nTargetValue + CENT) || coinLowestLarger.first <= nBest))
    {
        setCoinsRet.insert(coinLowestLarger.second);
        nValueRet += coinLowestLarger.first;
    }
    else {
        for (unsigned int i = 0; i < vValue.size(); i++)
            if (vfBest[i])
            {
                setCoinsRet.insert(vValue[i].second);
                nValueRet += vValue[i].first;
            }

        if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE) && gArgs.GetBoolArg("-printpriority"))
        {
            //// debug print
            LogPrintf("SelectCoins() best subset: ");
            for (unsigned int i = 0; i < vValue.size(); i++)
                if (vfBest[i])
                    LogPrintf("%s ", FormatMoney(vValue[i].first));
            LogPrintf("total %s", FormatMoney(nBest));
        }
    }

    return true;
}

bool CWallet::SelectSmallestCoins(int64_t nTargetValue, unsigned int nSpendTime, int nConfMine, int nConfTheirs, vector<COutput> vCoins, set<pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64_t& nValueRet) const
{
    setCoinsRet.clear();
    nValueRet = 0;

    sort(vCoins.begin(), vCoins.end(), smallestcoincomp());

    for (auto output : vCoins) {
        const CWalletTx* const pcoin = output.tx;

        if (output.nDepth < (pcoin->IsFromMe() ? nConfMine : nConfTheirs)) {
            continue;
        }

        // Follow the timestamp rules
        if (pcoin->nTime > nSpendTime) {
            continue;
        }

        setCoinsRet.emplace(pcoin, output.i);
        nValueRet += pcoin->vout[output.i].nValue;

        if (nValueRet >= nTargetValue) {
            return true;
        }
    }

    return false;
}

//! \brief Upper bound on the number of inputs the contract-tx "smallest coins
//! first" selection may accumulate before falling back to normal target-based
//! selection. Derived from MAX_STANDARD_TX_SIZE with headroom reserved for the
//! contract payload(s), the burn/change outputs and per-tx overhead, using a
//! conservative per-P2PKH-input serialized-size estimate. Keeps a large burn on
//! a fragmented wallet from producing a non-standard (>MAX_STANDARD_TX_SIZE)
//! transaction (issue #3120).
static constexpr unsigned int CONTRACT_TX_INPUT_HEADROOM_BYTES = 20000;
static constexpr unsigned int CONTRACT_TX_BYTES_PER_INPUT = 200;
static_assert(MAX_STANDARD_TX_SIZE > CONTRACT_TX_INPUT_HEADROOM_BYTES,
              "contract-tx input headroom must be smaller than the standard tx size, "
              "otherwise the unsigned budget subtraction underflows into an enormous bound");
static const size_t MAX_CONTRACT_TX_SMALLEST_COIN_INPUTS =
    (MAX_STANDARD_TX_SIZE - CONTRACT_TX_INPUT_HEADROOM_BYTES) / CONTRACT_TX_BYTES_PER_INPUT;

bool CWallet::SelectCoins(int64_t nTargetValue, unsigned int nSpendTime, set<pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64_t& nValueRet, const CCoinControl* coinControl, bool contract) const
{
    vector<COutput> vCoins;
    AvailableCoins(vCoins, true, coinControl, false);

    // coin control -> return all selected outputs (we want all selected to go into the transaction for sure)
    if (coinControl && coinControl->HasSelected())
    {
        for (auto const& out : vCoins)
        {
            nValueRet += out.tx->vout[out.i].nValue;
            setCoinsRet.insert(make_pair(out.tx, out.i));
        }
        return (nValueRet >= nTargetValue);
    }

    if (contract) {
        LogPrint(BCLog::LogFlags::ESTIMATEFEE, "INFO %s: Contract is included so SelectContractCoins will be used.", __func__);

        // vCoins is not used again in this branch, so move it in to avoid copying
        // a potentially large coin vector (the fragmented-wallet case #3120 targets).
        return SelectContractCoins(nTargetValue, nSpendTime, std::move(vCoins), setCoinsRet, nValueRet);
    }

    return (SelectCoinsMinConf(nTargetValue, nSpendTime, 1, 10, vCoins, setCoinsRet, nValueRet) ||
            SelectCoinsMinConf(nTargetValue, nSpendTime, 1, 1, vCoins, setCoinsRet, nValueRet)  ||
            SelectCoinsMinConf(nTargetValue, nSpendTime, 0, 1, vCoins, setCoinsRet, nValueRet));
}

bool CWallet::SelectContractCoins(int64_t nTargetValue, unsigned int nSpendTime, vector<COutput> vCoins,
                                  set<pair<const CWalletTx*,unsigned int> >& setCoinsRet, int64_t& nValueRet) const
{
    // Prefer consuming the smallest UTXOs for contract transactions (dust
    // consolidation), but bound the input count. On a heavily-fragmented wallet
    // -- normal for a long-running staker -- a contract carrying a non-trivial
    // burn (e.g. registerpool's 100 GRC) would otherwise sweep thousands of tiny
    // inputs and push the transaction past MAX_STANDARD_TX_SIZE, so
    // CreateTransaction rejects it ("tx size ... greater than standard").
    const bool funded =
        SelectSmallestCoins(nTargetValue, nSpendTime, 1, 10, vCoins, setCoinsRet, nValueRet) ||
        SelectSmallestCoins(nTargetValue, nSpendTime, 1, 1, vCoins, setCoinsRet, nValueRet)  ||
        SelectSmallestCoins(nTargetValue, nSpendTime, 0, 1, vCoins, setCoinsRet, nValueRet);

    // Smallest-first funds the target iff the eligible coins sum to at least it;
    // if it cannot, neither can the target-based selection over the same coins
    // and confirmation tiers, so report the shortfall directly rather than
    // repeating the work.
    if (!funded) {
        return false;
    }

    // Funded within a standard-tx-safe input budget: keep the smallest-first set.
    if (setCoinsRet.size() <= MAX_CONTRACT_TX_SMALLEST_COIN_INPUTS) {
        return true;
    }

    // Funded, but the smallest-first set is too large for a standard transaction.
    // Fall back to the normal target-based selection, which picks a near-minimal
    // input set exactly as an ordinary send does (issue #3120).
    LogPrint(BCLog::LogFlags::ESTIMATEFEE,
             "INFO %s: smallest-coin selection needs %u inputs (over the standard-tx budget of %u); "
             "falling back to target-based coin selection.",
             __func__, static_cast<unsigned int>(setCoinsRet.size()),
             static_cast<unsigned int>(MAX_CONTRACT_TX_SMALLEST_COIN_INPUTS));

    // Discard the oversized smallest-coin selection before the fallback.
    setCoinsRet.clear();
    nValueRet = 0;

    return (SelectCoinsMinConf(nTargetValue, nSpendTime, 1, 10, vCoins, setCoinsRet, nValueRet) ||
            SelectCoinsMinConf(nTargetValue, nSpendTime, 1, 1, vCoins, setCoinsRet, nValueRet)  ||
            SelectCoinsMinConf(nTargetValue, nSpendTime, 0, 1, vCoins, setCoinsRet, nValueRet));
}

/* Select coins from wallet for staking
//
// All wallet based information to be checked here and sent to miner as requested by this function
// 1) Check if we have a balance
// 2) Check if we have a balance after the reserve is applied to consider staking with
// 3) Check if we have coins eligible to stake
// 4) Iterate through the wallet of stakable utxos and return them to miner if we can stake with them
//
// Formula Stakable = ((SPENDABLE - RESERVED) > UTXO)
*/
bool CWallet::SelectCoinsForStaking(unsigned int nSpendTime, std::vector<StakeCandidate>& vCoinsRet,
                                    GRC::MinerStatus::ErrorFlags& not_staking_error,
                                    int64_t& balance_out,
                                    bool fMiner) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    std::string function = __func__;
    function += ": ";

    vector<StakeCandidate> vCoins;

    // The balance is now calculated INSIDE of AvailableCoinsForStaking while iterating through wallet map
    // and reported back out to maintain compatibility with overall MinerStatus fields, which all are retained
    // but some really not necessary, and also provide the miner with the balance for staking efficiency calculations.
    // It may seem odd to reverse the flow from the original code, but the original code called the GetBalance()
    // function under the impression that call was cheap. It is not. It iterates through the entire wallet map to
    // compute the balance to do the cutoff at the balance level here. Old wallets can have 100000 transactions or more,
    // most of which are spent. For example, a testnet wallet used as a sidestaking target had 210000 map entries.
    // If the cutoff at the balance level passes then the old code went to AvailableCoinsForStaking, where we went
    // through the map AGAIN. Silly. Just go through the map once, do all of the required work there, and then get
    // the balance_out as a by-product.
    // For that 210000 transaction wallet, all of these changes have reduced the time in the miner loop from >750 msec
    // down to < 450 msec.
    AvailableCoinsForStaking(vCoins, nSpendTime, balance_out, fMiner);

    int64_t BalanceToConsider = balance_out;

    // Check if we have a spendable balance. (This is not strictly necessary but retained for legacy purposes.)
    if (BalanceToConsider <= 0)
    {
        if (fMiner) not_staking_error = GRC::MinerStatus::NO_COINS;

        return false;
    }
    // Check if we have a balance to stake with after the reserve is applied. (This is not strictly necessary
    // but retained for legacy purposes.)
    BalanceToConsider -= nReserveBalance;

    if (BalanceToConsider <= 0)
    {
        if (fMiner) not_staking_error = GRC::MinerStatus::ENTIRE_BALANCE_RESERVED;

        return false;
    }

    if (LogInstance().WillLogCategory(BCLog::LogFlags::MINER) && fMiner)
        LogPrintf("SelectCoinsForStaking: Balance considered for staking %.8f", BalanceToConsider / (double) COIN);

    // These two blocks below comprise the only truly required test. The others above are maintained for legacy purposes.
    if (vCoins.empty())
    {
        if (fMiner) not_staking_error = GRC::MinerStatus::NO_MATURE_COINS;

        return false;
    }

    // Iterate through the wallet of stakable utxos and return them to miner if we can stake with them. I would like
    // to get rid of this iteration too, but unfortunately, we need the computed balance for the test.
    vCoinsRet.clear();

    for (const StakeCandidate& candidate : vCoins)
    {
        const CWalletTx *pcoin = candidate.tx;
        const unsigned int i = candidate.n;

        // If the Spendable balance is more then utxo value it is classified as able to stake
        if (BalanceToConsider >= pcoin->vout[i].nValue)
        {
            if (LogInstance().WillLogCategory(BCLog::LogFlags::MINER) && fMiner)
            {
                LogPrintf("SelectCoinsForStaking: UTXO=%s (BalanceToConsider=%.8f >= Value=%.8f)",
                          pcoin->GetHash().ToString(),
                          BalanceToConsider / (double) COIN,
                          pcoin->vout[i].nValue / (double) COIN);
            }

            vCoinsRet.push_back(candidate);
        }
     }

    // Check if we have any utxos to send back at this point and if not the reasoning behind this
    if (vCoinsRet.empty())
    {
        if (fMiner) not_staking_error = GRC::MinerStatus::NO_UTXOS_AVAILABLE_DUE_TO_RESERVE;

        return false;
    }

    // See AvailableCoinsForStaking: the "miner" label exists only while StakeMiner
    // is cycling. fMiner is false on the difficulty/ETTS path.
    if (fMiner) g_timer.GetTimes(function + "select loop", "miner");

    // Randomize the vector order to keep PoS truly a roll of dice in which utxo has a chance to stake first
    if (fMiner)
    {
        Shuffle(vCoinsRet.begin(), vCoinsRet.end(), FastRandomContext());
    }

    if (fMiner) g_timer.GetTimes(function + "shuffle", "miner");

    return true;
}

bool CWallet::FundTransaction(CTransaction& tx, int64_t& nFeeRet, int& nChangePosInOut,
                              std::string& strFailReason, const CCoinControl* coinControl)
{
    std::vector<std::pair<CScript, int64_t>> vecSend;

    // Collect existing outputs
    for (const auto& txOut : tx.vout)
    {
        vecSend.push_back(std::make_pair(txOut.scriptPubKey, txOut.nValue));
    }

    // Seed the wallet tx with the input transaction's nTime. Post-F3
    // CTransaction fields are const, so we build an initializer via
    // CMutableTransaction and construct CWalletTx from the resulting
    // CTransaction.
    CMutableTransaction mtxInit;
    mtxInit.nTime = tx.nTime;
    CWalletTx wtx(this, CTransaction(std::move(mtxInit)));
    CReserveKey reservekey(this);

    if (!CreateTransaction(vecSend, wtx, reservekey, nFeeRet, nChangePosInOut, coinControl))
    {
        strFailReason = "Insufficient funds or unable to create transaction";
        return false;
    }

    // Keep the change key so it isn't returned to the pool and reused by
    // another transaction before the caller broadcasts this one.
    reservekey.KeepKey();

    // Post-F3 CTransaction fields are const — copy through a CMutableTransaction
    // and reassign. Strip signatures so the caller gets an unsigned funded tx.
    CMutableTransaction mtxOut(tx);
    mtxOut.vin = wtx.vin;
    mtxOut.vout = wtx.vout;
    for (auto& txin : mtxOut.vin)
    {
        txin.scriptSig = CScript();
    }
    tx = CTransaction(std::move(mtxOut));

    return true;
}

std::optional<std::vector<int64_t>> SubtractFromOutputs(const std::vector<std::pair<CScript, int64_t>>& vecSend,
                                                        const std::set<size_t>& subtract_fee_outputs,
                                                        int64_t deduction)
{
    if (subtract_fee_outputs.empty() || *subtract_fee_outputs.rbegin() >= vecSend.size()) {
        return std::nullopt;
    }

    std::vector<int64_t> amounts;
    amounts.reserve(vecSend.size());

    for (const auto& s : vecSend) {
        amounts.push_back(s.second);
    }

    const int64_t outputs = static_cast<int64_t>(subtract_fee_outputs.size());

    for (const size_t index : subtract_fee_outputs) {
        amounts[index] -= deduction / outputs;
    }

    amounts[*subtract_fee_outputs.begin()] -= deduction % outputs;

    for (const size_t index : subtract_fee_outputs) {
        if (amounts[index] <= 0) {
            return std::nullopt;
        }
    }

    return amounts;
}

int64_t MessageBurnAmount(const CTransaction& tx)
{
    if (!tx.vContracts.empty() && tx.vContracts[0].m_type == GRC::ContractType::MESSAGE) {
        return tx.vContracts[0].RequiredBurnAmount();
    }

    return 0;
}

//! How many passes the automated beacon renewal's build may make at a fee that
//! is not its minimum before it is refused. A renewal settles in two or three.
static constexpr int MAX_RENEWAL_FEE_PASSES = 8;

bool CWallet::CreateTransaction(const vector<pair<CScript, int64_t> >& vecSend, set<pair<const CWalletTx*,unsigned int>>& setCoins_in,
                                CWalletTx& wtxNew, CReserveKey& reservekey, int64_t& nFeeRet, int& nChangePosRet,
                                const CCoinControl* coinControl, bool change_back_to_input_address,
                                int64_t nEnforcedMinFee, const StakingKeyAccess* renewal_access,
                                const std::set<size_t>& subtract_fee_outputs)
{
    int64_t nValueOut = 0;
    int64_t message_fee = 0;
    set<pair<const CWalletTx*,unsigned int>> setCoins_out;

    bool provided_coin_set = !setCoins_in.empty();

    for (auto const& s : vecSend)
    {
        if (nValueOut < 0)
            return error("%s: invalid output value: %" PRId64, __func__, nValueOut);
        nValueOut += s.second;
    }

    if (vecSend.empty() || nValueOut < 0)
        return error("%s: invalid output value: %" PRId64, __func__, nValueOut);

    // Add the burn fee for a transaction with a custom user message:
    message_fee = MessageBurnAmount(wtxNew);
    nValueOut += message_fee;

    // "Subtract fee from amount": the listed outputs pay the fee and the message
    // burn between them (SubtractFromOutputs), so the inputs need cover only the
    // amounts in vecSend and the sender is debited exactly those. That target
    // does not move with the fee, which is what lets one selection serve every
    // pass of the loop below.
    const bool subtract_fee = !subtract_fee_outputs.empty();

    // Never for the automated beacon renewal: its outputs and its burn are fixed
    // (GRC::IsRenewalShape() below). No caller passes both, so a call that does
    // is refused.
    if (subtract_fee && renewal_access) {
        return error("%s: outputs to subtract the fee from given with the renewal's access", __func__);
    }

    if (subtract_fee && *subtract_fee_outputs.rbegin() >= vecSend.size()) {
        return error("%s: output %u to subtract the fee from is out of range (%u outputs)",
                     __func__, *subtract_fee_outputs.rbegin(), vecSend.size());
    }

    wtxNew.BindWallet(this);

    {
        LOCK2(cs_main, cs_wallet);

        // The staking-only restriction, enforced where every spend must pass
        // rather than at each entry point that remembers to ask.
        //
        // All five CreateTransaction overloads funnel here, so this covers the
        // RPC surface, the GUI's interfaces::Wallet path, voting, contracts and
        // PSGT alike. It was previously checked only by EnsureWalletIsUnlocked,
        // SendMoney and two sites in rawtransaction.cpp, which left the
        // interface send path unguarded: a GUI send while unlocked for staking
        // only was built, signed and committed. CreateCoinStake does NOT build
        // through here, so staking itself is unaffected.
        //
        // Inside the lock, not at function entry. GetUnlockScope() takes and
        // releases cs_KeyStore, so a check made before this LOCK2 could pass on
        // a fully unlocked wallet that another thread then locks and re-unlocks
        // staking-only -- Unlock() takes cs_wallet, so holding it here is what
        // makes the check and the signing atomic with respect to that. It still
        // precedes nFeeRet below, which the caller's failure branch may read.
        //
        // It guards BUILDING; committing is covered by the callers' lock, not by
        // a second check. Every path that commits holds cs_wallet from the build
        // through CommitTransaction -- SendMoney and SendContractTx since #3389,
        // and WalletImpl::sendCoins and the RPCs that commit directly under
        // their own cs_main and cs_wallet scope -- so a narrowing cannot land
        // between building and committing. The GUI's fee dialog sits outside that scope: sendCoins
        // returns without committing, and the re-invocation after the user
        // accepts rebuilds the transaction, passing this check again.
        //
        // So a re-check at commit would add nothing, and authorisation belongs
        // at the START of an operation anyway: a send that was permitted when it
        // began should finish. It would also need the renewal's access threaded
        // through commit.
        //
        // The automated beacon renewal's access is the one exception. What it
        // may build is fixed below: its shape is checked before anything is
        // signed, and it is signed through the staking accessor.
        //
        // Asked as "may this thread use the keys", so a capability scope open
        // on the calling thread lets its operation build on a wallet unlocked
        // for staking only, and nothing else does. A locked wallet is refused
        // here too, where before it failed at the first signature.
        if (!CanUseKeys() && !renewal_access) {
            return error("%s: the wallet's keys may not be used: it is locked, or unlocked for staking only "
                         "with no capability for this operation", __func__);
        }

        // The renewal signs through the staking accessor, which reaches the keys
        // while the wallet is unlocked for staking only. Every other build signs
        // with the wallet's own keys.
        std::optional<StakingSigningProvider> renewal_signer;

        if (renewal_access) {
            renewal_signer.emplace(*this, *renewal_access);
        }

        const SigningProvider& signer = renewal_signer
            ? static_cast<const SigningProvider&>(*renewal_signer)
            : static_cast<const SigningProvider&>(*this);

        // What the renewal's shape is checked against: the CPID of this node's
        // own researcher, which cannot change while cs_main is held, and the
        // burn its contracts require.
        const GRC::CpidOption renewal_cpid = renewal_access ? GRC::Researcher::Get()->Id().TryCpid() : std::nullopt;
        CAmount renewal_burn = 0;

        if (renewal_access) {
            for (const auto& contract : wtxNew.vContracts) {
                renewal_burn += contract.RequiredBurnAmount();
            }
        }

        // txdb must be opened before the mapWallet lock
        CTxDB txdb("r");
        {
            // The caller can enforce a fee above the normal size-based fee (e.g. splitunspent's
            // per-piece fee). The while loop below only ever raises nFeeRet, so the enforced
            // minimum is preserved.
            //
            // The renewal pays the minimum fee for its size, which the loop works
            // out from nothing.
            nFeeRet = renewal_access ? 0 : max(nTransactionFee, nEnforcedMinFee);

            // Whether setCoins_out holds the selection a subtract-fee transaction keeps.
            bool subtract_fee_coins_selected = false;

            // The renewal's coins once a pass has paid more than their minimum
            // fee, and the passes it has made at a fee that was not the minimum
            // (both below).
            set<pair<const CWalletTx*,unsigned int>> renewal_coins;
            int renewal_fee_passes = 0;

            while (true)
            {
                CMutableTransaction mtx;
                mtx.nTime = wtxNew.nTime;
                mtx.nVersion = wtxNew.nVersion;
                mtx.vContracts = wtxNew.vContracts;

                wtxNew.fFromMe = true;

                // With subtract_fee the outputs pay the fee and burn, so the
                // inputs need cover only the amounts in vecSend.
                int64_t nTotalValue = subtract_fee ? nValueOut - message_fee : nValueOut + nFeeRet;

                // What this pass pays out, the burn included. Less than nValueOut
                // by the fee and burn taken from the outputs when subtract_fee.
                int64_t nValuePaid = nValueOut;

                // vouts to the payees
                if (subtract_fee)
                {
                    const std::optional<std::vector<int64_t>> amounts =
                        SubtractFromOutputs(vecSend, subtract_fee_outputs, nFeeRet + message_fee);

                    if (!amounts) {
                        return error("%s: the fee and burn, %s, would use up an amount they are to come out of",
                                     __func__, FormatMoney(nFeeRet + message_fee));
                    }

                    nValuePaid = message_fee;

                    for (size_t i = 0; i < vecSend.size(); ++i) {
                        mtx.vout.emplace_back((*amounts)[i], vecSend[i].first);
                        nValuePaid += (*amounts)[i];
                    }
                }
                else
                {
                    for (auto const& s : vecSend)
                        mtx.vout.emplace_back(s.second, s.first);
                }

                // Add the burn fee for a transaction with a custom user message:
                if (message_fee > 0)
                {
                    mtx.vout.emplace_back(message_fee, CScript() << OP_RETURN);
                }

                int64_t nValueIn = 0;

                // If provided coin set is empty, choose coins to use.
                if (!provided_coin_set && subtract_fee_coins_selected)
                {
                    // A subtract-fee transaction keeps its first selection: the
                    // target has not moved, and choosing again could only change
                    // the input set, and with it the size the fee was raised for.
                    for (const auto& coin : setCoins_out)
                    {
                        nValueIn += coin.first->vout[coin.second].nValue;
                    }
                }
                else if (!provided_coin_set && renewal_coins.empty())
                {
                    setCoins_out.clear();

                    // If the transaction contains a contract, we want to select the
                    // smallest UTXOs available:
                    //
                    // TODO: make this configurable for users that wish to avoid the
                    // privacy issues caused by lumping inputs into one transaction.
                    //
                    const bool contract = (!coinControl || !coinControl->HasSelected())
                        && !wtxNew.vContracts.empty()
                        && wtxNew.vContracts[0].m_type != GRC::ContractType::MESSAGE;

                    // Notice that setCoins_out is that set PRODUCED by SelectCoins. Tying this to the input
                    // parameter of CreateTransaction was a major bug here before. It is now separated.
                    if (!SelectCoins(nTotalValue, mtx.nTime, setCoins_out, nValueIn, coinControl, contract)) {
                        return error("%s: Failed to select coins", __func__);
                    }

                    subtract_fee_coins_selected = subtract_fee;

                    if (LogInstance().WillLogCategory(BCLog::LogFlags::ESTIMATEFEE))
                    {
                        CAmount setcoins_total = 0;

                        for (const auto& output: setCoins_out)
                        {
                            setcoins_total += output.first->vout[output.second].nValue;
                        }

                        LogPrintf("INFO %s: Just after SelectCoins: "
                                 "nTotalValue = %s, nValueIn = %s, nValuePaid = %s, setCoins total = %s.",
                                  __func__,
                                  FormatMoney(nTotalValue),
                                  FormatMoney(nValueIn),
                                  FormatMoney(nValuePaid),
                                  FormatMoney(setcoins_total));
                    }

                }
                else if (!provided_coin_set)
                {
                    // The renewal's coins, kept from an earlier pass.
                    setCoins_out = renewal_coins;

                    for (auto const& input : setCoins_out)
                    {
                        nValueIn += input.first->vout[input.second].nValue;
                    }
                }
                else
                {
                    // Add up input value for the provided set of coins.
                    for (auto const& input : setCoins_in)
                    {
                        int64_t nCredit = input.first->vout[input.second].nValue;
                        nValueIn += nCredit;
                    }
                }

                // With subtract_fee this is the inputs less the amounts in vecSend,
                // the same on every pass: a rise in the fee comes out of the outputs.
                int64_t nChange = nValueIn - nValuePaid - nFeeRet;

                // Note: In the case where CreateTransaction is called with a provided input set of coins,
                // if the nValueIn of those coins is sufficient to cover the minimum nTransactionFee that starts
                // the while loop, it will pass the first iteration. If the size of the transaction causes the nFeeRet
                // to elevate and a second pass shows that the nValueOut + required fee is greater than that available
                // i.e. negative change, then the loop is exited with an error. The reasoning for this is that
                // in the case of no provided coin set, SelectTransaction above will be given the chance to modify its
                // selection to cover the increased fees, hopefully converging on an appropriate solution. In the case
                // of a provided set of inputs, that set is immutable for this transaction, so no point in continuing.
                // The renewal's kept coins are fixed in the same way.
                if ((provided_coin_set || !renewal_coins.empty()) && nChange < 0)
                {
                    return error("%s: Total value of inputs, %s, cannot cover the transaction fees of %s. "
                                 "CreateTransaction aborted.",
                                 __func__,
                                 FormatMoney(nValueIn),
                                 FormatMoney(nFeeRet));
                }

                LogPrint(BCLog::LogFlags::ESTIMATEFEE, "INFO %s: Before CENT test: nValueIn = %s, nValuePaid = %s, "
                        "nChange = %s, nFeeRet = %s.",
                         __func__,
                         FormatMoney(nValueIn),
                         FormatMoney(nValuePaid),
                         FormatMoney(nChange),
                         FormatMoney(nFeeRet));

                // if sub-cent change is required, the fee must be raised to at least GetBaseFee
                // or until nChange becomes zero
                // NOTE: this depends on the exact behaviour of GetMinFee
                //
                // Not with subtract_fee: there the change is the sender's untouched
                // remainder, and moving part of it into the fee would debit the sender
                // more than the amounts entered. The fee check below raises the fee
                // out of the outputs instead.
                if (!subtract_fee && nFeeRet < GetBaseFee(CTransaction(mtx)) && nChange > 0 && nChange < CENT)
                {
                    int64_t nMoveToFee = min(nChange, GetBaseFee(CTransaction(mtx)) - nFeeRet);
                    nChange -= nMoveToFee;
                    nFeeRet += nMoveToFee;

                    LogPrint(BCLog::LogFlags::ESTIMATEFEE, "INFO %s: After CENT limit adjustment: nChange = %s, "
                             "nFeeRet = %s",
                             __func__,
                             FormatMoney(nChange),
                             FormatMoney(nFeeRet));
                }

                if (nChange > 0)
                {
                    // Fill a vout to ourself
                    // TODO : pass in scriptChange instead of reservekey so
                    // change transaction isn't always pay-to-bitcoin-address
                    CScript scriptChange;

                    // coin control: send change to custom address
                    if (coinControl && !std::get_if<CNoDestination>(&coinControl->destChange)) {
                        LogPrintf("INFO: %s: Setting custom change address: %s", __func__,
                                  EncodeDestination(coinControl->destChange));

                        scriptChange.SetDestination(coinControl->destChange);
                    } else { // no coin control
                        // The renewal sends its change back to an input's address
                        // as well, so that it draws no key from the pool.
                        if (change_back_to_input_address || renewal_access) { // send change back to an existing input address
                            CTxDestination change_address;

                            if (!setCoins_out.empty()) {
                                // Select the first input with a valid address as the change address. This seems as good
                                // a choice as any, and is the fastest.
                                for (const auto& input : setCoins_out) {
                                    const CScript& input_script = input.first->vout[input.second].scriptPubKey;

                                    if (ExtractDestination(input_script, change_address)) {
                                        // The renewal's change goes back to the very script the coin was paid
                                        // to, as its fixed shape requires (GRC::IsRenewalShape()). For a coin
                                        // paid to a public key, which a coinstake makes, that is not the script
                                        // of the address the key has.
                                        if (renewal_access) {
                                            scriptChange = input_script;
                                        } else {
                                            scriptChange.SetDestination(change_address);
                                        }

                                        break;
                                    }
                                }

                                LogPrintf("INFO: %s: Sending change to input address %s", __func__,
                                          EncodeDestination(change_address));
                            }
                        } else { // send change to newly generated address
                            //  Note: We use a new key here to keep it from being obvious which side is the change.
                            //  The drawback is that by not reusing a previous key, the change may be lost if a
                            //  backup is restored, if the backup doesn't have the new private key for the change.
                            //  If we reused the old key, it would be possible to add code to look for and
                            //  rediscover unknown transactions that were written with keys of ours to recover
                            //  post-backup change.

                            // Reserve a new key pair from key pool
                            CPubKey vchPubKey;
                            if (!reservekey.GetReservedKey(vchPubKey))
                            {
                                LogPrintf("Keypool ran out, please call keypoolrefill first");
                                return false;
                            }

                            scriptChange.SetDestination(vchPubKey.GetID());
                        }
                    }

                    // Insert change output at random position in the transaction:
                    int nChangeInsertPos = GetRand<int>(mtx.vout.size());
                    mtx.vout.insert(mtx.vout.begin() + nChangeInsertPos, CTxOut(nChange, scriptChange));
                    nChangePosRet = nChangeInsertPos;
                }
                else
                {
                    reservekey.ReturnKey();
                    nChangePosRet = -1;
                }

                // The provided inputs, or else the ones SelectCoins chose.
                const set<pair<const CWalletTx*,unsigned int>>& coins = provided_coin_set ? setCoins_in : setCoins_out;

                for (auto const& coin : coins)
                {
                    mtx.vin.push_back(CTxIn(coin.first->GetHash(),coin.second));
                }

                // The renewal's fixed shape, checked before anything is signed.
                // Its fee is the minimum for the size the transaction will have
                // once signed, so a build at another fee goes round again at that
                // one.
                //
                // A build at a lower fee selects again, as the check after
                // signing does for every other build. A build at a higher fee
                // keeps its coins, which pay their own minimum: a selection for
                // a larger amount can take fewer coins than one for a smaller
                // amount did (past the input count a standard transaction
                // allows, a contract's selection falls back from the smallest
                // coins to the fewest), so selecting again could go back and
                // forth. The passes are bounded all the same, and a renewal that
                // does not settle on its minimum is refused below.
                if (renewal_access)
                {
                    const std::optional<CAmount> renewal_fee = GRC::RenewalMinimumFee(mtx, *this);

                    if (renewal_fee && nFeeRet != *renewal_fee && ++renewal_fee_passes <= MAX_RENEWAL_FEE_PASSES)
                    {
                        if (nFeeRet > *renewal_fee)
                        {
                            renewal_coins = coins;
                        }

                        nFeeRet = *renewal_fee;
                        continue;
                    }

                    if (!renewal_cpid || !GRC::IsRenewalShape(mtx, *renewal_cpid, renewal_burn, nFeeRet, *this))
                    {
                        return error("%s: renewal transaction not in the permitted shape", __func__);
                    }
                }

                // Sign on the mutable transaction while it's still live.
                // Post-F3, CTransaction fields are const, so signing can
                // only happen via CMutableTransaction. The copy-back to
                // wtxNew's CTransaction base class happens after all
                // signing is complete.
                int nIn = 0;
                for (auto const& coin : coins)
                {
                    if (!SignSignature(signer, *coin.first, mtx, nIn++))
                    {
                        return error("%s: Failed to sign tx", __func__);
                    }
                }

                // Copy the signed mutable transaction into the CWalletTx base.
                // We overwrite only the CTransaction base-class slice so
                // CWalletTx/CMerkleTx members (mapValue, vOrderForm, etc.) are
                // preserved. After this, mtx is moved-from; do not use it.
                static_cast<CTransaction&>(wtxNew) = CTransaction(std::move(mtx));

                // Limit size
                unsigned int nBytes = ::GetSerializeSize(static_cast<const CTransaction&>(wtxNew), SER_NETWORK, PROTOCOL_VERSION);
                if (nBytes >= MAX_STANDARD_TX_SIZE) {
                    return error("%s: tx size %d greater than standard %d", __func__, nBytes, MAX_STANDARD_TX_SIZE);
                }

                // Check that enough fee is included. The renewal's minimum fee was
                // taken at the largest size its signatures can have, so this check
                // passes it as built.
                int64_t nPayFee = renewal_access ? 0 : nTransactionFee * (1 + (int64_t)nBytes / 1000);
                int64_t nMinFee = GetMinFee(wtxNew, 1000, GMF_SEND, nBytes);

                LogPrint(BCLog::LogFlags::ESTIMATEFEE, "INFO %s: nTransactionFee = %s, nBytes = %" PRId64 ", nPayFee = %s"
                         ", nMinFee = %s, nFeeRet = %s.",
                         __func__,
                         FormatMoney(nTransactionFee),
                         nBytes,
                         FormatMoney(nPayFee),
                         FormatMoney(nMinFee),
                         FormatMoney(nFeeRet));

                if (nFeeRet < max(nPayFee, nMinFee))
                {
                    nFeeRet = max(nPayFee, nMinFee);
                    continue;
                }

                LogPrint(BCLog::LogFlags::ESTIMATEFEE, "INFO %s: FINAL nValueIn = %s, nChange = %s, nTransactionFee = %s,"
                         " nBytes = %" PRId64 ", nPayFee = %s, nMinFee = %s, nFeeRet = %s.",
                         __func__,
                         FormatMoney(nValueIn),
                         FormatMoney(nChange),
                         FormatMoney(nTransactionFee),
                         nBytes,
                         FormatMoney(nPayFee),
                         FormatMoney(nMinFee),
                         FormatMoney(nFeeRet));

                // Fill vtxPrev by copying from previous transactions vtxPrev
                wtxNew.AddSupportingTransactions(txdb);
                wtxNew.fTimeReceivedIsTxTime = true;

                break;
            }
        }
    }
    return true;
}

bool CWallet::CreateTransaction(const vector<pair<CScript, int64_t> >& vecSend, CWalletTx& wtxNew, CReserveKey& reservekey,
    int64_t& nFeeRet, int& nChangePosRet, const CCoinControl* coinControl, bool change_back_to_input_address,
    const StakingKeyAccess* renewal_access, const std::set<size_t>& subtract_fee_outputs)
{
    // Initialize setCoins empty to let CreateTransaction choose via SelectCoins...
    set<pair<const CWalletTx*,unsigned int>> setCoins;

    return CreateTransaction(vecSend, setCoins, wtxNew, reservekey, nFeeRet, nChangePosRet, coinControl,
                             change_back_to_input_address, /*nEnforcedMinFee=*/0, renewal_access,
                             subtract_fee_outputs);
}

bool CWallet::CreateTransaction(const vector<pair<CScript, int64_t> >& vecSend, CWalletTx& wtxNew, CReserveKey& reservekey,
    int64_t& nFeeRet, const CCoinControl* coinControl, bool change_back_to_input_address,
    const StakingKeyAccess* renewal_access, const std::set<size_t>& subtract_fee_outputs)
{
    int nChangePosRet = -1;
    return CreateTransaction(vecSend, wtxNew, reservekey, nFeeRet, nChangePosRet, coinControl,
                             change_back_to_input_address, renewal_access, subtract_fee_outputs);
}

bool CWallet::CreateTransaction(const vector<pair<CScript, int64_t> >& vecSend, set<pair<const CWalletTx*,unsigned int>>& setCoins,
    CWalletTx& wtxNew, CReserveKey& reservekey, int64_t& nFeeRet, const CCoinControl* coinControl, bool change_back_to_input_address,
    int64_t nEnforcedMinFee)
{
    int nChangePosRet = -1;
    return CreateTransaction(vecSend, setCoins, wtxNew, reservekey, nFeeRet, nChangePosRet, coinControl, change_back_to_input_address,
                             nEnforcedMinFee);
}




bool CWallet::CreateTransaction(CScript scriptPubKey, int64_t nValue, CWalletTx& wtxNew, CReserveKey& reservekey,
                                int64_t& nFeeRet, const CCoinControl* coinControl, bool change_back_to_input_address)
{
    vector< pair<CScript, int64_t> > vecSend;
    vecSend.push_back(make_pair(scriptPubKey, nValue));
    return CreateTransaction(vecSend, wtxNew, reservekey, nFeeRet, coinControl, change_back_to_input_address);
}

// Call after CreateTransaction unless you want to abort
bool CWallet::CommitTransaction(CWalletTx& wtxNew, CReserveKey& reservekey, DeferredRelay* relay)
{
    if (GetDevbuildCripple())
    {
        return error("CommitTransaction(): Development build restrictions in effect");
    }
    {
        LOCK2(cs_main, cs_wallet);
        LogPrint(BCLog::LogFlags::VERBOSE, "CommitTransaction:\n%s", wtxNew.ToString());
        {
            // This is only to keep the database open to defeat the auto-flush for the
            // duration of this scope.  This is the only place where this optimization
            // maybe makes sense; please don't do it anywhere else.
            CWalletDB* pwalletdb = fFileBacked ? new CWalletDB(strWalletFile, "r+") : nullptr;

            // Take key pair from key pool so it won't be used again
            reservekey.KeepKey();

            // Set state to mempool BEFORE AddToWallet to avoid dual initialization
            // This prevents AddToWallet from triggering expensive CTxDB lookups
            // for unrecognized state, since we know this tx will go to mempool
            wtxNew.SetTxState(TxStateInMempool{});

            // Add tx to wallet, because if it has change it's also ours,
            // otherwise just for transaction history.
            AddToWallet(wtxNew, pwalletdb);

            // Mark old coins as spent
            set<CWalletTx*> setCoins;
            for (auto const& txin : wtxNew.vin)
            {
                CWalletTx &coin = mapWallet[txin.prevout.hash];
                coin.BindWallet(this);
                coin.MarkSpent(txin.prevout.n);
                coin.WriteToDisk(pwalletdb);
                NotifyTransactionChanged(this, coin.GetHash(), CT_UPDATED);
            }

            if (fFileBacked)
                delete pwalletdb;
        }

        // Track how many getdata requests our transaction gets
        mapRequestCount[wtxNew.GetHash()] = 0;

        // Broadcast
        CValidationState state;
        if (!::AcceptToMemoryPool(mempool, wtxNew, state, nullptr))
        {
            const uint256 hash = wtxNew.GetHash();
            LogPrintf("CommitTransaction() : Error: Transaction %s not valid: %s",
                      hash.ToString(), state.GetRejectReason());

            // The send is already recorded and its inputs marked spent above, and
            // the caller tells the user it failed. Abandon it: the resend pass
            // then never offers it to peers, the abandoned state survives a
            // restart, and its inputs go back to coin selection, except one that
            // another wallet transaction that still stands, the pool or the chain
            // also spends.
            unsigned int inputs_released = 0;
            if (AbandonTransaction(hash, &inputs_released)) {
                LogPrintf("CommitTransaction(): abandoned %s, releasing %u input(s).",
                          hash.ToString(), inputs_released);
            }
            return false;
        }

        // Locally originated: register for rebroadcast until we see the network
        // pick it up, and so it survives a restart (see CTxMemPool::m_unbroadcast).
        //
        // Registered before the announcement below rather than after it, which is
        // also the more correct order: a peer that getdatas the transaction the
        // instant it is announced now finds the entry and clears it, instead of
        // racing the registration and leaving it parked until the next sweep.
        mempool.AddUnbroadcast(wtxNew.GetHash());
    }

    // The announcement happens with THIS function's cs_main/cs_wallet guard
    // released, because the relay path takes a peer's cs_inventory while
    // SendMessages takes cs_inventory and then cs_wallet (#3391). Reading wtxNew
    // here is not a cs_wallet access: AddToWallet above inserted a COPY into
    // mapWallet, so wtxNew remains the caller's own object and the inactive check
    // reads the state this function just set.
    //
    // Releasing this guard is NOT sufficient on its own, though. A caller may
    // still hold cs_wallet across this call -- WalletImpl::sendCoins does, for
    // the whole of its send scope -- and then announcing here would put the
    // announcement back under the wallet lock. Such callers pass their own queue,
    // which outlives their guard, and this function only fills it.
    if (relay) {
        CTxDB txdb("r");
        wtxNew.QueueRelay(txdb, *relay);
    } else {
        wtxNew.RelayWalletTransaction();
    }

    return true;
}




string CWallet::SendMoney(CScript scriptPubKey, int64_t nValue, CWalletTx& wtxNew, DeferredRelay* relay)
{
    // A caller that passes no relay still gets its announcement deferred: this
    // one is declared before the lock below, so it flushes after the lock is
    // released (#3391). Relaying under cs_wallet would be safe (the lock rule on
    // CConnman::ForEachNode, #3443), but there is no reason to hold the wallet
    // across the broadcast.
    DeferredRelay own_relay;

    // Held across the whole send -- the scope checks, the build and the commit --
    // so a narrowing to staking-only (RestrictToStakingOnly takes cs_wallet) waits
    // for an in-flight send to finish instead of landing between building and
    // committing it (#3389). cs_main first is the canonical order, and both are
    // recursive, so callers that already hold them are unaffected.
    LOCK2(cs_main, cs_wallet);

    CReserveKey reservekey(this);
    // Initialised: the failure branch below reads it, and CreateTransaction can
    // return before seeding it.
    int64_t nFeeRequired = 0;

    if (IsLocked())
    {
        string strError = _("Error: Wallet locked, unable to create transaction  ");
        LogPrintf("SendMoney() : %s", strError);
        return strError;
    }
    // After the lock check, so this refuses a wallet unlocked for staking only
    // unless a capability scope is open on this thread.
    if (!CanUseKeys())
    {
        string strError = _("Error: Wallet unlocked for staking only, unable to create transaction.");
        LogPrintf("SendMoney() : %s", strError);
        return strError;
    }
    // 12-9-2015 Ensure user has confirmed balance before sending coins

    if (!CreateTransaction(scriptPubKey, nValue, wtxNew, reservekey, nFeeRequired))
    {
        string strError;
        if (nValue + nFeeRequired > GetBalance())
            strError = strprintf(_("Error: This transaction requires a transaction fee of at least %s because of its amount, complexity, or use of recently received funds  "), FormatMoney(nFeeRequired));
        else
            strError = _("Error: Transaction creation failed  ");
        LogPrintf("SendMoney() : %s", strError);
        return strError;
    }

    if (!CommitTransaction(wtxNew, reservekey, relay ? relay : &own_relay))
        return _("Error: The transaction was rejected.  This might happen if some of the coins in your wallet were already spent, such as if you used a copy of wallet.dat and coins were spent in the copy but not marked as spent here.");

    return "";
}

string CWallet::SendMoneyToDestination(const CTxDestination& address, int64_t nValue, CWalletTx& wtxNew,
                                       DeferredRelay* relay)
{
    // Check amount
    if (nValue <= 0)        return _("Invalid amount");

    if (nValue + nTransactionFee > GetBalance())
        return _("Insufficient funds");

    // Parse Bitcoin address
    CScript scriptPubKey;
    scriptPubKey.SetDestination(address);

    return SendMoney(scriptPubKey, nValue, wtxNew, relay);
}


DBErrors CWallet::LoadWallet(bool& fFirstRunRet)
{
    if (!fFileBacked)
        return DB_LOAD_OK;
    fFirstRunRet = false;
    DBErrors nLoadWalletRet = CWalletDB(strWalletFile,"cr+").LoadWallet(this);
    if (nLoadWalletRet == DB_NEED_REWRITE)
    {
        if (CDB::Rewrite(strWalletFile, "\x04pool"))
        {
            LOCK(cs_wallet);
            setKeyPool.clear();
            // Note: can't top-up keypool here, because wallet is locked.
            // User will be prompted to unlock wallet the next operation
            // that requires a new key.
        }
    }

    // A wallet that loaded with errors it can live with, such as a key record that cannot be
    // read, goes on as one that loaded: it is used, so it needs its flush thread and its id.
    if (nLoadWalletRet != DB_LOAD_OK && nLoadWalletRet != DB_NONCRITICAL_ERROR)
        return nLoadWalletRet;
    {
        LOCK(cs_wallet);

        // A first run is a wallet file that holds no key, no master key record and no default
        // key. The default key does not decide it alone, because -salvagewallet writes the keys
        // back without it, and init makes a new HD master key in a wallet in its first run.
        std::set<CKeyID> keys;
        GetKeys(keys);

        fFirstRunRet = !vchDefaultKey.IsValid() && keys.empty() && mapMasterKeys.empty();
    }

    // Mint a persistent per-wallet UUID on first load if absent, for the
    // multiprocess identity handshake (fingerprints *which wallet* a node serves).
    // Skipped on mockable chains (regtest), whose wallet DB is not persisted -- a
    // fresh UUID every restart would false-trip the GUI's identity binding. Not
    // secret, not key-derived; a write failure just leaves it empty (identity is
    // then reported as "unavailable" and the GUI skips binding).
    if (m_wallet_uuid.empty() && !Params().IsMockableChain())
    {
        std::vector<unsigned char> uuid(16);
        GetStrongRandBytes(uuid);
        if (CWalletDB(strWalletFile).WriteWalletUuid(uuid)) {
            m_wallet_uuid = std::move(uuid);
        } else {
            LogPrintf("%s: WARNING: could not persist wallet UUID; multiprocess "
                      "identity binding is disabled for this wallet", __func__);
        }
    }

    NewThread(ThreadFlushWalletDB, &strWalletFile);

    LogPrintf("LoadWallet: started wallet flush thread.");

    return nLoadWalletRet;
}



DBErrors CWallet::ZapWalletTx(std::vector<CWalletTx>& vWtx)
{
    if (!fFileBacked)
        return DB_LOAD_OK;
    DBErrors nZapWalletTxRet = CWalletDB(strWalletFile,"cr+").ZapWalletTx(this, vWtx);
    if (nZapWalletTxRet == DB_NEED_REWRITE)
    {
        if (CDB::Rewrite(strWalletFile, "\x04pool"))
        {
            LOCK(cs_wallet);
            setKeyPool.clear();
            // Note: can't top-up keypool here, because wallet is locked.
            // User will be prompted to unlock wallet the next operation
            // that requires a new key.
        }
    }

    if (nZapWalletTxRet != DB_LOAD_OK)
        return nZapWalletTxRet;

    return DB_LOAD_OK;
}



bool CWallet::CanBookAddress(const CTxDestination& address)
{
    return !IsPostQuantumDestination(address) || IsV16Enabled(sigscheme::NextBlockHeight());
}

bool CWallet::SetAddressBookName(const CTxDestination& address, const string& strName)
{
    if (!CanBookAddress(address)) {
        LogPrintf("%s: %s is not booked: an address of this form is booked once the chain reaches block "
                  "version 16", __func__, EncodeDestination(address));
        return false;
    }

    bool fUpdated = false;
    std::string strPurpose;
    {
        LOCK(cs_wallet); // mapAddressBook
        auto mi = mapAddressBook.find(address);
        fUpdated = mi != mapAddressBook.end();
        mapAddressBook[address].name = strName;
        strPurpose = mapAddressBook[address].purpose;
    }
    NotifyAddressBookChanged(this, address, strName, (::IsMine(*this, address) != ISMINE_NO),
                             strPurpose, (fUpdated ? CT_UPDATED : CT_NEW) );
    if (!fFileBacked)
        return false;
    return CWalletDB(strWalletFile).WriteName(EncodeDestination(address), strName);
}

bool CWallet::SetAddressBookPurpose(const CTxDestination& address, const string& strPurpose)
{
    if (!CanBookAddress(address)) {
        LogPrintf("%s: %s is not booked: an address of this form is booked once the chain reaches block "
                  "version 16", __func__, EncodeDestination(address));
        return false;
    }

    bool fUpdated = false;
    std::string strName;
    {
        LOCK(cs_wallet); // mapAddressBook
        // Determine new-vs-updated BEFORE operator[] creates the entry, so a purpose set on a
        // not-yet-known address emits CT_NEW (matching SetAddressBookName) rather than telling a
        // GUI subscriber to update a row it never inserted.
        fUpdated = mapAddressBook.count(address);
        mapAddressBook[address].purpose = strPurpose;
        strName = mapAddressBook[address].name;
    }
    NotifyAddressBookChanged(this, address, strName, (::IsMine(*this, address) != ISMINE_NO),
                             strPurpose, (fUpdated ? CT_UPDATED : CT_NEW));
    if (!fFileBacked)
        return false;
    return CWalletDB(strWalletFile).WritePurpose(EncodeDestination(address), strPurpose);
}

bool CWallet::DelAddressBookName(const CTxDestination& address)
{
    {
        LOCK(cs_wallet); // mapAddressBook

        mapAddressBook.erase(address);
    }

    NotifyAddressBookChanged(this, address, "", (::IsMine(*this, address) != ISMINE_NO), "", CT_DELETED);

    if (!fFileBacked)
        return false;

    // Erase both records with a single CWalletDB instance and no short-circuit, so a failed
    // purpose-erase can never skip the load-bearing name-erase (which would leave a ghost
    // label on disk after the in-memory entry is already gone). Erasing an absent record is
    // safe -- CDB::Erase returns true on DB_NOTFOUND.
    CWalletDB walletdb(strWalletFile);
    bool fErasedPurpose = walletdb.ErasePurpose(EncodeDestination(address));
    bool fErasedName = walletdb.EraseName(EncodeDestination(address));
    return fErasedPurpose && fErasedName;
}

bool CWallet::GetTransaction(const uint256 &hashTx, CWalletTx& wtx)
{
    {
        LOCK(cs_wallet);
        map<uint256, CWalletTx>::iterator mi = mapWallet.find(hashTx);
        if (mi != mapWallet.end())
        {
            wtx = mi->second;
            return true;
        }
    }
    return false;
}

std::vector<CTxDestination> CWallet::NoteUnopenedKeys(std::optional<CPubKey>& new_default_key) EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    std::vector<CTxDestination> noted;

    for (const CPubKey& pubkey : UnopenedKeys()) {
        if (!m_unopened_keys_noted.insert(pubkey.GetID()).second) continue;

        LogPrintf("WARNING: %s: the key of %s does not open with the wallet passphrase, although other keys do. "
                  "Its record in the wallet file is damaged or holds the data of another key. The key is set "
                  "aside: the wallet does not use it and does not count what was paid to it. The record stays "
                  "in the wallet file.",
                  __func__, EncodeDestination(pubkey.GetID()));
        noted.push_back(pubkey.GetID());
    }

    if (noted.empty()) {
        return noted;
    }

    AddMiscWarning(_("Some wallet keys do not open with the passphrase and are set aside. getwalletinfo lists "
                     "their addresses."));

    // What was paid to a key that is set aside is not the wallet's to spend.
    MarkDirty();

    // A key pool entry for one of them goes, record and all. Before the first unlock of a
    // session no key is known not to open, and a locked wallet would give the entry out.
    try {
        std::set<CKeyID> noted_ids;
        for (const CTxDestination& address : noted) {
            if (const CKeyID* id = std::get_if<CKeyID>(&address)) noted_ids.insert(*id);
        }

        CWalletDB walletdb(strWalletFile);
        for (const int64_t index : std::set<int64_t>(setKeyPool)) {
            CKeyPool entry;
            if (walletdb.ReadPool(index, entry) && noted_ids.count(entry.vchPubKey.GetID())) {
                setKeyPool.erase(index);
                if (walletdb.ErasePool(index)) {
                    LogPrintf("%s: key pool entry %" PRId64 " is removed: its key is set aside", __func__, index);
                } else {
                    LogPrintf("WARNING: %s: key pool entry %" PRId64 " of a key set aside could not be erased from "
                              "the wallet file. It is not given out in this session, and the first unlock after "
                              "the next start tries again.", __func__, index);
                }
            }
        }
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: key pool entries of keys set aside are not removed: %s", __func__, e.what());
    }

    // A default key among them must not stay: the wallet falls back on its default key where
    // it has no other to give out. Its place is taken by a key the pool holds, and no key is
    // made for it here.
    if (vchDefaultKey.IsValid() && !HaveKey(vchDefaultKey.GetID())) {
        vchDefaultKey = CPubKey();

        try {
            // Its record goes first. A locked start loads it, and gives it out while the pool
            // has no key.
            if (fFileBacked && !CWalletDB(strWalletFile).EraseDefaultKey()) {
                LogPrintf("WARNING: %s: the record of the default key, which is set aside, could not be erased",
                          __func__);
            }

            int64_t index = -1;
            CKeyPool entry;
            ReserveKeyFromKeyPool(index, entry, /*top_up=*/false);
            if (index != -1) {
                if (SetDefaultKey(entry.vchPubKey)) {
                    KeepKey(index);
                    new_default_key = entry.vchPubKey;
                } else {
                    ReturnKey(index);
                }
            }
        } catch (const std::exception& e) {
            LogPrintf("WARNING: %s: no new default key: %s", __func__, e.what());
        }
    }

    return noted;
}

void CWallet::LoadUnreadableKey(const std::optional<CPubKey>& pubkey)
{
    if (!pubkey) {
        ++m_unreadable_unnamed_records;
        LogPrintf("WARNING: %s: a key record names no key that can be read. It stays in the file.", __func__);
    } else if (m_unreadable_keys.insert(*pubkey).second) {
        LogPrintf("WARNING: %s: the key record of %s cannot be read. The key is set aside, and its record stays "
                  "in the file.", __func__, EncodeDestination(pubkey->GetID()));
    }
}

unsigned int CWallet::UnreadableKeyRecords() const
{
    return m_unreadable_keys.size() + m_unreadable_unnamed_records;
}

std::vector<CPubKey> CWallet::UnreadableKeys() const
{
    return {m_unreadable_keys.begin(), m_unreadable_keys.end()};
}

std::vector<CKeyID> CWallet::LostKeys() const
{
    std::set<CKeyID> unreadable;
    for (const CPubKey& pubkey : m_unreadable_keys) {
        unreadable.insert(pubkey.GetID());
    }

    std::vector<CKeyID> lost;
    for (const CKeyID& id : m_key_data_ids) {
        if (HaveKey(id) || IsUnopenedKey(id) || unreadable.count(id)) continue;
        // A seed that is lost has a warning of its own, and nothing is paid to a seed.
        const auto meta = mapKeyMetadata.find(id);
        if (meta != mapKeyMetadata.end() && meta->second.hdKeypath == "m") continue;
        lost.push_back(id);
    }
    return lost;
}

void CWallet::RememberLostKey(const CPubKey& pubkey)
{
    if (!pubkey.IsFullyValid()) return;
    const CKeyID id = pubkey.GetID();
    if (HaveKey(id) || IsUnopenedKey(id) || m_unreadable_keys.count(pubkey) || m_key_data_ids.count(id)) return;

    // When it was made is not known, and the start of the chain stands for it, as for an imported
    // key.
    CKeyMetadata& meta = mapKeyMetadata[id];
    if (!meta.nCreateTime) meta.nCreateTime = 1;
    try {
        if (fFileBacked && !CWalletDB(strWalletFile).WriteKeyMetadata(pubkey, meta)) {
            LogPrintf("WARNING: %s: the key data of %s, which the wallet does not hold, could not be written",
                      __func__, EncodeDestination(id));
            return;
        }
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: %s", __func__, e.what());
        return;
    }
    m_key_data_ids.insert(id);
    LogPrintf("%s: the wallet does not hold the key of %s, which a record names, and keeps key data for it so "
              "that it names the key among its lost keys", __func__, EncodeDestination(id));
}

std::optional<std::string> CWallet::NoteLostKeys()
{
    bool unacknowledged = false;
    for (const CKeyID& id : LostKeys()) {
        if (IsLostKeyAcknowledged(id)) continue;
        unacknowledged = true;
        LogPrintf("WARNING: %s: the wallet knows of the key of %s and holds no record of it that it can use",
                  __func__, EncodeDestination(id));
    }
    if (!unacknowledged) return std::nullopt;

    const std::string warning = LostKeysWarning();
    AddMiscWarning(warning);
    return warning;
}

void CWallet::LoadLostKeyAcknowledged(const CKeyID& id)
{
    m_lost_keys_acknowledged.insert(id);
}

bool CWallet::IsLostKeyAcknowledged(const CKeyID& id) const
{
    return m_lost_keys_acknowledged.count(id) > 0;
}

bool CWallet::AcknowledgeLostKey(const CKeyID& id)
{
    if (IsLostKeyAcknowledged(id)) return true;
    if (fFileBacked && !CWalletDB(strWalletFile).WriteLostKeyAcknowledged(id, GetTime())) return false;
    m_lost_keys_acknowledged.insert(id);
    LogPrintf("%s: the key of %s is acknowledged as lost", __func__, EncodeDestination(id));
    return true;
}

void CWallet::ForgetLostKeyAcknowledgement(const CKeyID& id)
{
    if (!m_lost_keys_acknowledged.erase(id)) return;
    try {
        if (fFileBacked && !CWalletDB(strWalletFile).EraseLostKeyAcknowledged(id)) {
            LogPrintf("WARNING: %s: the acknowledgement of %s as lost could not be erased", __func__,
                      EncodeDestination(id));
        }
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: %s", __func__, e.what());
    }
    LogPrintf("%s: the key of %s, acknowledged as lost, is back", __func__, EncodeDestination(id));
}

namespace {
//! The child number n in the HD path m/0'/0'/<n>' of a key, or nothing for another path.
std::optional<uint32_t> HDChildNumber(const std::string& path)
{
    static const std::string prefix = "m/0'/0'/";
    if (path.size() < prefix.size() + 2 || path.compare(0, prefix.size(), prefix) != 0 || path.back() != '\'') {
        return std::nullopt;
    }

    uint32_t number;
    if (!ParseUInt32(path.substr(prefix.size(), path.size() - prefix.size() - 1), &number)
        || number >= BIP32_HARDENED_KEY_LIMIT) {
        return std::nullopt;
    }

    return number;
}
} // namespace

CWallet::SeedRepair CWallet::RepairFromSeeds()
{
    SeedRepair repair;

    try {
        if (!CanCreateKeys()) {
            return repair;
        }

        // A key can be set aside although the wallet holds it: its record loaded, and another record
        // of it could not be read, such as an encrypted record in an unencrypted wallet. No seed has
        // to make it again. Its record is written again from the key the wallet holds, which erases
        // the other, and since the wallet held it all along, no scan is needed.
        const std::vector<CPubKey> unreadable{m_unreadable_keys.begin(), m_unreadable_keys.end()};
        for (const CPubKey& pubkey : unreadable) {
            CKey key;
            if (!GetKey(pubkey.GetID(), key)) continue;

            // Without key data the load dates the wallet to the start of the chain. The key data
            // written now says the same, as the key data of an imported key does.
            CKeyMetadata& meta = mapKeyMetadata[pubkey.GetID()];
            if (!meta.nCreateTime) meta.nCreateTime = 1;

            if (AddKey(key)) {
                LogPrintf("%s: the wallet holds the key of %s, and its record is written again from it", __func__,
                          EncodeDestination(pubkey.GetID()));
            } else {
                LogPrintf("WARNING: %s: the record of %s could not be written again from the key the wallet "
                          "holds", __func__, EncodeDestination(pubkey.GetID()));
            }
        }

        // The keys that are set aside: their records do not open, or the load could not read them.
        std::set<CKeyID> set_aside;
        for (const CPubKey& pubkey : UnopenedKeys()) {
            set_aside.insert(pubkey.GetID());
        }
        for (const CPubKey& pubkey : m_unreadable_keys) {
            set_aside.insert(pubkey.GetID());
        }

        // The seed of the seed phrase record, when its own record is lost or set aside. The record
        // holds the phrase enciphered under the phrase's own password, so only a phrase made
        // without one opens here. It is tried once a session.
        if (!m_phrase_seed_tried && !m_seed_phrase_data.IsNull() && !HaveKey(m_seed_phrase_data.masterKeyID)) {
            m_phrase_seed_tried = true;

            CKeyingMaterial blob;
            CKey seed;
            if (GetSeedPhraseBlob(blob)
                && GRC::Mnemonics::ParseSeedPhrase(GRC::Mnemonics::EncodeSeedPhrase(MakeByteSpan(blob)),
                                                   SecureString(), seed)
                && seed.GetPubKey().GetID() == m_seed_phrase_data.masterKeyID) {
                CKeyMetadata meta(m_seed_phrase_data.nBirthday);
                meta.hdKeypath = "m";
                meta.hdMasterKeyID = m_seed_phrase_data.masterKeyID;
                mapKeyMetadata[m_seed_phrase_data.masterKeyID] = meta;
                if (AddKey(seed)) {
                    repair.seed_from_phrase = m_seed_phrase_data.masterKeyID;
                    set_aside.erase(m_seed_phrase_data.masterKeyID);
                    LogPrintf("%s: the HD seed %s is made again from the seed phrase record", __func__,
                              m_seed_phrase_data.masterKeyID.GetHex());
                }
            }
        }

        // As many keys as the key pool holds: how far a counter is trusted beyond the children the
        // key data knows of, and how far a walk for keys set aside goes beyond them.
        const unsigned int default_pool = IsHDEnabled() ? DEFAULT_KEYPOOL_SIZE : DEFAULT_KEYPOOL_SIZE_PRE_HD;
        const uint32_t look_ahead = std::clamp<int64_t>(gArgs.GetArg("-keypool", default_pool), 1, 10000);

        // The seeds, and the children of each that the key data knows of, by child number. A seed's
        // key data gives the time it was made, which no child of it can predate.
        std::map<CKeyID, std::map<uint32_t, CKeyID>> children;
        std::map<CKeyID, int64_t> seed_time;
        for (const auto& [id, meta] : mapKeyMetadata) {
            if (meta.hdMasterKeyID.IsNull()) continue;
            if (meta.hdKeypath == "m") {
                children[meta.hdMasterKeyID];
                seed_time[meta.hdMasterKeyID] = meta.nCreateTime;
            } else if (const std::optional<uint32_t> number = HDChildNumber(meta.hdKeypath)) {
                children[meta.hdMasterKeyID].emplace(*number, id);
            }
        }

        // A key set aside whose key data names no seed may be a child of any seed.
        bool set_aside_unnamed = false;
        for (const CKeyID& id : set_aside) {
            const auto meta = mapKeyMetadata.find(id);
            if (meta == mapKeyMetadata.end() || meta->second.hdMasterKeyID.IsNull()) set_aside_unnamed = true;
        }

        // The HD chain's counter says how many children its seed made, but a counter a damaged
        // record carries can be anything. It is trusted as far as the number of children the key
        // data knows of and as many beyond as the key pool holds. A counter beyond that is logged
        // and not trusted at all.
        std::optional<uint32_t> trusted_counter;
        if (IsHDEnabled()) {
            const uint64_t limit = uint64_t{children[hdChain.masterKeyID].size()} + look_ahead;
            if (hdChain.nExternalChainCounter > limit) {
                LogPrintf("WARNING: %s: the HD chain's counter %u is beyond the last child of its seed that the "
                          "wallet knows of (%u), and is not trusted.", __func__, hdChain.nExternalChainCounter,
                          (unsigned int) children[hdChain.masterKeyID].size());
            } else {
                trusted_counter = hdChain.nExternalChainCounter;
            }
        }

        // Keys set aside whose key data names no seed are looked for among the first children of
        // every seed, once a session.
        const bool walk_all = set_aside_unnamed && !m_all_seeds_walked;
        if (walk_all) m_all_seeds_walked = true;

        CWalletDB walletdb(strWalletFile);
        bool bookmark_erased = false;

        for (const auto& [seed_id, known] : children) {
            const bool active = IsHDEnabled() && seed_id == hdChain.masterKeyID;

            // The child numbers to derive, which a sound wallet does not have: a child the key data
            // knows of whose key the wallet does not hold or has set aside; for the active seed, a
            // number below a trusted counter that the key data does not know of; and the first
            // children of every seed, when keys set aside name no seed.
            std::set<uint32_t> numbers;
            for (const auto& [number, id] : known) {
                if (set_aside.count(id) || !HaveKey(id)) numbers.insert(number);
            }
            if (active && trusted_counter) {
                for (uint32_t number = 0; number < *trusted_counter; ++number) {
                    if (!known.count(number)) numbers.insert(number);
                }
            }
            if (walk_all) {
                const uint64_t end = std::min<uint64_t>(uint64_t{known.size()} + look_ahead, BIP32_HARDENED_KEY_LIMIT);
                for (uint32_t number = 0; number < end; ++number) {
                    numbers.insert(number);
                }
            }
            if (numbers.empty()) continue;

            CKey seed;
            if (!GetKey(seed_id, seed)) continue;
            const CExtKey chain = HDExternalChain(seed);

            std::optional<uint32_t> last_found;
            for (const uint32_t number : numbers) {
                CExtKey child;
                if (!chain.Derive(child, number | BIP32_HARDENED_KEY_LIMIT)) continue;

                const CPubKey pubkey = child.key.GetPubKey();
                const CKeyID id = pubkey.GetID();
                const bool aside = set_aside.count(id) > 0;
                const bool have = !aside && HaveKey(id);

                // A child the seed made and the file lost: the key data knows of it, or it is below
                // a trusted counter. A child neither says the seed made is not added.
                const bool made = known.count(number) || (active && trusted_counter && number < *trusted_counter);
                if (!aside && !have && !made) continue;
                last_found = std::max(last_found.value_or(number), number);

                const std::string path = strprintf("m/0'/0'/%u'", number);
                CKeyMetadata& meta = mapKeyMetadata[id];
                const bool described = meta.hdMasterKeyID == seed_id && meta.hdKeypath == path;
                if (!described) {
                    meta.hdKeypath = path;
                    meta.hdMasterKeyID = seed_id;
                    if (!meta.nCreateTime) meta.nCreateTime = seed_time[seed_id];
                }

                if (have) {
                    if (!described) walletdb.WriteKeyMetadata(pubkey, meta);
                    continue;
                }

                // What was paid to a key made again is found by a scan of the chain, which the
                // best block records would stop short of. They go before the first key is
                // written, so that a node stopped between the two writes still scans.
                if (!bookmark_erased) {
                    bookmark_erased = true;
                    if (fFileBacked && !walletdb.EraseBestBlock()) {
                        LogPrintf("WARNING: %s: the best block records could not be erased", __func__);
                    }
                }

                if (!AddKey(child.key)) {
                    LogPrintf("WARNING: %s: the key of %s, made again from the HD seed %s, could not be added",
                              __func__, EncodeDestination(id), seed_id.GetHex());
                    continue;
                }

                // What was paid to a key while the wallet did not hold it is unseen: a child the
                // file lost, a key whose record could not be read, or one set aside at an unlock,
                // which an earlier run may have set aside too and moved the bookmark past.
                repair.needs_scan = true;
                (aside ? repair.repaired : repair.added).push_back(pubkey);
                LogPrintf("%s: the key of %s is made again from the HD seed %s at %s, %s", __func__,
                          EncodeDestination(id), seed_id.GetHex(), path,
                          aside ? "and replaces the record that was set aside" : "where the file had lost it");
            }

            // The HD chain's counter follows the last child found, so that a new key is not one the
            // wallet already has.
            if (active && last_found && *last_found + 1 > hdChain.nExternalChainCounter) {
                hdChain.nExternalChainCounter = *last_found + 1;
                walletdb.WriteHDChain(hdChain);
            }
        }

        // What was paid to a key made again is the wallet's again, and coin control, which lists
        // the outputs the wallet owns, reads them again.
        if (!repair.repaired.empty() || !repair.added.empty()) {
            MarkDirty();
            NotifyTransactionsBulkChanged();
        }

        // What the seeds cover is made again, and what is still lost is lost.
        m_seeds_repaired = true;
    } catch (const std::exception& e) {
        LogPrintf("WARNING: %s: %s", __func__, e.what());
    }

    return repair;
}

std::optional<std::string> CWallet::ReplaceUnheldHDSeed() EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    // A wallet that does not hold the seed its HD chain names cannot make a key. A salvage
    // that could not read the seed's record leaves one, and so does an unlock that set the
    // seed's key aside. A new seed is made only where keys may be made: an unencrypted wallet,
    // or one with a full unlock.
    if (!IsHDEnabled() || HaveKey(hdChain.masterKeyID) || !CanCreateKeys()) {
        return std::nullopt;
    }

    const CKeyID lost = hdChain.masterKeyID;
    const bool phrase_seed = HasSeedPhrase() && m_seed_phrase_data.masterKeyID == lost;

    if (!SetHDMasterKey(GenerateNewHDMasterKey())) {
        return std::nullopt;
    }

    LogPrintf("WARNING: %s: the wallet does not hold the HD seed %s that its HD chain names. It has a new seed "
              "%s for the keys it makes from now on, and keeps the keys it has.",
              __func__, lost.GetHex(), hdChain.masterKeyID.GetHex());

    std::string warning = strprintf(_("The wallet does not hold its HD seed %s and has a new one. New addresses come "
                                      "from the new seed."), lost.GetHex());
    if (phrase_seed) {
        warning += " " + _("They are not covered by your seed phrase. Run restoreseedphrase to make the phrase's "
                           "seed the wallet's seed again.");
    }

    return warning;
}

bool CWallet::SetDefaultKey(const CPubKey &vchPubKey) EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    if (fFileBacked)
    {
        if (!CWalletDB(strWalletFile).WriteDefaultKey(vchPubKey))
            return false;
    }
    vchDefaultKey = vchPubKey;
    return true;
}

//
// Mark old keypool keys as used,
// and generate all new keys
//
bool CWallet::NewKeyPool()
{
    {
        LOCK(cs_wallet);

        // Refused before anything is retired. Where no key can be made, the old
        // pool is all the wallet has to draw from, and a caller that ignores
        // the result (sethdseed does) would otherwise leave it with none. That
        // includes a grant on a locked wallet, where a timed relock has landed
        // inside a capability scope.
        if (!CanCreateKeys())
            return false;

        CWalletDB walletdb(strWalletFile);
        for (auto const& nIndex : setKeyPool)
            walletdb.ErasePool(nIndex);
        setKeyPool.clear();

        unsigned int default_size = IsHDEnabled() ? DEFAULT_KEYPOOL_SIZE : DEFAULT_KEYPOOL_SIZE_PRE_HD;
        int64_t nKeys = max(gArgs.GetArg("-keypool", default_size), (int64_t)0);
        for (int i = 0; i < nKeys; i++)
        {
            int64_t nIndex = i+1;
            walletdb.WritePool(nIndex, CKeyPool(GenerateNewKey()));
            setKeyPool.insert(nIndex);
        }
        LogPrintf("CWallet::NewKeyPool wrote %" PRId64 " new keys", nKeys);
    }
    return true;
}

bool CWallet::TopUpKeyPool(unsigned int nSize)
{
    {
        LOCK(cs_wallet);

        // A locked wallet has no master key to make a key with, and one
        // unlocked for staking only withholds the HD seed and the key writer.
        // The pool is topped up again once keys may be created.
        if (!CanCreateKeys()) {
            if (IsUnlockedForStakingOnly()) {
                LogPrint(BCLog::LogFlags::WALLETDB, "%s: skipped, wallet unlocked for staking only", __func__);
            }
            return false;
        }

        CWalletDB walletdb(strWalletFile);

        // Top up key pool
        unsigned int nTargetSize;
        if (nSize > 0) {
            nTargetSize = nSize;
        } else {
            unsigned int default_size = IsHDEnabled() ? DEFAULT_KEYPOOL_SIZE : DEFAULT_KEYPOOL_SIZE_PRE_HD;
            nTargetSize = max(gArgs.GetArg("-keypool", default_size), (int64_t)0);
        }

        while (setKeyPool.size() < (nTargetSize + 1))
        {
            int64_t nEnd = 1;
            if (!setKeyPool.empty())
                nEnd = *(--setKeyPool.end()) + 1;
            if (!walletdb.WritePool(nEnd, CKeyPool(GenerateNewKey())))
                throw runtime_error("TopUpKeyPool() : writing generated key failed");
            setKeyPool.insert(nEnd);
            LogPrint(BCLog::LogFlags::NOISY, "keypool added key %" PRId64 ", size=%" PRIszu, nEnd, setKeyPool.size());
        }
    }
    return true;
}

void CWallet::ReserveKeyFromKeyPool(int64_t& nIndex, CKeyPool& keypool, const bool top_up)
{
    nIndex = -1;
    keypool.vchPubKey = CPubKey();
    {
        LOCK(cs_wallet);

        // Taking a key the pool holds creates nothing, so it goes ahead in any
        // scope. Topping the pool up first does only where keys may be created.
        if (top_up && CanCreateKeys())
            TopUpKeyPool();

        // Get the oldest key
        if(setKeyPool.empty())
            return;

        CWalletDB walletdb(strWalletFile);

        nIndex = *(setKeyPool.begin());
        setKeyPool.erase(setKeyPool.begin());
        if (!walletdb.ReadPool(nIndex, keypool))
            throw runtime_error("ReserveKeyFromKeyPool() : read failed");
        // A pool entry for a key the wallet does not have, as a recovered wallet file can hold.
        // It leaves the pool for this session, and the next one is taken. The record is not
        // erased here, where reads such as getinfo's come too. The entry of a key that an unlock
        // set aside is erased by that unlock.
        while (!HaveKey(keypool.vchPubKey.GetID())) {
            LogPrintf("WARNING: %s: passing over key pool entry %" PRId64 ": the wallet does not have its key",
                      __func__, nIndex);

            if (setKeyPool.empty()) {
                nIndex = -1;
                keypool.vchPubKey = CPubKey();
                return;
            }

            nIndex = *(setKeyPool.begin());
            setKeyPool.erase(setKeyPool.begin());
            if (!walletdb.ReadPool(nIndex, keypool))
                throw runtime_error("ReserveKeyFromKeyPool() : read failed");
        }
        assert(keypool.vchPubKey.IsValid());
        if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE) && gArgs.GetBoolArg("-printkeypool"))
            LogPrintf("keypool reserve %" PRId64, nIndex);
    }
}

int64_t CWallet::AddReserveKey(const CKeyPool& keypool)
{
    {
        LOCK2(cs_main, cs_wallet);
        CWalletDB walletdb(strWalletFile);

        int64_t nIndex = 1 + *(--setKeyPool.end());
        if (!walletdb.WritePool(nIndex, keypool))
            throw runtime_error("AddReserveKey() : writing added key failed");
        setKeyPool.insert(nIndex);
        return nIndex;
    }
    return -1;
}

void CWallet::KeepKey(int64_t nIndex)
{
    // Remove from key pool
    if (fFileBacked)
    {
        CWalletDB walletdb(strWalletFile);
        walletdb.ErasePool(nIndex);
    }
    LogPrint(BCLog::LogFlags::VERBOSE, "keypool keep %" PRId64, nIndex);
}

void CWallet::ReturnKey(int64_t nIndex)
{
    // Return to key pool
    {
        LOCK(cs_wallet);
        setKeyPool.insert(nIndex);
    }
    LogPrint(BCLog::LogFlags::VERBOSE, "keypool return %" PRId64, nIndex);
}

bool CWallet::GetKeyFromPool(CPubKey& result, bool fAllowReuse)
{
    int64_t nIndex = 0;
    CKeyPool keypool;
    {
        LOCK(cs_wallet);
        ReserveKeyFromKeyPool(nIndex, keypool);
        if (nIndex == -1)
        {
            if (fAllowReuse && vchDefaultKey.IsValid())
            {
                result = vchDefaultKey;
                return true;
            }
            if (!CanCreateKeys()) {
                if (IsUnlockedForStakingOnly()) {
                    LogPrintf("WARNING: %s: the key pool is empty, and no key can be made while the wallet "
                              "is unlocked for staking only. A full unlock refills the pool.", __func__);
                }
                return false;
            }
            result = GenerateNewKey();
            return true;
        }
        KeepKey(nIndex);
        result = keypool.vchPubKey;
    }
    return true;
}

int64_t CWallet::GetOldestKeyPoolTime()
{
    int64_t nIndex = 0;
    CKeyPool keypool;

    // getinfo and getwalletinfo read this. The reservation tops the pool up
    // only where keys may be created, so under staking only they create none.
    ReserveKeyFromKeyPool(nIndex, keypool);
    if (nIndex == -1)
        return  GetAdjustedTime();
    ReturnKey(nIndex);
    return keypool.nTime;
}

std::map<CTxDestination, int64_t> CWallet::GetAddressBalances()
{
    map<CTxDestination, int64_t> balances;

    {
        LOCK(cs_wallet);
        for (auto walletEntry : mapWallet)
        {
            CWalletTx *pcoin = &walletEntry.second;

            if (!IsFinalTx(*pcoin) || !pcoin->IsTrusted())
                continue;

            if ((pcoin->IsCoinBase() || pcoin->IsCoinStake()) && pcoin->GetBlocksToMaturity() > 0)
                continue;

            int nDepth = pcoin->GetDepthInMainChain();
            if (nDepth < (pcoin->IsFromMe() ? 0 : 1))
                continue;

            for (unsigned int i = 0; i < pcoin->vout.size(); i++)
            {
                CTxDestination addr;
                if (IsMine(pcoin->vout[i]) == ISMINE_NO)
                    continue;
                if(!ExtractDestination(pcoin->vout[i].scriptPubKey, addr))
                    continue;

                int64_t n = pcoin->IsSpent(i) ? 0 : pcoin->vout[i].nValue;

                if (!balances.count(addr))
                    balances[addr] = 0;
                balances[addr] += n;
            }
        }
    }

    return balances;
}

set< set<CTxDestination> > CWallet::GetAddressGroupings() EXCLUSIVE_LOCKS_REQUIRED(cs_wallet)
{
    set< set<CTxDestination> > groupings;
    set<CTxDestination> grouping;

    for (auto walletEntry : mapWallet)
    {
        CWalletTx *pcoin = &walletEntry.second;

        if (pcoin->vin.size() > 0 && (IsMine(pcoin->vin[0]) != ISMINE_NO))
        {
            bool any_mine = false;

            // group all input addresses with each other
            for (auto const& txin : pcoin->vin)
            {
                CTxDestination address;

                // If the input is not mine, ignore it.
                if (IsMine(txin) == ISMINE_NO) continue;

                const CScript& scriptPubKey = mapWallet[txin.prevout.hash].vout[txin.prevout.n].scriptPubKey;

                if (!ExtractDestination(scriptPubKey, address)) continue;

                grouping.insert(address);
                any_mine = true;
            }

            // group change with input addresses
            if (any_mine) {
                for (auto const& txout : pcoin->vout)
                    if (IsChange(txout))
                    {
                        CTxDestination txoutAddr;
                        if(!ExtractDestination(txout.scriptPubKey, txoutAddr))
                            continue;
                        grouping.insert(txoutAddr);
                    }
            }

            if (grouping.size() > 0) {
                groupings.insert(grouping);
                grouping.clear();
            }
        }

        // group lone addrs by themselves
        for (unsigned int i = 0; i < pcoin->vout.size(); i++)
            if (IsMine(pcoin->vout[i]) != ISMINE_NO)
            {
                CTxDestination address;
                if(!ExtractDestination(pcoin->vout[i].scriptPubKey, address))
                    continue;
                grouping.insert(address);
                groupings.insert(grouping);
                grouping.clear();
            }
    }

    set< set<CTxDestination>* > uniqueGroupings; // a set of pointers to groups of addresses
    map< CTxDestination, set<CTxDestination>* > setmap;  // map addresses to the unique group containing it
    for (auto const& grouping : groupings)
    {
        // make a set of all the groups hit by this new group
        set< set<CTxDestination>* > hits;
        map< CTxDestination, set<CTxDestination>* >::iterator it;
        for (auto const& address : grouping)
            if ((it = setmap.find(address)) != setmap.end())
                hits.insert(it->second);

        // merge all hit groups into a new single group and delete old groups
        set<CTxDestination>* merged = new set<CTxDestination>(grouping);
        for (auto const& hit : hits)
        {
            merged->insert(hit->begin(), hit->end());
            uniqueGroupings.erase(hit);
            delete hit;
        }
        uniqueGroupings.insert(merged);

        // update setmap
        for (auto const& element : *merged)
            setmap[element] = merged;
    }

    set< set<CTxDestination> > ret;
    for (auto const& uniqueGrouping : uniqueGroupings)
    {
        ret.insert(*uniqueGrouping);
        delete uniqueGrouping;
    }

    return ret;
}

// ppcoin: check 'spent' consistency between wallet and txindex
// ppcoin: fix wallet spent state according to txindex
namespace {
//! Whether the spends \p wtx made still stand, so the spent bits it set on its
//! parents' outputs must stay set. Shared by ReleaseSpendsNotInActiveChain and
//! ReleaseTransactionInputs, which both have to leave alone an output some
//! other, still-standing wallet transaction consumes.
bool SpendIsActive(const CWalletTx& wtx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Unconfirmed and relayable: the inputs are genuinely committed and the
    // flags must stand, or the wallet would happily respend a transaction it
    // is still rebroadcasting.
    if (wtx.isInMempool()) return true;

    // Unrecognized is a not-yet-migrated legacy state, not a statement about the
    // chain. Leave it to ResolveUnrecognizedTx rather than guessing.
    if (wtx.isUnrecognized()) return true;

    if (const auto* conf = wtx.state<TxStateConfirmed>()) {
        const auto mi = mapBlockIndex.find(conf->m_confirmed_block_hash);
        if (mi == mapBlockIndex.end() || mi->second == nullptr) return false;

        return mi->second->IsInMainChain();
    }

    // Inactive: conflicted, abandoned, or demoted because its block is gone.
    // None of those spends are in the active chain.
    return false;
}
} // anonymous namespace

void CWallet::ReleaseSpendsNotInActiveChain(int& nReleased, int64_t& nAmountReleased, bool fCheckOnly)
{
    nReleased = 0;
    nAmountReleased = 0;

    // cs_main for mapBlockIndex; cs_wallet for mapWallet. Canonical order.
    LOCK2(cs_main, cs_wallet);

    // A spend only counts if the transaction that made it is in the ACTIVE chain.
    // Anything else -- a confirming block we have not synced to yet, a block on a
    // side chain, or one that no longer exists after a reset -- has not happened as
    // far as the chain is concerned, so the flags it left behind are wrong.
    //
    // Deliberately confirmed-state transactions only. A transaction tagged
    // in-mempool has genuinely committed its inputs and must keep its flags, or
    // the wallet would happily respend them. Read that tag as "unconfirmed and
    // relayable" rather than "presently pooled": an EXPIRY or SIZELIMIT eviction
    // keeps it, and ResolveUnrecognizedTx resolves a restarted own unconfirmed
    // transaction to it. That is the point -- the wallet is still rebroadcasting
    // those, so their inputs are exactly the ones it must not hand back to coin
    // selection. AbandonTransaction is the deliberate way to release them.
    // NOTE the state handling here, which is not optional bookkeeping. This runs
    // AFTER ReacceptWalletTransactions, and ValidateConfirmedTx demotes any confirmed
    // transaction whose block is missing or off the main chain:
    //
    //     if (it == mapBlockIndex.end() || !it->second->IsInMainChain()) {
    //         wtx.SetTxState(TxStateInactive{false});
    //
    // After a chain reset that is EVERY transaction in the wallet, so testing only
    // for TxStateConfirmed would skip precisely the ones needing release and this
    // whole pass would do nothing.
    // Collect first, write second: on an ordinary startup nothing qualifies and we
    // never touch the wallet database at all.
    // Keyed to dedupe: two wallet transactions can name the same prevout (a
    // conflicting pair), which would otherwise be counted and written twice.
    std::map<std::pair<uint256, unsigned int>, CWalletTx*> release;

    for (auto& [hash, wtx] : mapWallet) {
        if (SpendIsActive(wtx)) continue;

        // This transaction's spends have not happened on the active chain. Clear the
        // flags it set on the outputs it consumed.
        for (const CTxIn& txin : wtx.vin) {
            auto it = mapWallet.find(txin.prevout.hash);
            if (it == mapWallet.end()) continue;

            CWalletTx& prev = it->second;

            if (txin.prevout.n >= prev.vout.size()) continue;
            if (IsMine(prev.vout[txin.prevout.n]) == ISMINE_NO) continue;
            if (!prev.IsSpent(txin.prevout.n)) continue;

            const auto key = std::make_pair(txin.prevout.hash, txin.prevout.n);
            if (release.emplace(key, &prev).second) {
                nReleased++;
                nAmountReleased += prev.vout[txin.prevout.n].nValue;
            }
        }
    }

    if (release.empty()) return;

    // An output consumed by a spender that IS active must keep its flag, whatever
    // some other wallet transaction says about it.
    //
    // Skipping the active transaction itself is not enough. vfSpent is a single bit
    // per output and does not record which transaction set it, so for a conflicting
    // pair -- one spender in the mempool, one abandoned or conflicted -- the
    // inactive side reaches the same prevout and would clear the bit the mempool
    // side still depends on. The output then looks spendable again and the wallet
    // can build a transaction double-spending its own unconfirmed input.
    //
    // The tx-index pass below cannot cover this: a mempool spend has no index entry,
    // so the chain has no opinion to defer to.
    //
    // Deferred until there is at least one candidate, deliberately. Building this
    // set costs a second full walk of mapWallet and every vin, and on an ordinary
    // startup -- where nothing qualifies -- the result would be discarded unused.
    // On a large wallet that is a real cost at every single start.
    {
        std::set<std::pair<uint256, unsigned int>> spent_by_active;
        for (const auto& [hash, wtx] : mapWallet) {
            if (!SpendIsActive(wtx)) continue;
            for (const CTxIn& txin : wtx.vin) {
                spent_by_active.emplace(txin.prevout.hash, txin.prevout.n);
            }
        }

        int still_spent = 0;
        for (auto it = release.begin(); it != release.end(); ) {
            if (spent_by_active.count(it->first)) {
                nReleased--;
                nAmountReleased -= it->second->vout[it->first.second].nValue;
                it = release.erase(it);
                still_spent++;
            } else {
                ++it;
            }
        }

        if (still_spent > 0) {
            LogPrintf("INFO: %s: left %d output(s) marked spent - another wallet transaction that "
                      "IS in the active chain or the mempool also spends them, and vfSpent cannot "
                      "record which spender set the flag",
                      __func__, still_spent);
        }
    }

    if (release.empty()) return;

    // Defer to the chain wherever the chain has an opinion.
    //
    // "The spending transaction the wallet remembers is not in the active chain" is
    // NOT the same claim as "this output is unspent", and where they disagree the
    // chain wins. A wallet moved between nodes can remember a spender whose block is
    // not on this node's chain while the output is nevertheless spent here, by a
    // different or replaced transaction. Releasing those is simply wrong.
    //
    // Observed on a Windows 11 VM with a 6.25M GRC mainnet wallet copied from another
    // node: this pass released 3,462 outputs on EVERY startup and FixSpentCoins re-marked
    // exactly those 3,462 immediately afterwards, every time. The end state was right
    // only because FixSpentCoins runs after this -- thousands of pointless wallet
    // writes per start, resting on call order, and a window in which the wallet
    // believes it can spend coins the chain says are gone.
    //
    // One ReadTxIndex per CANDIDATE, not per wallet transaction, so this stays cheap:
    // it is bounded by what we are about to release, and it runs only when there is
    // something to release. FixSpentCoins pays an index read for all of mapWallet.
    //
    // The reset case, which this pass exists for, is unaffected: with the block data
    // gone the tx index has no entry, the chain has no opinion, and the release
    // proceeds exactly as before.
    {
        CTxDB txdb("r");
        int deferred = 0;

        for (auto it = release.begin(); it != release.end(); ) {
            const uint256& prev_hash = it->first.first;
            const unsigned int n = it->first.second;

            CTxIndex txindex;
            const bool chain_says_spent = txdb.ReadTxIndex(prev_hash, txindex)
                && txindex.vSpent.size() > n
                && !txindex.vSpent[n].IsNull();

            if (chain_says_spent) {
                nReleased--;
                nAmountReleased -= it->second->vout[n].nValue;
                it = release.erase(it);
                deferred++;
            } else {
                ++it;
            }
        }

        if (deferred > 0) {
            LogPrintf("INFO: %s: left %d output(s) marked spent - the spending transaction is not in "
                      "the active chain but the chain's tx index reports the output spent, so the "
                      "wallet's record of the spender is stale rather than the flag being wrong",
                      __func__, deferred);
        }
    }

    if (release.empty()) return;

    LogPrintf("INFO: %s: %d output(s) totalling %s were marked spent by transactions that are not in "
              "the active chain (the chain was reset or rolled back under this wallet); %s",
              __func__, nReleased, FormatMoney(nAmountReleased),
              fCheckOnly ? "not repairing (check only)" : "releasing them");

    if (fCheckOnly) return;

    CWalletDB walletdb(strWalletFile);

    for (const auto& [key, prev] : release) {
        prev->MarkUnspent(key.second);
        prev->WriteToDisk(&walletdb);
    }
}

void CWallet::FixSpentCoins(int& nMismatchFound, int64_t& nBalanceInQuestion, bool fCheckOnly)
{
    nMismatchFound = 0;
    nBalanceInQuestion = 0;

    // cs_main is required by the CT_UPDATED notification contract below (and
    // guards the txindex reads). Callers either already hold it
    // (ReorganizeChain, and init for its whole wallet-load block) or hold
    // neither lock (the checkwallet/repairwallet RPCs), so taking both here
    // is safe in the canonical order.
    LOCK2(cs_main, cs_wallet);
    vector<CWalletTx*> vCoins;
    vCoins.reserve(mapWallet.size());
    for (map<uint256, CWalletTx>::iterator it = mapWallet.begin(); it != mapWallet.end(); ++it) {
        vCoins.push_back(&it->second);
    }

    CWalletDB walletdb(strWalletFile);

    // Transactions whose vfSpent was repaired below; notified once each after
    // the loop so derived views hear about the availability changes (this runs
    // from ReorganizeChain's otherwise-silent cleanup as well as the
    // repairwallet RPC).
    std::set<uint256> repaired;

    // An output consumed by a mempool transaction is spent whatever the tx
    // index says: a mempool spend has no index entry, so the chain has no
    // opinion to defer to. Without this, every own transaction sitting in the
    // mempool -- one resurrected by a reorganize, or simply unconfirmed when
    // repairwallet runs -- has its inputs handed back as spendable, and the
    // wallet can build a transaction, or a coinstake, that double-spends its
    // own pending transaction.
    std::set<COutPoint> spent_in_mempool;
    {
        LOCK(mempool.cs);
        for (const auto& [outpoint, inpoint] : mempool.mapNextTx) {
            spent_in_mempool.insert(outpoint);
        }
    }

    CTxDB txdb("r");

    // FixSpentCoins does not clear the spent bit of an output consumed by an own
    // unconfirmed transaction the pool does not hold while that transaction can
    // still confirm. It does not set a bit another path has cleared. The wallet
    // still tags such a transaction in-mempool and rebroadcasts it -- a size
    // eviction keeps the tag -- and ReleaseSpendsNotInActiveChain, which runs
    // just before this at startup, leaves its inputs marked for the same reason.
    // Freeing them lets the wallet build a transaction that conflicts with one
    // peers may still hold. (A send the pool refuses at commit is abandoned
    // there, so it never stands.)
    //
    // It stops standing once it can never confirm, judged from the chain and the
    // pool because nothing re-tags it: the chain has spent one of its inputs
    // elsewhere, the pool holds a different spend of one of its inputs, or an
    // input comes from a transaction found in neither the index, the pool, nor
    // this set. Such a parent may still confirm later (ResendWalletTransactions
    // offers back an inactive transaction a disconnect stranded), so on that
    // branch this pass still errs toward freeing, as it did before. A child whose
    // parent was conflicted is the case this pass still frees: this pass is what
    // frees that child's other inputs. AbandonTransaction remains the way to
    // release a spend that still stands.
    std::set<COutPoint> spent_by_standing;
    {
        std::set<uint256> standing;
        for (const auto& [hash, wtx] : mapWallet) {
            if (!wtx.isInMempool() || mempool.exists(hash) || txdb.ContainsTx(hash)) continue;
            if (HasChainSpentInput(wtx, txdb)) continue;

            bool input_spent_in_pool = false;
            for (const CTxIn& txin : wtx.vin) {
                if (spent_in_mempool.count(txin.prevout)) {
                    input_spent_in_pool = true;
                    break;
                }
            }
            if (input_spent_in_pool) continue;

            standing.insert(hash);
        }

        bool pruned = true;
        while (pruned) {
            pruned = false;
            for (auto it = standing.begin(); it != standing.end();) {
                bool parent_missing = false;
                for (const CTxIn& txin : mapWallet.at(*it).vin) {
                    const uint256& parent = txin.prevout.hash;
                    if (!standing.count(parent) && !mempool.exists(parent) && !txdb.ContainsTx(parent)) {
                        parent_missing = true;
                        break;
                    }
                }
                if (parent_missing) {
                    it = standing.erase(it);
                    pruned = true;
                } else {
                    ++it;
                }
            }
        }

        for (const uint256& hash : standing) {
            for (const CTxIn& txin : mapWallet.at(hash).vin) {
                spent_by_standing.insert(txin.prevout);
            }
        }
    }

    int kept_for_standing = 0;

    for (auto const& pcoin : vCoins)
    {
        // Find the corresponding transaction index
        CTxIndex txindex;
        if (!txdb.ReadTxIndex(pcoin->GetHash(), txindex)) {
            continue;
        }
        for (unsigned int n=0; n < pcoin->vout.size(); n++)
        {
            if ((IsMine(pcoin->vout[n]) != ISMINE_NO) && pcoin->IsSpent(n) && (txindex.vSpent.size() <= n || txindex.vSpent[n].IsNull())
                && !spent_in_mempool.count(COutPoint(pcoin->GetHash(), n))
                && !spent_by_standing.count(COutPoint(pcoin->GetHash(), n)))
            {
                LogPrintf("FixSpentCoins found lost coin %s gC %s[%d], %s",
                    FormatMoney(pcoin->vout[n].nValue).c_str(), pcoin->GetHash().ToString().c_str(), n, fCheckOnly? "repair not attempted" : "repairing");
                nMismatchFound++;
                nBalanceInQuestion += pcoin->vout[n].nValue;
                if (!fCheckOnly)
                {
                    pcoin->MarkUnspent(n);
                    pcoin->WriteToDisk(&walletdb);
                    repaired.insert(pcoin->GetHash());
                }
            }
            else if ((IsMine(pcoin->vout[n]) != ISMINE_NO) && pcoin->IsSpent(n) && (txindex.vSpent.size() <= n || txindex.vSpent[n].IsNull())
                && !spent_in_mempool.count(COutPoint(pcoin->GetHash(), n)))
            {
                kept_for_standing++;
            }
            else if ((IsMine(pcoin->vout[n]) != ISMINE_NO) && !pcoin->IsSpent(n) && (txindex.vSpent.size() > n && !txindex.vSpent[n].IsNull()))
            {
                LogPrintf("FixSpentCoins found spent coin %s gC %s[%d], %s",
                    FormatMoney(pcoin->vout[n].nValue).c_str(), pcoin->GetHash().ToString().c_str(), n, fCheckOnly? "repair not attempted" : "repairing");
                nMismatchFound++;
                nBalanceInQuestion += pcoin->vout[n].nValue;
                if (!fCheckOnly)
                {
                    pcoin->MarkSpent(n);
                    pcoin->WriteToDisk(&walletdb);
                    repaired.insert(pcoin->GetHash());
                }
            }
        }
    }

    if (kept_for_standing > 0) {
        LogPrintf("INFO: %s: left %d output(s) marked spent - an own unconfirmed transaction the pool does not "
                  "hold can still confirm; abandontransaction releases them",
                  __func__, kept_for_standing);
    }

    for (const uint256& hash : repaired) {
        NotifyTransactionChanged(this, hash, CT_UPDATED);
    }
}

// ppcoin: disable transaction (only for coinstake)
unsigned int CWallet::ReleaseTransactionInputs(const CTransaction& tx, CWalletDB* pwalletdb)
{
    unsigned int released = 0;

    const uint256 hash = tx.GetHash();

    // vfSpent is one bit per output and does not record which transaction set it.
    // When another wallet transaction whose spends still stand consumes the same
    // output -- a conflicting pair, the other side one the wallet still tags
    // in-mempool (pooled or evicted), unrecognized, or confirmed on the active
    // chain -- the bit is that transaction's as much as this one's, and clearing it
    // would hand the output back to coin selection while it is spent.
    // ReleaseSpendsNotInActiveChain makes the same check. \p tx itself is excluded
    // by hash: the resend erase path releases a transaction that still carries the
    // in-mempool tag.
    //
    // The contested outputs are found in one walk of the wallet, and only once an
    // input is actually about to be released. The prevout comparison runs first, so
    // SpendIsActive -- a block index lookup for a confirmed entry -- runs only for a
    // real conflict.
    std::optional<std::set<COutPoint>> contested;
    const auto spent_by_another_active = [&](const COutPoint& prevout) EXCLUSIVE_LOCKS_REQUIRED(cs_main, cs_wallet) {
        if (!contested) {
            std::set<COutPoint> own;
            for (const CTxIn& txin : tx.vin) own.insert(txin.prevout);

            contested.emplace();
            for (const auto& [other_hash, other] : mapWallet) {
                if (other_hash == hash) continue;

                for (const CTxIn& other_in : other.vin) {
                    if (own.count(other_in.prevout) && SpendIsActive(other)) {
                        contested->insert(other_in.prevout);
                    }
                }
            }
        }

        return contested->count(prevout) != 0;
    };

    // An output the pool or the chain already spends keeps its bit as well, whether
    // or not the wallet holds that spend. One made from a copy of this wallet, or
    // with a key imported since, need never reach it: a rescan reads blocks, not the
    // pool. Clearing the bit would hand the output to coin selection, and a send
    // that selects it would be refused. FixSpentCoins applies the same two rules: it
    // does not clear a bit a pooled spend accounts for, and it sets one the index
    // records.
    std::unique_ptr<CTxDB> txdb;
    const auto spent_in_pool_or_chain = [&](const COutPoint& prevout) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        const char* spender = nullptr;
        {
            LOCK(mempool.cs);
            if (mempool.mapNextTx.count(prevout)) spender = "the mempool holds a spend of it";
        }

        if (!spender) {
            if (!txdb) txdb = std::make_unique<CTxDB>("r");

            CTxIndex txindex;
            if (txdb->ReadTxIndex(prevout.hash, txindex)
                && prevout.n < txindex.vSpent.size() && !txindex.vSpent[prevout.n].IsNull()) {
                spender = "a transaction in a block spends it";
            }
        }

        return spender;
    };

    std::set<uint256> parents_released;

    // Same reversal BlockDisconnected performs for a transaction that has left the
    // chain: clear the parents' spent bits so the coins become selectable again.
    for (const auto& txin : tx.vin) {
        auto parent_it = mapWallet.find(txin.prevout.hash);
        if (parent_it == mapWallet.end()) continue;

        CWalletTx& parent_wtx = parent_it->second;

        if (txin.prevout.n >= parent_wtx.vout.size()) {
            LogPrintf("WARN: %s: invalid prevout.n %u for parent tx %s", __func__,
                      txin.prevout.n, txin.prevout.hash.ToString());
            continue;
        }

        if (IsMine(parent_wtx.vout[txin.prevout.n]) == ISMINE_NO) continue;

        // Only act on outputs actually marked spent. MarkUnspent self-guards, so
        // without this the count would report outputs it did not change and every
        // parent would be rewritten to disk regardless. IsSpent also reports false
        // for a vfSpent vector shorter than vout, which is the same "nothing to
        // release" case; the bounds check above keeps it from throwing.
        if (!parent_wtx.IsSpent(txin.prevout.n)) continue;

        if (spent_by_another_active(txin.prevout)) {
            LogPrintf("INFO: %s: left output %s:%u marked spent - another wallet transaction that "
                      "still stands spends it too.",
                      __func__, txin.prevout.hash.ToString(), txin.prevout.n);
            continue;
        }

        if (const char* spender = spent_in_pool_or_chain(txin.prevout)) {
            LogPrintf("INFO: %s: left output %s:%u marked spent - %s.",
                      __func__, txin.prevout.hash.ToString(), txin.prevout.n, spender);
            continue;
        }

        parent_wtx.MarkUnspent(txin.prevout.n);
        parent_wtx.MarkDirty();
        if (pwalletdb) parent_wtx.WriteToDisk(pwalletdb);
        ++released;
        parents_released.insert(txin.prevout.hash);
    }

    // Announce each parent once, as BlockDisconnected does after the same
    // reversal. Whoever spent these outputs announced the parent when it marked
    // them, and a listener that re-reads a transaction's outputs on CT_UPDATED,
    // as the GUI coin store does, keeps them out of its list until this matching
    // announcement. cs_main and cs_wallet, asserted above, satisfy the
    // CT_UPDATED handler contract.
    for (const uint256& parent_hash : parents_released) {
        NotifyTransactionChanged(this, parent_hash, CT_UPDATED);
    }

    return released;
}

void CWallet::DisableTransaction(const CTransaction &tx)
{
    if (!tx.IsCoinStake() || !IsFromMe(tx))
        return; // only disconnecting coinstake requires marking input unspent

    LOCK(cs_wallet);

    CWalletDB walletdb(strWalletFile);

    const uint256& hash = tx.GetHash();

    // Clean up mapTxSpends entries for this transaction
    for (const auto& txin : tx.vin) {
        auto range = mapTxSpends.equal_range(txin.prevout);
        for (auto iter = range.first; iter != range.second; ) {
            if (iter->second == hash) {
                iter = mapTxSpends.erase(iter);
            } else {
                ++iter;
            }
        }
    }

    for (auto const& txin : tx.vin)
    {
        map<uint256, CWalletTx>::iterator mi = mapWallet.find(txin.prevout.hash);
        if (mi != mapWallet.end())
        {
            CWalletTx& prev = mi->second;
            if (txin.prevout.n < prev.vout.size() && (IsMine(prev.vout[txin.prevout.n]) != ISMINE_NO))
            {
                prev.MarkUnspent(txin.prevout.n);
                prev.WriteToDisk(&walletdb);
            }
        }
    }
}

bool CReserveKey::GetReservedKey(CPubKey& pubkey)
{
    // The callers already hold the wallet lock, under names the analysis cannot
    // tie to pwallet->cs_wallet. It is recursive, so taking it here costs them
    // nothing and covers the read of vchDefaultKey below.
    LOCK(pwallet->cs_wallet);

    if (nIndex == -1)
    {
        CKeyPool keypool;
        pwallet->ReserveKeyFromKeyPool(nIndex, keypool);
        if (nIndex != -1)
            vchPubKey = keypool.vchPubKey;
        else {
            if (pwallet->vchDefaultKey.IsValid()) {
                LogPrintf("CReserveKey::GetReservedKey(): Warning: Using default key instead of a new key, top up your keypool!");
                vchPubKey = pwallet->vchDefaultKey;
            } else
                return false;
        }
    }
    assert(vchPubKey.IsValid());
    pubkey = vchPubKey;
    return true;
}

bool CReserveKey::GetReservedKeyWithoutTopUp(CPubKey& pubkey)
{
    if (nIndex == -1)
    {
        CKeyPool keypool;
        pwallet->ReserveKeyFromKeyPool(nIndex, keypool, /*top_up=*/false);

        if (nIndex == -1) {
            return false;
        }

        vchPubKey = keypool.vchPubKey;
    }

    pubkey = vchPubKey;
    return true;
}

void CReserveKey::KeepKey()
{
    if (nIndex != -1)
        pwallet->KeepKey(nIndex);
    nIndex = -1;
    vchPubKey = CPubKey();
}

void CReserveKey::ReturnKey()
{
    if (nIndex != -1)
        pwallet->ReturnKey(nIndex);
    nIndex = -1;
    vchPubKey = CPubKey();
}

void CWallet::GetAllReserveKeys(set<CKeyID>& setAddress) const
{
    setAddress.clear();

    CWalletDB walletdb(strWalletFile);

    LOCK2(cs_main, cs_wallet);
    for (auto const& id : setKeyPool)
    {
        CKeyPool keypool;
        if (!walletdb.ReadPool(id, keypool))
            throw runtime_error("GetAllReserveKeyHashes() : read failed");
        // An entry for a key the wallet does not have, as a recovered wallet file can hold, or
        // with a key that is no key at all, reserves nothing.
        if (!keypool.vchPubKey.IsValid())
            continue;
        CKeyID keyID = keypool.vchPubKey.GetID();
        if (!HaveKey(keyID))
            continue;
        setAddress.insert(keyID);
    }
}

void CWallet::GetKeyBirthTimes(std::map<CKeyID, int64_t> &mapKeyBirth) const EXCLUSIVE_LOCKS_REQUIRED(cs_main, cs_wallet)
{
    mapKeyBirth.clear();

    // get birth times for keys with metadata
    for (std::map<CKeyID, CKeyMetadata>::const_iterator it = mapKeyMetadata.begin(); it != mapKeyMetadata.end(); it++)
        if (it->second.nCreateTime)
            mapKeyBirth[it->first] = it->second.nCreateTime;

    // map in which we'll infer heights of other keys
    CBlockIndex *pindexMax = GRC::BlockFinder::FindByHeight(nBestHeight);
    std::map<CKeyID, CBlockIndex*> mapKeyFirstBlock;
    std::set<CKeyID> setKeys;
    GetKeys(setKeys);
    for (auto const&keyid : setKeys) {
        if (mapKeyBirth.count(keyid) == 0)
            mapKeyFirstBlock[keyid] = pindexMax;
    }
    setKeys.clear();

    // if there are no such keys, we're done
    if (mapKeyFirstBlock.empty())
        return;

    // find first block that affects those keys, if there are any left
    std::vector<CKeyID> vAffected;
    for (std::map<uint256, CWalletTx>::const_iterator it = mapWallet.begin(); it != mapWallet.end(); it++) {
        // iterate over all wallet transactions...
        const CWalletTx& wtx = it->second;
        const auto* conf = wtx.state<TxStateConfirmed>();
        if (!conf) continue;
        BlockMap::iterator blit = mapBlockIndex.find(conf->m_confirmed_block_hash);
        if (blit != mapBlockIndex.end() && blit->second->IsInMainChain()) {
            // ... which are already in a block
            int nHeight = blit->second->nHeight;
            for (auto const& txout : wtx.vout) {
                // iterate over all their outputs
                ::ExtractAffectedKeys(*this, txout.scriptPubKey, vAffected);
                for (auto const& keyid : vAffected) {
                    // ... and all their affected keys
                    std::map<CKeyID, CBlockIndex*>::iterator rit = mapKeyFirstBlock.find(keyid);
                    if (rit != mapKeyFirstBlock.end() && nHeight < rit->second->nHeight)
                        rit->second = blit->second;
                }
                vAffected.clear();
            }
        }
    }

    // Extract block timestamps for those keys
    for (std::map<CKeyID, CBlockIndex*>::const_iterator it = mapKeyFirstBlock.begin(); it != mapKeyFirstBlock.end(); it++)
        mapKeyBirth[it->first] = it->second->nTime - 7200; // block times can be 2h off
}

int64_t CWallet::GetLastBackupTime() const
{
    int64_t out_backup_time = 0;
    CWalletDB(strWalletFile).ReadBackupTime(out_backup_time);

    return out_backup_time;
}

void CWallet::StoreLastBackupTime(const int64_t backup_time)
{
    CWalletDB(strWalletFile).WriteBackupTime(backup_time);
}

GRC::MinedType GetGeneratedType(const CWallet *wallet, const CWalletTx& wtx, unsigned int vout) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto* conf = wtx.state<TxStateConfirmed>();

    if (!conf) {
        return GRC::MinedType::ORPHANED;
    }

    const auto mi = mapBlockIndex.find(conf->m_confirmed_block_hash);

    if (mi == mapBlockIndex.end()) {
        return GRC::MinedType::ORPHANED;
    }

    const CBlockIndex* const blkindex = mi->second;

    // The wallet is told of a block's transactions while the block is being
    // connected. The block is then the next one on the tip, not yet in the main
    // chain, and the transaction index does not have its transactions until the
    // connection is committed. So the type comes from the wallet's own record of
    // the transaction and from the block index, which has the claim's data by
    // then, and the block being connected counts as in the chain.
    if (!blkindex->IsInMainChain() && blkindex->pprev != pindexBest) {
        return GRC::MinedType::ORPHANED;
    }

    // If we are calling GetGeneratedType, this is a transaction
    // that corresponds (is integral to) the block. We check whether
    // the block is a superblock, and if so we set the GRC::MinedType to
    // SUPERBLOCK if vout is 1 as that should override the others here.
    if (vout == 1 && blkindex->IsSuperblock())
    {
        return GRC::MinedType::SUPERBLOCK;
    }

    // Basic CoinStake Support
    if (wtx.vout.size() == 2)
    {
        if (blkindex->ResearchSubsidy() == 0)
            return GRC::MinedType::POS;

        else
            return GRC::MinedType::POR;
    }

    // Side/Split Stake Support
    else if (wtx.vout.size() >= 3)
    {
        // The first output of the coinstake has the same owner as the input.
        bool fIsCoinStakeMine = (wallet->IsMine(wtx.vout[1]) != ISMINE_NO) ? true : false;
        bool fIsOutputMine = (wallet->IsMine(wtx.vout[vout]) != ISMINE_NO) ? true : false;

        // This will be at an index value one unit beyond the end of the vector is m_mrc_researchers.size()
        // in the claim is zero.
        unsigned int mrc_index_start = wtx.vout.size() - blkindex->m_mrc_researchers.size();

        // If output 1 is mine and the pubkey (address) for the output is the same as
        // output 1, it is a split stake return from my stake.
        if (fIsCoinStakeMine && wtx.vout[vout].scriptPubKey == wtx.vout[1].scriptPubKey)
        {
            if (blkindex->ResearchSubsidy() == 0)
                return GRC::MinedType::POS;

            else
                return GRC::MinedType::POR;
        }
        else
        {
            // If the coinstake is mine...
            if (fIsCoinStakeMine)
            {
                // ... you can sidestake back to yourself...
                if (fIsOutputMine)
                {
                    if (blkindex->ResearchSubsidy() == 0)
                        return GRC::MinedType::POS_SIDE_STAKE_RCV;
                    else
                        return GRC::MinedType::POR_SIDE_STAKE_RCV;
                }
                // ... or the output is not mine, then this must be a
                // sidestake sent to someone else or an MRC payment.
                else
                {
                    if (blkindex->ResearchSubsidy() == 0 && vout < mrc_index_start) {
                        return GRC::MinedType::POS_SIDE_STAKE_SEND;
                    } else if (vout >= mrc_index_start) {
                        return GRC::MinedType::MRC_SEND;
                    } else {
                        return GRC::MinedType::POR_SIDE_STAKE_SEND;
                    }
                }
            }
            // otherwise, the coinstake return is not mine... (i.e. someone else...)
            else
            {
                // ... but the output is mine, then this must be a
                // received sidestake or mrc payment from the staker.
                if (fIsOutputMine)
                {
                    if (blkindex->ResearchSubsidy() == 0 && vout < mrc_index_start) {
                        return GRC::MinedType::POS_SIDE_STAKE_RCV;
                    } else if (vout >= mrc_index_start) {
                        return GRC::MinedType::MRC_RCV;
                    } else {
                        return GRC::MinedType::POR_SIDE_STAKE_RCV;
                    }
                }

                // the asymmetry is that the case when neither the first coinstake output
                // nor the selected output are mine, then this coinstake is irrelevant.
            }
        }
    }

    return GRC::MinedType::UNKNOWN;
}

bool CWallet::UpgradeWallet(int version, std::string& error)
{
    int prev_version = GetVersion();
    if (version == 0) {
        LogPrintf("Performing wallet upgrade to %i", wallet::FEATURE_LATEST);
        version = wallet::FEATURE_LATEST;
    } else {
        LogPrintf("Allowing wallet upgrade up to %i", version);
    }
    if (version < prev_version) {
        error = strprintf("Cannot downgrade wallet from version %i to version %i. Wallet version unchanged.", prev_version, version);
        return false;
    }

    LOCK(cs_wallet);

    // Permanently upgrade to the version
    SetMinVersion(wallet::GetClosestWalletFeature(version));

    bool hd_upgrade = false;
    if (wallet::IsFeatureSupported(version, wallet::FEATURE_HD) && !IsHDEnabled()) {
        LogPrintf("Upgrading wallet to HD");

        CPubKey masterPubKey = GenerateNewHDMasterKey();
        if (!SetHDMasterKey(masterPubKey)) {
            error = "Storing master key failed";
            return false;
        }
        hd_upgrade = true;
    }

    if (hd_upgrade) {
        if (!NewKeyPool()) {
            error = "Unable to generate keys";
            return false;
        }
    }

    return true;
}

// Transaction conflict tracking and abandonment

std::set<uint256> CWallet::GetConflicts(const uint256& txid) const
{
    std::set<uint256> conflicts;
    auto it = mapWallet.find(txid);
    if (it == mapWallet.end()) {
        return conflicts;
    }

    const CWalletTx& wtx = it->second;

    // Find transactions that spend the same inputs
    for (const auto& txin : wtx.vin) {
        auto range = mapTxSpends.equal_range(txin.prevout);
        for (auto iter = range.first; iter != range.second; ++iter) {
            if (iter->second != txid) {
                conflicts.insert(iter->second);
            }
        }
    }

    return conflicts;
}

bool CWallet::IsAbandoned(const uint256& txid) const
{
    auto it = mapWallet.find(txid);
    if (it == mapWallet.end()) {
        return false;
    }

    const auto* inactive = it->second.state<TxStateInactive>();
    return inactive && inactive->m_abandoned;
}

bool CWallet::AbandonTransaction(const uint256& txid, unsigned int* inputs_released)
{
    LOCK(cs_wallet);

    if (inputs_released) *inputs_released = 0;

    auto it = mapWallet.find(txid);
    if (it == mapWallet.end()) {
        return false;
    }

    CWalletTx& wtx = it->second;

    // Can only abandon unconfirmed transactions the pool does not hold.
    //
    // Membership is asked of the pool, not of the tag. isInMempool() means
    // "unconfirmed and relayable" here, not "presently pooled":
    // TransactionRemovedFromMempool deliberately keeps the tag through an EXPIRY
    // or SIZELIMIT eviction, and ResolveUnrecognizedTx now resolves a restarted
    // own unconfirmed transaction to it as well. Gating on the tag would refuse
    // exactly the evicted transactions this RPC exists to release -- and before
    // that resolver change, the only thing that made them abandonable was the
    // bug of remarking them inactive on every restart.
    if (wtx.isConfirmed() || mempool.exists(txid)) {
        LogPrintf("AbandonTransaction: Cannot abandon confirmed or mempool tx %s",
                  txid.ToString());
        return false;
    }

    std::unique_ptr<CWalletDB> pwalletdb;
    if (fFileBacked) pwalletdb = std::make_unique<CWalletDB>(strWalletFile);

    // Undo what an abandoned transaction's spends recorded: its mapTxSpends rows,
    // and its parents' spent bits. Both steps are idempotent.
    const auto undo_spends = [&](const uint256& hash, const CWalletTx& spender) EXCLUSIVE_LOCKS_REQUIRED(cs_main, cs_wallet) {
        for (const auto& txin : spender.vin) {
            auto range = mapTxSpends.equal_range(txin.prevout);
            for (auto iter = range.first; iter != range.second; ) {
                if (iter->second == hash) {
                    iter = mapTxSpends.erase(iter);
                } else {
                    ++iter;
                }
            }
        }

        // Clearing mapTxSpends is only half the reversal: coin selection reads the
        // parents' vfSpent bits, so without this the inputs of an abandoned
        // transaction stay locked and the balance stays depressed until
        // FixSpentCoins runs at startup or via repairwallet.
        const unsigned int released = ReleaseTransactionInputs(spender, pwalletdb.get());
        if (inputs_released) *inputs_released += released;
    };

    // An abandoned transaction is not abandoned again, and its children were
    // handled the first time. Its own spends are undone again, though: an
    // identical transaction committed since -- a retry that rebuilt the same
    // inputs, outputs and time -- merges into this entry, which AddToWallet
    // leaves abandoned, and restores both its mapTxSpends rows and its inputs'
    // spent bits.
    if (wtx.isInactive()) {
        const auto* inactive = wtx.state<TxStateInactive>();
        if (inactive && inactive->m_abandoned) {
            LogPrint(BCLog::LogFlags::VERBOSE, "AbandonTransaction: tx %s already abandoned",
                     txid.ToString());
            undo_spends(txid, wtx);
            return true;
        }
    }

    // Collect all transactions to abandon (this tx + dependent children)
    std::set<uint256> todo;
    std::set<uint256> done;
    todo.insert(txid);

    while (!todo.empty()) {
        uint256 now = *todo.begin();
        todo.erase(todo.begin());
        done.insert(now);

        auto it2 = mapWallet.find(now);
        if (it2 == mapWallet.end()) continue;
        CWalletTx& cur_wtx = it2->second;

        // Same predicate as the entry gate: pool membership, not the tag. The
        // first iteration is the target transaction itself, so a divergence here
        // would let the entry gate admit it and this skip drop it.
        if (cur_wtx.isConfirmed() || mempool.exists(now)) {
            continue;
        }

        // Mark as abandoned
        LogPrint(BCLog::LogFlags::VERBOSE, "AbandonTransaction: Abandoning tx %s",
                 now.ToString());

        cur_wtx.SetTxState(TxStateInactive{true});
        cur_wtx.MarkDirty();

        // Write to disk
        if (pwalletdb) {
            cur_wtx.WriteToDisk(pwalletdb.get());
        }

        NotifyTransactionChanged(this, now, CT_UPDATED);

        // Find and queue child transactions (transactions spending this tx's outputs)
        for (size_t i = 0; i < cur_wtx.vout.size(); i++) {
            COutPoint outpoint(now, i);
            auto range = mapTxSpends.equal_range(outpoint);
            for (auto iter = range.first; iter != range.second; ++iter) {
                if (done.count(iter->second) == 0) {
                    todo.insert(iter->second);
                }
            }
        }

        // Done per transaction inside the cascade so descendants release their
        // inputs too. Note that ReleaseTransactionInputs only mutates existing
        // mapWallet entries and never inserts or erases, so cur_wtx and the loop's
        // iterators stay valid.
        undo_spends(now, cur_wtx);
    }

    return true;
}

// CMerkleTx and the CWalletTx mempool-acceptance methods moved here from
// main.cpp (issue #3125, workstream C3): only the wallet derives from
// CMerkleTx, mirroring Bitcoin's relocation of the class into the wallet.

int CMerkleTx::SetMerkleBranch(const CBlock* pblock) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CBlock blockTmp;
    if (pblock == nullptr) {
        // Load the block this tx is in
        CTxIndex txindex;
        if (!CTxDB("r").ReadTxIndex(GetHash(), txindex))
            return 0;
        if (!ReadBlockFromDisk(blockTmp, txindex.pos.nFile, txindex.pos.nBlockPos, Params().GetConsensus()))
            return 0;
        pblock = &blockTmp;
    }

    // Update the tx's hashBlock
    hashBlock = pblock->GetHash(true);

    // Locate the transaction
    for (nIndex = 0; nIndex < (int)pblock->vtx.size(); nIndex++)
        if (pblock->vtx[nIndex] == *(CTransaction*)this)
            break;
    if (nIndex == (int)pblock->vtx.size())
    {
        nIndex = -1;
        LogPrintf("ERROR: SetMerkleBranch() : couldn't find tx in block");
        return 0;
    }

    // Is the tx in a block that's in the main chain
    BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
    if (mi == mapBlockIndex.end())
        return 0;
    CBlockIndex* pindex = mi->second;
    if (!pindex || !pindex->IsInMainChain())
        return 0;

    return pindexBest->nHeight - pindex->nHeight + 1;
}

int CMerkleTx::GetDepthInMainChainINTERNAL(CBlockIndex* &pindexRet) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (hashBlock.IsNull() || nIndex == -1)
        return 0;

    BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
    if (mi == mapBlockIndex.end())
        return 0;

    CBlockIndex* pindex = mi->second;
    if (!pindex || !pindex->IsInMainChain())
        return 0;

    pindexRet = pindex;
    return pindexBest->nHeight - pindex->nHeight + 1;
}

int CMerkleTx::GetDepthInMainChain(CBlockIndex* &pindexRet) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    int nResult = GetDepthInMainChainINTERNAL(pindexRet);
    if (nResult == 0 && !mempool.exists(GetHash()))
        return -1; // Not in chain, not in mempool

    return nResult;
}

int CMerkleTx::GetBlocksToMaturity() const
{
    // The same early outs as below, so an ordinary transaction never pays for
    // the depth lookup.
    if (!(IsCoinBase() || IsCoinStake()) || Params().IsMockableChain())
        return 0;
    return GetBlocksToMaturity(GetDepthInMainChain());
}

int CMerkleTx::GetBlocksToMaturity(int depth) const
{
    if (!(IsCoinBase() || IsCoinStake()))
        return 0;
    // Under -regtest, treat coinbase/coinstake outputs as immediately mature so
    // the genesis premine can be staked at height 1 without bootstrap loops.
    // The +10 below would otherwise make regtest unable to produce a first
    // PoS block (no spendable UTXO to stake against).
    if (Params().IsMockableChain())
        return 0;
    return max(0, (nCoinbaseMaturity+10) - depth);
}


bool CMerkleTx::AcceptToMemoryPool() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CValidationState state;
    return ::AcceptToMemoryPool(mempool, *this, state, nullptr);
}



bool CWalletTx::AcceptWalletTransaction(CTxDB& txdb) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Add previous supporting transactions first
    for (auto& tx : vtxPrev)
    {
        if (!(tx.IsCoinBase() || tx.IsCoinStake()))
        {
            uint256 hash = tx.GetHash();
            if (!mempool.exists(hash) && !txdb.ContainsTx(hash))
                tx.AcceptToMemoryPool();
        }
    }
    return AcceptToMemoryPool();
}

bool CWalletTx::AcceptWalletTransaction() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CTxDB txdb("r");
    return AcceptWalletTransaction(txdb);
}

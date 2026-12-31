// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "txmempool.h"
#include <key_io.h>
#include "alert.h"
#include "version.h"
#include "txdb.h"
#include "rpc/server.h"
#include "rpc/passphrase_params.h"
#include "rpc/protocol.h"
#include "rpc/util.h"
#include "init.h"
#include "node/shutdown.h"
#include "miner.h"
#include "net_processing.h"
#include "streams.h"
#include "util.h"
#include "gridcoin/backup.h"
#include "gridcoin/beacon.h"
#include "gridcoin/mnemonics.h"
#include "gridcoin/sidestake.h"
#include "gridcoin/staking/difficulty.h"
#include "policy/fees.h"
#include "scheduler.h"
#include "policy/policy.h"
#include "wallet/autounlock_setup.h"
#include "wallet/coincontrol.h"
#include "gridcoin/staking/status.h"
#include "gridcoin/tx_message.h"
#include "wallet/wallet.h"
#include "wallet/walletdb.h"
#include "wallet/walletutil.h"
#include "wallet/ismine.h"
#include "wallet/diagnose.h"

#include <stdexcept>
#include <univalue.h>

using namespace std;


extern void TopUpKeyPoolAfterUnlock();
extern void TxToJSON(const CTransaction& tx, const uint256 hashBlock, UniValue& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

static void accountingDeprecationCheck()
{
    if (!gArgs.GetBoolArg("-enableaccounts", false))
        throw runtime_error(
            "Accounting API is deprecated and will be removed in future.\n"
            "It can easily result in negative or odd balances if misused or misunderstood, which has happened in the field.\n"
            "If you still want to enable it, add to your config file enableaccounts=1\n");

    if (gArgs.GetBoolArg("-staking", true))
        throw runtime_error("If you want to use accounting API, staking must be disabled, add to your config file staking=0\n");
}

//!
//! \brief Emit a one-time-per-process log warning that an account RPC is deprecated.
//!
//! The accounts subsystem is being retired (see issue #3086); the label RPCs
//! (setlabel/getaddressesbylabel/listlabels) are the replacement. Used by the account RPCs
//! that remain callable so operators get a heads-up without log spam on every call.
//!
static void warnAccountRpcDeprecated(const std::string& strRpc)
{
    static std::set<std::string> setWarned;
    static RecursiveMutex cs_warned;

    LOCK(cs_warned);
    if (setWarned.insert(strRpc).second)
        LogPrintf("WARNING: RPC '%s' is deprecated: the accounts subsystem is being retired. "
                  "Use the label RPCs (setlabel/getaddressesbylabel/listlabels) instead.", strRpc);
}

//!
//! \brief Gate an account RPC that has no balance-ledger involvement behind -enableaccounts.
//!
//! Unlike accountingDeprecationCheck(), this does NOT require staking to be disabled -- it is
//! for account RPCs that only touch the address book (e.g. getaccountaddress), not the
//! double-entry balance ledger. Always emits the deprecation warning first.
//!
static void accountAddressDeprecationCheck(const std::string& strRpc)
{
    warnAccountRpcDeprecated(strRpc);

    if (!gArgs.GetBoolArg("-enableaccounts", false))
        throw runtime_error(strprintf(
            "The '%s' RPC is deprecated (the accounts subsystem is being retired).\n"
            "Use getnewaddress together with setlabel instead.\n"
            "To keep using it during the deprecation window, add enableaccounts=1 to your config file.\n",
            strRpc));
}

std::string HelpRequiringPassphrase()
{
    return pwalletMain->IsCrypted()
        ? "\nrequires the wallet to be unlocked with walletpassphrase first (not for staking only),"
          " or the passphrase sent with the request (the client's -stdinelevate option)"
        : "";
}

void EnsureWalletIsUnlocked(const CWallet& wallet)
{
    if (wallet.IsLocked())
        throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED, "Error: Please enter the wallet passphrase with walletpassphrase first.");
    // A capability scope open on this thread, such as one for a request that
    // carries the passphrase, lets the request through a staking-only unlock.
    if (!wallet.CanUseKeys())
        throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED, "Error: Wallet is unlocked for staking only.");
}

void EnsureWalletIsUnlocked()
{
    EnsureWalletIsUnlocked(*pwalletMain);
}

void WalletTxToJSON(const CWalletTx& wtx, UniValue& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    int confirms = wtx.GetDepthInMainChain();
    entry.pushKV("confirmations", confirms);
    if (wtx.IsCoinBase() || wtx.IsCoinStake())
        entry.pushKV("generated", true);
    if (confirms > 0)
    {
        if (const auto* conf = wtx.state<TxStateConfirmed>()) {
            entry.pushKV("blockhash", conf->m_confirmed_block_hash.GetHex());
            entry.pushKV("blockindex", conf->m_position_in_block);
            entry.pushKV("blocktime", (int)(mapBlockIndex[conf->m_confirmed_block_hash]->nTime));
        }
    }
    entry.pushKV("txid", wtx.GetHash().GetHex());
    entry.pushKV("time", wtx.GetTxTime());
    entry.pushKV("timereceived", (int)wtx.nTimeReceived);
    for (auto const& item : wtx.mapValue)
        entry.pushKV(item.first, item.second);
}

string AccountFromValue(const UniValue& value)
{
    string strAccount = value.get_str();
    if (strAccount == "*")
        throw JSONRPCError(RPC_WALLET_INVALID_ACCOUNT_NAME, "Invalid account name");
    return strAccount;
}

string LabelFromValue(const UniValue& value)
{
    string strLabel = value.get_str();
    if (strLabel == "*")
        throw JSONRPCError(RPC_WALLET_INVALID_LABEL_NAME, "Invalid label name");
    return strLabel;
}

static const RPCHelpMan getinfo_help{
    "getinfo",
    "Returns an object containing various state info about the running node, network, and wallet.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "version", "Node version string."},
            {RPCResult::Type::NUM, "minor_version", "Client minor version number."},
            {RPCResult::Type::NUM, "protocolversion", "P2P protocol version."},
            {RPCResult::Type::NUM, "walletversion", "Wallet version."},
            {RPCResult::Type::STR_AMOUNT, "balance", "Current confirmed wallet balance."},
            {RPCResult::Type::STR_AMOUNT, "newmint", "Pending new minted coins (research rewards)."},
            {RPCResult::Type::STR_AMOUNT, "stake", "Current pending stake reward."},
            {RPCResult::Type::NUM, "blocks", "Current best block height."},
            {RPCResult::Type::BOOL, "in_sync", "Whether the node is in sync with the network."},
            {RPCResult::Type::NUM, "timeoffset", "Network time offset in seconds."},
            {RPCResult::Type::NUM, "uptime", "Process uptime in seconds."},
            {RPCResult::Type::STR_AMOUNT, "moneysupply", "Current network money supply."},
            {RPCResult::Type::NUM, "connections", "Number of active P2P connections."},
            {RPCResult::Type::STR, "proxy", "Configured proxy (empty when unset)."},
            {RPCResult::Type::STR, "ip", "External IP as seen by peers."},
            {RPCResult::Type::OBJ, "difficulty", "",
                {
                    {RPCResult::Type::NUM, "current", "Current network difficulty."},
                    {RPCResult::Type::NUM, "target", "Target network difficulty."},
                }},
            {RPCResult::Type::BOOL, "testnet", "Whether the node is running on testnet."},
            {RPCResult::Type::NUM_TIME, "keypoololdest", "Oldest key in the wallet keypool (unix epoch)."},
            {RPCResult::Type::NUM, "keypoolsize", "Number of keys in the wallet keypool."},
            {RPCResult::Type::STR_AMOUNT, "paytxfee", "Configured per-kB transaction fee."},
            {RPCResult::Type::STR_AMOUNT, "mininput", "Minimum input value to consider for spending."},
            {RPCResult::Type::NUM_TIME, "unlocked_until", /*optional=*/true, "Time until wallet auto-locks (encrypted wallets only)."},
            {RPCResult::Type::STR, "errors", "Any current error/warning text from the node."},
        }},
    RPCExamples{
        HelpExampleCli("getinfo", "") +
        HelpExampleRpc("getinfo", "")},
};
const RPCHelpMan& getinfo_helpman() { return getinfo_help; }

UniValue getinfo(const UniValue& params)
{
    proxyType proxy;
    GetProxy(NET_IPV4, proxy);

    UniValue obj(UniValue::VOBJ);
    UniValue diff(UniValue::VOBJ);

    // Connection count via the CConnman node-access API (issue #2558 PR 9a);
    // GetNodeCount takes m_nodes_mutex internally before we acquire the heavier
    // cs_main + cs_wallet pair, so no new cs_main→m_nodes_mutex ordering edge.
    int connections = g_connman ? (int)g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL) : 0;

    // Peer-reported external IP via the CConnman API (issue #2558 PR 9d).
    std::string addr_seen_by_peer_ip = g_connman ? g_connman->GetAddrSeenByPeer().ToStringIP() : "";

    LOCK2(cs_main, pwalletMain->cs_wallet);

    obj.pushKV("version",       FormatFullVersion());
    obj.pushKV("minor_version", CLIENT_VERSION_MINOR);

    obj.pushKV("protocolversion", PROTOCOL_VERSION);
    obj.pushKV("walletversion", pwalletMain->GetVersion());
    obj.pushKV("balance",       ValueFromAmount(pwalletMain->GetBalance()));
    obj.pushKV("newmint",       ValueFromAmount(pwalletMain->GetNewMint()));
    obj.pushKV("stake",         ValueFromAmount(pwalletMain->GetStake()));
    obj.pushKV("blocks",        nBestHeight);
    obj.pushKV("in_sync",       !OutOfSyncByAge());
    obj.pushKV("timeoffset",    GetTimeOffset());
    obj.pushKV("uptime",        g_timer.GetElapsedTime("uptime", "default") / 1000);
    obj.pushKV("moneysupply",   ValueFromAmount(pindexBest->nMoneySupply));
    obj.pushKV("connections",   connections);
    obj.pushKV("proxy",         (proxy.IsValid() ? proxy.ToStringIPPort() : string()));
    obj.pushKV("ip",            addr_seen_by_peer_ip);

    diff.pushKV("current", GRC::GetCurrentDifficulty());
    diff.pushKV("target", GRC::GetTargetDifficulty());
    obj.pushKV("difficulty",    diff);

    obj.pushKV("testnet",       OnTestnet());
    obj.pushKV("keypoololdest", pwalletMain->GetOldestKeyPoolTime());
    obj.pushKV("keypoolsize",   (int)pwalletMain->GetKeyPoolSize());
    obj.pushKV("paytxfee",      ValueFromAmount(nTransactionFee));
    obj.pushKV("mininput",      ValueFromAmount(nMinimumInputValue));
    if (pwalletMain->IsCrypted())
        obj.pushKV("unlocked_until", pwalletMain->GetUnlockDeadline().value_or(0));
    obj.pushKV("errors",        GetWarnings("statusbar"));
    return obj;
}

static const RPCHelpMan getwalletinfo_help{
    "getwalletinfo",
    "Displays information about the wallet.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "walletversion", "Wallet version."},
            {RPCResult::Type::STR_AMOUNT, "balance", "Current confirmed wallet balance."},
            {RPCResult::Type::STR_AMOUNT, "newmint", "Pending new minted coins (research rewards)."},
            {RPCResult::Type::STR_AMOUNT, "stake", "Current pending stake reward."},
            {RPCResult::Type::NUM_TIME, "keypoololdest", "Oldest key in the wallet keypool (unix epoch)."},
            {RPCResult::Type::NUM, "keypoolsize", "Number of keys in the wallet keypool."},
            {RPCResult::Type::NUM_TIME, "unlocked_until", /*optional=*/true, "Time until wallet auto-locks (encrypted wallets only)."},
            {RPCResult::Type::STR, "unlock_scope", "How far the wallet is unlocked: \"locked\", \"staking_only\" "
                "(it stakes, and spends or signs only for an operation the wallet passphrase authorises, such "
                "as a request that carries it) or \"full\". An unencrypted wallet reads \"full\". An operation "
                "authorised that way does not change it."},
            {RPCResult::Type::STR_HEX, "masterkeyid", /*optional=*/true, "HD master key id (HD wallets only)."},
            {RPCResult::Type::ARR, "keys_set_aside", /*optional=*/true,
                "Addresses of the keys that are set aside: an unlock of this session set them aside because "
                "they do not open with the passphrase, or the load did because their records cannot be read. "
                "The wallet neither uses them nor counts what was paid to them.",
                {
                    {RPCResult::Type::STR, "address", "The address of a key that is set aside."},
                }},
            {RPCResult::Type::ARR, "keys_lost", /*optional=*/true,
                "Addresses of the keys the wallet knows of by their key data and holds no record of that it "
                "can use, after a salvage or other damage lost their records. The wallet makes again the keys "
                "of an HD seed it holds, at the start or at a full unlock; the others come back from a backup, "
                "or by importprivkey. A key that acknowledgelostkeys acknowledged is listed under "
                "keys_lost_acknowledged instead.",
                {
                    {RPCResult::Type::STR, "address", "The address of a key that is lost."},
                }},
            {RPCResult::Type::ARR, "keys_lost_acknowledged", /*optional=*/true,
                "Addresses of the lost keys that acknowledgelostkeys acknowledged. The standing warning about "
                "lost keys leaves them out.",
                {
                    {RPCResult::Type::STR, "address", "The address of a lost key that is acknowledged."},
                }},
            {RPCResult::Type::BOOL, "staking", "Whether the staking miner is currently active."},
            {RPCResult::Type::STR, "mining-error", "Most recent staking miner error, if any."},
        }},
    RPCExamples{
        HelpExampleCli("getwalletinfo", "") +
        HelpExampleRpc("getwalletinfo", "")},
};
const RPCHelpMan& getwalletinfo_helpman() { return getwalletinfo_help; }

UniValue getwalletinfo(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        res.pushKV("walletversion", pwalletMain->GetVersion());
        res.pushKV("balance",       ValueFromAmount(pwalletMain->GetBalance()));
        res.pushKV("newmint",       ValueFromAmount(pwalletMain->GetNewMint()));
        res.pushKV("stake",         ValueFromAmount(pwalletMain->GetStake()));
        res.pushKV("keypoololdest", pwalletMain->GetOldestKeyPoolTime());
        res.pushKV("keypoolsize",   (int)pwalletMain->GetKeyPoolSize());

        if (pwalletMain->IsCrypted())
            res.pushKV("unlocked_until", pwalletMain->GetUnlockDeadline().value_or(0));

        // The wallet-wide scope, which a capability open on this thread does
        // not change.
        const UnlockScope scope = pwalletMain->GetUnlockScope();
        res.pushKV("unlock_scope", scope == UnlockScope::Full          ? "full"
                                   : scope == UnlockScope::StakingOnly ? "staking_only"
                                                                       : "locked");

        CKeyID masterKeyID = pwalletMain->GetHDChain().masterKeyID;
        if (!masterKeyID.IsNull())
            res.pushKV("masterkeyid", masterKeyID.GetHex());

        // Keys an unlock of this session set aside because they did not open, and keys whose
        // records the load could not read.
        std::vector<CPubKey> set_aside_keys = pwalletMain->UnopenedKeys();
        for (const CPubKey& pubkey : pwalletMain->UnreadableKeys()) {
            set_aside_keys.push_back(pubkey);
        }
        if (!set_aside_keys.empty()) {
            UniValue set_aside(UniValue::VARR);
            for (const CPubKey& pubkey : set_aside_keys) {
                set_aside.push_back(EncodeDestination(pubkey.GetID()));
            }
            res.pushKV("keys_set_aside", set_aside);
        }

        // Keys the wallet knows of and holds no usable record of, those the user has not
        // acknowledged and those the user has.
        UniValue lost(UniValue::VARR);
        UniValue acknowledged(UniValue::VARR);
        for (const CKeyID& id : pwalletMain->LostKeys()) {
            (pwalletMain->IsLostKeyAcknowledged(id) ? acknowledged : lost).push_back(EncodeDestination(id));
        }
        if (!lost.empty()) res.pushKV("keys_lost", lost);
        if (!acknowledged.empty()) res.pushKV("keys_lost_acknowledged", acknowledged);
    }

    res.pushKV("staking", g_miner_status.StakingActive());
    res.pushKV("mining-error", g_miner_status.FormatErrors());

    return res;
}

static const RPCHelpMan acknowledgelostkeys_help{
    "acknowledgelostkeys",
    "Records that the user knows of keys that the wallet has lost, as getwalletinfo lists them under\n"
    "keys_lost. getwalletinfo then lists them under keys_lost_acknowledged, and the standing warning\n"
    "about lost keys leaves them out. A key that comes back leaves both lists.\n"
    "The balance shows what the loss cost, and it is complete only after the keys that the HD seeds\n"
    "cover are made again and the chain is scanned. So this is refused on an encrypted wallet before a\n"
    "full unlock of this session, while the node is not in sync, while the wallet file has no record of\n"
    "a finished scan, and after keys were made again until the next start has scanned for them.",
    {
        {"addresses", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
            "The addresses of the lost keys to acknowledge. Every lost key when omitted.",
            {
                {"address", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "An address that keys_lost lists."},
            }},
    },
    RPCResult{RPCResult::Type::ARR, "", "The addresses of the keys acknowledged as lost.",
        {
            {RPCResult::Type::STR, "address", "An address acknowledged as lost."},
        }},
    RPCExamples{
        HelpExampleCli("acknowledgelostkeys", "") +
        HelpExampleCli("acknowledgelostkeys", "\"[\\\"address\\\"]\"") +
        HelpExampleRpc("acknowledgelostkeys", "[\"address\"]")},
};
const RPCHelpMan& acknowledgelostkeys_helpman() { return acknowledgelostkeys_help; }

UniValue acknowledgelostkeys(const UniValue& params)
{
    if (params.size() > 1) {
        throw std::runtime_error(acknowledgelostkeys_help.ToString());
    }

    // The user judges what the loss cost by the balance, which is complete only once the keys
    // that the HD seeds cover are made again, and the chain is in sync and scanned for every key
    // the wallet holds.
    LOCK2(cs_main, pwalletMain->cs_wallet);

    // An elevation of a locked wallet, or of one unlocked for staking only, opens the keys for
    // this call, which makes no key again. A full unlock does, and so does a key made under an
    // elevation.
    if (!pwalletMain->m_seeds_repaired) {
        throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED,
                           "Unlock the wallet fully first: a full unlock makes again the keys that its HD seeds "
                           "cover, which may hold coins. Acknowledge the lost keys once the balance is complete.");
    }
    if (pwalletMain->m_rescan_at_next_start) {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "Keys were made again from the HD seed, and the next start scans the chain for what was "
                           "paid to them. Restart the wallet, and acknowledge the lost keys once that scan has "
                           "rebuilt the balance.");
    }
    CBlockLocator locator;
    if (!CWalletDB(pwalletMain->strWalletFile).ReadBestBlock(locator) || locator.IsNull()) {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "The wallet file has no record of a finished scan of the chain, so the balance is not "
                           "complete yet. Restart the wallet, and acknowledge the lost keys once the scan has "
                           "finished.");
    }
    if (IsInitialBlockDownload() || OutOfSyncByAge()) {
        throw JSONRPCError(RPC_CLIENT_IN_INITIAL_DOWNLOAD,
                           "The node is not in sync, so the balance is not complete yet. Acknowledge the lost keys "
                           "once it is in sync.");
    }

    const std::vector<CKeyID> lost = pwalletMain->LostKeys();
    std::vector<CKeyID> which;
    if (params.size() == 1 && !params[0].isNull()) {
        for (const UniValue& value : params[0].get_array().getValues()) {
            const CTxDestination destination = DecodeDestination(value.get_str());
            const CKeyID* id = std::get_if<CKeyID>(&destination);
            if (!id || std::find(lost.begin(), lost.end(), *id) == lost.end()) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
                                   strprintf("%s is not a lost key of this wallet", value.get_str()));
            }
            which.push_back(*id);
        }
    } else {
        which = lost;
    }

    UniValue result(UniValue::VARR);
    for (const CKeyID& id : which) {
        if (!pwalletMain->AcknowledgeLostKey(id)) {
            throw JSONRPCError(RPC_WALLET_ERROR,
                               strprintf("Cannot write the acknowledgement of %s to the wallet file",
                                         EncodeDestination(id)));
        }
        result.push_back(EncodeDestination(id));
    }

    // With no lost key left that the user has not acknowledged, the standing warning goes.
    bool unacknowledged = false;
    for (const CKeyID& id : lost) {
        if (!pwalletMain->IsLostKeyAcknowledged(id)) unacknowledged = true;
    }
    if (!unacknowledged) {
        CWallet::RemoveMiscWarning(CWallet::LostKeysWarning());
    }

    return result;
}

static const RPCHelpMan getnewpubkey_help{
    "getnewpubkey",
    "Returns new public key for coinbase generation.",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The account name (deprecated; accounts subsystem is deprecated and may be removed in a future release)."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "pubkey", "The new public key, hex-encoded."},
    RPCExamples{
        HelpExampleCli("getnewpubkey", "") +
        HelpExampleRpc("getnewpubkey", "")},
};
const RPCHelpMan& getnewpubkey_helpman() { return getnewpubkey_help; }

UniValue getnewpubkey(const UniValue& params)
{
    // Parse the account first so we don't generate a key if there's an error
    string strAccount;
    if (params.size() > 0)
        strAccount = AccountFromValue(params[0]);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (pwalletMain->CanCreateKeys())
        pwalletMain->TopUpKeyPool();

    // Generate a new key that is added to wallet
    CPubKey newKey;
    if (!pwalletMain->GetKeyFromPool(newKey, false))
        throw JSONRPCError(RPC_WALLET_KEYPOOL_RAN_OUT, "Error: Keypool ran out, please call keypoolrefill first");
    CKeyID keyID = newKey.GetID();

    pwalletMain->SetAddressBookName(keyID, strAccount);

    return HexStr(newKey);
}


static const RPCHelpMan getnewaddress_help{
    "getnewaddress",
    "Returns a new Gridcoin address for receiving payments. "
    "If [account] is specified, it is added to the address book so payments received "
    "with the address will be credited to [account].",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The account name (deprecated; accounts subsystem is deprecated and may be removed in a future release)."},
    },
    RPCResult{RPCResult::Type::STR, "address", "The new Gridcoin address."},
    RPCExamples{
        HelpExampleCli("getnewaddress", "") +
        HelpExampleRpc("getnewaddress", "")},
};
const RPCHelpMan& getnewaddress_helpman() { return getnewaddress_help; }

UniValue getnewaddress(const UniValue& params)
{
    // Parse the account first so we don't generate a key if there's an error
    string strAccount;
    if (params.size() > 0)
        strAccount = AccountFromValue(params[0]);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (pwalletMain->CanCreateKeys())
        pwalletMain->TopUpKeyPool();

    // Generate a new key that is added to wallet
    CPubKey newKey;
    if (!pwalletMain->GetKeyFromPool(newKey, false))
        throw JSONRPCError(RPC_WALLET_KEYPOOL_RAN_OUT, "Error: Keypool ran out, please call keypoolrefill first");
    CKeyID keyID = newKey.GetID();

    pwalletMain->SetAddressBookName(keyID, strAccount);

    return EncodeDestination(keyID);
}


CTxDestination GetAccountAddress(string strAccount, bool bForceNew=false) EXCLUSIVE_LOCKS_REQUIRED(pwalletMain->cs_wallet)
{
    CWalletDB walletdb(pwalletMain->strWalletFile);

    CAccount account;
    walletdb.ReadAccount(strAccount, account);

    bool bKeyUsed = false;

    // A key the wallet does not have, as an unlock that set it aside leaves, is not given out.
    if (account.vchPubKey.IsValid() && !pwalletMain->HaveKey(account.vchPubKey.GetID()))
        bKeyUsed = true;

    // Check if the current key has been used
    if (account.vchPubKey.IsValid() && !bKeyUsed)
    {
        CScript scriptPubKey;
        scriptPubKey.SetDestination(account.vchPubKey.GetID());
        for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin();
             it != pwalletMain->mapWallet.end() && account.vchPubKey.IsValid();
             ++it)
        {
            const CWalletTx& wtx = it->second;
            for (auto const& txout : wtx.vout)
                if (txout.scriptPubKey == scriptPubKey)
                    bKeyUsed = true;
        }
    }

    // Generate a new key
    if (!account.vchPubKey.IsValid() || bForceNew || bKeyUsed)
    {
        if (!pwalletMain->GetKeyFromPool(account.vchPubKey, false))
            throw JSONRPCError(RPC_WALLET_KEYPOOL_RAN_OUT, "Error: Keypool ran out, please call keypoolrefill first");

        pwalletMain->SetAddressBookName(account.vchPubKey.GetID(), strAccount);
        walletdb.WriteAccount(strAccount, account);
    }

    return CTxDestination(account.vchPubKey.GetID());
}

static const RPCHelpMan getaccountaddress_help{
    "getaccountaddress",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Returns the current Gridcoin address for receiving payments to this account.",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::NO, "The account name (use \"\" for the default account)."},
    },
    RPCResult{RPCResult::Type::STR, "", "The address associated with this account."},
    RPCExamples{
        HelpExampleCli("getaccountaddress", "\"\"") +
        HelpExampleRpc("getaccountaddress", "\"myaccount\"")},
};
const RPCHelpMan& getaccountaddress_helpman() { return getaccountaddress_help; }

UniValue getaccountaddress(const UniValue& params)
{
    accountAddressDeprecationCheck("getaccountaddress");

    // Parse the account first so we don't generate a key if there's an error
    string strAccount = AccountFromValue(params[0]);

    UniValue ret(UniValue::VSTR);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    ret = EncodeDestination(GetAccountAddress(strAccount));

    return ret;
}

static const RPCHelpMan setaccount_help{
    "setaccount",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Sets the account associated with the given address.",
    {
        {"gridcoinaddress", RPCArg::Type::STR, RPCArg::Optional::NO, "The address."},
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "The account name. Default: empty string."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("setaccount", "\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\" \"myaccount\"") +
        HelpExampleRpc("setaccount", "\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\", \"myaccount\"")},
};
const RPCHelpMan& setaccount_helpman() { return setaccount_help; }

UniValue setaccount(const UniValue& params)
{
    warnAccountRpcDeprecated("setaccount");

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDestination address = DecodeDestination(params[0].get_str());
    if (!IsValidDestination(address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin address");

    string strAccount;
    if (params.size() > 1)
        strAccount = AccountFromValue(params[1]);

    // The 'unused current key' fixup below is an account-only concept (it detaches another
    // account's current key) with no label analogue, so it only runs when accounts are
    // explicitly enabled. Without -enableaccounts, setaccount behaves like setlabel.
    if (gArgs.GetBoolArg("-enableaccounts", false) && pwalletMain->mapAddressBook.count(address))
    {
        string strOldAccount = pwalletMain->mapAddressBook[address].name;
        if (address == GetAccountAddress(strOldAccount))
            GetAccountAddress(strOldAccount, true);
    }

    pwalletMain->SetAddressBookName(address, strAccount);
    pwalletMain->SetAddressBookPurpose(address,
        (IsMine(*pwalletMain, address) != ISMINE_NO) ? "receive" : "send");

    return NullUniValue;
}


static const RPCHelpMan getaccount_help{
    "getaccount",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Returns the account associated with the given address.",
    {
        {"gridcoinaddress", RPCArg::Type::STR, RPCArg::Optional::NO, "The address."},
    },
    RPCResult{RPCResult::Type::STR, "", "The account name (empty string for the default account)."},
    RPCExamples{
        HelpExampleCli("getaccount", "\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\"") +
        HelpExampleRpc("getaccount", "\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\"")},
};
const RPCHelpMan& getaccount_helpman() { return getaccount_help; }

UniValue getaccount(const UniValue& params)
{
    warnAccountRpcDeprecated("getaccount");

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDestination address = DecodeDestination(params[0].get_str());
    if (!IsValidDestination(address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin address");

    string strAccount;

    auto mi = pwalletMain->mapAddressBook.find(address);
    if (mi != pwalletMain->mapAddressBook.end() && !mi->second.name.empty()) {
        strAccount = mi->second.name;
    }
    return strAccount;
}


static const RPCHelpMan getaddressesbyaccount_help{
    "getaddressesbyaccount",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Returns the list of addresses for the given account.",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::NO, "The account name."},
    },
    RPCResult{RPCResult::Type::ARR, "", "Addresses associated with the given account.",
        {{RPCResult::Type::STR, "address", "An address in the account."}}},
    RPCExamples{
        HelpExampleCli("getaddressesbyaccount", "\"myaccount\"") +
        HelpExampleRpc("getaddressesbyaccount", "\"myaccount\"")},
};
const RPCHelpMan& getaddressesbyaccount_helpman() { return getaddressesbyaccount_help; }

UniValue getaddressesbyaccount(const UniValue& params)
{
    warnAccountRpcDeprecated("getaddressesbyaccount");

    string strAccount = AccountFromValue(params[0]);

    // Find all addresses that have the given account
    UniValue ret(UniValue::VARR);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    for (auto const& item : pwalletMain->mapAddressBook)
    {
        const CTxDestination& address = item.first;
        const string& strName = item.second.name;
        if (strName == strAccount)
            ret.push_back(EncodeDestination(address));
    }
    return ret;
}

static const RPCHelpMan setlabel_help{
    "setlabel",
    "Sets the label associated with the given address.",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO, "The Gridcoin address to be associated with a label."},
        {"label", RPCArg::Type::STR, RPCArg::Optional::NO, "The label to assign to the address."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("setlabel", "\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\" \"tabby\"") +
        HelpExampleRpc("setlabel", "\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\", \"tabby\"")},
};
const RPCHelpMan& setlabel_helpman() { return setlabel_help; }

UniValue setlabel(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDestination dest = DecodeDestination(params[0].get_str());
    if (!IsValidDestination(dest))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin address");

    string strLabel = LabelFromValue(params[1]);

    // Owned addresses are receiving addresses; everything else is a sending address. The bool
    // returns are ignored on purpose: in-memory (non-file-backed) wallets return false even on
    // success (see CWallet::SetAddressBookName).
    pwalletMain->SetAddressBookName(dest, strLabel);
    pwalletMain->SetAddressBookPurpose(dest,
        (IsMine(*pwalletMain, dest) != ISMINE_NO) ? "receive" : "send");

    return NullUniValue;
}

static const RPCHelpMan getaddressesbylabel_help{
    "getaddressesbylabel",
    "Returns the list of addresses assigned the specified label.",
    {
        {"label", RPCArg::Type::STR, RPCArg::Optional::NO, "The label."},
    },
    RPCResult{RPCResult::Type::OBJ_DYN, "", "json object with addresses as keys",
        {
            {RPCResult::Type::OBJ, "address", "json object with information about the address",
                {
                    {RPCResult::Type::STR, "purpose", "Purpose of address: \"receive\", \"send\", or \"unknown\" for entries that predate the label system and have not yet been migrated (see migratelabels)."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getaddressesbylabel", "\"tabby\"") +
        HelpExampleRpc("getaddressesbylabel", "\"tabby\"")},
};
const RPCHelpMan& getaddressesbylabel_helpman() { return getaddressesbylabel_help; }

UniValue getaddressesbylabel(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    string strLabel = LabelFromValue(params[0]);

    // Bitcoin 0.17 shape: an object keyed by address, each value an object carrying the purpose.
    // mapAddressBook keys are unique CTxDestinations and EncodeDestination is 1:1, so no dedup
    // guard is needed.
    UniValue ret(UniValue::VOBJ);
    for (auto const& item : pwalletMain->mapAddressBook)
    {
        if (item.second.name != strLabel)
            continue;
        UniValue value(UniValue::VOBJ);
        value.pushKV("purpose", item.second.purpose);
        ret.pushKV(EncodeDestination(item.first), value);
    }

    if (ret.empty())
        throw JSONRPCError(RPC_WALLET_INVALID_LABEL_NAME, string("No addresses with label ") + strLabel);

    return ret;
}

static const RPCHelpMan listlabels_help{
    "listlabels",
    "Returns the list of all labels, or labels that are assigned to addresses with a specific purpose.",
    {
        {"purpose", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "Address purpose to list labels for ('send','receive'). An empty string is the same as not providing this argument."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::STR, "label", "Label name."},
        }},
    RPCExamples{
        "\nList all labels\n"
        + HelpExampleCli("listlabels", "") +
        "\nList labels that have receiving addresses\n"
        + HelpExampleCli("listlabels", "receive") +
        "\nAs a JSON-RPC call\n"
        + HelpExampleRpc("listlabels", "receive")},
};
const RPCHelpMan& listlabels_helpman() { return listlabels_help; }

UniValue listlabels(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    string strPurpose;
    if (params.size() > 0)
        strPurpose = params[0].get_str();

    // Reject an unknown purpose filter rather than silently returning [] (matches Bitcoin).
    if (!strPurpose.empty() && strPurpose != "send" && strPurpose != "receive")
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid purpose (expected \"send\" or \"receive\")");

    // std::set gives sorted, de-duplicated label names.
    set<string> setLabels;
    for (auto const& entry : pwalletMain->mapAddressBook)
    {
        // Skip the implicit empty default label (e.g. GetAccountAddress / default-key stubs).
        if (entry.second.name.empty())
            continue;
        if (strPurpose.empty() || entry.second.purpose == strPurpose)
            setLabels.insert(entry.second.name);
    }

    UniValue ret(UniValue::VARR);
    for (auto const& name : setLabels)
        ret.push_back(name);

    return ret;
}

//! Defined beside the receivedby* tally further down, where its definition belongs; declared
//! here because migratelabels books exactly the set it returns.
static void GetQualifyingUnbookedAddresses(set<CTxDestination>& setAddress, int nMinDepth,
                                           const isminefilter& filter)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet);

static const RPCHelpMan migratelabels_help{
    "migratelabels",
    "One-time maintenance for the accounts -> labels transition: backfill the purpose\n"
    "(\"receive\"/\"send\") on address-book entries that predate the label system and loaded with\n"
    "purpose \"unknown\". Owned addresses are tagged \"receive\", all others \"send\".\n"
    "\n"
    "The address-book names themselves need no conversion -- an account name already IS the\n"
    "label -- so this only fills in the missing purpose so entries are first-class labels (e.g.\n"
    "so `listlabels \"receive\"` finds them).\n"
    "\n"
    "It also books wallet addresses that have no address-book entry at all but were paid at\n"
    "least once from outside the wallet, under the default \"\" label with purpose \"receive\" --\n"
    "the same set listreceivedbylabel already groups under \"\". This is what setlabel <address>\n"
    "\"\" would do for each of them, and it makes getreceivedbylabel \"\" and the \"\" row of\n"
    "listreceivedbylabel agree by construction rather than by parallel tallies. Addresses that\n"
    "only ever received change are not booked.\n"
    "\n"
    "Safe to run repeatedly: entries that already carry a purpose are left untouched, and an\n"
    "address booked by a previous run is no longer unbooked.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "examined", "Number of address-book entries examined."},
            {RPCResult::Type::NUM, "updated", "Number of entries whose purpose was backfilled."},
            {RPCResult::Type::NUM, "booked", "Number of previously unbooked addresses with an "
                                             "external receipt that were added under \"\"."},
        }},
    RPCExamples{
        HelpExampleCli("migratelabels", "") +
        HelpExampleRpc("migratelabels", "")},
};
const RPCHelpMan& migratelabels_helpman() { return migratelabels_help; }

UniValue migratelabels(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Collect first, then update: SetAddressBookPurpose persists and emits a signal per entry.
    // It only assigns to an existing map node's value (no key insert/erase), so iterating while
    // updating would be safe -- collecting first just keeps the read and write passes separate
    // and avoids redundant work.
    vector<CTxDestination> vUpdate;
    int nExamined = 0;
    for (auto const& entry : pwalletMain->mapAddressBook)
    {
        ++nExamined;
        if (entry.second.purpose == "unknown")
            vUpdate.push_back(entry.first);
    }

    for (auto const& dest : vUpdate)
        pwalletMain->SetAddressBookPurpose(dest,
            (IsMine(*pwalletMain, dest) != ISMINE_NO) ? "receive" : "send");

    // Book what the grouped receivedby views already surface under "": wallet addresses
    // (including watch-only, per ISMINE_ALL below) with no
    // address-book entry that were paid at least once from outside the wallet. Booking them is
    // what makes the default-label views agree by construction -- GetAccountAddresses("") then
    // returns them, so the twin tally and the grouped "" row read the same address set instead
    // of arriving at it two ways.
    //
    // minconf 0 deliberately: this is a one-time migration over receipts that already exist,
    // and an address is no less ours for having been paid in an unconfirmed transaction.
    //
    // The pair of calls is exactly what setlabel(<address>, "") does. Re-running is a no-op:
    // GetQualifyingUnbookedAddresses skips anything already in the address book.
    set<CTxDestination> setUnbooked;
    GetQualifyingUnbookedAddresses(setUnbooked, 0, ISMINE_ALL);

    for (auto const& dest : setUnbooked) {
        pwalletMain->SetAddressBookName(dest, "");
        pwalletMain->SetAddressBookPurpose(dest, "receive");
    }

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("examined", nExamined);
    ret.pushKV("updated", (int)vUpdate.size());
    ret.pushKV("booked", (int)setUnbooked.size());
    return ret;
}

static const RPCHelpMan sendtoaddress_help{
    "sendtoaddress",
    "Send an amount of GRC to the given Gridcoin address. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address to send to."},
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::NO,
            "The amount in GRC to send (rounded to the nearest 0.000001)."},
        {"comment", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Comment used to store what the transaction is for. Not part of the transaction, just kept in your wallet."},
        {"comment_to", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Comment to store the name of the person or organization to which you're sending the transaction. Not part of the transaction."},
        {"message", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Optional message to add to the receiver (TxMessage contract). Accepted but "
            "DISCARDED once MESSAGE contracts are disabled by the network; the payment is "
            "still sent and a warning is written to the log. The argument is retained so "
            "existing callers keep working."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "txid", "The transaction id."},
    RPCExamples{
        HelpExampleCli("sendtoaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\" 100") +
        HelpExampleCli("sendtoaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\" 100 \"donation\" \"charity\"") +
        HelpExampleRpc("sendtoaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\", 100, \"donation\", \"charity\"")},
};
const RPCHelpMan& sendtoaddress_helpman() { return sendtoaddress_help; }

UniValue sendtoaddress(const UniValue& params)
{
    // Declared before the guard so it announces after that guard releases: the
    // relay path takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391).
    DeferredRelay relay;

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDestination address = DecodeDestination(params[0].get_str());
    if (!IsValidDestination(address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin address");

    // Amount
    int64_t nAmount = AmountFromValue(params[1]);

    // Wallet comments
    CWalletTx wtx;
    if (params.size() > 2 && !params[2].isNull() && !params[2].get_str().empty())
        wtx.mapValue["comment"] = params[2].get_str();
    if (params.size() > 3 && !params[3].isNull() && !params[3].get_str().empty())
        wtx.mapValue["to"]      = params[3].get_str();
    if (params.size() > 4 && !params[4].isNull() && !params[4].get_str().empty()) {
        // The `message` argument is retained deliberately after MESSAGE contracts
        // are disabled, rather than removed: dropping it would turn every existing
        // caller's invocation into a "too many parameters" error at the mandatory.
        // Instead the payment still goes through and the message is discarded, so a
        // caller that ignores the warning loses the note, not the send.
        //
        // The result stays a bare txid string, so there is nowhere in the return to
        // put the warning; it goes to the log. Changing the result to an object to
        // carry it would break every client parsing the string and would alter the
        // RPC's heritage fingerprint, which is a worse trade than a log line.
        //
        // Tested against nBestHeight + 1, the height this transaction could first
        // be mined at, rather than the current tip: that is what CheckContracts
        // will judge it by in a block, and it stops the wallet from building a
        // transaction that is already doomed on the last block before the gate.
        if (!IsMessageContractEnabled(nBestHeight + 1)) {
            // Worded as intent, not outcome: this runs before
            // SendMoneyToDestination(), so claiming the payment was sent would
            // record a payment that a later failure never made. What is certain
            // at this point is only that no message contract will be attached.
            LogPrintf("WARNING: %s: MESSAGE contracts are disabled from height %d; the message "
                      "argument is being discarded and the payment attempted without it.",
                      __func__, GetMessageContractDisableHeight());
        } else {
            CMutableTransaction mtx;
            mtx.vContracts.emplace_back(
                GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, params[4].get_str()));
            static_cast<CTransaction&>(wtx) = CTransaction(std::move(mtx));
        }
    }

    // Refused for a staking-only unlock too, unless this thread may use the
    // keys, as sendmany and sendfrom are.
    EnsureWalletIsUnlocked();

    string strError = pwalletMain->SendMoneyToDestination(address, nAmount, wtx, &relay);
    if (!strError.empty())
        throw JSONRPCError(RPC_WALLET_ERROR, strError);

    return wtx.GetHash().GetHex();
}

static const RPCHelpMan listaddressgroupings_help{
    "listaddressgroupings",
    "Lists groups of addresses which have had their common ownership made public by "
    "common use as inputs or as the resulting change in past transactions.",
    {},
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::ARR, "", "A grouping of addresses",
                {
                    {RPCResult::Type::ARR_FIXED, "", "address/balance/account triple",
                        {
                            {RPCResult::Type::STR, "address", "The Gridcoin address."},
                            {RPCResult::Type::STR_AMOUNT, "balance", "The balance attributed to the address."},
                            {RPCResult::Type::STR, "account", /*optional=*/true, "Account name (deprecated; present when set)."},
                        }},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listaddressgroupings", "") +
        HelpExampleRpc("listaddressgroupings", "")},
};
const RPCHelpMan& listaddressgroupings_helpman() { return listaddressgroupings_help; }

UniValue listaddressgroupings(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    UniValue jsonGroupings(UniValue::VARR);
    map<CTxDestination, int64_t> balances = pwalletMain->GetAddressBalances();
    for (auto const& grouping : pwalletMain->GetAddressGroupings())
    {
        UniValue jsonGrouping(UniValue::VARR);
        for (auto const& address : grouping)
        {
            UniValue addressInfo(UniValue::VARR);
            addressInfo.push_back(EncodeDestination(address));
            addressInfo.push_back(ValueFromAmount(balances[address]));
            {
                if (pwalletMain->mapAddressBook.find(address) != pwalletMain->mapAddressBook.end())
                    addressInfo.push_back(pwalletMain->mapAddressBook.find(address)->second.name);
            }
            jsonGrouping.push_back(addressInfo);
        }
        jsonGroupings.push_back(jsonGrouping);
    }
    return jsonGroupings;
}

static const RPCHelpMan signmessage_help{
    "signmessage",
    "Sign a message with the private key of an address. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address that owns the private key to sign with."},
        {"message", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The message to sign."},
    },
    RPCResult{RPCResult::Type::STR, "signature", "The base64-encoded compact signature."},
    RPCExamples{
        HelpExampleCli("signmessage", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\" \"hello world\"") +
        HelpExampleRpc("signmessage", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\", \"hello world\"")},
};
const RPCHelpMan& signmessage_helpman() { return signmessage_help; }

UniValue signmessage(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    EnsureWalletIsUnlocked();

    string strAddress = params[0].get_str();
    string strMessage = params[1].get_str();

    CTxDestination addr = DecodeDestination(strAddress);
    if (!IsValidDestination(addr))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid address");

    CKeyID* keyID = std::get_if<CKeyID>(&addr);
    if (!keyID)
        throw JSONRPCError(RPC_TYPE_ERROR, "Address does not refer to key");

    CKey key;
    if (!pwalletMain->GetKey(*keyID, key))
        throw JSONRPCError(RPC_WALLET_ERROR, "Private key not available");

    CDataStream ss(SER_GETHASH, 0);
    ss << strMessageMagic;
    ss << strMessage;

    vector<unsigned char> vchSig;
    if (!key.SignCompact(Hash(ss), vchSig))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Sign failed");

    return EncodeBase64(&vchSig[0], vchSig.size());
}

static const RPCHelpMan verifymessage_help{
    "verifymessage",
    "Verify a signed message.",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address that signed the message."},
        {"signature", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The base64-encoded compact signature produced by signmessage."},
        {"message", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The message that was signed."},
    },
    RPCResult{RPCResult::Type::BOOL, "verified", "true if the signature verifies the message for the address."},
    RPCExamples{
        HelpExampleCli("verifymessage", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\" \"signature\" \"hello world\"") +
        HelpExampleRpc("verifymessage", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\", \"signature\", \"hello world\"")},
};
const RPCHelpMan& verifymessage_helpman() { return verifymessage_help; }

UniValue verifymessage(const UniValue& params)
{
    string strAddress  = params[0].get_str();
    string strSign     = params[1].get_str();
    string strMessage  = params[2].get_str();

    LOCK(cs_main);

    CTxDestination addr = DecodeDestination(strAddress);
    if (!IsValidDestination(addr))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid address");

    CKeyID* keyID = std::get_if<CKeyID>(&addr);
    if (!keyID)
        throw JSONRPCError(RPC_TYPE_ERROR, "Address does not refer to key");

    bool fInvalid = false;
    vector<unsigned char> vchSig = DecodeBase64(strSign.c_str(), &fInvalid);

    if (fInvalid)
        throw JSONRPCError(RPC_TYPE_ERROR, "Malformed base64 encoding");

    CDataStream ss(SER_GETHASH, 0);
    ss << strMessageMagic;
    ss << strMessage;

    CPubKey pubkey;
    if (!pubkey.RecoverCompact(Hash(ss), vchSig))
        return false;

    return pubkey.GetID() == *keyID;
}


//! One receipt this wallet can claim from a transaction, coalesced per destination.
struct ReceivedOutput
{
    CTxDestination dest;
    int64_t nAmount;
    //! Newly minted value: our stake/research reward, a sidestake paid to us, or an MRC
    //! payout. Generated value is never change, so ListReceived surfaces it on unbooked
    //! addresses even though our own coinstake is a transaction this wallet funded.
    bool fGenerated;
};

//! Shared eligibility gate for the six receivedby* RPCs. Coinbase stays excluded (a Gridcoin
//! divergence from upstream, which counts mature coinbase -- see doc/rpc-heritage.md);
//! non-final transactions are skipped; the caller's minconf applies; and generated value must
//! have matured, the same rule GetAccountBalance() and CWallet::AvailableCoins() apply, so a
//! receivedby* total never counts coins getbalance refuses to count. GetBlocksToMaturity()
//! returns 0 immediately for non-generated transactions, so the extra chain-index lookup is
//! paid only by wallet coinstakes.
static bool ReceiptTxEligible(const CWalletTx& wtx, int nMinDepth, int& nDepth)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    if (wtx.IsCoinBase() || !IsFinalTx(wtx)) return false;

    nDepth = wtx.GetDepthInMainChain();
    if (nDepth < nMinDepth) return false;

    return wtx.GetBlocksToMaturity() == 0;
}

//! Receipts this wallet can claim from wtx, one entry per destination.
//!
//! Ordinary transactions: every output owned under `filter`, at face value.
//!
//! Coinstakes need netting. A Gridcoin coinstake both RETURNS the staked principal and MINTS
//! the reward (see SplitCoinStakeOutput in miner.cpp): vout[0] is the empty marker, vout[1..m]
//! all carry vout[1]'s scriptPubKey and hold the principal plus our cut of the reward, then
//! come the sidestakes and, last, the MRC payouts. Crediting the split outputs at face value
//! would report the principal we already owned as income, so they are summed and the staked
//! principal is netted out. Every other owned output -- a sidestake or MRC payout back to us,
//! or anything we own in a coinstake somebody else staked -- is a face-value receipt.
//!
//! `filter` must be at least as permissive as the ownership test the caller applies to
//! outputs: the principal is resolved with GetDebit(filter), and a narrower filter silently
//! reports 0, which would book a watch-only staker's whole principal as income.
static void TallyTxReceipts(const CWalletTx& wtx, const isminefilter& filter,
                            std::vector<ReceivedOutput>& vReceived)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    vReceived.clear();

    // Coalesce per destination. One coinstake really can pay the same destination twice: a
    // voluntary sidestake back to the staking address is built with SetDestination (P2PKH)
    // while the coinstake output is P2PK (CreateCoinStake converts TX_PUBKEYHASH kernels), so
    // the script-equality self-sidestake guard in SplitCoinStakeOutput never fires. Both
    // scripts extract to the same CKeyID, so coalescing keeps them on one row -- and it stops
    // one transaction pushing its txid into a tallyitem more than once.
    const auto credit_receipt = [&vReceived](const CTxDestination& dest, int64_t nValue, bool fGenerated) {
        for (ReceivedOutput& out : vReceived) {
            if (out.dest == dest) {
                out.nAmount += nValue;
                out.fGenerated |= fGenerated;
                return;
            }
        }
        vReceived.push_back({dest, nValue, fGenerated});
    };

    const bool fIsCoinStake = wtx.IsCoinStake();

    // vout[1] has the same owner as the coinstake input (consensus), so it decides whether we
    // staked this block or were merely paid by it. IsCoinStake() guarantees vout.size() >= 2.
    const bool fStakeIsMine = fIsCoinStake
        && (IsMine(*pwalletMain, wtx.vout[1].scriptPubKey) & filter);

    CTxDestination stakeDest;
    bool fHaveStakeDest = false;
    int64_t nStakeGroup = 0;

    if (fStakeIsMine) {
        fHaveStakeDest = ExtractDestination(wtx.vout[1].scriptPubKey, stakeDest);
    }

    // Only a coinstake carries the empty marker at vout[0]; every other transaction can be
    // paid at index 0, and coinbase is already excluded by ReceiptTxEligible.
    for (unsigned int i = fIsCoinStake ? 1 : 0; i < wtx.vout.size(); ++i)
    {
        const CTxOut& txout = wtx.vout[i];

        // A stake split, not a receipt: it carries the principal back to us and is netted
        // below. Equal scripts imply an equal destination, so an owned output at a DIFFERENT
        // destination can never be absorbed into the group.
        if (fStakeIsMine && txout.scriptPubKey == wtx.vout[1].scriptPubKey) {
            nStakeGroup += txout.nValue;
            continue;
        }

        CTxDestination dest;
        if (!ExtractDestination(txout.scriptPubKey, dest)) continue;
        if (!(IsMine(*pwalletMain, dest) & filter)) continue;

        credit_receipt(dest, txout.nValue, fIsCoinStake);
    }

    if (!fStakeIsMine || !fHaveStakeDest) return;

    // GetDebit() resolves the staked input through mapWallet. If the funding transaction is
    // not there -- a wallet restored without a full rescan, or a key imported after the fact
    // -- it reports 0 and the principal becomes indistinguishable from the reward. Drop the
    // group rather than book the principal as income.
    const int64_t nPrincipal = wtx.GetDebit(filter);

    if (nPrincipal <= 0) {
        LogPrint(BCLog::LogFlags::VERBOSE, "%s: coinstake %s: staked input not in the wallet; "
                 "omitting the stake reward from the received tally", __func__,
                 wtx.GetHash().ToString());
        return;
    }

    credit_receipt(stakeDest, std::max<int64_t>(0, nStakeGroup - nPrincipal), true);
}

static const RPCHelpMan getreceivedbyaddress_help{
    "getreceivedbyaddress",
    "Returns the total amount received by the given Gridcoin address in transactions "
    "with at least [minconf] confirmations.\n"
    "\n"
    "Coinstake receipts are included. A sidestake or MRC payout received from another\n"
    "staker's coinstake counts at face value; a coinstake this wallet staked counts only\n"
    "the net reward, because the staked principal it returns is not income. Generated\n"
    "amounts are counted only once mature. Coinbase outputs are never counted.\n"
    "\n"
    "Outputs are matched by destination, so amounts paid to the address as a bare public\n"
    "key (the form every coinstake output takes) are counted too.",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address to total received-by."},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Minimum number of confirmations for transactions to be counted (default: 1)."},
    },
    RPCResult{RPCResult::Type::STR_AMOUNT, "amount",
        "The total amount received by the address."},
    RPCExamples{
        HelpExampleCli("getreceivedbyaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\" 6") +
        HelpExampleRpc("getreceivedbyaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\", 6")},
};
const RPCHelpMan& getreceivedbyaddress_helpman() { return getreceivedbyaddress_help; }

UniValue getreceivedbyaddress(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Bitcoin address
    CTxDestination address = DecodeDestination(params[0].get_str());
    if (!IsValidDestination(address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin address");
    if (IsMine(*pwalletMain, address) == ISMINE_NO)
        return ValueFromAmount(0);

    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 1)
        nMinDepth = params[1].get_int();

    // Tally. Matching is by destination, not by raw scriptPubKey: a coinstake pays P2PK even
    // when the staked UTXO was P2PKH (CreateCoinStake converts the kernel script), so a script
    // comparison against the address would miss every staking receipt -- and every plain P2PK
    // payment, which listreceivedbyaddress has always counted.
    int64_t nAmount = 0;
    std::vector<ReceivedOutput> vReceived;

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;

        int nDepth = 0;
        if (!ReceiptTxEligible(wtx, nMinDepth, nDepth)) continue;

        // ISMINE_ALL: this RPC has no watch-only switch and has always counted watch-only
        // receipts, so the coinstake principal must be netted over the same ownership set.
        TallyTxReceipts(wtx, ISMINE_ALL, vReceived);

        for (auto const& received : vReceived) {
            if (received.dest == address) {
                nAmount += received.nAmount;
            }
        }
    }

    return ValueFromAmount(nAmount);
}


void GetAccountAddresses(string strAccount, set<CTxDestination>& setAddress) EXCLUSIVE_LOCKS_REQUIRED(pwalletMain->cs_wallet)
{
    for (auto const& item : pwalletMain->mapAddressBook)
    {
        const CTxDestination& address = item.first;
        const string& strName = item.second.name;
        if (strName == strAccount)
            setAddress.insert(address);
    }
}

static const RPCHelpMan getreceivedbyaccount_help{
    "getreceivedbyaccount",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Use getreceivedbylabel instead.\n"
    "\n"
    "Returns the total amount received by addresses with <account> in transactions with at least\n"
    "[minconf] confirmations.\n"
    "\n"
    "Addresses carrying <account> in the address book are tallied. For the default \"\"\n"
    "account the tally also includes wallet addresses with no address book entry that were\n"
    "paid at least once from outside the wallet -- the same set listreceivedbyaccount groups\n"
    "under \"\" when called with includeWatchonly=true (this tally, like this RPC's booked\n"
    "tally, has always included watch-only). An unbooked address that only ever received\n"
    "change stays excluded.\n"
    "\n"
    "Coinstake receipts are included. A sidestake or MRC payout received from another\n"
    "staker's coinstake counts at face value; a coinstake this wallet staked counts only\n"
    "the net reward, because the staked principal it returns is not income. Generated\n"
    "amounts are counted only once mature. Coinbase outputs are never counted.",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::NO, "The account name."},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Minimum confirmations. Default: 1."},
    },
    RPCResult{RPCResult::Type::STR_AMOUNT, "", "Total amount received by addresses in the account."},
    RPCExamples{
        HelpExampleCli("getreceivedbyaccount", "\"myaccount\"") +
        HelpExampleCli("getreceivedbyaccount", "\"myaccount\" 6") +
        HelpExampleRpc("getreceivedbyaccount", "\"myaccount\", 6")},
};
const RPCHelpMan& getreceivedbyaccount_helpman() { return getreceivedbyaccount_help; }

//! Wallet destinations with no address book entry that were paid at least once from outside
//! the wallet -- the set ListReceived folds into its "" row when invoked over the same
//! ownership filter (see the loop at the end of ListReceived, and CWallet::IsChange for why a
//! purely internal receipt does not qualify). Callers here pass ISMINE_ALL, matching the
//! twins' historical inclusion of watch-only; the list variants include watch-only only with
//! includeWatchonly=true, so a purely watch-only unbooked address appears in the twins but
//! not in a default list invocation -- the same asymmetry the booked "" tally has always had.
//! Generated value qualifies even though our own coinstake is a transaction this wallet
//! funded, matching the fGenerated arm there.
//!
//! Deliberately a second walk rather than shared code: ListReceived needs the per-address
//! tally it is already accumulating, so folding this in would either duplicate that work or
//! reshape a function six RPCs depend on. The two are pinned against each other by
//! getreceivedby_default_label_matches_grouped_row in addressbook_tests.
static void GetQualifyingUnbookedAddresses(set<CTxDestination>& setAddress, int nMinDepth,
                                           const isminefilter& filter)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    std::vector<ReceivedOutput> vReceived;

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;

        int nDepth = 0;
        if (!ReceiptTxEligible(wtx, nMinDepth, nDepth)) continue;

        const bool fTxFromMe = wtx.IsFromMe(filter);

        TallyTxReceipts(wtx, filter, vReceived);

        for (auto const& received : vReceived) {
            if (fTxFromMe && !received.fGenerated) continue;
            if (pwalletMain->mapAddressBook.count(received.dest)) continue;

            setAddress.insert(received.dest);
        }
    }
}

//! Total received by the given address set in transactions with at least nMinDepth
//! confirmations. Shared tally for getreceivedbyaccount and its label twin getreceivedbylabel.
static int64_t TallyReceivedByAddresses(const set<CTxDestination>& setAddress, int nMinDepth)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    int64_t nAmount = 0;
    std::vector<ReceivedOutput> vReceived;

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;

        int nDepth = 0;
        if (!ReceiptTxEligible(wtx, nMinDepth, nDepth)) continue;

        // ISMINE_ALL: this tally has always counted watch-only receipts (the ownership test
        // below was IsMine(...) != ISMINE_NO), so the coinstake principal must be netted over
        // the same ownership set. A narrower filter would resolve it to 0.
        TallyTxReceipts(wtx, ISMINE_ALL, vReceived);

        for (auto const& received : vReceived) {
            if (setAddress.count(received.dest)) {
                nAmount += received.nAmount;
            }
        }
    }
    return nAmount;
}

UniValue getreceivedbyaccount(const UniValue& params)
{
    accountingDeprecationCheck();

    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 1)
        nMinDepth = params[1].get_int();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Get the set of pub keys assigned to account
    string strAccount = AccountFromValue(params[0]);
    set<CTxDestination> setAddress;
    GetAccountAddresses(strAccount, setAddress);

    // The default account is where the grouped view also puts owned addresses carrying no
    // address book entry, so tally them here or the two answer the same question differently.
    // ISMINE_ALL is the ownership set TallyReceivedByAddresses already nets the coinstake
    // principal over, so the qualification test uses it too.
    if (strAccount.empty()) GetQualifyingUnbookedAddresses(setAddress, nMinDepth, ISMINE_ALL);

    return ValueFromAmount(TallyReceivedByAddresses(setAddress, nMinDepth));
}

static const RPCHelpMan getreceivedbylabel_help{
    "getreceivedbylabel",
    "Returns the total amount received by addresses with <label> in transactions with at least\n"
    "[minconf] confirmations.\n"
    "\n"
    "Addresses carrying <label> in the address book are tallied. For the default \"\" label\n"
    "the tally also includes wallet addresses with no address book entry that were paid at\n"
    "least once from outside the wallet -- the same set listreceivedbylabel groups under\n"
    "\"\" when called with includeWatchonly=true (this tally, like this RPC's booked tally,\n"
    "has always included watch-only). An unbooked address that only ever received change\n"
    "stays excluded.\n"
    "\n"
    "Coinstake receipts are included. A sidestake or MRC payout received from another\n"
    "staker's coinstake counts at face value; a coinstake this wallet staked counts only\n"
    "the net reward, because the staked principal it returns is not income. Generated\n"
    "amounts are counted only once mature. Coinbase outputs are never counted.",
    {
        {"label", RPCArg::Type::STR, RPCArg::Optional::NO, "The selected label, may be the default label using \"\"."},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Minimum confirmations. Default: 1."},
    },
    RPCResult{RPCResult::Type::STR_AMOUNT, "", "Total amount received for this label."},
    RPCExamples{
        HelpExampleCli("getreceivedbylabel", "\"tabby\"") +
        HelpExampleCli("getreceivedbylabel", "\"tabby\" 6") +
        HelpExampleRpc("getreceivedbylabel", "\"tabby\", 6")},
};
const RPCHelpMan& getreceivedbylabel_helpman() { return getreceivedbylabel_help; }

UniValue getreceivedbylabel(const UniValue& params)
{
    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 1)
        nMinDepth = params[1].get_int();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    // The label IS the address-book name, so the address lookup is identical to the account
    // twin's -- minus the accounting gate: this reads only the address book and wallet txs,
    // never the acentry ledger, and an unknown label simply tallies to zero (Bitcoin 0.17).
    string strLabel = LabelFromValue(params[0]);
    set<CTxDestination> setAddress;
    GetAccountAddresses(strLabel, setAddress);

    // Same default-label rollup as the account twin above.
    if (strLabel.empty()) GetQualifyingUnbookedAddresses(setAddress, nMinDepth, ISMINE_ALL);

    return ValueFromAmount(TallyReceivedByAddresses(setAddress, nMinDepth));
}

int64_t GetAccountBalance(CWalletDB& walletdb, const string& strAccount, int nMinDepth, const isminefilter& filter = ISMINE_SPENDABLE) EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    int64_t nBalance = 0;

    // Tally wallet transactions
    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;
        if (!IsFinalTx(wtx) || wtx.GetDepthInMainChain() < 0) {
            continue;
        }

        int64_t nReceived, nSent, nFee;
        wtx.GetAccountAmounts(strAccount, nReceived, nSent, nFee, filter);

        if (nReceived != 0 && wtx.GetDepthInMainChain() >= nMinDepth && wtx.GetBlocksToMaturity() == 0)
            nBalance += nReceived;
        nBalance -= nSent + nFee;
    }

    // Tally internal accounting entries
    nBalance += walletdb.GetAccountCreditDebit(strAccount);

    return nBalance;
}

int64_t GetAccountBalance(const string& strAccount, int nMinDepth, const isminefilter& filter = ISMINE_SPENDABLE) EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    CWalletDB walletdb(pwalletMain->strWalletFile);
    return GetAccountBalance(walletdb, strAccount, nMinDepth, filter);
}


static const RPCHelpMan getbalance_help{
    "getbalance",
    "If account is not specified, returns the server's total available balance. "
    "If account is specified, returns the balance in the account. "
    "Note that the account \"\" is not the same as leaving the parameter out. "
    "The server total may be different to the balance in the default \"\" account.",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The selected account, or \"*\" for the entire wallet (default account is \"\"). "
            "Accounts subsystem is deprecated and may be removed in a future release."},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Only include transactions confirmed at least this many times (default: 1)."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Also include balance in watchonly addresses (see 'importaddress'). Default: false."},
    },
    RPCResult{RPCResult::Type::STR_AMOUNT, "amount", "The total amount in GRC for this account/wallet."},
    RPCExamples{
        HelpExampleCli("getbalance", "") +
        HelpExampleCli("getbalance", "\"*\" 5") +
        HelpExampleRpc("getbalance", "\"*\", 5")},
};
const RPCHelpMan& getbalance_helpman() { return getbalance_help; }

UniValue getbalance(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (params.size() == 0)
        return  ValueFromAmount(pwalletMain->GetBalance());

    int nMinDepth = 1;
    isminefilter filter = ISMINE_SPENDABLE;

    if (params.size() > 1)
    {
        nMinDepth = params[1].get_int();
        if (params.size() > 2)
        {
            if (params[2].get_bool()) filter = filter | ISMINE_WATCH_ONLY;
        }
    }

    if (params[0].get_str() == "*")
    {
        // Calculate total balance a different way from GetBalance()
        // (GetBalance() sums up all unspent TxOuts)
        // getbalance and getbalance '*' 0 should return the same number.
        int64_t nBalance = 0;

        for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
        {
            const CWalletTx& wtx = it->second;
            if (!wtx.IsTrusted())
                continue;

            int64_t allFee;
            string strSentAccount;
            list<COutputEntry> listReceived;
            list<COutputEntry> listSent;

            wtx.GetAmounts(listReceived, listSent, allFee, strSentAccount, filter);

            if (wtx.GetDepthInMainChain() >= nMinDepth && wtx.GetBlocksToMaturity() == 0)
            {
                for (auto const& r : listReceived)
                {
                    nBalance += r.amount;
                }
            }
            for (auto const& s : listSent)
            {
                nBalance -= s.amount;
            }

            nBalance -= allFee;
        }

    return ValueFromAmount(nBalance);
    }

    accountingDeprecationCheck();

    string strAccount = AccountFromValue(params[0]);

    int64_t nBalance = GetAccountBalance(strAccount, nMinDepth, filter);

    return ValueFromAmount(nBalance);
}

static const RPCHelpMan getbalancedetail_help{
    "getbalancedetail",
    "Returns the wallet balance broken down by the outputs that compose it. "
    "The output list is similar to listtransactions and totals to the wallet's spendable balance.",
    {
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Only include transactions confirmed at least this many times (default: 1)."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Also include balance in watchonly addresses (see 'importaddress'). Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_AMOUNT, "balance", "Sum of received minus sent, in GRC."},
            {RPCResult::Type::STR_AMOUNT, "fees", "Sum of fees attributed to this wallet's transactions."},
            {RPCResult::Type::ARR, "list", "",
                {
                    {RPCResult::Type::ELISION, "", "output detail (see listtransactions)"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getbalancedetail", "") +
        HelpExampleCli("getbalancedetail", "6 true") +
        HelpExampleRpc("getbalancedetail", "6, true")},
};
const RPCHelpMan& getbalancedetail_helpman() { return getbalancedetail_help; }

UniValue getbalancedetail(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    int nMinDepth = 1;
    isminefilter filter = ISMINE_SPENDABLE;

    if (params.size() > 0)
    {
        nMinDepth = params[0].get_int();
        if (params.size() > 1)
        {
            if (params[1].get_bool()) filter = filter | ISMINE_WATCH_ONLY;
        }
    }

    UniValue ret(UniValue::VOBJ);
    UniValue items(UniValue::VARR);

    // Calculate total balance a different way from GetBalance()
    // (GetBalance() sums up all unspent TxOuts)
    int64_t nBalance = 0;
    int64_t totalFee = 0;

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;
        if (!wtx.IsTrusted())
            continue;

        int64_t allFee;
        string strSentAccount;
        list<COutputEntry> listReceived;
        list<COutputEntry> listSent;

        wtx.GetAmounts(listReceived, listSent, allFee, strSentAccount, filter);

        uint256 txid = wtx.GetHash();

        if (wtx.GetDepthInMainChain() >= nMinDepth && wtx.GetBlocksToMaturity() == 0)
        {
            for (auto const& r : listReceived)
            {
                std::string addressStr;

                addressStr = IsValidDestination(r.destination) ? EncodeDestination(r.destination) : std::string {};

                nBalance += r.amount;

                UniValue item(UniValue::VOBJ);

                item.pushKV("timestamp", (int64_t) wtx.nTime);
                item.pushKV("txid", txid.ToString());
                item.pushKV("address", addressStr);
                item.pushKV("amount", ValueFromAmount(r.amount));

                items.push_back(item);
            }
        }

        for (auto const& s : listSent)
        {
            std::string addressStr;

            addressStr = IsValidDestination(s.destination) ? EncodeDestination(s.destination) : std::string {};

            nBalance -= s.amount;

            UniValue item(UniValue::VOBJ);

            item.pushKV("timestamp", (int64_t) wtx.nTime);
            item.pushKV("txid", txid.ToString());
            item.pushKV("address", addressStr);
            item.pushKV("amount", ValueFromAmount(-s.amount));

            items.push_back(item);
        }

        nBalance -= allFee;
        totalFee += allFee;

        UniValue item(UniValue::VOBJ);

        if (allFee)
        {
            item.pushKV("timestamp", (int64_t) wtx.nTime);
            item.pushKV("txid", txid.ToString());
            item.pushKV("address", std::string {});
            item.pushKV("fee", ValueFromAmount(allFee));

            items.push_back(item);
        }
    }

    ret.pushKV("balance", ValueFromAmount(nBalance));
    ret.pushKV("fees", ValueFromAmount(totalFee));
    ret.pushKV("list", items);

    return ret;
}


static const RPCHelpMan getunconfirmedbalance_help{
    "getunconfirmedbalance",
    "Returns the unconfirmed balance in the wallet.",
    {},
    RPCResult{RPCResult::Type::STR_AMOUNT, "amount", "Total unconfirmed balance in GRC."},
    RPCExamples{
        HelpExampleCli("getunconfirmedbalance", "") +
        HelpExampleRpc("getunconfirmedbalance", "")},
};
const RPCHelpMan& getunconfirmedbalance_helpman() { return getunconfirmedbalance_help; }

UniValue getunconfirmedbalance(const UniValue& params)
{
    return ValueFromAmount(pwalletMain->GetUnconfirmedBalance());
}



static const RPCHelpMan movecmd_help{
    "move",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Move funds from one account in your wallet to another.\n"
    "\n"
    "Note: the C++ function name is `movecmd` (because `move` is a C++ keyword); the dispatch entry\n"
    "registers it as `move`.",
    {
        {"fromaccount", RPCArg::Type::STR, RPCArg::Optional::NO, "Source account name."},
        {"toaccount", RPCArg::Type::STR, RPCArg::Optional::NO, "Destination account name."},
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::NO, "Amount in GRC to move."},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Unused parameter retained for backwards compatibility. Default: 1."},
        {"comment", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "Optional comment string."},
    },
    RPCResult{RPCResult::Type::BOOL, "", "True on success."},
    RPCExamples{
        HelpExampleCli("move", "\"acct1\" \"acct2\" 0.01") +
        HelpExampleRpc("move", "\"acct1\", \"acct2\", 0.01")},
};
const RPCHelpMan& movecmd_helpman() { return movecmd_help; }

UniValue movecmd(const UniValue& params)
{
    accountingDeprecationCheck();

    string strFrom = AccountFromValue(params[0]);
    string strTo = AccountFromValue(params[1]);
    int64_t nAmount = AmountFromValue(params[2]);

    if (params.size() > 3)
        // unused parameter, used to be nMinDepth, keep type-checking it though
        (void)params[3].get_int();
    string strComment;
    if (params.size() > 4)
        strComment = params[4].get_str();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CWalletDB walletdb(pwalletMain->strWalletFile);
    if (!walletdb.TxnBegin())
        throw JSONRPCError(RPC_DATABASE_ERROR, "database error");

    int64_t nNow = GetAdjustedTime();

    // Debit
    CAccountingEntry debit;
    debit.nOrderPos = pwalletMain->IncOrderPosNext(&walletdb);
    debit.strAccount = strFrom;
    debit.nCreditDebit = -nAmount;
    debit.nTime = nNow;
    debit.strOtherAccount = strTo;
    debit.strComment = strComment;
    walletdb.WriteAccountingEntry(debit);

    // Credit
    CAccountingEntry credit;
    credit.nOrderPos = pwalletMain->IncOrderPosNext(&walletdb);
    credit.strAccount = strTo;
    credit.nCreditDebit = nAmount;
    credit.nTime = nNow;
    credit.strOtherAccount = strFrom;
    credit.strComment = strComment;
    walletdb.WriteAccountingEntry(credit);

    if (!walletdb.TxnCommit())
        throw JSONRPCError(RPC_DATABASE_ERROR, "database error");

    return true;
}


static const RPCHelpMan sendfrom_help{
    "sendfrom",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Send GRC from an account to a Gridcoin address. Use sendtoaddress instead. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Account to send from."},
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address to send to."},
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::NO,
            "The amount in GRC (rounded to the nearest 0.000001)."},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Only use the balance confirmed at least this many times (default: 1)."},
        {"comment", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Wallet-local comment describing what the transaction is for."},
        {"comment_to", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Wallet-local comment naming the recipient."},
        {"message", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Optional message to add to the receiver (TxMessage contract). Accepted but "
            "DISCARDED once MESSAGE contracts are disabled by the network; the payment is "
            "still sent and a warning is written to the log. The argument is retained so "
            "existing callers keep working."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "txid", "The transaction id."},
    RPCExamples{
        HelpExampleCli("sendfrom", "\"tabby\" \"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\" 100 6") +
        HelpExampleRpc("sendfrom", "\"tabby\", \"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\", 100, 6")},
};
const RPCHelpMan& sendfrom_helpman() { return sendfrom_help; }

UniValue sendfrom(const UniValue& params)
{
    // sendfrom always spends against an account's ledger balance (GetAccountBalance below),
    // so it is gated like the rest of the accounting API. Use sendtoaddress instead.
    accountingDeprecationCheck();

    string strAccount = AccountFromValue(params[0]);

    // Declared before the guard so it announces after that guard releases: the
    // relay path takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391).
    DeferredRelay relay;

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDestination address = DecodeDestination(params[1].get_str());
    if (!IsValidDestination(address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin address");
    int64_t nAmount = AmountFromValue(params[2]);

    int nMinDepth = 1;
    if (params.size() > 3)
        nMinDepth = params[3].get_int();

    CWalletTx wtx;
    wtx.strFromAccount = strAccount;
    if (params.size() > 4 && !params[4].isNull() && !params[4].get_str().empty())
        wtx.mapValue["comment"] = params[4].get_str();
    if (params.size() > 5 && !params[5].isNull() && !params[5].get_str().empty())
        wtx.mapValue["to"]      = params[5].get_str();
    if (params.size() > 6 && !params[6].isNull() && !params[6].get_str().empty()) {
        // Same treatment as sendtoaddress: the argument stays, the message is
        // discarded once MESSAGE contracts are disabled, and the payment still
        // goes out. See the comment there for why the warning is logged rather
        // than returned.
        if (!IsMessageContractEnabled(nBestHeight + 1)) {
            // Worded as intent, not outcome: this runs before
            // SendMoneyToDestination(), so claiming the payment was sent would
            // record a payment that a later failure never made. What is certain
            // at this point is only that no message contract will be attached.
            LogPrintf("WARNING: %s: MESSAGE contracts are disabled from height %d; the message "
                      "argument is being discarded and the payment attempted without it.",
                      __func__, GetMessageContractDisableHeight());
        } else {
            CMutableTransaction mtx;
            mtx.vContracts.emplace_back(
                GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, params[6].get_str()));
            static_cast<CTransaction&>(wtx) = CTransaction(std::move(mtx));
        }
    }

    EnsureWalletIsUnlocked();

    // Check funds
    int64_t nBalance = GetAccountBalance(strAccount, nMinDepth);
    if (nAmount > nBalance)
        throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS, "Account has insufficient funds");

    // Send
    string strError = pwalletMain->SendMoneyToDestination(address, nAmount, wtx, &relay);
    if (!strError.empty())
        throw JSONRPCError(RPC_WALLET_ERROR, strError);

    return wtx.GetHash().GetHex();
}

static const RPCHelpMan sendmany_help{
    "sendmany",
    "Send GRC to multiple addresses in a single transaction. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"fromaccount", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Specify account name to use; use \"\" to use all addresses in the wallet. "
            "Accounts subsystem is deprecated and may be removed in a future release."},
        {"amounts", RPCArg::Type::OBJ_USER_KEYS, RPCArg::Optional::NO,
            "A JSON object with addresses as keys and GRC amounts as values.",
            {
                {"address", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED,
                    "GRC amount to send to this address (rounded to the nearest 0.000001)."},
            }},
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Only use balance confirmed at least this many times (default: 1)."},
        {"comment", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Wallet-local comment describing what the transaction is for."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "txid", "The transaction id."},
    RPCExamples{
        HelpExampleCli("sendmany",
            "\"\" \"{\\\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\\\":1.5,\\\"SkNNd1234567890abcdefghijklmnopqr\\\":0.5}\"") +
        HelpExampleRpc("sendmany",
            "\"\", {\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\":1.5,\"SkNNd1234567890abcdefghijklmnopqr\":0.5}")},
};
const RPCHelpMan& sendmany_helpman() { return sendmany_help; }

UniValue sendmany(const UniValue& params)
{
    string strAccount = AccountFromValue(params[0]);
    bool bFromAccount = false;

    if (!strAccount.empty())
        bFromAccount = true;

    // `sendmany "" {...}` is the normal whole-wallet send and stays ungated. Only a real
    // named fromaccount draws on the deprecated account-balance ledger.
    if (bFromAccount)
        accountingDeprecationCheck();

    UniValue sendTo = params[1].get_obj();
    int nMinDepth = 1;
    if (params.size() > 2)
        nMinDepth = params[2].get_int();

    // Announced after this scope unlocks: the relay path reached from
    // CommitTransaction takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391). Declared before the guard so it
    // outlives it.
    DeferredRelay relay;

    LOCK2(cs_main, pwalletMain->cs_wallet);

    CWalletTx wtx;

    if (bFromAccount)
        wtx.strFromAccount = strAccount;

    if (params.size() > 3 && !params[3].isNull() && !params[3].get_str().empty())
        wtx.mapValue["comment"] = params[3].get_str();

    set<CTxDestination> setAddress;
    vector<pair<CScript, int64_t> > vecSend;
    vector<string> addrList = sendTo.getKeys();

    int64_t totalAmount = 0;
    for (auto const& name_: addrList)
    {
        CTxDestination address = DecodeDestination(name_);
        if (!IsValidDestination(address))
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, string("Invalid Gridcoin address: ")+name_);

        if (setAddress.count(address))
            throw JSONRPCError(RPC_INVALID_PARAMETER, string("Invalid parameter, duplicated address: ")+name_);
        setAddress.insert(address);

        CScript scriptPubKey;
        scriptPubKey.SetDestination(address);
        int64_t nAmount = AmountFromValue(sendTo[name_]);

        totalAmount += nAmount;

        vecSend.push_back(make_pair(scriptPubKey, nAmount));
    }

    EnsureWalletIsUnlocked();

    // Check funds & Support non-account sendmany
    int64_t nBalance = 0;

    if (bFromAccount) {
        nBalance = GetAccountBalance(strAccount, nMinDepth);
    } else {
        isminefilter filter = ISMINE_SPENDABLE;

        for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
        {
            const CWalletTx& wtx = it->second;
            if (!wtx.IsTrusted()) {
                continue;
            }

            int64_t allFee;
            string strSentAccount;
            list<COutputEntry> listReceived;
            list<COutputEntry> listSent;
            wtx.GetAmounts(listReceived, listSent, allFee, strSentAccount, filter);
            if (wtx.GetDepthInMainChain() >= nMinDepth && wtx.GetBlocksToMaturity() == 0)
            {
                for (auto const& r : listReceived) {
                    nBalance += r.amount;
                }
            }
            for (auto const& r : listSent) {
                nBalance -= r.amount;
            }
            nBalance -= allFee;
        }
    }

    if (totalAmount > nBalance)
        throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS, "Account has insufficient funds");

    // Send
    CReserveKey keyChange(pwalletMain);
    int64_t nFeeRequired = 0;
    bool fCreated = pwalletMain->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired);
    if (!fCreated)
    {
        if (totalAmount + nFeeRequired > pwalletMain->GetBalance())
            throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS, "Insufficient funds");
        throw JSONRPCError(RPC_WALLET_ERROR, "Transaction creation failed");
    }
    if (!pwalletMain->CommitTransaction(wtx, keyChange, &relay))
        throw JSONRPCError(RPC_WALLET_ERROR, "Transaction commit failed");

    return wtx.GetHash().GetHex();
}

static const RPCHelpMan addmultisigaddress_help{
    "addmultisigaddress",
    "Add a nrequired-to-sign multisignature address to the wallet. "
    "Each key is a Gridcoin address or hex-encoded public key. "
    "If [account] is specified, assign address to [account].",
    {
        {"nrequired", RPCArg::Type::NUM, RPCArg::Optional::NO,
            "The number of required signatures out of the n keys."},
        {"keys", RPCArg::Type::ARR, RPCArg::Optional::NO,
            "A JSON array of Gridcoin addresses or hex-encoded public keys.",
            {
                {"key", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
                    "A Gridcoin address or hex-encoded public key."},
            }},
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The account name (deprecated; accounts subsystem is deprecated and may be removed in a future release)."},
    },
    RPCResult{RPCResult::Type::STR, "address", "The P2SH multisig address."},
    RPCExamples{
        HelpExampleCli("addmultisigaddress",
            "2 \"[\\\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\\\",\\\"SkNNd1234567890abcdefghijklmnopqr\\\"]\"") +
        HelpExampleRpc("addmultisigaddress",
            "2, [\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\",\"SkNNd1234567890abcdefghijklmnopqr\"]")},
};
const RPCHelpMan& addmultisigaddress_helpman() { return addmultisigaddress_help; }

UniValue addmultisigaddress(const UniValue& params)
{
    int nRequired = params[0].get_int();
    const UniValue& keys = params[1].get_array();
    string strAccount;
    if (params.size() > 2)
        strAccount = AccountFromValue(params[2]);

    // Gather public keys
    if (nRequired < 1)
        throw runtime_error("a multisignature address must require at least one key to redeem");
    if ((int)keys.size() < nRequired)
        throw runtime_error(
            strprintf("not enough keys supplied "
                      "(got %" PRIszu " keys, but need at least %d to redeem)", keys.size(), nRequired));

    if (keys.size() > 16)       throw runtime_error("Number of addresses involved in the multisignature address creation > 16\nReduce the number");

    std::vector<CPubKey> pubkeys;
    pubkeys.reserve(keys.size());

    LOCK2(cs_main, pwalletMain->cs_wallet);

    for (unsigned int i = 0; i < keys.size(); i++)
    {
        const std::string& ks = keys[i].get_str();

        // Case 1: Bitcoin address and we have full public key:
        CTxDestination address = DecodeDestination(ks);
        if (IsValidDestination(address))
        {
            CKeyID* keyID = std::get_if<CKeyID>(&address);
            if (!keyID)
                throw runtime_error(
                    strprintf("%s does not refer to a key",ks));
            CPubKey vchPubKey;
            if (!pwalletMain->GetPubKey(*keyID, vchPubKey))
                throw runtime_error(
                    strprintf("no full public key for address %s",ks));
            if (!vchPubKey.IsValid())
                throw runtime_error(" Invalid public key: "+ks);
            pubkeys.push_back(vchPubKey);
        }

        // Case 2: hex public key
        else if (IsHex(ks))
        {
            CPubKey vchPubKey(ParseHex(ks));
            if (!vchPubKey.IsValid())
                throw runtime_error(" Invalid public key: "+ks);
            pubkeys.push_back(vchPubKey);
        }
        else
        {
            throw runtime_error(" Invalid public key: "+ks);
        }
    }

    // Construct using pay-to-script-hash:
    CScript inner;
    inner.SetMultisig(nRequired, pubkeys);
    CScriptID innerID = inner.GetID();
    if (!pwalletMain->AddCScript(inner))
        throw runtime_error("AddCScript() failed");

    pwalletMain->SetAddressBookName(innerID, strAccount);
    return EncodeDestination(innerID);
}

static const RPCHelpMan addredeemscript_help{
    "addredeemscript",
    "Add a P2SH address with a specified redeemScript to the wallet. "
    "If [account] is specified, assign address to [account].",
    {
        {"redeemScript", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "The hex-encoded redeem script."},
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The account name (deprecated; accounts subsystem is deprecated and may be removed in a future release)."},
    },
    RPCResult{RPCResult::Type::STR, "address", "The P2SH address corresponding to the redeem script."},
    RPCExamples{
        HelpExampleCli("addredeemscript", "\"512103...ae\"") +
        HelpExampleRpc("addredeemscript", "\"512103...ae\"")},
};
const RPCHelpMan& addredeemscript_helpman() { return addredeemscript_help; }

UniValue addredeemscript(const UniValue& params)
{
    string strAccount;
    if (params.size() > 1)
        strAccount = AccountFromValue(params[1]);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Construct using pay-to-script-hash:
    vector<unsigned char> innerData = ParseHexV(params[0], "redeemScript");
    CScript inner(innerData.begin(), innerData.end());
    CScriptID innerID = inner.GetID();
    if (!pwalletMain->AddCScript(inner))
        throw runtime_error("AddCScript() failed");

    pwalletMain->SetAddressBookName(innerID, strAccount);
    return EncodeDestination(innerID);
}

struct tallyitem
{
    int64_t nAmount;
    int nConf;
    vector<uint256> txids;
    bool fIsWatchonly;
    bool fIsExternal;

    tallyitem()
    {
        nAmount = 0;
        nConf = std::numeric_limits<int>::max();
        fIsWatchonly = false;
        fIsExternal = false;
    }
};

//! When fByAccounts (grouped) rows carry the address-book name under strGroupKey: "account"
//! for the deprecated account twin, "label" for listreceivedbylabel. Same grouping either way
//! -- the name IS the label.
UniValue ListReceived(const UniValue& params, bool fByAccounts, const string& strGroupKey = "account") EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    // Minimum confirmations
    int nMinDepth = 1;
    if (params.size() > 0)
        nMinDepth = params[0].get_int();

    // Whether to include empty accounts
    bool fIncludeEmpty = false;
    isminefilter filter = ISMINE_SPENDABLE;
    if(params.size() > 2)
         if(params[2].get_bool())
             filter = filter | ISMINE_WATCH_ONLY;

    if (params.size() > 1)
        fIncludeEmpty = params[1].get_bool();

    // Tally
    map<CTxDestination, tallyitem> mapTally;
    std::vector<ReceivedOutput> vReceived;

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;

        int nDepth = 0;
        if (!ReceiptTxEligible(wtx, nMinDepth, nDepth))
            continue;

        // A tx the wallet did not fund is an external receipt for every owned output it
        // pays; one the wallet funded only produces change (see CWallet::IsChange) -- except
        // for value a coinstake MINTED, which is income, not change.
        const bool fTxFromMe = wtx.IsFromMe(filter);

        TallyTxReceipts(wtx, filter, vReceived);

        for (auto const& received : vReceived)
        {
            isminefilter mine = IsMine(*pwalletMain, received.dest);

            tallyitem& item = mapTally[received.dest];
            item.nAmount += received.nAmount;
            item.nConf = min(item.nConf, nDepth);
            item.txids.push_back(wtx.GetHash());
            if (mine & ISMINE_WATCH_ONLY)
              item.fIsWatchonly = true;
            if (!fTxFromMe || received.fGenerated)
                item.fIsExternal = true;
        }
    }

    // Reply
    UniValue ret(UniValue::VARR);
    map<string, tallyitem> mapAccountTally;

    for (auto const& item : pwalletMain->mapAddressBook)
    {
        const CTxDestination& address = item.first;
        const string& strAccount = item.second.name;
        map<CTxDestination, tallyitem>::iterator it = mapTally.find(address);
        if (it == mapTally.end() && !fIncludeEmpty)
            continue;

        int64_t nAmount = 0;

        int nConf = std::numeric_limits<int>::max();
        bool fIsWatchonly = false;
        if (it != mapTally.end())
        {
            nAmount = it->second.nAmount;
            nConf = it->second.nConf;
            fIsWatchonly = it->second.fIsWatchonly;
        }

        if (fByAccounts)
        {
            tallyitem& item = mapAccountTally[strAccount];
            item.nAmount += nAmount;
            item.nConf = min(item.nConf, nConf);
            item.fIsWatchonly = fIsWatchonly;
        }
        else
        {
            UniValue obj(UniValue::VOBJ);
            if (fIsWatchonly) {
                obj.pushKV("involvesWatchonly", true);
            }
            obj.pushKV("address",       EncodeDestination(address));
            obj.pushKV("account",       strAccount);
            obj.pushKV("amount",        ValueFromAmount(nAmount));
            obj.pushKV("confirmations", (nConf == std::numeric_limits<int>::max() ? 0 : nConf));

            UniValue transactions(UniValue::VARR);
            if(it != mapTally.end())
            {
                for (const uint256& _item : it->second.txids) {
                    transactions.push_back(_item.GetHex());
                }
            }
            obj.pushKV("txids", transactions);
            ret.push_back(obj);
        }
    }

    // Wallet addresses with tallied receipts that have no address book entry. Only list
    // addresses paid at least once from outside the wallet: an unbooked address whose every
    // tallied output came from wallet-funded transactions is treated as change (see
    // CWallet::IsChange; receipts inside wallet-cofunded transactions share this fate) and
    // stays hidden, matching upstream. Qualifying rows carry the default ("") name.
    for (auto const& tally : mapTally)
    {
        const CTxDestination& address = tally.first;
        const tallyitem& tallied = tally.second;

        if (!tallied.fIsExternal || pwalletMain->mapAddressBook.count(address))
            continue;

        if (fByAccounts)
        {
            tallyitem& item = mapAccountTally[""];
            item.nAmount += tallied.nAmount;
            item.nConf = min(item.nConf, tallied.nConf);
            if (tallied.fIsWatchonly)
                item.fIsWatchonly = true;
        }
        else
        {
            UniValue obj(UniValue::VOBJ);
            if (tallied.fIsWatchonly) {
                obj.pushKV("involvesWatchonly", true);
            }
            obj.pushKV("address",       EncodeDestination(address));
            obj.pushKV("account",       "");
            obj.pushKV("amount",        ValueFromAmount(tallied.nAmount));
            obj.pushKV("confirmations", (tallied.nConf == std::numeric_limits<int>::max() ? 0 : tallied.nConf));

            UniValue transactions(UniValue::VARR);
            for (const uint256& txid : tallied.txids) {
                transactions.push_back(txid.GetHex());
            }
            obj.pushKV("txids", transactions);
            ret.push_back(obj);
        }
    }

    if (fByAccounts)
    {
        for (const auto& it : mapAccountTally)
        {
            int64_t nAmount = it.second.nAmount;
            int nConf = it.second.nConf;
            UniValue obj(UniValue::VOBJ);
            if (it.second.fIsWatchonly)
                obj.pushKV("involvesWatchonly", true);
            // "account" leads the row (frozen legacy layout); "label" trails it, matching
            // Bitcoin's serialized order for listreceivedbylabel.
            if (strGroupKey == "account")
                obj.pushKV(strGroupKey, it.first);
            obj.pushKV("amount", ValueFromAmount(nAmount));
            obj.pushKV("confirmations", (nConf == std::numeric_limits<int>::max() ? 0 : nConf));
            if (strGroupKey != "account")
                obj.pushKV(strGroupKey, it.first);
            ret.push_back(obj);
        }
    }

    return ret;
}

static const RPCHelpMan listreceivedbyaddress_help{
    "listreceivedbyaddress",
    "List balances by receiving address.\n"
    "\n"
    "Wallet addresses with received payments are listed even when they have no address book\n"
    "entry (shown with account \"\"). An included address reports its full received total,\n"
    "change included, matching getreceivedbyaddress. Addresses whose payments all arrived in\n"
    "transactions funded by this wallet (change, or receipts inside wallet-cofunded\n"
    "transactions) are omitted until given an address book entry; qualification is evaluated\n"
    "within the same minconf filter.\n"
    "\n"
    "Coinstake receipts are included. A sidestake or MRC payout received from another\n"
    "staker's coinstake counts at face value; a coinstake this wallet staked counts only\n"
    "the net reward, because the staked principal it returns is not income. Generated\n"
    "amounts are counted only once mature. Coinbase outputs are never counted. Minted value\n"
    "is never change, so a staking or sidestake address is listed even with no address book\n"
    "entry.",
    {
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The minimum number of confirmations before payments are included (default: 1)."},
        {"includeempty", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Whether to include address book addresses that haven't received any payments (default: false)."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Whether to include watchonly addresses (see 'importaddress'). Default: false."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::BOOL, "involvesWatchonly", /*optional=*/true,
                        "Only returned if imported addresses were involved in transaction."},
                    {RPCResult::Type::STR, "address", "The receiving Gridcoin address."},
                    {RPCResult::Type::STR, "account", "The account of the receiving address (deprecated; default account is \"\")."},
                    {RPCResult::Type::STR_AMOUNT, "amount", "The total amount in GRC received by the address."},
                    {RPCResult::Type::NUM, "confirmations", "Confirmations of the most recent transaction included."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listreceivedbyaddress", "") +
        HelpExampleCli("listreceivedbyaddress", "6 true") +
        HelpExampleRpc("listreceivedbyaddress", "6, true, true")},
};
const RPCHelpMan& listreceivedbyaddress_helpman() { return listreceivedbyaddress_help; }

UniValue listreceivedbyaddress(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    return ListReceived(params, false);
}

static const RPCHelpMan listreceivedbyaccount_help{
    "listreceivedbyaccount",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Use listreceivedbylabel instead.\n"
    "\n"
    "List balances by account. Payments to wallet addresses without an address book entry\n"
    "are counted under the default \"\" account at their full received total (change\n"
    "included). Addresses whose payments all arrived in transactions funded by this wallet\n"
    "are not counted. Note that getreceivedbyaccount \"\" reads only the address book, so it\n"
    "does not include these amounts.\n"
    "\n"
    "Coinstake receipts are included. A sidestake or MRC payout received from another\n"
    "staker's coinstake counts at face value; a coinstake this wallet staked counts only\n"
    "the net reward, because the staked principal it returns is not income. Generated\n"
    "amounts are counted only once mature. Coinbase outputs are never counted. Minted value\n"
    "is never change, so a staking or sidestake address is counted even with no address book\n"
    "entry.",
    {
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Minimum confirmations before payments are included. Default: 1."},
        {"includeempty", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include accounts that haven't received any payments. Default: false."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include watch-only addresses (see importaddress). Default: false."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::BOOL, "involvesWatchonly", /*optional=*/true,
                        "Only returned if imported addresses were involved in transactions."},
                    {RPCResult::Type::STR, "account", "Account name of the receiving account."},
                    {RPCResult::Type::STR_AMOUNT, "amount", "Total amount received by addresses in this account."},
                    {RPCResult::Type::NUM, "confirmations", "Confirmations of the most recent transaction."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listreceivedbyaccount", "") +
        HelpExampleRpc("listreceivedbyaccount", "6, true")},
};
const RPCHelpMan& listreceivedbyaccount_helpman() { return listreceivedbyaccount_help; }

UniValue listreceivedbyaccount(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    accountingDeprecationCheck();

    return ListReceived(params, true);
}

static const RPCHelpMan listreceivedbylabel_help{
    "listreceivedbylabel",
    "List received transactions by label.\n"
    "\n"
    "Payments to wallet addresses without an address book entry are counted under the\n"
    "default \"\" label at their full received total (change included). Addresses whose\n"
    "payments all arrived in transactions funded by this wallet are not counted. Note that\n"
    "getreceivedbylabel \"\" reads only the address book, so it does not include these\n"
    "amounts.\n"
    "\n"
    "Coinstake receipts are included. A sidestake or MRC payout received from another\n"
    "staker's coinstake counts at face value; a coinstake this wallet staked counts only\n"
    "the net reward, because the staked principal it returns is not income. Generated\n"
    "amounts are counted only once mature. Coinbase outputs are never counted. Minted value\n"
    "is never change, so a staking or sidestake address is counted even with no address book\n"
    "entry.",
    {
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Minimum confirmations before payments are included. Default: 1."},
        {"includeempty", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include labels that haven't received any payments. Default: false."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include watch-only addresses (see importaddress). Default: false."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::BOOL, "involvesWatchonly", /*optional=*/true,
                        "Only returned if imported addresses were involved in transactions."},
                    {RPCResult::Type::STR_AMOUNT, "amount", "Total amount received by addresses with this label."},
                    {RPCResult::Type::NUM, "confirmations", "Confirmations of the most recent transaction."},
                    {RPCResult::Type::STR, "label", "The label of the receiving address. The default label is \"\"."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listreceivedbylabel", "") +
        HelpExampleRpc("listreceivedbylabel", "6, true")},
};
const RPCHelpMan& listreceivedbylabel_helpman() { return listreceivedbylabel_help; }

UniValue listreceivedbylabel(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    // No accounting gate: grouping by label reads only the address book, never the acentry
    // ledger (Bitcoin 0.17's replacement for listreceivedbyaccount).
    return ListReceived(params, true, "label");
}

 void ListTransactions(const CWalletTx& wtx, const string& strAccount, int nMinDepth,
                       bool fLong, UniValue& ret, const isminefilter& filter = ISMINE_SPENDABLE,
                       bool stakes_only = false) EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
 {
    int64_t nFee;
    string strSentAccount;
    list<COutputEntry> listReceived;
    list<COutputEntry> listSent;

    wtx.GetAmounts(listReceived, listSent, nFee, strSentAccount, filter);

    bool fAllAccounts = (strAccount == string("*") || strAccount.empty());
    bool involvesWatchonly = wtx.IsFromMe(ISMINE_WATCH_ONLY);

    // List: Sent
    if ((!listSent.empty() || nFee != 0) && (fAllAccounts || strAccount == strSentAccount) && !stakes_only)
    {
        for (auto const& s : listSent)
        {
            UniValue entry(UniValue::VOBJ);
            if(involvesWatchonly || (::IsMine(*pwalletMain, s.destination) & ISMINE_WATCH_ONLY))
                            entry.pushKV("involvesWatchonly", true);
            entry.pushKV("account", strSentAccount);

            std::string addressStr;

            addressStr = IsValidDestination(s.destination) ? EncodeDestination(s.destination) : std::string {};

            entry.pushKV("address", addressStr);

            if (wtx.IsCoinBase() || wtx.IsCoinStake())
            {
                if (wtx.GetDepthInMainChain() < 1)
                    entry.pushKV("category", "orphan");
                else if (wtx.GetBlocksToMaturity() > 0)
                    entry.pushKV("category", "immature");
                else
                    entry.pushKV("category", "generate");

                GRC::MinedType gentype = GetGeneratedType(pwalletMain, wtx, s.vout);

                switch (gentype)
                {
                    case GRC::MinedType::POR                 :    entry.pushKV("type", "POR");                     break;
                    case GRC::MinedType::POS                 :    entry.pushKV("type", "POS");                     break;
                    case GRC::MinedType::ORPHANED            :    entry.pushKV("type", "ORPHANED");                break;
                    case GRC::MinedType::POS_SIDE_STAKE_RCV  :    entry.pushKV("type", "POS SIDE STAKE RECEIVED"); break;
                    case GRC::MinedType::POR_SIDE_STAKE_RCV  :    entry.pushKV("type", "POR SIDE STAKE RECEIVED"); break;
                    case GRC::MinedType::POS_SIDE_STAKE_SEND :    entry.pushKV("type", "POS SIDE STAKE SENT");     break;
                    case GRC::MinedType::POR_SIDE_STAKE_SEND :    entry.pushKV("type", "POR SIDE STAKE SENT");     break;
                    case GRC::MinedType::MRC_SEND            :    entry.pushKV("type", "MRC PAYMENT SENT");        break;
                    default                             :    entry.pushKV("type", "UNKNOWN");                 break;
                }
            }
            else
            {
                entry.pushKV("category", "send");
                entry.pushKV("fee", ValueFromAmount(-nFee));
            }

            entry.pushKV("amount", ValueFromAmount(-s.amount));
            //  entry.pushKV("vout", s.vout);
            if (fLong) WalletTxToJSON(wtx, entry);
            ret.push_back(entry);
        }
    }

    // List: Received
    if (listReceived.size() > 0 && wtx.GetDepthInMainChain() >= nMinDepth)
    {
        for (auto const& r : listReceived)
        {
            string account;

            if (pwalletMain->mapAddressBook.count(r.destination))
                account = pwalletMain->mapAddressBook[r.destination].name;

            if (fAllAccounts || (account == strAccount))
            {
                UniValue entry(UniValue::VOBJ);
                if(involvesWatchonly || (::IsMine(*pwalletMain, r.destination) & ISMINE_WATCH_ONLY))
                          entry.pushKV("involvesWatchonly", true);
                entry.pushKV("account", account);

                std::string addressStr;

                addressStr = IsValidDestination(r.destination) ? EncodeDestination(r.destination) : std::string {};

                entry.pushKV("address", addressStr);

                if (wtx.IsCoinBase() || wtx.IsCoinStake())
                {
                    if (wtx.GetDepthInMainChain() < 1)
                        entry.pushKV("category", "orphan");
                    else if (wtx.GetBlocksToMaturity() > 0)
                        entry.pushKV("category", "immature");
                    else
                        entry.pushKV("category", "generate");

                    GRC::MinedType gentype = GetGeneratedType(pwalletMain, wtx, r.vout);

                    switch (gentype)
                    {
                        case GRC::MinedType::POR                 :    entry.pushKV("Type", "POR");                     break;
                        case GRC::MinedType::POS                 :    entry.pushKV("Type", "POS");                     break;
                        case GRC::MinedType::ORPHANED            :    entry.pushKV("Type", "ORPHANED");                break;
                        case GRC::MinedType::POS_SIDE_STAKE_RCV  :    entry.pushKV("Type", "POS SIDE STAKE RECEIVED"); break;
                        case GRC::MinedType::POR_SIDE_STAKE_RCV  :    entry.pushKV("Type", "POR SIDE STAKE RECEIVED"); break;
                        case GRC::MinedType::POS_SIDE_STAKE_SEND :    entry.pushKV("Type", "POS SIDE STAKE SENT");     break;
                        case GRC::MinedType::POR_SIDE_STAKE_SEND :    entry.pushKV("Type", "POR SIDE STAKE SENT");     break;
                        case GRC::MinedType::MRC_RCV             :    entry.pushKV("Type", "MRC PAYMENT RECEIVED");    break;
                        case GRC::MinedType::MRC_SEND            :    entry.pushKV("Type", "MRC PAYMENT SENT");        break;
                        default                             :    entry.pushKV("Type", "UNKNOWN");                 break;
                    }

                    // Skip posting this entry if stakes only is desired and not an actual stake.
                    if (stakes_only && gentype != GRC::MinedType::POR && gentype != GRC::MinedType::POS) continue;
                }
                else
                {
                    // Skip posting this entry for non-stake receives.
                    if (stakes_only) continue;

                    entry.pushKV("category", "receive");
                }
                entry.pushKV("fee", ValueFromAmount(-nFee));
                entry.pushKV("amount", ValueFromAmount(r.amount));
                if (fLong) WalletTxToJSON(wtx, entry);
                ret.push_back(entry);
            }
        }
    }
}

void AcentryToJSON(const CAccountingEntry& acentry, const string& strAccount, UniValue& ret)
{
    bool fAllAccounts = (strAccount == string("*"));

    if (fAllAccounts || acentry.strAccount == strAccount)
    {
        UniValue entry(UniValue::VOBJ);
        entry.pushKV("account", acentry.strAccount);
        entry.pushKV("category", "move");
        entry.pushKV("time", acentry.nTime);
        entry.pushKV("amount", ValueFromAmount(acentry.nCreditDebit));
        entry.pushKV("otheraccount", acentry.strOtherAccount);
        entry.pushKV("comment", acentry.strComment);
        ret.push_back(entry);
    }
}

static const RPCHelpMan listtransactions_help{
    "listtransactions",
    "Returns up to 'count' most recent transactions skipping the first 'from' transactions for account 'account'.",
    {
        {"account", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The account name; if omitted, list transactions for all accounts. "
            "Accounts subsystem is deprecated and may be removed in a future release."},
        {"count", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The number of transactions to return (default: 10)."},
        {"from", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The number of transactions to skip (default: 0)."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include transactions to watchonly addresses (see 'importaddress'). Default: false."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::ELISION, "", "transaction object; see 'gettransaction' for the full schema"},
        }},
    RPCExamples{
        HelpExampleCli("listtransactions", "") +
        HelpExampleCli("listtransactions", "\"*\" 20 100") +
        HelpExampleRpc("listtransactions", "\"*\", 20, 100")},
};
const RPCHelpMan& listtransactions_helpman() { return listtransactions_help; }

UniValue listtransactions(const UniValue& params)
{
    string strAccount = "*";
    int nCount = 10;
    int nFrom = 0;
    isminefilter filter = ISMINE_SPENDABLE;
    if (params.size() > 0)
    {
        strAccount = params[0].get_str();
        if (params.size() > 1)
        {
            nCount = params[1].get_int();
            if (params.size() > 2)
            {
                nFrom = params[2].get_int();
                if(params.size() > 3)
                {
                    if(params[3].get_bool())
                        filter = filter | ISMINE_WATCH_ONLY;
                }
            }
        }
    }
    if (nCount < 0)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Negative count");
    if (nFrom < 0)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Negative from");

    // The two are added to find how many entries to collect, and each may be
    // as large as an int, so the sum is taken in 64 bits.
    const int64_t wanted = (int64_t)nCount + nFrom;

    UniValue ret(UniValue::VARR);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::list<CAccountingEntry> acentries;
    CWallet::TxItems txOrdered = pwalletMain->OrderedTxItems(acentries, strAccount);

    // iterate backwards until we have nCount items to return:
    // Use hash-based lookup and value-based storage to avoid dangling pointers
    for (CWallet::TxItems::reverse_iterator it = txOrdered.rbegin(); it != txOrdered.rend(); ++it)
    {
        const uint256& txid = it->second.first;
        // Look up transaction by hash if it's not a zero hash (which indicates an accounting entry)
        if (!txid.IsNull()) {
            auto wtx_it = pwalletMain->mapWallet.find(txid);
            if (wtx_it != pwalletMain->mapWallet.end()) {
                ListTransactions(wtx_it->second, strAccount, 0, true, ret, filter);
            }
        }

        // Access the optional accounting entry (copy, not pointer)
        const auto& pacentry_opt = it->second.second;
        if (pacentry_opt.has_value()) {
            AcentryToJSON(pacentry_opt.value(), strAccount, ret);
        }

        if ((int64_t)ret.size() >= wanted) {
            break;
        }
    }
    // ret is newest to oldest

    if (nFrom > (int)ret.size())
        nFrom = ret.size();
    if ((int64_t)nFrom + nCount > (int64_t)ret.size())
        nCount = ret.size() - nFrom;

    std::vector<UniValue> arrTmp = ret.getValues();

    std::vector<UniValue>::iterator first = arrTmp.begin();
    std::advance(first, nFrom);
    std::vector<UniValue>::iterator last = arrTmp.begin();
    std::advance(last, nFrom+nCount);

    if (last != arrTmp.end()) arrTmp.erase(last, arrTmp.end());
    if (first != arrTmp.begin()) arrTmp.erase(arrTmp.begin(), first);

    std::reverse(arrTmp.begin(), arrTmp.end()); // Return oldest to newest
    ret.clear();
    ret.setArray();
    ret.push_backV(arrTmp);

    return ret;
}

static const RPCHelpMan liststakes_help{
    "liststakes",
    "Returns the count most recent stake transactions.",
    {
        {"count", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Maximum number of stake transactions to return (default: 10)."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::ELISION, "", "stake transaction object; see 'listtransactions'"},
        }},
    RPCExamples{
        HelpExampleCli("liststakes", "") +
        HelpExampleCli("liststakes", "25") +
        HelpExampleRpc("liststakes", "25")},
};
const RPCHelpMan& liststakes_helpman() { return liststakes_help; }

UniValue liststakes(const UniValue& params)
{
    string strAccount = "*";
    int nCount = 10;
    isminefilter filter = ISMINE_SPENDABLE;
    if (params.size() > 0)
    {
        nCount = params[0].get_int();
    }

    if (nCount < 0)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Negative count");
    }

    UniValue ret_superset(UniValue::VARR);
    UniValue ret(UniValue::VARR);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::list<CAccountingEntry> acentries;
    CWallet::TxItems txOrdered = pwalletMain->OrderedTxItems(acentries, strAccount);

    // iterate backwards until we have at least nCount items to return:
    // Use hash-based lookup and value-based storage to avoid dangling pointers
    for (CWallet::TxItems::reverse_iterator it = txOrdered.rbegin(); it != txOrdered.rend(); ++it)
    {
        const uint256& txid = it->second.first;
        // Look up transaction by hash if it's not a zero hash (which indicates an accounting entry)
        if (!txid.IsNull()) {
            auto wtx_it = pwalletMain->mapWallet.find(txid);
            if (wtx_it != pwalletMain->mapWallet.end()) {
                ListTransactions(wtx_it->second, strAccount, 0, true, ret_superset, filter, true);
            }
        }

        // Access the optional accounting entry (copy, not pointer)
        const auto& pacentry_opt = it->second.second;
        if (pacentry_opt.has_value()) {
            AcentryToJSON(pacentry_opt.value(), strAccount, ret_superset);
        }

        if ((int)ret_superset.size() >= nCount) break;
    }
    // ret is newest to oldest, for the stake listings, we will leave in that order.
    std::vector<UniValue> arrTmp = ret_superset.getValues();

    for (const auto& iter : arrTmp)
    {
        ret.push_back(iter);
    }

    return ret;
}

static const RPCHelpMan listaccounts_help{
    "listaccounts",
    "DEPRECATED. The accounts subsystem is deprecated and may be removed in a future release.\n"
    "Returns a JSON object where keys are account names and values are account balances.",
    {
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Only include transactions with at least this many confirmations. Default: 1."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include balances in watch-only addresses (see importaddress). Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ_DYN, "", "Mapping of account name to balance",
        {{RPCResult::Type::STR_AMOUNT, "account", "Total balance for the account."}}},
    RPCExamples{
        HelpExampleCli("listaccounts", "") +
        HelpExampleRpc("listaccounts", "6, true")},
};
const RPCHelpMan& listaccounts_helpman() { return listaccounts_help; }

UniValue listaccounts(const UniValue& params)
{
    accountingDeprecationCheck();

    int nMinDepth = 1;
    isminefilter includeWatchonly = ISMINE_SPENDABLE;
    if (params.size() > 0)
    {
         nMinDepth = params[0].get_int();
         if(params.size() > 1)
             if(params[1].get_bool())
                 includeWatchonly = includeWatchonly | ISMINE_WATCH_ONLY;
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);

    map<string, int64_t> mapAccountBalances;
    for (auto const& entry : pwalletMain->mapAddressBook) {
       if (IsMine(*pwalletMain, entry.first) & includeWatchonly) // This address belongs to me
            mapAccountBalances[entry.second.name] = 0;
    }

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); ++it)
    {
        const CWalletTx& wtx = it->second;
        int64_t nFee;
        string strSentAccount;
        list<COutputEntry> listReceived;
        list<COutputEntry> listSent;
        int nDepth = wtx.GetDepthInMainChain();
        if (nDepth < 0)
            continue;
        wtx.GetAmounts(listReceived, listSent, nFee, strSentAccount, includeWatchonly);
        mapAccountBalances[strSentAccount] -= nFee;
        for (auto const& s : listSent)
            mapAccountBalances[strSentAccount] -= s.amount;
        if (nDepth >= nMinDepth && wtx.GetBlocksToMaturity() == 0)
        {
            for (auto const& r : listReceived)
                if (pwalletMain->mapAddressBook.count(r.destination))
                    mapAccountBalances[pwalletMain->mapAddressBook[r.destination].name] += r.amount;
                else
                    mapAccountBalances[""] += r.amount;
        }
    }

    list<CAccountingEntry> acentries;
    CWalletDB(pwalletMain->strWalletFile).ListAccountCreditDebit("*", acentries);
    for (auto const& entry : acentries)
        mapAccountBalances[entry.strAccount] += entry.nCreditDebit;

    UniValue ret(UniValue::VOBJ);
    for (auto const& accountBalance : mapAccountBalances) {
        ret.pushKV(accountBalance.first, ValueFromAmount(accountBalance.second));
    }
    return ret;
}

static const RPCHelpMan listsinceblock_help{
    "listsinceblock",
    "Get all transactions in blocks since block [blockhash], or all transactions if omitted.",
    {
        {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED,
            "The block hash to list transactions since."},
        {"target_confirmations", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The confirmations required, must be 1 or more."},
        {"include_watchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Include transactions to watchonly addresses (see 'importaddress'). Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "transactions", "",
                {
                    {RPCResult::Type::ELISION, "", "transaction object; see 'listtransactions'"},
                }},
            {RPCResult::Type::STR_HEX, "lastblock",
                "The hash of the last block considered."},
        }},
    RPCExamples{
        HelpExampleCli("listsinceblock", "") +
        HelpExampleCli("listsinceblock",
            "\"36507bf934ffeb556b4140a8d57750954ad4c3c3cd8abad3b8a7fd293ae6e93b\" 6") +
        HelpExampleRpc("listsinceblock",
            "\"36507bf934ffeb556b4140a8d57750954ad4c3c3cd8abad3b8a7fd293ae6e93b\", 6")},
};
const RPCHelpMan& listsinceblock_helpman() { return listsinceblock_help; }

UniValue listsinceblock(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    CBlockIndex* pindex = nullptr;
    int target_confirms = 1;
    isminefilter filter = ISMINE_SPENDABLE;
    if (params.size() > 0)
    {
        uint256 blockId;

        blockId.SetHex(params[0].get_str());
        BlockMap::iterator it = mapBlockIndex.find(blockId);
        if (it != mapBlockIndex.end())
            pindex = it->second;

        if (params.size() > 1)
        {
            target_confirms = params[1].get_int();

            if (target_confirms < 1)
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid parameter");

            if(params.size() > 2)
            {
                if(params[2].get_bool())
                    filter = filter | ISMINE_WATCH_ONLY;
            }
        }
    }

    int depth = pindex ? (1 + nBestHeight - pindex->nHeight) : -1;
    UniValue transactions(UniValue::VARR);

    for (map<uint256, CWalletTx>::iterator it = pwalletMain->mapWallet.begin(); it != pwalletMain->mapWallet.end(); it++)
    {
        CWalletTx tx = it->second;

        if (depth == -1 || tx.GetDepthInMainChain() < depth)
            ListTransactions(tx, "*", 0, true, transactions, filter);
    }

    int target_height = pindexBest->nHeight + 1 - target_confirms;
    CBlockIndex *block;
        for (block = pindexBest;
             block && block->nHeight > target_height;
             block = block->pprev)  { }
    uint256 lastblock = block ? block->GetBlockHash() : uint256();

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("transactions", transactions);
    ret.pushKV("lastblock", lastblock.GetHex());

    return ret;

}

static const RPCHelpMan gettransaction_help{
    "gettransaction",
    "Get detailed information about an in-wallet transaction.",
    {
        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "The transaction id."},
        {"includeWatchonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Whether to include watchonly addresses in balance calculation and details[]. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ELISION, "", "transaction detail; see WalletTxToJSON for full keys"},
        }},
    RPCExamples{
        HelpExampleCli("gettransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"") +
        HelpExampleRpc("gettransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"")},
};
const RPCHelpMan& gettransaction_helpman() { return gettransaction_help; }

UniValue gettransaction(const UniValue& params)
{
    uint256 hash;
    hash.SetHex(params[0].get_str());
    isminefilter filter = ISMINE_SPENDABLE;
    if(params.size() > 1)
         if(params[1].get_bool())
             filter = filter | ISMINE_WATCH_ONLY;
    UniValue entry(UniValue::VOBJ);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (pwalletMain->mapWallet.count(hash))
    {
        const CWalletTx& wtx = pwalletMain->mapWallet[hash];

        TxToJSON(wtx, uint256(), entry);

        int64_t nCredit = wtx.GetCredit();
        int64_t nDebit = wtx.GetDebit();
        int64_t nNet = nCredit - nDebit;

        bool IsFee = wtx.IsFromMe() && !wtx.IsCoinBase() && !wtx.IsCoinStake();

        int64_t nFee = (IsFee ? wtx.GetValueOut() - nDebit : 0);

        if (IsFee)
            entry.pushKV("fee", ValueFromAmount(nFee));

        entry.pushKV("amount", ValueFromAmount(nNet - nFee));

        WalletTxToJSON(wtx, entry);

        UniValue details(UniValue::VARR);
        ListTransactions(pwalletMain->mapWallet[hash], "*", 0, false, details, filter);
        entry.pushKV("details", details);
    }
    else
    {
        CTransaction tx;
        uint256 hashBlock;
        if (GetTransaction(hash, tx, hashBlock))
        {
            TxToJSON(tx, uint256(), entry);
            if (hashBlock.IsNull())
                entry.pushKV("confirmations", 0);
            else
            {
                entry.pushKV("blockhash", hashBlock.GetHex());
                BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
                if (mi != mapBlockIndex.end() && mi->second) {
                    CBlockIndex* pindex = mi->second;
                    if (pindex->IsInMainChain())
                        entry.pushKV("confirmations", 1 + nBestHeight - pindex->nHeight);
                    else
                        entry.pushKV("confirmations", 0);
                }
            }
        }
        else
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "No information available about transaction");
    }

    return entry;
}

static const RPCHelpMan abandontransaction_help{
    "abandontransaction",
    "Mark in-wallet transaction <txid> as abandoned. "
    "This will mark this transaction and all its in-wallet descendants as abandoned, "
    "which will allow their inputs to be respent. It can be used to replace stuck or evicted transactions. "
    "It only works on transactions which are not included in a block and are not currently in the mempool. "
    "That includes a transaction a block has conflicted (a transaction in that block spends one of its inputs); once it is "
    "abandoned, the wallet does not offer it back to the mempool if that block is later disconnected. "
    "Calling it again on an abandoned transaction leaves it abandoned.",
    {
        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "The transaction id (must be in the wallet)."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("abandontransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"") +
        HelpExampleRpc("abandontransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"")},
};
const RPCHelpMan& abandontransaction_helpman() { return abandontransaction_help; }

UniValue abandontransaction(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    uint256 hash;
    hash.SetHex(params[0].get_str());

    if (!pwalletMain->mapWallet.count(hash))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid or non-wallet transaction id");

    if (!pwalletMain->AbandonTransaction(hash))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Transaction not eligible for abandonment");

    return NullUniValue;
}

static const RPCHelpMan cancelunbroadcasttransaction_help{
    "cancelunbroadcasttransaction",
    "Cancel a transaction that no peer has requested from this node yet.\n"
    "\nDrops the transaction from the mempool and from relay memory, abandons it in\n"
    "the wallet, and releases the inputs it consumed so they can be spent again.\n"
    "\nOnly permitted while the transaction is still unbroadcast -- this node announced\n"
    "it and no peer has requested it (the 'unbroadcast' field of getmempoolentry).\n"
    "Once a peer has fetched the transaction, dropping it here accomplishes nothing:\n"
    "peers hold it and re-announce it straight back.\n"
    "\nThat gate is a strong signal, not a proof. It records that no peer has asked US\n"
    "for the transaction, which is not the same as the transaction never having reached\n"
    "the network -- a peer that already has it will never ask. In particular a\n"
    "transaction submitted with sendrawtransaction is marked unbroadcast even if it is\n"
    "already circulating. Confirm with getrawmempool on another node when it matters.\n"
    "\nOne case is known rather than merely unproven, and is refused outright: a\n"
    "transaction put back in the pool by a chain reorganization. It still awaits\n"
    "announcement, so getmempoolentry reports it as unbroadcast, but peers have\n"
    "certainly seen it and cancelling it locally would only release its inputs.\n"
    "\nRefuses if any other pooled transaction spends this one. Cancel those first;\n"
    "removing a parent while its children remain would leave them unspendable in the\n"
    "pool, and a child may have propagated even when its parent did not. Wallet\n"
    "descendants that are not in the mempool are not checked, but are abandoned along\n"
    "with this transaction.",
    {
        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The transaction id to cancel."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "txid", "The cancelled transaction id."},
            {RPCResult::Type::BOOL, "wallet_abandoned", "Whether the wallet entry was marked abandoned. False when the transaction is not one of this wallet's."},
            {RPCResult::Type::NUM, "inputs_released", "How many of this wallet's outputs the transaction had consumed were marked spendable again."},
        }},
    RPCExamples{
        HelpExampleCli("cancelunbroadcasttransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"") +
        HelpExampleRpc("cancelunbroadcasttransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"")},
};
const RPCHelpMan& cancelunbroadcasttransaction_helpman() { return cancelunbroadcasttransaction_help; }

UniValue cancelunbroadcasttransaction(const UniValue& params)
{
    const uint256 hash = uint256S(params[0].get_str());

    // cs_main before cs_wallet (AbandonTransaction asserts cs_main and takes
    // cs_wallet); mempool.cs is taken inside the pool accessors below.
    LOCK(cs_main);

    CTransaction tx;

    // The gate and the removal must be atomic with respect to the pool. The
    // unbroadcast flag is cleared by net_processing the instant a peer's getdata
    // arrives (net_processing.cpp), and every pool accessor here takes and releases
    // mempool.cs on its own -- so checking and then removing under separate
    // acquisitions leaves a window in which the transaction starts propagating
    // between the two, and the removal lands on a transaction the gate would have
    // rejected. Hold cs across the whole decision; it is recursive, so the accessors
    // below re-enter it. Released before the wallet work: the signal below reaches
    // CWallet and taking cs_wallet under mempool.cs would introduce a new ordering.
    {
        LOCK(mempool.cs);

        if (!mempool.lookup(hash, tx)) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Transaction not in mempool");
        }

        // One lookup, so the refusal and the reason given for it cannot disagree.
        const std::optional<UnbroadcastReason> unbroadcast_reason = mempool.GetUnbroadcastReason(hash);

        if (unbroadcast_reason != std::optional{UnbroadcastReason::NeverSent}) {
            // Two different refusals, so say which. A transaction re-pooled by a
            // reorg is still "unbroadcast" in the sense that it wants announcing,
            // but peers demonstrably HAD it -- it was in a block, or in their
            // pools -- so cancelling it here cancels nothing and would hand the
            // inputs back while the network can still mine the original.
            throw JSONRPCError(RPC_INVALID_PARAMETER,
                unbroadcast_reason
                    ? "Transaction was re-pooled by a chain reorganization, so peers have "
                      "already seen it. Removing it here would not cancel it, and would "
                      "release its inputs while the network can still confirm the original."
                    : "Transaction is propagating: at least one peer has already requested it, so "
                      "removing it here would not cancel it -- peers hold it and would re-announce "
                      "it. Only a still-unbroadcast transaction can be cancelled.");
        }

        // Refuse rather than cascade. A recursive removal could drop a child that HAS
        // propagated (a peer can hold a child whose parent it never fetched), which
        // would silently exceed what the unbroadcast gate authorises.
        for (unsigned int i = 0; i < tx.vout.size(); ++i) {
            const auto it = mempool.mapNextTx.find(COutPoint(hash, i));
            if (it != mempool.mapNextTx.end()) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf(
                    "Transaction %s in the mempool spends output %u of this one. Cancel "
                    "the descendants first.", it->second.ptx->GetHash().ToString(), i));
            }
        }

        mempool.remove(tx, /*fRecursive=*/false, MemPoolRemovalReason::UNKNOWN);
    }

    // Removing it from the pool is not enough to stop serving it. The getdata loop
    // answers from relay memory first and only falls back to the mempool, and those
    // cached entries live 15 minutes with expiry as their only removal path. An
    // unbroadcast transaction is by definition one already announced to peers, so
    // their getdata requests are still queued and staggered; without this purge the
    // node would hand out the "cancelled" transaction to each of them in turn.
    RemoveFromRelayMemory(hash);

    // Tell subscribers the transaction left the pool. What makes the
    // AbandonTransaction below possible is the mempool.remove() above, not this
    // signal: AbandonTransaction asks the pool directly, so the removal has to stay
    // ahead of it -- reorder the two and the abandon is refused, leaving the inputs
    // committed. CWallet::TransactionRemovedFromMempool maps UNKNOWN to
    // TxStateInactive{false} -- inactive but NOT abandoned, deliberately leaving the
    // abandoned flag for the user-initiated call below. The signal is delivered
    // synchronously (CMainSignals::TransactionRemovedFromMempool invokes the slot
    // inline), so the state is updated before the next statement runs.
    GetMainSignals().TransactionRemovedFromMempool(MakeTransactionRef(tx),
                                                   MemPoolRemovalReason::UNKNOWN);

    bool abandoned = false;
    unsigned int released = 0;

    if (pwalletMain) {
        // Abandoning releases the inputs, which is what lets a replacement be built
        // immediately -- the entire point of cancelling.
        abandoned = pwalletMain->AbandonTransaction(hash, &released);
    }

    LogPrintf("WARN: %s: cancelled unbroadcast transaction %s (wallet_abandoned=%d, "
              "inputs_released=%u)", __func__, hash.ToString(), abandoned, released);

    UniValue result(UniValue::VOBJ);
    result.pushKV("txid", hash.GetHex());
    result.pushKV("wallet_abandoned", abandoned);
    result.pushKV("inputs_released", (uint64_t)released);
    return result;
}

static const RPCHelpMan getrawwallettransaction_help{
    "getrawwallettransaction",
    "Get a string that is serialized, hex-encoded data for the given txid from the wallet.",
    {
        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "The transaction id (must be in the wallet)."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "data",
        "Serialized, hex-encoded data for the transaction."},
    RPCExamples{
        HelpExampleCli("getrawwallettransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"") +
        HelpExampleRpc("getrawwallettransaction", "\"1075db55d416d3ca199f55b6084e2115b9345e16c5cf302fc80e9d5fbf5d48d\"")},
};
const RPCHelpMan& getrawwallettransaction_helpman() { return getrawwallettransaction_help; }

UniValue getrawwallettransaction(const UniValue& params)
{
    const uint256 hash = uint256S(params[0].get_str());

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const auto iter = pwalletMain->mapWallet.find(hash);

    if (iter == pwalletMain->mapWallet.end()) {
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Transaction not in wallet");
    }

    CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
    ssTx << static_cast<const CTransaction&>(iter->second);

    return HexStr(ssTx);
}


static const RPCHelpMan backupwallet_help{
    "backupwallet",
    "Backup the wallet, config, and settings files. Old retained backups are pruned.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "Backup wallet success", "Whether wallet.dat was backed up successfully."},
            {RPCResult::Type::BOOL, "Backup config success", "Whether gridcoinresearch.conf was backed up successfully."},
            {RPCResult::Type::BOOL, "Backup settings success", "Whether gridcoinsettings.json was backed up successfully."},
            {RPCResult::Type::BOOL, "Maintain backup file retention success", "Whether retention pruning succeeded."},
            {RPCResult::Type::NUM, "Number of files removed", "Number of old backup files pruned."},
            {RPCResult::Type::ARR, "Files removed", "Names of pruned backup files.",
                {
                    {RPCResult::Type::STR, "", "Name of a removed backup file."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("backupwallet", "") +
        HelpExampleRpc("backupwallet", "")},
};
const RPCHelpMan& backupwallet_helpman() { return backupwallet_help; }

UniValue backupwallet(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    bool bWalletBackupResults = GRC::BackupWallet(*pwalletMain, GRC::GetBackupFilename("wallet.dat"));
    bool bConfigBackupResults = GRC::BackupConfigFile(GRC::GetBackupFilename("gridcoinresearch.conf"));
    bool bSettingsBackupResults = GRC::BackupSettingsFile(GRC::GetBackupFilename("gridcoinsettings.json"));

    std::vector<std::string> backup_file_type;

    backup_file_type.push_back("wallet.dat");
    backup_file_type.push_back("gridcoinresearch.conf");
    backup_file_type.push_back("gridcoinsettings.json");

    std::vector<std::string> files_removed;
    UniValue u_files_removed(UniValue::VARR);

    bool bMaintainBackupResults = GRC::MaintainBackups(GRC::GetBackupPath(), backup_file_type, 0, 0, files_removed);

    for (const auto& iter : files_removed)
    {
        u_files_removed.push_back(iter);
    }

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("Backup wallet success", bWalletBackupResults);
    ret.pushKV("Backup config success", bConfigBackupResults);
    ret.pushKV("Backup settings success", bSettingsBackupResults);
    ret.pushKV("Maintain backup file retention success", bMaintainBackupResults);
    ret.pushKV("Number of files removed", (int64_t) files_removed.size());
    ret.pushKV("Files removed", u_files_removed);

    return ret;
}

static const RPCHelpMan maintainbackups_help{
    "maintainbackups",
    "Prune old backups of wallet.dat, gridcoinresearch.conf and gridcoinsettings.json in the "
    "backup directory. The limits apply to each of the three separately, and only files with "
    "the names the core gives its backups are deleted.\n"
    "\n"
    "To run this command, -maintainbackupretention must be set as an argument "
    "during Gridcoin startup or given in the config file with "
    "maintainbackupretention=1.\n"
    "\n"
    "If arguments are omitted, the values from walletbackupretainnumfiles and "
    "walletbackupretainnumdays in the config file are used (365 each if neither "
    "is set, 0 for the other if only one is). Both arguments must be supplied together or both omitted.\n"
    "\n"
    "WARNING: retention will not allow both values to be set lower than 7 - "
    "values below 7 are clamped to 7 to prevent unintended data loss. The "
    "rule that retains the greater number of files wins.",
    {
        {"retention_by_number", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Number of most-recent backup files to retain (non-negative integer)."},
        {"retention_by_days", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Number of days of backups to retain (non-negative integer)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "Maintain backup file retention success",
                "Whether the maintenance succeeded."},
            {RPCResult::Type::NUM, "Number of files removed",
                "Count of files deleted from the backup directory."},
            {RPCResult::Type::ARR, "Files removed",
                "List of file paths that were removed.",
                {
                    {RPCResult::Type::STR, "", "Path of a removed file."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("maintainbackups", "")
      + HelpExampleCli("maintainbackups", "30 90")
      + HelpExampleRpc("maintainbackups", "30, 90")
    }
};
const RPCHelpMan& maintainbackups_helpman() { return maintainbackups_help; }

UniValue maintainbackups(const UniValue& params)
{
    // IsValidNumArgs accepts 0, 1, or 2 because RPCHelpMan ranges are contiguous.
    // maintainbackups only accepts {0, 2} — reject 1 explicitly.
    if (params.size() == 1) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            "Both retention_by_number and retention_by_days must be specified together, or both omitted.");
    }

    unsigned int retention_by_num = 0;
    unsigned int retention_by_days = 0;

    if (params.size() == 2) {
        const int num_arg  = params[0].get_int();
        const int days_arg = params[1].get_int();
        if (num_arg < 0 || days_arg < 0) {
            throw JSONRPCError(RPC_INVALID_PARAMETER,
                "Retention values must be non-negative integers.");
        }
        retention_by_num  = static_cast<unsigned int>(num_arg);
        retention_by_days = static_cast<unsigned int>(days_arg);
    }

    std::vector<std::string> backup_file_type;

    backup_file_type.push_back("wallet.dat");
    backup_file_type.push_back("gridcoinresearch.conf");
    backup_file_type.push_back("gridcoinsettings.json");

    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::vector<std::string> files_removed;
    UniValue u_files_removed(UniValue::VARR);

    bool bMaintainBackupResults = GRC::MaintainBackups(GRC::GetBackupPath(), backup_file_type,
                                              retention_by_num, retention_by_days, files_removed);

    for (const auto& iter : files_removed)
    {
        u_files_removed.push_back(iter);
    }

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("Maintain backup file retention success", bMaintainBackupResults);
    ret.pushKV("Number of files removed", (int64_t) files_removed.size());
    ret.pushKV("Files removed", u_files_removed);

    return ret;
}


static const RPCHelpMan keypoolrefill_help{
    "keypoolrefill",
    "Fills the keypool. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"newsize", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The new keypool size (default: from -keypool option)."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("keypoolrefill", "") +
        HelpExampleCli("keypoolrefill", "1000") +
        HelpExampleRpc("keypoolrefill", "1000")},
};
const RPCHelpMan& keypoolrefill_helpman() { return keypoolrefill_help; }

UniValue keypoolrefill(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    unsigned int default_size = pwalletMain->IsHDEnabled() ? DEFAULT_KEYPOOL_SIZE : DEFAULT_KEYPOOL_SIZE_PRE_HD;
    unsigned int nSize = max(gArgs.GetArg("-keypool", default_size), (int64_t)0);
    if (params.size() > 0) {
        if (params[0].get_int() < 0)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid parameter, expected valid size");
        nSize = (unsigned int) params[0].get_int();
    }

    EnsureWalletIsUnlocked();

    pwalletMain->TopUpKeyPool(nSize);

    if (pwalletMain->GetKeyPoolSize() < nSize)
        throw JSONRPCError(RPC_WALLET_ERROR, "Error refreshing keypool.");

    return NullUniValue;
}


//! Tops the key pool up after a full unlock. walletpassphrase schedules it as a
//! job, so it runs on the scheduler's thread.
void TopUpKeyPoolAfterUnlock()
{
    // An exception leaving a job ends the scheduler's thread, and every later
    // job, the relock among them, would go unrun. After an unlock for staking
    // only the top-up makes no key and returns false, which is not an error.
    // This catch is for a wallet that may make keys and fails to, such as one
    // whose HD seed is missing, or one locked part way through the top-up.
    try {
        pwalletMain->TopUpKeyPool();
    } catch (const std::exception& e) {
        LogPrintf("ERROR: %s: the key pool was not topped up: %s", __func__, e.what());
    }
}


static const RPCHelpMan walletpassphrase_help{
    "walletpassphrase",
    "Stores the wallet decryption key in memory for <timeout> seconds, "
    "allowing operations that require an unlocked wallet (sending, signing, "
    "staking). Requires the wallet to be encrypted.\n"
    "\n"
    "If <stakingonly> is true, the wallet is unlocked for staking only and "
    "sending functions remain disabled for that unlock. The restriction belongs "
    "to the unlock, so locking clears it and the next unlock states its own.\n"
    "\n"
    "Timeouts greater than 100000000 seconds are clamped to that value to "
    "avoid a macOS/libevent bug.",
    {
        {"passphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The wallet passphrase."},
        {"timeout", RPCArg::Type::NUM, RPCArg::Optional::NO,
            "The time in seconds to keep the decryption key in memory."},
        {"stakingonly", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, unlock for staking only; sending functions remain "
            "disabled. Defaults to false."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("walletpassphrase", "\"mypassphrase\" 60")
      + HelpExampleCli("walletpassphrase", "\"mypassphrase\" 60 true")
      + HelpExampleRpc("walletpassphrase", "\"mypassphrase\", 60")
    }
};
const RPCHelpMan& walletpassphrase_helpman() { return walletpassphrase_help; }

//! The body of walletpassphrase. params[0] is not read; the passphrase is the SecureString.
static UniValue WalletPassphraseBody(const SecureString& strWalletPass, const UniValue& params)
{
    if (!pwalletMain->IsCrypted())
        throw JSONRPCError(RPC_WALLET_WRONG_ENC_STATE, "Error: running with an unencrypted wallet, but walletpassphrase was called.");

    if (!pwalletMain->IsLocked())
        throw JSONRPCError(RPC_WALLET_ALREADY_UNLOCKED, "Error: Wallet is already unlocked, use walletlock first if need to change unlock settings.");

    // Adapted from Bitcoin (20190511)...
    // Get the timeout
    int64_t nSleepTime = params[1].get_int64();
    // Timeout cannot be negative or zero, otherwise it will relock immediately.
    if (nSleepTime <= 0) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Timeout cannot be negative or zero.");
    }
    // Clamp timeout
    constexpr int64_t MAX_SLEEP_TIME = 100000000; // larger values trigger a macos/libevent bug?
    if (nSleepTime > MAX_SLEEP_TIME) {
        nSleepTime = MAX_SLEEP_TIME;
        LogPrintf("WARN: walletpassphrase: timeout is too large. Set to limit of 100000000 seconds.");
    }

    // Refuse here, with a message that says what is wrong, rather than letting
    // Unlock's refusal surface as "the passphrase was incorrect".
    //
    // The published handle, not g_scheduler: reading the plain unique_ptr from an
    // RPC thread would race the assignment in AppInit2. The scheduler is now
    // built before the RPC server, so startup is covered. This RPC stays
    // answerable through shutdown, where a dropped relock is harmless because
    // the unlock does not survive the process (closed #3388).
    //
    // Advisory. Unlock re-decides atomically when it arms, because the scheduler
    // can stop during the key derivation in between; this is only here so the
    // common case gets a message that names the cause.
    if (!g_scheduler_handle.load(std::memory_order_acquire)) {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "Error: the automatic relock cannot be scheduled right now, because the "
                           "node is still starting up or is shutting down. The wallet has NOT been "
                           "unlocked. Try again once the node is running.");
    }

    // ppcoin: if the user's OS account is compromised, prevent trivial
    // sendmoney. The scope travels with the unlock instead of being written to
    // a global afterwards, so the wallet is never briefly unlocked without it.
    const UnlockScope scope = (params.size() > 2 && params[2].get_bool())
        ? UnlockScope::StakingOnly
        : UnlockScope::Full;

    if (strWalletPass.length() > 0) {
        // No lock is held across the call. Unlock() takes cs_wallet for what
        // needs it, and a wrong passphrase sleeps before it returns, which must
        // not happen under cs_main or cs_wallet.
        CWallet::UnlockFailure failure = CWallet::UnlockFailure::None;

        if (!pwalletMain->Unlock(strWalletPass, scope, std::chrono::seconds(nSleepTime), &failure)) {
            // A right passphrase can still fail here: the relock may be
            // unschedulable, or the timeout may have run out during the key
            // derivation, and either way the wallet is left LOCKED rather than
            // unlocked with nothing to close it. Saying "incorrect passphrase"
            // for that would send the user after the wrong problem.
            // Another unlock won the race between the guard above and the
            // wallet taking its own lock. Same answer that guard gives.
            if (failure == CWallet::UnlockFailure::AlreadyUnlocked) {
                throw JSONRPCError(RPC_WALLET_ALREADY_UNLOCKED,
                                   "Error: Wallet is already unlocked, use walletlock first if "
                                   "need to change unlock settings.");
            }

            // The node began shutting down while the attempt waited its turn.
            if (failure == CWallet::UnlockFailure::Abandoned) {
                throw JSONRPCError(RPC_WALLET_ERROR,
                                   "Error: the node is shutting down; the wallet passphrase was not checked.");
            }

            if (failure == CWallet::UnlockFailure::NoMasterKey) {
                throw JSONRPCError(RPC_WALLET_ERROR, std::string("Error: ") + CWallet::NO_MASTER_KEY_TEXT);
            }

            if (failure == CWallet::UnlockFailure::RelockUnavailable) {
                throw JSONRPCError(RPC_WALLET_ERROR,
                                   "Error: the wallet passphrase was accepted, but the automatic "
                                   "relock could not be scheduled, so the wallet has been locked "
                                   "again and is NOT unlocked. This happens while the node is "
                                   "starting up or shutting down, and for a timeout so short that "
                                   "it expires while the key is being derived. Try again with a "
                                   "longer timeout once the node is running.");
            }

            // Check if the passphrase has a null character
            if (strWalletPass.find('\0') == std::string::npos) {
                throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT, "Error: The wallet passphrase entered was incorrect.");
            } else {
                throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT, "Error: The wallet passphrase entered is incorrect. "
                                                                    "It contains a null character (ie - a zero byte). "
                                                                    "If the passphrase was set with a version of this software prior to 5.4.6, "
                                                                    "please try again with only the characters up to - but not including - "
                                                                    "the first null character. If this is successful, please set a new "
                                                                    "passphrase to avoid this issue in the future.");
            }
        }
    } else {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Passphrase cannot be empty.");
    }

    // A staking-only unlock makes no keys, so there is nothing to top up.
    //
    // The top-up runs on the scheduler, as the relock does. Shutdown stops the
    // scheduler, which lets a job in progress finish, before it flushes and
    // deletes the wallet and calls ECC_Stop(), so no key is made after those.
    // A null handle or a refusal means shutdown has begun, and the next unlock,
    // or the next key taken while unlocked, tops the pool up.
    //
    // The scheduler runs one job at a time, so a timed unlock that ends while
    // the top-up runs stays open until the top-up finishes and the relock job
    // runs.
    if (scope == UnlockScope::Full) {
        if (CScheduler* scheduler = g_scheduler_handle.load(std::memory_order_acquire)) {
            (void)scheduler->scheduleFromNowIfRunning(TopUpKeyPoolAfterUnlock, std::chrono::milliseconds{0});
        }
    }

    return NullUniValue;
}


static const RPCHelpMan walletpassphrasechange_help{
    "walletpassphrasechange",
    "Changes the wallet passphrase from <oldpassphrase> to <newpassphrase>. "
    "Requires the wallet to be encrypted.",
    {
        {"oldpassphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The current wallet passphrase."},
        {"newpassphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The new wallet passphrase."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("walletpassphrasechange", "\"oldpassphrase\" \"newpassphrase\"")
      + HelpExampleRpc("walletpassphrasechange", "\"oldpassphrase\", \"newpassphrase\"")
    }
};
const RPCHelpMan& walletpassphrasechange_helpman() { return walletpassphrasechange_help; }

//! The body of walletpassphrasechange. params[0] and params[1] are not read.
static UniValue WalletPassphraseChangeBody(const SecureString& strOldWalletPass,
                                           const SecureString& strNewWalletPass,
                                           const UniValue& params)
{
    if (!pwalletMain->IsCrypted())
        throw JSONRPCError(RPC_WALLET_WRONG_ENC_STATE, "Error: running with an unencrypted wallet, but walletpassphrasechange was called.");

    if (strOldWalletPass.length() < 1 || strNewWalletPass.length() < 1)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Passphrase cannot be empty.");

    // No lock is held across the call. ChangeWalletPassphrase() takes
    // cs_wallet itself, and a wrong passphrase waits before it returns, which
    // must not happen under cs_main or cs_wallet.
    CWallet::UnlockFailure failure = CWallet::UnlockFailure::None;

    if (!pwalletMain->ChangeWalletPassphrase(strOldWalletPass, strNewWalletPass, &failure)) {
        // The node began shutting down while the attempt waited its turn, as
        // walletpassphrase reports it.
        if (failure == CWallet::UnlockFailure::Abandoned) {
            throw JSONRPCError(RPC_WALLET_ERROR,
                               "Error: the node is shutting down; the wallet passphrase was not checked.");
        }

        if (failure == CWallet::UnlockFailure::NoMasterKey) {
            throw JSONRPCError(RPC_WALLET_ERROR, std::string("Error: ") + CWallet::NO_MASTER_KEY_TEXT);
        }

        // Check if the old passphrase had a null character
        if (strOldWalletPass.find('\0') == std::string::npos) {
            throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT, "Error: The wallet passphrase entered was incorrect.");
        } else {
            throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT, "Error: The old wallet passphrase entered is incorrect. "
                                                                "It contains a null character (ie - a zero byte). "
                                                                "If the old passphrase was set with a version of this software prior to 5.4.6, "
                                                                "please try again with only the characters up to - but not including - "
                                                                "the first null character.");
        }
    }

    return NullUniValue;
}

static const RPCHelpMan setautounlock_help{
    "setautounlock",
    "Stores the wallet passphrase for autounlock, so that the node unlocks the wallet for staking only "
    "when it starts. The passphrase is checked first, and the wallet's unlock is left as it is. A "
    "passphrase stored before is replaced. Requires an encrypted wallet, on a platform with a store for "
    "the passphrase (Windows). "
    "gridcoinresearchd -stdinwalletpassphrase setautounlock reads the passphrase from standard input, "
    "so that it is not on the command line.",
    {
        {"passphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The wallet passphrase."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "scope", "Who can decrypt the stored passphrase: \"machine\" when the "
                                            "node runs as your account, \"service\" when it runs as the "
                                            "Gridcoin service."},
            {RPCResult::Type::STR, "location", "Where the passphrase is stored."},
            {RPCResult::Type::STR, "warning", "Who else can obtain the passphrase in this scope."},
            {RPCResult::Type::BOOL, "verified", "Whether the stored file was read back and checked. False "
                                                "when it was written but could not be read back; the node "
                                                "checks it when it next starts."},
        }},
    RPCExamples{
        HelpExampleCli("-stdinwalletpassphrase setautounlock", "")
      + HelpExampleRpc("setautounlock", "\"passphrase\"")
    }
};
const RPCHelpMan& setautounlock_helpman() { return setautounlock_help; }

static const RPCHelpMan clearautounlock_help{
    "clearautounlock",
    "Turns autounlock off: removes the stored wallet passphrase and locks the wallet. The passphrase is "
    "checked first; on any error nothing is changed. Removing when nothing is stored succeeds. "
    "gridcoinresearchd -stdinwalletpassphrase clearautounlock reads the passphrase from standard input, "
    "so that it is not on the command line.",
    {
        {"passphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The wallet passphrase."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "removed", "True: no passphrase is stored any more."},
            {RPCResult::Type::BOOL, "wallet_locked", "Whether the wallet is locked."},
        }},
    RPCExamples{
        HelpExampleCli("-stdinwalletpassphrase clearautounlock", "")
      + HelpExampleRpc("clearautounlock", "\"passphrase\"")
    }
};
const RPCHelpMan& clearautounlock_helpman() { return clearautounlock_help; }

//! Throws the RPC error for \p result of autounlock setup, unless it is a success.
static void ThrowUnlessAutoUnlockDone(const std::string& method, AutoUnlockSetupResult result,
                                      const std::string& error)
{
    switch (result) {
    case AutoUnlockSetupResult::Ok:
    case AutoUnlockSetupResult::OkUnverified:
        return;
    case AutoUnlockSetupResult::WrongPassphrase:
        throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT, "Error: The wallet passphrase entered was incorrect.");
    case AutoUnlockSetupResult::NotEncrypted:
        throw JSONRPCError(RPC_WALLET_WRONG_ENC_STATE,
                           "Error: running with an unencrypted wallet, but " + method + " was called.");
    case AutoUnlockSetupResult::Unsupported:
        throw JSONRPCError(RPC_MISC_ERROR, AUTOUNLOCK_UNSUPPORTED_TEXT);
    case AutoUnlockSetupResult::StoreFailed:
        throw JSONRPCError(RPC_MISC_ERROR, error);
    }

    throw JSONRPCError(RPC_MISC_ERROR, error);
}

//! The body of setautounlock. params[0] is not read.
static UniValue SetAutoUnlockBody(const SecureString& passphrase, const UniValue& params)
{
    if (passphrase.empty()) throw JSONRPCError(RPC_INVALID_PARAMETER, "Passphrase cannot be empty.");

    // No lock is held across the call: a wrong passphrase waits before it returns, and
    // the store does file I/O and encryption.
    std::string error;
    const AutoUnlockSetupResult result = SetAutoUnlockSecret(*pwalletMain, passphrase, error);

    ThrowUnlessAutoUnlockDone("setautounlock", result, error);

    const AutoUnlockStoreStatus status = GetAutoUnlockStatus();

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("scope", status.scope);
    ret.pushKV("location", status.location);
    ret.pushKV("warning", AutoUnlockScopeWarning(status.scope));
    ret.pushKV("verified", result == AutoUnlockSetupResult::Ok);

    return ret;
}

//! The body of clearautounlock. params[0] is not read.
static UniValue ClearAutoUnlockBody(const SecureString& passphrase, const UniValue& params)
{
    if (passphrase.empty()) throw JSONRPCError(RPC_INVALID_PARAMETER, "Passphrase cannot be empty.");

    std::string error;
    const AutoUnlockSetupResult result = ClearAutoUnlockSecret(*pwalletMain, passphrase, error);

    ThrowUnlessAutoUnlockDone("clearautounlock", result, error);

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("removed", true);
    ret.pushKV("wallet_locked", pwalletMain->IsLocked());

    return ret;
}

/** Classify a wallet transaction's TxState into a human-readable name. */
static const char* ClassifyWalletTxState(const CWalletTx& wtx)
{
    if (wtx.isInMempool())     return "mempool";
    if (wtx.isConfirmed())     return "confirmed";
    if (wtx.isInactive())      return "inactive";
    if (wtx.isUnrecognized())  return "unrecognized";
    return "unknown";
}

/**
 * Inspect wallet transaction states (DEBUG)
 * Shows the internal state of all wallet transactions for debugging Issue #1157.
 */
static const RPCHelpMan inspectwalletstate_help{
    "inspectwalletstate",
    "Diagnostic command to inspect transaction states in the wallet. "
    "Shows how many transactions are in each state and identifies issues. "
    "Useful for debugging the transaction state machine introduced in Issue #1157.",
    {
        {"verbose", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Show per-transaction details including inactive/unrecognized transaction data. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "total_transactions", "Total number of transactions in the wallet."},
            {RPCResult::Type::OBJ, "state_counts", "",
                {
                    {RPCResult::Type::NUM, "mempool",      "Transactions currently in the mempool."},
                    {RPCResult::Type::NUM, "confirmed",    "Transactions confirmed in a block."},
                    {RPCResult::Type::NUM, "inactive",     "Transactions in the inactive state (abandoned or conflicted)."},
                    {RPCResult::Type::NUM, "unrecognized", "Transactions whose state could not be classified."},
                }},
            {RPCResult::Type::OBJ, "balance_calculation", "Diagnostic balance breakdown.",
                {
                    {RPCResult::Type::ELISION, "", "trusted/confirmed counts and sums"},
                }},
            {RPCResult::Type::ARR, "inactive_transactions", /*optional=*/true,
                "Per-transaction inactive details (verbose only).",
                {{RPCResult::Type::ELISION, "", ""}}},
            {RPCResult::Type::ARR, "unrecognized_transactions", /*optional=*/true,
                "Per-transaction unrecognized details (verbose only).",
                {{RPCResult::Type::ELISION, "", ""}}},
            {RPCResult::Type::ARR, "all_transactions", /*optional=*/true,
                "Every wallet transaction with state breakdown (verbose only).",
                {{RPCResult::Type::ELISION, "", ""}}},
        }},
    RPCExamples{
        HelpExampleCli("inspectwalletstate", "") +
        HelpExampleCli("inspectwalletstate", "true") +
        HelpExampleRpc("inspectwalletstate", "true")},
};
const RPCHelpMan& inspectwalletstate_helpman() { return inspectwalletstate_help; }

UniValue inspectwalletstate(const UniValue& params)
{
    bool fVerbose = false;
    if (params.size() > 0)
        fVerbose = params[0].get_bool();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    UniValue result(UniValue::VOBJ);
    UniValue state_counts(UniValue::VOBJ);
    UniValue inactive_list(UniValue::VARR);
    UniValue unrecognized_list(UniValue::VARR);
    UniValue verbose_list(UniValue::VARR);

    int total = 0;
    int mempool_count = 0;
    int confirmed_count = 0;
    int inactive_count = 0;
    int unrecognized_count = 0;

    int trusted_confirmed = 0;
    int64_t balance_sum = 0;

    for (const auto& item : pwalletMain->mapWallet)
    {
        const CWalletTx& wtx = item.second;
        total++;

        // Classify using TxState (always active — the state system is the
        // single source of truth after wallet load / migration).
        if (wtx.isInMempool()) {
            mempool_count++;
        } else if (wtx.isConfirmed()) {
            confirmed_count++;
        } else if (wtx.isInactive()) {
            inactive_count++;

            if (fVerbose) {
                UniValue info(UniValue::VOBJ);
                info.pushKV("txid", wtx.GetHash().GetHex());
                info.pushKV("depth", wtx.GetDepthInMainChain());
                if (const auto* inactive = wtx.state<TxStateInactive>()) {
                    info.pushKV("abandoned", inactive->m_abandoned);
                }
                info.pushKV("hashBlock_legacy", wtx.hashBlock.GetHex());
                info.pushKV("isConfirmed", wtx.IsConfirmed());
                info.pushKV("isTrusted", wtx.IsTrusted());
                info.pushKV("amount", ValueFromAmount(wtx.GetCredit() - wtx.GetDebit()));
                info.pushKV("time", (int64_t)wtx.nTime);
                inactive_list.push_back(info);
            }
        } else if (wtx.isUnrecognized()) {
            unrecognized_count++;

            if (fVerbose) {
                UniValue info(UniValue::VOBJ);
                info.pushKV("txid", wtx.GetHash().GetHex());
                info.pushKV("depth", wtx.GetDepthInMainChain());
                if (const auto* unrec = wtx.state<TxStateUnrecognized>()) {
                    info.pushKV("legacy_block_hash", unrec->m_block_hash.GetHex());
                    info.pushKV("legacy_index", unrec->m_index);
                }
                info.pushKV("isConfirmed", wtx.IsConfirmed());
                info.pushKV("isTrusted", wtx.IsTrusted());
                unrecognized_list.push_back(info);
            }
        }

        // Balance calculation audit
        if (wtx.IsTrusted() && (wtx.IsConfirmed() || wtx.fFromMe)) {
            trusted_confirmed++;
            balance_sum += wtx.GetAvailableCredit();
        }

        // Verbose: full per-transaction dump
        if (fVerbose) {
            UniValue tx_info(UniValue::VOBJ);
            tx_info.pushKV("txid", wtx.GetHash().GetHex());
            tx_info.pushKV("state", ClassifyWalletTxState(wtx));
            tx_info.pushKV("depth", wtx.GetDepthInMainChain());
            tx_info.pushKV("isConfirmed", wtx.IsConfirmed());
            tx_info.pushKV("isTrusted", wtx.IsTrusted());
            tx_info.pushKV("credit", ValueFromAmount(wtx.GetAvailableCredit()));
            tx_info.pushKV("counted_in_balance", wtx.IsTrusted() && (wtx.IsConfirmed() || wtx.fFromMe));
            verbose_list.push_back(tx_info);
        }
    }

    // --- Always-visible summary ---
    result.pushKV("total_transactions", total);

    state_counts.pushKV("mempool", mempool_count);
    state_counts.pushKV("confirmed", confirmed_count);
    state_counts.pushKV("inactive", inactive_count);
    state_counts.pushKV("unrecognized", unrecognized_count);
    result.pushKV("state_counts", state_counts);

    UniValue balance_info(UniValue::VOBJ);
    balance_info.pushKV("transactions_counted_in_balance", trusted_confirmed);
    balance_info.pushKV("calculated_balance", ValueFromAmount(balance_sum));
    balance_info.pushKV("getbalance_result", ValueFromAmount(pwalletMain->GetBalance()));
    result.pushKV("balance_calculation", balance_info);

    // Warnings (always shown as counts; per-tx detail gated behind verbose)
    if (inactive_count > 0) {
        result.pushKV("warning_inactive",
            strprintf("Found %d inactive transaction(s) - these won't contribute to balance", inactive_count));
    }
    if (unrecognized_count > 0) {
        result.pushKV("warning_unrecognized",
            strprintf("Found %d unrecognized transaction(s) - may not be counted in balance", unrecognized_count));
    }

    // --- Verbose-only detail ---
    if (fVerbose) {
        if (inactive_count > 0)
            result.pushKV("inactive_transactions", inactive_list);
        if (unrecognized_count > 0)
            result.pushKV("unrecognized_transactions", unrecognized_list);
        result.pushKV("all_transactions", verbose_list);
    }

    return result;
}

/**
 * Run the wallet diagnose checks
 */
static const RPCHelpMan walletdiagnose_help{
    "walletdiagnose",
    "Runs several diagnostic tests on the wallet (connection counts, sync state, "
    "client version, BOINC path, CPID, clock, TCP port, difficulty, ETTS).",
    {},
    RPCResult{RPCResult::Type::OBJ_DYN, "", "",
        {
            {RPCResult::Type::ELISION, "", "diagnostic key/result entry"},
        }},
    RPCExamples{
        HelpExampleCli("walletdiagnose", "") +
        HelpExampleRpc("walletdiagnose", "")},
};
const RPCHelpMan& walletdiagnose_helpman() { return walletdiagnose_help; }

using DiagnoseTestSet = std::set<std::pair<std::string, std::unique_ptr<DiagnoseLib::Diagnose>>>;

//! walletdiagnose's state phase: the researcher mode and the checks that read
//! chain or researcher state, all under the caller's one cs_main hold, so that
//! no block connection or researcher reload lands between or inside them.
static void RunDiagnoseStatePhase(const DiagnoseTestSet& testSet) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Resolve the researcher mode the tests branch on (reads core researcher
    // state, not the GUI model).
    DiagnoseLib::Diagnose::setResearcherModel();

    for (const auto& i : testSet) {
        if (DiagnoseLib::Diagnose::RunsUnderCsMain(i.second->getTestName())) {
            i.second->runCheck();
        }
    }
}

UniValue walletdiagnose(const UniValue& params)
{
    // One diagnostic run at a time, this RPC's or the Diagnostics dialog's. The
    // lock covers the run from the tests' construction through the destruction
    // of testSet, which is declared after it. cs_main is taken only for the
    // state phase below; cs_wallet is never taken here.
    AssertLockNotHeld(DiagnoseLib::Diagnose::cs_diagnose_run);
    LOCK(DiagnoseLib::Diagnose::cs_diagnose_run);

    DiagnoseTestSet testSet;
    //Construct the tests needed.
    //If need to add a test m just add it to the below set.
    //Check Diagnose.h for the base class to create tests.
    testSet.insert(make_pair(std::string("check_connection_count"),
                             std::make_unique<DiagnoseLib::CheckConnectionCount>()));
    testSet.insert(make_pair(std::string("check_outbound_connection_count"),
                             std::make_unique<DiagnoseLib::CheckOutboundConnectionCount>()));
    testSet.insert(make_pair(std::string("verify_wallet_is_synced"),
                             std::make_unique<DiagnoseLib::VerifyWalletIsSynced>()));
    testSet.insert(make_pair(std::string("check_client_version"),
                             std::make_unique<DiagnoseLib::CheckClientVersion>()));
    testSet.insert(make_pair(std::string("verify_boinc_path"),
                             std::make_unique<DiagnoseLib::VerifyBoincPath>()));
    testSet.insert(make_pair(std::string("verify_cpid_has_rac"),
                             std::make_unique<DiagnoseLib::VerifyCPIDHasRAC>()));
    testSet.insert(make_pair(std::string("verify_cpid_is_Active"),
                             std::make_unique<DiagnoseLib::VerifyCPIDIsActive>()));
    testSet.insert(make_pair(std::string("verify_cpid_valid"),
                             std::make_unique<DiagnoseLib::VerifyCPIDValid>()));
    testSet.insert(make_pair(std::string("verify_clock"),
                             std::make_unique<DiagnoseLib::VerifyClock>()));
    testSet.insert(make_pair(std::string("verify_tcp_port"),
                             std::make_unique<DiagnoseLib::VerifyTCPPort>()));
    testSet.insert(make_pair(std::string("check_difficulty"),
                             std::make_unique<DiagnoseLib::CheckDifficulty>()));
    testSet.insert(make_pair(std::string("check_etts"),
                             std::make_unique<DiagnoseLib::CheckETTS>()));

    // Network phase: the checks that read no chain or researcher state, with no
    // cs_main held, since they can wait on the network. In label order
    // check_connection_count runs before verify_clock and verify_tcp_port, which
    // read its result.
    for (auto& i : testSet) {
        if (!DiagnoseLib::Diagnose::RunsUnderCsMain(i.second->getTestName())) {
            i.second->runCheck();
        }
    }

    {
        LOCK(cs_main);
        RunDiagnoseStatePhase(testSet);
    }

    UniValue obj(UniValue::VOBJ);

    for (auto& i : testSet) {
        auto& diagnosetest = i.second;
        auto diagnoselabel = i.first;
        UniValue diff(UniValue::VOBJ);
        const std::string tooltip = DiagnoseLib::ArgSubstitute(diagnosetest->getResultsTip(),
                                                               diagnosetest->getTipArgs());
        const std::string result = DiagnoseLib::ArgSubstitute(diagnosetest->getResultsString(),
                                                              diagnosetest->getStringArgs());

        if (diagnosetest->getResults() == DiagnoseLib::Diagnose::NONE) {
            diff.pushKV("result", "NA");
        } else if (diagnosetest->getResults() == DiagnoseLib::Diagnose::FAIL) {
            diff.pushKV("result", "FAIL");
        } else if (diagnosetest->getResults() == DiagnoseLib::Diagnose::WARNING) {
            diff.pushKV("result", "WARNING");
        } else {
            diff.pushKV("result", "PASS");
        }
        diff.pushKV("desc", result);
        diff.pushKV("info", tooltip);
        obj.pushKV(diagnoselabel, diff);
    }

    return obj;
}

static const RPCHelpMan walletlock_help{
    "walletlock",
    "Removes the wallet encryption key from memory, locking the wallet. "
    "After calling this method, you will need to call walletpassphrase again "
    "before being able to call any methods which require the wallet to be "
    "unlocked. Requires the wallet to be encrypted.",
    {},
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("walletlock", "")
      + HelpExampleRpc("walletlock", "")
    }
};
const RPCHelpMan& walletlock_helpman() { return walletlock_help; }

UniValue walletlock(const UniValue& params)
{
    if (!pwalletMain->IsCrypted())
        throw JSONRPCError(RPC_WALLET_WRONG_ENC_STATE, "Error: running with an unencrypted wallet, but walletlock was called.");

    LOCK2(cs_main, pwalletMain->cs_wallet);

    {
        pwalletMain->Lock();
    }

    return NullUniValue;
}


static const RPCHelpMan encryptwallet_help{
    "encryptwallet",
    "Encrypts the wallet with the given passphrase. "
    "After encryption, the node will shut down and must be restarted. "
    "Backups made before the encryption still hold the unencrypted keys: the result names "
    "the automatic ones in the backup directory, and nothing deletes them.",
    {
        {"passphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The passphrase used to encrypt the wallet. Must be non-empty."},
    },
    RPCResult{RPCResult::Type::STR, "message",
        "Confirmation message, then a warning that names the automatic wallet backups made before "
        "the encryption; the daemon stops after returning."},
    RPCExamples{
        HelpExampleCli("encryptwallet", "\"mypassphrase\"") +
        HelpExampleRpc("encryptwallet", "\"mypassphrase\"")},
};
const RPCHelpMan& encryptwallet_helpman() { return encryptwallet_help; }

//! The body of encryptwallet. params[0] is not read.
static UniValue EncryptWalletBody(const SecureString& strWalletPass, const UniValue& params)
{
    if (pwalletMain->IsCrypted())
        throw JSONRPCError(RPC_WALLET_WRONG_ENC_STATE, "Error: running with an encrypted wallet, but encryptwallet was called.");

    if (strWalletPass.length() < 1)
        throw runtime_error(
            "encryptwallet <passphrase>\n"
            "Encrypts the wallet with <passphrase>.\n");

    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (pwalletMain->UnreadableKeyRecords() > 0) {
        throw JSONRPCError(RPC_WALLET_ENCRYPTION_FAILED,
                           "Error: some key records of the wallet cannot be read, and encrypting the wallet would "
                           "leave them in the file unencrypted. getwalletinfo lists their keys. Salvage the wallet "
                           "(-salvagewallet) or restore it from a backup first.");
    }

    if (!pwalletMain->EncryptWallet(strWalletPass))
        throw JSONRPCError(RPC_WALLET_ENCRYPTION_FAILED, "Error: Failed to encrypt the wallet.");

    // BDB seems to have a bad habit of writing old data into
    // slack space in .dat files; that is bad if the old data is
    // unencrypted private keys. So:
    MarkStopRequested();
    StartShutdown();

    // The automatic backups made before the encryption hold the unencrypted keys, and are
    // named so that the user can delete them by hand; nothing here deletes one. Backup names
    // carry whole seconds, so one named in the second the encryption finished counts as made
    // before it.
    const fs::path backup_dir = GRC::GetBackupPath();
    const std::vector<fs::path> found = GRC::ListAutomaticWalletBackupsBefore(backup_dir, GetTime() + 1);

    return "wallet encrypted; Gridcoin server stopping, restart to run with encrypted wallet. The keypool has been flushed and a new HD seed was generated (if you are using HD). You need to make a new backup.\n"
           + GRC::PreEncryptionBackupWarning(backup_dir, found);
}

std::vector<SecureString> ReadPassphraseParams(const std::string& method, const UniValue& params)
{
    const std::vector<int>* indexes = PassphraseParamIndexes(method);

    if (indexes == nullptr) {
        throw JSONRPCError(RPC_METHOD_NOT_FOUND, "Method not found");
    }

    // Each passphrase is built in its own reserved secure buffer and moved into the vector, which
    // is reserved first. Constructing the elements from an initializer list would copy them, and a
    // short passphrase would then sit in the string's inline storage, which nothing cleanses.
    std::vector<SecureString> passphrases;
    passphrases.reserve(indexes->size());

    for (const int index : *indexes) {
        SecureString passphrase;
        passphrase.reserve(100);
        passphrase = std::string_view{params[static_cast<size_t>(index)].get_str()};

        passphrases.push_back(std::move(passphrase));
    }

    return passphrases;
}

UniValue ExecutePassphraseCommand(const std::string& method, const std::vector<SecureString>& passphrases, const UniValue& params)
{
    const std::vector<int>* indexes = PassphraseParamIndexes(method);

    if (indexes == nullptr) {
        throw JSONRPCError(RPC_METHOD_NOT_FOUND, "Method not found");
    }

    if (passphrases.size() != indexes->size()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("%s takes %u passphrase%s", method, indexes->size(), indexes->size() == 1 ? "" : "s"));
    }

    if (method == "walletpassphrase") return WalletPassphraseBody(passphrases[0], params);
    if (method == "walletpassphrasechange") return WalletPassphraseChangeBody(passphrases[0], passphrases[1], params);
    if (method == "encryptwallet") return EncryptWalletBody(passphrases[0], params);
    if (method == "setautounlock") return SetAutoUnlockBody(passphrases[0], params);
    if (method == "clearautounlock") return ClearAutoUnlockBody(passphrases[0], params);

    throw JSONRPCError(RPC_METHOD_NOT_FOUND, "Method not found");
}

UniValue walletpassphrase(const UniValue& params)
{
    return ExecutePassphraseCommand("walletpassphrase", ReadPassphraseParams("walletpassphrase", params), params);
}

UniValue walletpassphrasechange(const UniValue& params)
{
    return ExecutePassphraseCommand("walletpassphrasechange", ReadPassphraseParams("walletpassphrasechange", params), params);
}

UniValue encryptwallet(const UniValue& params)
{
    return ExecutePassphraseCommand("encryptwallet", ReadPassphraseParams("encryptwallet", params), params);
}

UniValue setautounlock(const UniValue& params)
{
    return ExecutePassphraseCommand("setautounlock", ReadPassphraseParams("setautounlock", params), params);
}

UniValue clearautounlock(const UniValue& params)
{
    return ExecutePassphraseCommand("clearautounlock", ReadPassphraseParams("clearautounlock", params), params);
}

class DescribeAddressVisitor
{
public:
    UniValue operator()(const CNoDestination &dest) const { return UniValue(); }

    UniValue operator()(const CKeyID &keyID) const {
        UniValue obj(UniValue::VOBJ);
        CPubKey vchPubKey;
        pwalletMain->GetPubKey(keyID, vchPubKey);
        obj.pushKV("isscript", false);
        obj.pushKV("pubkey", HexStr(vchPubKey));
        obj.pushKV("iscompressed", vchPubKey.IsCompressed());
        return obj;
    }

    UniValue operator()(const CScriptID &scriptID) const {
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("isscript", true);
        CScript subscript;
        pwalletMain->GetCScript(scriptID, subscript);
        std::vector<CTxDestination> addresses;
        txnouttype whichType;
        int nRequired;
        ExtractDestinations(subscript, whichType, addresses, nRequired);
        obj.pushKV("script", GetTxnOutputType(whichType));
        obj.pushKV("hex", HexStr(subscript));
        UniValue a(UniValue::VARR);
        for (auto const& addr : addresses)
            a.push_back(EncodeDestination(addr));
        obj.pushKV("addresses", a);
        if (whichType == TX_MULTISIG)
            obj.pushKV("sigsrequired", nRequired);
        return obj;
    }
};

static const RPCHelpMan validateaddress_help{
    "validateaddress",
    "Return information about the given Gridcoin address.",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address to validate."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "isvalid", "Whether the address is valid."},
            {RPCResult::Type::STR, "address", /*optional=*/true, "The decoded address (only when valid)."},
            {RPCResult::Type::BOOL, "ismine", /*optional=*/true, "Whether the wallet owns the address."},
            {RPCResult::Type::BOOL, "isscript", /*optional=*/true, "Whether the address is a P2SH script address."},
            {RPCResult::Type::STR_HEX, "pubkey", /*optional=*/true, "Hex-encoded public key (only when ismine and not script)."},
            {RPCResult::Type::BOOL, "iscompressed", /*optional=*/true, "Whether the public key is compressed."},
            {RPCResult::Type::STR, "script", /*optional=*/true, "Script type (only when ismine and isscript)."},
            {RPCResult::Type::STR_HEX, "hex", /*optional=*/true, "Hex-encoded redeem script (script address only)."},
            {RPCResult::Type::ARR, "addresses", /*optional=*/true, "Embedded addresses (script address only).",
                {
                    {RPCResult::Type::STR, "", "An embedded Gridcoin address."},
                }},
            {RPCResult::Type::NUM, "sigsrequired", /*optional=*/true, "Required signatures (multisig script address only)."},
            {RPCResult::Type::STR, "account", /*optional=*/true, "The associated account name (deprecated)."},
            {RPCResult::Type::STR, "hdkeypath", /*optional=*/true, "HD key derivation path (HD wallets only)."},
            {RPCResult::Type::STR_HEX, "hdmasterkeyid", /*optional=*/true, "HD master key id (HD wallets only)."},
        }},
    RPCExamples{
        HelpExampleCli("validateaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\"") +
        HelpExampleRpc("validateaddress", "\"SD1qpYx1mAdLPZJyTrL4S4n7B2y4VLBLnJ\"")},
};
const RPCHelpMan& validateaddress_helpman() { return validateaddress_help; }

UniValue validateaddress(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    CTxDestination dest = DecodeDestination(params[0].get_str());
    bool isValid = IsValidDestination(dest);

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("isvalid", isValid);
    if (isValid)
    {
        string currentAddress = EncodeDestination(dest);
        ret.pushKV("address", currentAddress);
        bool fMine = IsMine(*pwalletMain, dest) != ISMINE_NO;
        ret.pushKV("ismine", fMine);
        if (fMine) {
            UniValue detail = std::visit(DescribeAddressVisitor(), dest);
            ret.pushKVs(detail);
        }
        if (pwalletMain->mapAddressBook.count(dest))
            ret.pushKV("account", pwalletMain->mapAddressBook[dest].name);
        CKeyID* keyID = std::get_if<CKeyID>(&dest);
        if (pwalletMain && keyID && pwalletMain->mapKeyMetadata.count(*keyID) && !pwalletMain->mapKeyMetadata[*keyID].hdKeypath.empty())
        {
            ret.pushKV("hdkeypath", pwalletMain->mapKeyMetadata[*keyID].hdKeypath);
            ret.pushKV("hdmasterkeyid", pwalletMain->mapKeyMetadata[*keyID].hdMasterKeyID.GetHex());
        }
    }
    return ret;
}

static const RPCHelpMan validatepubkey_help{
    "validatepubkey",
    "Return information about the given Gridcoin public key.",
    {
        {"pubkey", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "The hex-encoded Gridcoin public key to validate."},
        {"unused", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Unused; preserved for backward compatibility."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "isvalid", "Whether the public key is valid."},
            {RPCResult::Type::STR, "address", /*optional=*/true, "The derived Gridcoin address (only when valid)."},
            {RPCResult::Type::BOOL, "ismine", /*optional=*/true, "Whether the wallet owns the derived address."},
            {RPCResult::Type::BOOL, "iscompressed", /*optional=*/true, "Whether the public key is compressed."},
            {RPCResult::Type::BOOL, "isscript", /*optional=*/true, "Whether the derived address is a P2SH script (only when ismine)."},
            {RPCResult::Type::STR_HEX, "pubkey", /*optional=*/true, "Hex-encoded public key (only when ismine and not script)."},
            {RPCResult::Type::STR, "account", /*optional=*/true, "The associated account name (deprecated)."},
        }},
    RPCExamples{
        HelpExampleCli("validatepubkey", "\"03b1c2...\"") +
        HelpExampleRpc("validatepubkey", "\"03b1c2...\"")},
};
const RPCHelpMan& validatepubkey_helpman() { return validatepubkey_help; }

UniValue validatepubkey(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    std::vector<unsigned char> vchPubKey = ParseHex(params[0].get_str());

    CPubKey pubKey(vchPubKey);

    bool isValid = pubKey.IsValid();
    bool isCompressed = pubKey.IsCompressed();
    CKeyID keyID = pubKey.GetID();

    CTxDestination address(keyID);

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("isvalid", isValid);
    if (isValid)
    {
        CTxDestination dest = address;
        string currentAddress = EncodeDestination(address);
        ret.pushKV("address", currentAddress);
        bool fMine = IsMine(*pwalletMain, dest) != ISMINE_NO;
        ret.pushKV("ismine", fMine);
        ret.pushKV("iscompressed", isCompressed);
        if (fMine) {
            UniValue detail = std::visit(DescribeAddressVisitor(), dest);
            ret.pushKVs(detail);
        }
        if (pwalletMain->mapAddressBook.count(dest))
            ret.pushKV("account", pwalletMain->mapAddressBook[dest].name);
    }
    return ret;
}

// ppcoin: reserve balance from being staked for network protection
static const RPCHelpMan reservebalance_help{
    "reservebalance",
    "Reserve a balance in the wallet that will not be used for staking, leaving it "
    "spendable at any time. The reserve will protect UTXOs of any size to honor this "
    "setting. If no parameters are provided, the current setting is printed.",
    {
        {"reserve", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "true to turn balance reserve on, false to turn it off."},
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED,
            "The amount in GRC to reserve (rounded to cent). Required when reserve=true; forbidden when reserve=false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "reserve", "Whether a reserve amount is currently set."},
            {RPCResult::Type::STR_AMOUNT, "amount", "The current reserve amount in GRC."},
        }},
    RPCExamples{
        HelpExampleCli("reservebalance", "") +
        HelpExampleCli("reservebalance", "true 1000") +
        HelpExampleCli("reservebalance", "false") +
        HelpExampleRpc("reservebalance", "true, 1000")},
};
const RPCHelpMan& reservebalance_helpman() { return reservebalance_help; }

UniValue reservebalance(const UniValue& params)
{
    if (params.size() > 0)
    {
        bool fReserve = params[0].get_bool();
        if (fReserve)
        {
            if (params.size() == 1)
                throw runtime_error("must provide amount to reserve balance.\n");
            int64_t nAmount = AmountFromValue(params[1]);
            nAmount = (nAmount / CENT) * CENT;  // round to cent
            if (nAmount < 0)
                throw runtime_error("amount cannot be negative.\n");
            nReserveBalance = nAmount;
        }
        else
        {
            if (params.size() > 1)
                throw runtime_error("cannot specify amount to turn off reserve.\n");
            nReserveBalance = 0;
        }
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("reserve", (nReserveBalance > 0));
    result.pushKV("amount", ValueFromAmount(nReserveBalance));
    return result;
}


// Regtest-only: pause ThreadStakeMiner at a chosen chain height. Particl-analog
// of `walletsettings stakelimit`. Refuses on non-mockable chains so it cannot
// be accidentally invoked on mainnet/testnet. With no argument, reports the
// current limit. Limit of 0 disables the cap.
static const RPCHelpMan stakelimit_help{
    "stakelimit",
    "Pause ThreadStakeMiner once the chain height reaches <height> (regtest only).\n"
    "0 disables the cap. With no argument, reports the current cap.",
    {
        {"height", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Chain height at which to pause staking; 0 disables the cap."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "height", "The current stake-limit height (0 = no cap)."},
        }},
    RPCExamples{
        HelpExampleCli("stakelimit", "10") +
        HelpExampleRpc("stakelimit", "10")},
};
const RPCHelpMan& stakelimit_helpman() { return stakelimit_help; }

UniValue stakelimit(const UniValue& params)
{
    if (!Params().IsMockableChain()) {
        throw JSONRPCError(RPC_METHOD_NOT_FOUND, "stakelimit is only available on regtest");
    }

    if (params.size() == 1) {
        int new_limit = params[0].get_int();
        if (new_limit < 0) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "stakelimit height must be >= 0");
        }
        g_stakelimit_height.store(new_limit, std::memory_order_relaxed);
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("height", g_stakelimit_height.load(std::memory_order_relaxed));
    return result;
}


// Regtest-only: read, write and erase one record of the wallet file. A
// functional test builds a damaged wallet with it, one record at a time: a key
// with another key's data, a wallet without its seed, without its HD chain or
// without its master key record. Refused on the other networks, like stakelimit.
static const RPCHelpMan walletrecord_help{
    "walletrecord",
    "Read, write or erase one raw record of the wallet file (regtest only).\n"
    "The wallet in memory does not follow the change. Restart the node to load it.",
    {
        {"action", RPCArg::Type::STR, RPCArg::Optional::NO,
            "\"list\" for every record, \"put\" to write one, \"erase\" to remove one."},
        {"key", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED,
            "The record key in hex, as the database holds it. For put and erase."},
        {"value", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED,
            "The record value in hex. For put."},
    },
    RPCResult{RPCResult::Type::ANY, "", "For list, an array of {key, value} in hex. For put and erase, {done}."},
    RPCExamples{
        HelpExampleCli("walletrecord", "list") +
        HelpExampleCli("walletrecord", "erase \"076864636861696e\"") +
        HelpExampleRpc("walletrecord", "\"list\"")},
};
const RPCHelpMan& walletrecord_helpman() { return walletrecord_help; }

UniValue walletrecord(const UniValue& params)
{
    if (!Params().IsMockableChain()) {
        throw JSONRPCError(RPC_METHOD_NOT_FOUND, "walletrecord is only available on regtest");
    }

    if (params.size() < 1 || params.size() > 3) {
        throw std::runtime_error(walletrecord_help.ToString());
    }

    const std::string action = params[0].get_str();

    LOCK(pwalletMain->cs_wallet);

    CWalletDB walletdb(pwalletMain->strWalletFile);

    if (action == "list") {
        if (params.size() != 1) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "list takes no key and no value");
        }

        std::vector<CDBEnv::KeyValPair> records;
        if (!walletdb.ReadRawRecords(records)) {
            throw JSONRPCError(RPC_WALLET_ERROR, "Cannot read the wallet records");
        }

        UniValue result(UniValue::VARR);
        for (const CDBEnv::KeyValPair& record : records) {
            UniValue entry(UniValue::VOBJ);
            entry.pushKV("key", HexStr(record.first));
            entry.pushKV("value", HexStr(record.second));
            result.push_back(entry);
        }
        return result;
    }

    if (action != "put" && action != "erase") {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "action must be list, put or erase");
    }

    if (params.size() != (action == "put" ? 3u : 2u)) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "put takes a key and a value, erase takes a key");
    }

    if (!IsHex(params[1].get_str())) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "key must be hex, and not empty");
    }
    const std::vector<unsigned char> key = ParseHex(params[1].get_str());

    bool done = false;
    if (action == "put") {
        const std::string value_hex = params[2].get_str();
        if (!value_hex.empty() && !IsHex(value_hex)) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "value must be hex");
        }
        done = walletdb.WriteRawRecord(key, ParseHex(value_hex));
    } else {
        done = walletdb.EraseRawRecord(key);
    }

    if (!done) {
        throw JSONRPCError(RPC_WALLET_ERROR, action == "put" ? "Cannot write the record" : "No such record, or it cannot be erased");
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("done", true);
    return result;
}


// ppcoin: check wallet integrity
static const RPCHelpMan checkwallet_help{
    "checkwallet",
    "Check the wallet for integrity (mismatched spent coins).",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "wallet check passed", /*optional=*/true,
                "Present and true when no mismatches were found."},
            {RPCResult::Type::NUM, "mismatched spent coins", /*optional=*/true,
                "Number of mismatched spent coins detected (only present when nonzero)."},
            {RPCResult::Type::STR_AMOUNT, "amount in question", /*optional=*/true,
                "Total balance involved in the mismatches (only present when nonzero)."},
        }},
    RPCExamples{
        HelpExampleCli("checkwallet", "") +
        HelpExampleRpc("checkwallet", "")},
};
const RPCHelpMan& checkwallet_helpman() { return checkwallet_help; }

UniValue checkwallet(const UniValue& params)
{
    int nMismatchSpent;
    int64_t nBalanceInQuestion;
    pwalletMain->FixSpentCoins(nMismatchSpent, nBalanceInQuestion, true);
    UniValue result(UniValue::VOBJ);
    if (nMismatchSpent == 0)
        result.pushKV("wallet check passed", true);
    else
    {
        result.pushKV("mismatched spent coins", nMismatchSpent);
        result.pushKV("amount in question", ValueFromAmount(nBalanceInQuestion));
    }
    return result;
}


// ppcoin: repair wallet
static const RPCHelpMan repairwallet_help{
    "repairwallet",
    "Repair the wallet if checkwallet reports any problem (fixes mismatched spent coins).",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "wallet check passed", /*optional=*/true,
                "Present and true when no mismatches were found."},
            {RPCResult::Type::NUM, "mismatched spent coins", /*optional=*/true,
                "Number of mismatches that were corrected (only present when nonzero)."},
            {RPCResult::Type::STR_AMOUNT, "amount affected by repair", /*optional=*/true,
                "Total balance involved in the corrections (only present when nonzero)."},
        }},
    RPCExamples{
        HelpExampleCli("repairwallet", "") +
        HelpExampleRpc("repairwallet", "")},
};
const RPCHelpMan& repairwallet_helpman() { return repairwallet_help; }

UniValue repairwallet(const UniValue& params)
{
    int nMismatchSpent;
    int64_t nBalanceInQuestion;
    pwalletMain->FixSpentCoins(nMismatchSpent, nBalanceInQuestion);
    UniValue result(UniValue::VOBJ);
    if (nMismatchSpent == 0)
        result.pushKV("wallet check passed", true);
    else
    {
        result.pushKV("mismatched spent coins", nMismatchSpent);
        result.pushKV("amount affected by repair", ValueFromAmount(nBalanceInQuestion));
    }
    return result;
}

// NovaCoin: resend unconfirmed wallet transactions
static const RPCHelpMan resendtx_help{
    "resendtx",
    "Re-send unconfirmed transactions in the wallet.",
    {},
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("resendtx", "") +
        HelpExampleRpc("resendtx", "")},
};
const RPCHelpMan& resendtx_helpman() { return resendtx_help; }

UniValue resendtx(const UniValue& params)
{
    {
        LOCK(cs_main);
        pwalletMain->ResendWalletTransactions(true);
    }

    return NullUniValue;
}

// ppcoin: make a public-private key pair
static const RPCHelpMan makekeypair_help{
    "makekeypair",
    "Make a public/private key pair.",
    {
        {"prefix", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Optional preferred prefix for the public key."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "PrivateKey", "Hex-encoded private key."},
            {RPCResult::Type::STR_HEX, "PublicKey", "Hex-encoded public key."},
        }},
    RPCExamples{
        HelpExampleCli("makekeypair", "") +
        HelpExampleRpc("makekeypair", "")},
};
const RPCHelpMan& makekeypair_helpman() { return makekeypair_help; }

UniValue makekeypair(const UniValue& params)
{
    string strPrefix = "";
    if (params.size() > 0)
        strPrefix = params[0].get_str();

    CKey key;
    key.MakeNewKey(false);

    UniValue result(UniValue::VOBJ);
    result.pushKV("PrivateKey", HexStr(key.GetPrivKey()));
    result.pushKV("PublicKey", HexStr(key.GetPubKey()));
    return result;
}

static const RPCHelpMan burn_help{
    "burn",
    "Send an amount to an unspendable OP_RETURN output, optionally with a hex data payload. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::NO,
            "Amount to burn in GRC (rounded to the nearest 0.00000001)."},
        {"data", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED,
            "Optional hex-encoded payload to attach to the OP_RETURN output."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "txid", "The transaction id."},
    RPCExamples{
        HelpExampleCli("burn", "1.0") +
        HelpExampleCli("burn", "1.0 \"deadbeef\"") +
        HelpExampleRpc("burn", "1.0, \"deadbeef\"")},
};
const RPCHelpMan& burn_helpman() { return burn_help; }

UniValue burn(const UniValue& params)
{
    // Refused for a staking-only unlock too, unless this thread may use the
    // keys.
    EnsureWalletIsUnlocked();

    int64_t nAmount = AmountFromValue(params[0]);
    CScript scriptPubKey;

    if (params.size() > 1)
    {
        vector<unsigned char> data;
        if (params[1].get_str().size() > 0)
            data = ParseHexV(params[1], "Data");
        scriptPubKey = CScript() << OP_RETURN << data;
    }
    else
        scriptPubKey = CScript() << OP_RETURN;

    CWalletTx wtx;
    string strError = pwalletMain->SendMoney(scriptPubKey, nAmount, wtx);
    if (!strError.empty())
        throw JSONRPCError(RPC_WALLET_ERROR, strError);

    return wtx.GetHash().GetHex();
}

static const RPCHelpMan sethdseed_help{
    "sethdseed",
    "Set or generate a new HD wallet seed. Non-HD wallets will not be upgraded to being an HD wallet. "
    "Wallets that are already HD will have a new HD seed set so that new keys added to the keypool "
    "will be derived from this new seed. "
    "Note that you will need to MAKE A NEW BACKUP of your wallet after setting the HD wallet seed. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"newkeypool", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Whether to flush old unused addresses (including change addresses) from the keypool and regenerate it (default: true). "
            "If true, the next address from getnewaddress and change address from getrawchangeaddress will be from this new seed. "
            "If false, addresses from the existing keypool will be used until it has been depleted."},
        {"seed", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The WIF private key to use as the new HD seed; if not provided a random seed will be used. "
            "The seed value can be retrieved using the dumpwallet command. It is the private key marked hdmaster=1."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("sethdseed", "") +
        HelpExampleCli("sethdseed", "false") +
        HelpExampleCli("sethdseed", "true \"wifkey\"") +
        HelpExampleRpc("sethdseed", "true, \"wifkey\"")},
};
const RPCHelpMan& sethdseed_helpman() { return sethdseed_help; }

UniValue sethdseed(const UniValue& params)
{
    if (IsInitialBlockDownload()) {
        throw JSONRPCError(RPC_CLIENT_IN_INITIAL_DOWNLOAD, "Cannot set a new HD seed while still in Initial Block Download");
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Do not do anything to non-HD wallets
    if (!pwalletMain->IsHDEnabled()) {
        throw JSONRPCError(RPC_WALLET_ERROR, "Cannot set an HD seed on a non-HD wallet. Run the upgradewallet RPC first to upgrade a non-HD wallet to HD");
    }

    EnsureWalletIsUnlocked();

    bool flush_key_pool = true;
    if (!params[0].isNull()) {
        flush_key_pool = params[0].get_bool();
    }

    CPubKey master_pub_key;
    if (params[1].isNull()) {
        master_pub_key = pwalletMain->GenerateNewHDMasterKey();
    } else {
        CKey key = DecodeSecret(params[1].get_str());

        if (!key.IsValid()) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid private key");
        }

        if (false && HaveKey(*pwalletMain, key)) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Already have this key (either as an HD seed or as a loose private key)");
        }

        master_pub_key = pwalletMain->DeriveNewMasterHDKey(key);
    }

    if (pwalletMain->HasSeedPhrase()) {
        LogPrintf("WARNING: %s: this wallet's HD hierarchy was backed by a seed phrase; the new HD "
                  "seed is NOT covered by it. New keys will not be recoverable from the phrase. Run "
                  "restoreseedphrase to re-attach the phrase master.", __func__);
    }

    pwalletMain->SetHDMasterKey(master_pub_key);
    if (flush_key_pool) pwalletMain->NewKeyPool();

    return NullUniValue;
}

static const RPCHelpMan upgradewallet_help{
    "upgradewallet",
    "Upgrade the wallet to a newer version. Upgrades to the latest version if no version "
    "number is specified. New keys may be generated and a new wallet backup may be required. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"version", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The version number to upgrade to. Default is the latest wallet version."},
    },
    RPCResult{RPCResult::Type::STR, "error",
        "Empty string on success; otherwise an error message describing why the upgrade failed."},
    RPCExamples{
        HelpExampleCli("upgradewallet", "") +
        HelpExampleCli("upgradewallet", "169900") +
        HelpExampleRpc("upgradewallet", "169900")},
};
const RPCHelpMan& upgradewallet_helpman() { return upgradewallet_help; }

UniValue upgradewallet(const UniValue& params)
{
    EnsureWalletIsUnlocked();

    int version = 0;
    if (!params[0].isNull()) {
        version = params[0].get_int();
    }

    std::string error;
    if (!pwalletMain->UpgradeWallet(version, error)) {
        throw JSONRPCError(RPC_WALLET_ERROR, error);
    }
    return error;
}

namespace {
using SeedPhraseKeyClass = CWallet::SeedPhraseKeyClass;

//! True when the wallet holds any key that a restore from the phrase would
//! not recover. Requires the seed phrase record to be set.
bool WalletHasUncoveredKeys()
    EXCLUSIVE_LOCKS_REQUIRED(pwalletMain->cs_wallet)
{
    std::set<CKeyID> key_ids;
    pwalletMain->GetKeys(key_ids);

    for (const CKeyID& key_id : key_ids) {
        if (pwalletMain->ClassifySeedPhraseKey(key_id) != SeedPhraseKeyClass::COVERED) {
            return true;
        }
    }

    return false;
}

//! Highest HD child index (the k of m/0'/0'/k') derived from the phrase
//! master that appears in a wallet transaction output, or -1 if none. Used
//! to size the keypool look-ahead during a restore rescan.
int64_t MaxUsedSeedPhraseChildIndex(const CKeyID& phrase_master_id)
    EXCLUSIVE_LOCKS_REQUIRED(pwalletMain->cs_wallet)
{
    int64_t max_index = -1;

    for (const auto& tx_pair : pwalletMain->mapWallet) {
        for (const CTxOut& txout : tx_pair.second.vout) {
            CTxDestination dest;
            if (!ExtractDestination(txout.scriptPubKey, dest)) continue;

            const CKeyID* key_id = std::get_if<CKeyID>(&dest);
            if (!key_id) continue;

            const auto meta_iter = pwalletMain->mapKeyMetadata.find(*key_id);

            if (meta_iter == pwalletMain->mapKeyMetadata.end()
                || meta_iter->second.hdMasterKeyID != phrase_master_id)
            {
                continue;
            }

            // Parse the k out of "m/0'/0'/k'". The master itself ("m") has no
            // separator, and any keypath not in the wallet's hardened format
            // is rejected explicitly rather than mis-parsed.
            const std::string& keypath = meta_iter->second.hdKeypath;
            const std::string::size_type last_slash = keypath.rfind('/');
            if (last_slash == std::string::npos || last_slash + 2 > keypath.size()
                || keypath.back() != '\'')
            {
                continue;
            }

            uint32_t child_index = 0;
            if (!ParseUInt32(keypath.substr(last_slash + 1, keypath.size() - last_slash - 2), &child_index)) {
                continue;
            }

            max_index = std::max(max_index, (int64_t)child_index);
        }
    }

    return max_index;
}

//! Common gates for attaching a seed phrase to the wallet (create or restore).
void EnsureSeedPhrasePreconditions() EXCLUSIVE_LOCKS_REQUIRED(pwalletMain->cs_wallet)
{
    if (!pwalletMain->IsHDEnabled()) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "Cannot use a seed phrase on a non-HD wallet. Run the upgradewallet RPC first to "
            "upgrade a non-HD wallet to HD");
    }

    if (pwalletMain->HasSeedPhrase()) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "This wallet already has a seed phrase (use dumpseedphrase to view it). A wallet keeps "
            "a single seed phrase; to use a different one, restore it into a fresh wallet.");
    }

    EnsureWalletIsUnlocked();
}

SecureString SecureStringFromParam(const UniValue& param)
{
    if (param.isNull()) return SecureString{};

    const std::string& str = param.get_str();
    return SecureString(str.begin(), str.end());
}
} // anonymous namespace

static const RPCHelpMan makeseedphrase_help{
    "makeseedphrase",
    "Generate a new 24-word seed phrase and activate the HD master seed it protects as the "
    "wallet's HD master. New keys -- receiving and change -- derive from the phrase-backed "
    "master and are recoverable from the phrase (plus its phrase password) alone. Keys that "
    "already exist in the wallet, including legacy keys and keys derived from a prior HD "
    "master, remain usable but are NOT covered by the phrase; run getseedphraseinfo for a "
    "coverage report. The phrase is stored in wallet.dat (encrypted under the wallet "
    "passphrase once the wallet is encrypted) and can be re-displayed with dumpseedphrase. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"phrasepassword", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "An additional password baked into the phrase itself (default: empty). It is required "
            "together with the phrase to restore the wallet, and is independent of the wallet "
            "passphrase. Unlike BIP39, a wrong phrase password fails explicitly on restore instead "
            "of silently deriving a different wallet."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "seedphrase", "The 24-word seed phrase. Write it down now."},
            {RPCResult::Type::STR_HEX, "phrase_master_key_id", "Hash160 of the phrase-derived HD master public key."},
            {RPCResult::Type::NUM_TIME, "birthday", "Wallet birthday encoded in the phrase (unix epoch, day resolution)."},
            {RPCResult::Type::ARR, "warnings", "Coverage and backup warnings.",
                {
                    {RPCResult::Type::STR, "", ""},
                }},
        }},
    RPCExamples{
        HelpExampleCli("makeseedphrase", "") +
        HelpExampleCli("makeseedphrase", "\"correct horse\"") +
        HelpExampleRpc("makeseedphrase", "\"correct horse\"")},
};
const RPCHelpMan& makeseedphrase_helpman() { return makeseedphrase_help; }

UniValue makeseedphrase(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    EnsureSeedPhrasePreconditions();

    const SecureString phrase_password = SecureStringFromParam(params[0]);

    CKey master_key;
    const SecureString phrase = GRC::Mnemonics::GenerateSeedPhrase(phrase_password, master_key);

    // Recover the blob and birthday from the phrase itself. This doubles as
    // a round-trip self-check before the wallet commits to the new master.
    CSeedPhraseData data;
    data.vchBlob.resize(GRC::Mnemonics::ENCIPHERED_LENGTH);

    CKey check_key;
    if (!GRC::Mnemonics::DecodeSeedPhrase(phrase, MakeWritableByteSpan(data.vchBlob))
        || !GRC::Mnemonics::ParseSeedPhrase(phrase, phrase_password, check_key, &data.nBirthday)
        || !(check_key == master_key))
    {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "Generated seed phrase failed verification; the wallet was not changed");
    }

    const CPubKey master_pub_key = pwalletMain->DeriveNewMasterHDKey(master_key);
    data.masterKeyID = master_pub_key.GetID();

    // Store the phrase record before activating the master: if the write
    // fails, the wallet keeps its previous master and the new key is inert.
    if (!pwalletMain->SetSeedPhraseData(data)) {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "Failed to write the seed phrase record; the previous HD master remains active");
    }

    pwalletMain->SetHDMasterKey(master_pub_key);

    UniValue warnings(UniValue::VARR);
    warnings.push_back("Write the phrase down now. It can be re-displayed with dumpseedphrase while "
                       "the wallet is unlocked.");

    if (!pwalletMain->NewKeyPool()) {
        warnings.push_back("Keypool flush failed (wallet re-locked?); run keypoolrefill after "
                           "unlocking so new addresses derive from the phrase master.");
    }

    if (WalletHasUncoveredKeys()) {
        warnings.push_back("This wallet contains pre-existing keys that are NOT covered by the seed "
                           "phrase. Keep backing up wallet.dat; run getseedphraseinfo for details.");
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("seedphrase", std::string(phrase.begin(), phrase.end()));
    result.pushKV("phrase_master_key_id", data.masterKeyID.GetHex());
    result.pushKV("birthday", data.nBirthday);
    result.pushKV("warnings", warnings);

    return result;
}

static const RPCHelpMan restoreseedphrase_help{
    "restoreseedphrase",
    "Restore the HD master seed protected by a 24-word seed phrase and activate it as the "
    "wallet's HD master, then rescan the chain from the wallet birthday encoded in the phrase. "
    "The rescan extends the keypool automatically while transaction history reaches into the "
    "derivation look-ahead window, so wallets with deep key usage are fully recovered; the "
    "look-ahead tracks standard pay-to-public-key-hash usage, and a deep restore may take a "
    "while. Running it again with the wallet's own phrase is safe: it re-attaches the phrase "
    "master if something (e.g. sethdseed) moved the active master off it, and resumes an "
    "interrupted rescan. Keys that already exist in this wallet remain usable but are NOT "
    "covered by the phrase; for a clean restore, use a fresh wallet. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"seedphrase", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The 24-word seed phrase, words separated by single spaces."},
        {"phrasepassword", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The phrase password it was generated with (default: empty). A wrong password fails "
            "explicitly; it cannot silently restore a different wallet."},
        {"rescan", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Rescan the chain from the phrase birthday (default: true)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "phrase_master_key_id", "Hash160 of the phrase-derived HD master public key."},
            {RPCResult::Type::NUM_TIME, "birthday", "Wallet birthday encoded in the phrase (unix epoch, day resolution)."},
            {RPCResult::Type::NUM, "keys_derived", /*optional=*/true, "Number of HD child keys derived from the phrase master after the rescan."},
            {RPCResult::Type::NUM, "rescan_rounds", /*optional=*/true, "Number of rescan passes the keypool look-ahead required."},
            {RPCResult::Type::ARR, "warnings", "Coverage and backup warnings.",
                {
                    {RPCResult::Type::STR, "", ""},
                }},
        }},
    RPCExamples{
        HelpExampleCli("restoreseedphrase", "\"word1 word2 ... word24\"") +
        HelpExampleCli("restoreseedphrase", "\"word1 word2 ... word24\" \"correct horse\"") +
        HelpExampleRpc("restoreseedphrase", "\"word1 word2 ... word24\", \"correct horse\"")},
};
const RPCHelpMan& restoreseedphrase_helpman() { return restoreseedphrase_help; }

UniValue restoreseedphrase(const UniValue& params)
{
    if (IsInitialBlockDownload()) {
        // The look-ahead rescan can only see history the node already has;
        // restoring against a partial chain would silently under-derive.
        throw JSONRPCError(RPC_CLIENT_IN_INITIAL_DOWNLOAD,
                           "Cannot restore a seed phrase while still in Initial Block Download");
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (!pwalletMain->IsHDEnabled()) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "Cannot use a seed phrase on a non-HD wallet. Run the upgradewallet RPC first to "
            "upgrade a non-HD wallet to HD");
    }

    EnsureWalletIsUnlocked();

    const SecureString phrase = SecureStringFromParam(params[0]);
    const SecureString phrase_password = SecureStringFromParam(params[1]);
    const bool rescan = params[2].isNull() ? true : params[2].get_bool();

    CKey master_key;
    CSeedPhraseData data;
    data.vchBlob.resize(GRC::Mnemonics::ENCIPHERED_LENGTH);

    if (!GRC::Mnemonics::ParseSeedPhrase(phrase, phrase_password, master_key, &data.nBirthday)
        || !GRC::Mnemonics::DecodeSeedPhrase(phrase, MakeWritableByteSpan(data.vchBlob)))
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid seed phrase or wrong phrase password");
    }

    data.masterKeyID = master_key.GetPubKey().GetID();

    // Re-running the wallet's own phrase is allowed: it re-attaches the
    // phrase master (e.g. after sethdseed moved the active master off it)
    // and resumes an interrupted rescan. A different phrase is refused --
    // the wallet keeps a single phrase record.
    if (pwalletMain->HasSeedPhrase()
        && pwalletMain->GetSeedPhraseData().masterKeyID != data.masterKeyID)
    {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "This wallet already has a different seed phrase (use dumpseedphrase to view it). "
            "Restore a different phrase into a fresh wallet.");
    }

    UniValue warnings(UniValue::VARR);

    const bool have_record = pwalletMain->HasSeedPhrase();
    CPubKey master_pub_key;

    if (!pwalletMain->GetPubKey(data.masterKeyID, master_pub_key)) {
        master_pub_key = pwalletMain->DeriveNewMasterHDKey(master_key);
    }

    if (!have_record && !pwalletMain->SetSeedPhraseData(data)) {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "Failed to write the seed phrase record; the previous HD master remains active");
    }

    bool keypool_ok = true;

    if (pwalletMain->GetHDChain().masterKeyID != data.masterKeyID) {
        pwalletMain->SetHDMasterKey(master_pub_key);

        if (!pwalletMain->NewKeyPool()) {
            keypool_ok = false;
            warnings.push_back("Keypool flush failed (wallet re-locked?); unlock the wallet and run "
                               "restoreseedphrase again to finish the restore.");
        }
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("phrase_master_key_id", data.masterKeyID.GetHex());
    result.pushKV("birthday", data.nBirthday);

    if (rescan && keypool_ok) {
        // Find the first block at or after the phrase birthday, with the
        // same two-hour slack the scanner applies.
        CBlockIndex* pindex = pindexBest;
        while (pindex && pindex->pprev && pindex->nTime > data.nBirthday - 7200) {
            pindex = pindex->pprev;
        }

        // Restore look-ahead: this wallet only derives child keys when the
        // keypool is filled, so a single rescan can only discover use of the
        // initial derivation window. Make sure that window is at least one
        // look-ahead wide (a small -keypool must not shrink discovery), then
        // rescan, and while history reaches into the final look-ahead
        // window, extend the pool and rescan again until a full window of
        // derived keys shows no use.
        // Floor at the default so a small -keypool cannot shrink discovery,
        // and cap so the unsigned keypool interfaces cannot narrow/wrap on
        // absurd -keypool values.
        const int64_t lookahead = std::min<int64_t>(
            std::max<int64_t>(gArgs.GetArg("-keypool", DEFAULT_KEYPOOL_SIZE), DEFAULT_KEYPOOL_SIZE),
            1000000);

        if (!pwalletMain->TopUpKeyPool(lookahead)) {
            warnings.push_back("Keypool top-up failed (wallet re-locked?); unlock the wallet and "
                               "run restoreseedphrase again to finish the restore.");
        }

        int rounds = 0;

        for (;;) {
            pwalletMain->ScanForWalletTransactions(pindex, true);
            ++rounds;

            const int64_t max_used = MaxUsedSeedPhraseChildIndex(data.masterKeyID);
            const int64_t derived = pwalletMain->GetHDChain().nExternalChainCounter;

            if (max_used < 0 || max_used + lookahead < derived) break;

            if (rounds >= 100) {
                warnings.push_back("Keypool look-ahead stopped after 100 rounds with recent key use "
                                   "still near the derivation frontier; run restoreseedphrase again "
                                   "with a larger -keypool if funds are missing.");
                break;
            }

            if (!pwalletMain->TopUpKeyPool(pwalletMain->GetKeyPoolSize() + lookahead)) {
                warnings.push_back("Keypool top-up failed (wallet re-locked?); unlock the wallet and "
                                   "run restoreseedphrase again to finish the rescan.");
                break;
            }
        }

        pwalletMain->ReacceptWalletTransactions();

        result.pushKV("keys_derived", (int64_t)pwalletMain->GetHDChain().nExternalChainCounter);
        result.pushKV("rescan_rounds", rounds);
    } else if (!rescan) {
        warnings.push_back("Rescan skipped: historical transactions and used keys beyond the initial "
                           "keypool window are not recovered until restoreseedphrase is run again "
                           "with rescan enabled.");
    }

    if (WalletHasUncoveredKeys()) {
        warnings.push_back("This wallet contains pre-existing keys that are NOT covered by the seed "
                           "phrase. Keep backing up wallet.dat; run getseedphraseinfo for details.");
    }

    result.pushKV("warnings", warnings);

    return result;
}

static const RPCHelpMan dumpseedphrase_help{
    "dumpseedphrase",
    "Re-display the wallet's 24-word seed phrase from the record stored in wallet.dat. The "
    "phrase encodes its own encryption: viewing it does not require the phrase password, but "
    "restoring from it does. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "seedphrase", "The 24-word seed phrase."},
            {RPCResult::Type::STR_HEX, "phrase_master_key_id", "Hash160 of the phrase-derived HD master public key."},
            {RPCResult::Type::NUM_TIME, "birthday", "Wallet birthday encoded in the phrase (unix epoch, day resolution)."},
            {RPCResult::Type::BOOL, "phrase_master_is_active", "Whether the phrase-derived master is the wallet's active HD master."},
        }},
    RPCExamples{
        HelpExampleCli("dumpseedphrase", "") +
        HelpExampleRpc("dumpseedphrase", "")},
};
const RPCHelpMan& dumpseedphrase_helpman() { return dumpseedphrase_help; }

UniValue dumpseedphrase(const UniValue& params)
{
    LOCK(pwalletMain->cs_wallet);

    if (!pwalletMain->HasSeedPhrase()) {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "This wallet does not have a seed phrase. Use makeseedphrase to create one.");
    }

    EnsureWalletIsUnlocked();

    CKeyingMaterial blob;
    if (!pwalletMain->GetSeedPhraseBlob(blob)) {
        throw JSONRPCError(RPC_WALLET_ERROR, "Failed to read the seed phrase record: it does not decrypt or is damaged");
    }

    const SecureString phrase = GRC::Mnemonics::EncodeSeedPhrase(MakeByteSpan(blob));
    const CSeedPhraseData& data = pwalletMain->GetSeedPhraseData();

    UniValue result(UniValue::VOBJ);
    result.pushKV("seedphrase", std::string(phrase.begin(), phrase.end()));
    result.pushKV("phrase_master_key_id", data.masterKeyID.GetHex());
    result.pushKV("birthday", data.nBirthday);
    result.pushKV("phrase_master_is_active", pwalletMain->GetHDChain().masterKeyID == data.masterKeyID);

    return result;
}

static const RPCHelpMan getseedphraseinfo_help{
    "getseedphraseinfo",
    "Report how much of the wallet the seed phrase covers. Every wallet key is classified as "
    "covered (the phrase-derived master or HD-derived from it), prior-hd (derived from a "
    "retired HD master) or legacy (non-HD); unspent balance is attributed the same way. Keys "
    "outside the covered class -- and everything in the prior-hd and legacy classes, including "
    "any beacon keys listed -- cannot be recovered from the phrase and still require wallet.dat "
    "backups. Reveals no secrets and does not require the wallet to be unlocked.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "has_seed_phrase", "Whether the wallet has a seed phrase record."},
            {RPCResult::Type::STR_HEX, "active_hd_master_key_id", "Hash160 of the wallet's active HD master public key."},
            {RPCResult::Type::STR, "note", /*optional=*/true, "Guidance when no seed phrase exists."},
            {RPCResult::Type::STR_HEX, "phrase_master_key_id", /*optional=*/true, "Hash160 of the phrase-derived HD master public key."},
            {RPCResult::Type::NUM_TIME, "birthday", /*optional=*/true, "Wallet birthday encoded in the phrase."},
            {RPCResult::Type::BOOL, "phrase_master_is_active", /*optional=*/true, "Whether new keys derive from the phrase master."},
            {RPCResult::Type::BOOL, "blob_encrypted", /*optional=*/true, "Whether the stored phrase record is encrypted under the wallet passphrase."},
            {RPCResult::Type::OBJ, "keys", /*optional=*/true, "Wallet key counts by coverage class.",
                {
                    {RPCResult::Type::NUM, "covered", "Keys recoverable from the phrase."},
                    {RPCResult::Type::NUM, "prior_hd", "Keys derived from a retired HD master."},
                    {RPCResult::Type::NUM, "legacy", "Non-HD keys."},
                }},
            {RPCResult::Type::OBJ, "unspent_balance", /*optional=*/true, "Unspent balance by coverage class.",
                {
                    {RPCResult::Type::STR_AMOUNT, "covered", "Balance on phrase-covered keys."},
                    {RPCResult::Type::STR_AMOUNT, "prior_hd", "Balance on prior-HD keys."},
                    {RPCResult::Type::STR_AMOUNT, "legacy", "Balance on legacy keys."},
                    {RPCResult::Type::STR_AMOUNT, "other", "Balance on script outputs not attributable to a single key (e.g. P2SH)."},
                }},
            {RPCResult::Type::BOOL, "default_key_covered", /*optional=*/true, "Whether the wallet's default key is phrase-covered."},
            {RPCResult::Type::ARR, "wallet_beacons", /*optional=*/true, "Beacons whose private key is in this wallet.",
                {
                    {RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::STR, "cpid", "The researcher CPID the beacon is advertised for."},
                            {RPCResult::Type::STR_HEX, "key_id", "Hash160 of the beacon public key."},
                            {RPCResult::Type::STR, "status", "active, pending, or expired."},
                            {RPCResult::Type::BOOL, "covered", "Whether the beacon key is phrase-covered."},
                        }},
                }},
            {RPCResult::Type::BOOL, "sidestaking_enabled", /*optional=*/true, "Whether local sidestaking is currently enabled (-enablesidestaking)."},
            {RPCResult::Type::ARR, "sidestakes", /*optional=*/true, "All configured sidestakes (regardless of -enablesidestaking) and whether their wallet-owned targets are phrase-covered.",
                {
                    {RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::STR, "address", "The sidestake target address."},
                            {RPCResult::Type::NUM, "allocation_pct", "Allocation percentage."},
                            {RPCResult::Type::STR, "type", "local or mandatory."},
                            {RPCResult::Type::STR, "status", "The sidestake entry status."},
                            {RPCResult::Type::BOOL, "is_mine", "Whether this wallet can spend the target (script targets included)."},
                            {RPCResult::Type::BOOL, "covered", /*optional=*/true, "Whether the wallet-owned target is verified phrase-covered; script targets cannot be verified and count as uncovered."},
                        }},
                }},
            {RPCResult::Type::ARR, "warnings", /*optional=*/true, "Coverage warnings.",
                {
                    {RPCResult::Type::STR, "", ""},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getseedphraseinfo", "") +
        HelpExampleRpc("getseedphraseinfo", "")},
};
const RPCHelpMan& getseedphraseinfo_helpman() { return getseedphraseinfo_help; }

UniValue getseedphraseinfo(const UniValue& params)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    UniValue result(UniValue::VOBJ);

    const bool has_phrase = pwalletMain->HasSeedPhrase();
    result.pushKV("has_seed_phrase", has_phrase);
    result.pushKV("active_hd_master_key_id", pwalletMain->GetHDChain().masterKeyID.GetHex());

    if (!has_phrase) {
        result.pushKV("note", "This wallet has no seed phrase. Use makeseedphrase to create one; "
                              "keys that already exist will not be covered by it.");
        return result;
    }

    const CSeedPhraseData& data = pwalletMain->GetSeedPhraseData();
    const CKeyID& phrase_master_id = data.masterKeyID;

    result.pushKV("phrase_master_key_id", phrase_master_id.GetHex());
    result.pushKV("birthday", data.nBirthday);
    result.pushKV("phrase_master_is_active", pwalletMain->GetHDChain().masterKeyID == phrase_master_id);
    result.pushKV("blob_encrypted", pwalletMain->SeedPhraseBlobCrypted());

    // Key counts by coverage class.
    std::set<CKeyID> key_ids;
    pwalletMain->GetKeys(key_ids);

    int64_t keys_covered = 0;
    int64_t keys_prior_hd = 0;
    int64_t keys_legacy = 0;

    for (const CKeyID& key_id : key_ids) {
        switch (pwalletMain->ClassifySeedPhraseKey(key_id)) {
        case SeedPhraseKeyClass::COVERED:  ++keys_covered;  break;
        case SeedPhraseKeyClass::PRIOR_HD: ++keys_prior_hd; break;
        case SeedPhraseKeyClass::LEGACY:   ++keys_legacy;   break;
        }
    }

    UniValue keys(UniValue::VOBJ);
    keys.pushKV("covered", keys_covered);
    keys.pushKV("prior_hd", keys_prior_hd);
    keys.pushKV("legacy", keys_legacy);
    result.pushKV("keys", keys);

    // Unspent balance by coverage class, including coins staged for staking.
    std::vector<COutput> outputs;
    pwalletMain->AvailableCoins(outputs, false, nullptr, true);

    int64_t bal_covered = 0;
    int64_t bal_prior_hd = 0;
    int64_t bal_legacy = 0;
    int64_t bal_other = 0;

    for (const COutput& out : outputs) {
        const CTxOut& txout = out.tx->vout[out.i];

        // AvailableCoins with staking coins included pushes every output of
        // an immature wallet coinstake, including sidestake/MRC payouts to
        // foreign addresses -- only count outputs this wallet can spend.
        if (!(pwalletMain->IsMine(txout) & ISMINE_SPENDABLE)) continue;

        CTxDestination dest;
        const CKeyID* key_id = nullptr;

        if (ExtractDestination(txout.scriptPubKey, dest)) {
            key_id = std::get_if<CKeyID>(&dest);
        }

        if (!key_id) {
            bal_other += txout.nValue;
            continue;
        }

        switch (pwalletMain->ClassifySeedPhraseKey(*key_id)) {
        case SeedPhraseKeyClass::COVERED:  bal_covered += txout.nValue;  break;
        case SeedPhraseKeyClass::PRIOR_HD: bal_prior_hd += txout.nValue; break;
        case SeedPhraseKeyClass::LEGACY:   bal_legacy += txout.nValue;   break;
        }
    }

    UniValue balance(UniValue::VOBJ);
    balance.pushKV("covered", ValueFromAmount(bal_covered));
    balance.pushKV("prior_hd", ValueFromAmount(bal_prior_hd));
    balance.pushKV("legacy", ValueFromAmount(bal_legacy));
    balance.pushKV("other", ValueFromAmount(bal_other));
    result.pushKV("unspent_balance", balance);

    if (pwalletMain->vchDefaultKey.IsValid()) {
        result.pushKV("default_key_covered",
                      pwalletMain->ClassifySeedPhraseKey(pwalletMain->vchDefaultKey.GetID())
                          == SeedPhraseKeyClass::COVERED);
    }

    // Beacons whose private key lives in this wallet.
    UniValue beacons(UniValue::VARR);
    bool uncovered_beacon = false;

    // The coverage classification happens at the call sites rather than in
    // the lambda: thread-safety analysis does not propagate the held-locks
    // set into lambda bodies.
    const auto push_beacon = [&](const GRC::Cpid& cpid, const CKeyID& key_id, const char* status,
                                 bool covered) {
        uncovered_beacon |= !covered;

        UniValue entry(UniValue::VOBJ);
        entry.pushKV("cpid", cpid.ToString());
        entry.pushKV("key_id", key_id.GetHex());
        entry.pushKV("status", status);
        entry.pushKV("covered", covered);
        beacons.push_back(entry);
    };

    const int64_t now = GetAdjustedTime();

    for (const auto& beacon_pair : GRC::GetBeaconRegistry().Beacons()) {
        const CKeyID key_id = beacon_pair.second->m_public_key.GetID();

        if (pwalletMain->HaveKey(key_id)) {
            push_beacon(beacon_pair.first, key_id,
                        beacon_pair.second->Expired(now) ? "expired" : "active",
                        pwalletMain->ClassifySeedPhraseKey(key_id) == SeedPhraseKeyClass::COVERED);
        }
    }

    for (const auto& beacon_pair : GRC::GetBeaconRegistry().PendingBeacons()) {
        if (pwalletMain->HaveKey(beacon_pair.first)) {
            push_beacon(beacon_pair.second->m_cpid, beacon_pair.first,
                        beacon_pair.second->Expired(now) ? "expired" : "pending",
                        pwalletMain->ClassifySeedPhraseKey(beacon_pair.first)
                            == SeedPhraseKeyClass::COVERED);
        }
    }

    result.pushKV("wallet_beacons", beacons);

    // Sidestakes whose target this wallet can spend. A sidestake pointing at
    // an uncovered key continuously refills it with stake rewards, silently
    // undoing a sweep. ALL configured entries are reported -- including
    // local ones while -enablesidestaking is off, because re-enabling the
    // flag resumes paying them.
    UniValue sidestakes(UniValue::VARR);
    bool uncovered_sidestake = false;

    for (const auto& sidestake : GRC::GetSideStakeRegistry().SideStakeEntries()) {
        const CTxDestination dest = sidestake->GetDestination();
        const bool is_mine = ::IsMine(*pwalletMain, dest) & ISMINE_SPENDABLE;
        const CKeyID* key_id = std::get_if<CKeyID>(&dest);

        // A wallet-owned target that is not a single key (e.g. multisig)
        // cannot be verified as phrase-covered and is conservatively
        // treated as uncovered.
        const bool covered =
            is_mine && key_id
            && pwalletMain->ClassifySeedPhraseKey(*key_id) == SeedPhraseKeyClass::COVERED;

        uncovered_sidestake |= is_mine && !covered;

        UniValue entry(UniValue::VOBJ);
        entry.pushKV("address", EncodeDestination(dest));
        entry.pushKV("allocation_pct", sidestake->GetAllocation().ToPercent());
        entry.pushKV("type", sidestake->IsMandatory() ? "mandatory" : "local");
        entry.pushKV("status", sidestake->StatusToString());
        entry.pushKV("is_mine", is_mine);
        if (is_mine) entry.pushKV("covered", covered);
        sidestakes.push_back(entry);
    }

    result.pushKV("sidestaking_enabled", gArgs.GetBoolArg("-enablesidestaking"));
    result.pushKV("sidestakes", sidestakes);

    UniValue warnings(UniValue::VARR);

    if (bal_prior_hd + bal_legacy + bal_other > 0) {
        warnings.push_back("Some unspent balance is NOT recoverable from the seed phrase; a "
                           "wallet.dat backup is still required for it. Run sweepuncoveredcoins "
                           "to move it to phrase-covered keys.");
    }

    if (uncovered_beacon) {
        warnings.push_back("A beacon private key in this wallet is NOT recoverable from the seed "
                           "phrase. Rotate the beacon to a covered key: run beaconauth to generate "
                           "one, obtain the ownership proof from your BOINC project, then run "
                           "advertisebeaconv3.");
    }

    if (uncovered_sidestake) {
        warnings.push_back("A sidestake targets a wallet destination that is NOT verified as "
                           "covered by the seed phrase; whenever sidestaking is enabled, stake "
                           "rewards accrue to it and undo a sweep. Update the sidestake address "
                           "to a covered one.");
    }

    if (pwalletMain->GetHDChain().masterKeyID != phrase_master_id) {
        warnings.push_back("The active HD master is not the phrase master: NEW keys are not covered "
                           "by the seed phrase.");
    }

    result.pushKV("warnings", warnings);

    return result;
}

static const RPCHelpMan sweepuncoveredcoins_help{
    "sweepuncoveredcoins",
    "Sweep confirmed unspent outputs held on keys NOT covered by the wallet's seed phrase -- "
    "legacy keys and keys derived from a prior HD master -- to a phrase-covered address, so "
    "the funds become recoverable from the phrase alone. Covered coins are never touched. "
    "One transaction is sent per call, selecting the smallest outputs first and capped at "
    "the consolidation input limit (larger outputs are pulled in automatically if the "
    "smallest alone cannot pay the fee); run the command repeatedly until the result reports "
    "complete. Immature and unconfirmed uncovered outputs are reported as pending and picked "
    "up by later runs. Script outputs (e.g. multisig) cannot be classified per key and are "
    "never swept. "
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"destination", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "A phrase-covered wallet address to sweep to. If omitted, a fresh address is drawn "
            "from the keypool and verified to be phrase-covered."},
        {"max_inputs", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Maximum inputs for this sweep transaction (default and clamped to the consolidation "
            "input limit)."},
        {"dry_run", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, report what would be swept without sending a transaction (default: false)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "complete", "True when no uncovered outputs remain beyond this sweep, including immature and unconfirmed ones."},
            {RPCResult::Type::NUM, "swept_utxos", "Number of uncovered outputs selected."},
            {RPCResult::Type::STR_AMOUNT, "swept_amount", "Total input value selected."},
            {RPCResult::Type::STR_AMOUNT, "fee", "Transaction fee taken from the swept amount: the actual fee paid on a real run, an estimate on dry_run, 0 when nothing was selected."},
            {RPCResult::Type::STR, "destination", "The phrase-covered address swept to."},
            {RPCResult::Type::STR_HEX, "txid", /*optional=*/true, "Transaction id (absent on dry_run or when nothing was swept)."},
            {RPCResult::Type::NUM, "remaining_utxos", "Uncovered sweepable outputs left for later runs."},
            {RPCResult::Type::STR_AMOUNT, "remaining_amount", "Uncovered sweepable value left for later runs."},
            {RPCResult::Type::NUM, "pending_utxos", "Uncovered outputs not yet sweepable (immature coinstakes, unconfirmed)."},
            {RPCResult::Type::STR_AMOUNT, "pending_amount", "Uncovered value not yet sweepable."},
            {RPCResult::Type::BOOL, "dry_run", "Whether this was a dry run."},
        }},
    RPCExamples{
        HelpExampleCli("sweepuncoveredcoins", "") +
        HelpExampleCli("sweepuncoveredcoins", "\"address\" 600 true") +
        HelpExampleRpc("sweepuncoveredcoins", "\"address\"")},
};
const RPCHelpMan& sweepuncoveredcoins_helpman() { return sweepuncoveredcoins_help; }

UniValue sweepuncoveredcoins(const UniValue& params)
{
    // Announced after this scope unlocks: the relay path reached from
    // CommitTransaction takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391). Declared before the guard so it
    // outlives it.
    DeferredRelay relay;

    LOCK2(cs_main, pwalletMain->cs_wallet);

    if (!pwalletMain->HasSeedPhrase()) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "This wallet does not have a seed phrase, so nothing defines coverage. Use "
            "makeseedphrase or restoreseedphrase first.");
    }

    unsigned int max_inputs = GetMaxInputsForConsolidationTxn();
    if (!params[1].isNull()) {
        max_inputs = std::min<unsigned int>(std::max(params[1].get_int(), 1),
                                            GetMaxInputsForConsolidationTxn());
    }

    const bool dry_run = params[2].isNull() ? false : params[2].get_bool();

    if (!dry_run) EnsureWalletIsUnlocked();

    // Collect confirmed, spendable, per-key-classifiable outputs that the
    // phrase does not cover, sorted ascending by value.
    std::vector<COutput> outputs;
    pwalletMain->AvailableCoins(outputs, true, nullptr, false);

    // Yields the key id of a spendable single-key output, or nullopt for
    // anything that cannot be classified per key (scripts, watch-only).
    const auto spendable_key_of = [](const COutput& out) -> std::optional<CKeyID> {
        const CTxOut& txout = out.tx->vout[out.i];

        if (!(pwalletMain->IsMine(txout) & ISMINE_SPENDABLE)) return std::nullopt;

        CTxDestination dest;
        if (!ExtractDestination(txout.scriptPubKey, dest)) return std::nullopt;

        const CKeyID* key_id = std::get_if<CKeyID>(&dest);
        if (!key_id) return std::nullopt;

        return *key_id;
    };

    std::vector<std::pair<int64_t, COutput>> candidates;

    for (const COutput& out : outputs) {
        const std::optional<CKeyID> key_id = spendable_key_of(out);

        if (key_id && pwalletMain->ClassifySeedPhraseKey(*key_id) != SeedPhraseKeyClass::COVERED) {
            candidates.push_back(std::make_pair(out.tx->vout[out.i].nValue, out));
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    // Uncovered outputs that exist but are not yet sweepable (immature
    // coinstakes, unconfirmed): they surface on later runs and must keep
    // "complete" false. AvailableCoins with staking coins included sees
    // immature coinstake outputs; the confirmed set above is subtracted.
    std::set<std::pair<const CWalletTx*, unsigned int>> confirmed_set;
    for (const auto& candidate : candidates) {
        confirmed_set.insert(std::make_pair(candidate.second.tx, candidate.second.i));
    }

    uint64_t pending_utxos = 0;
    CAmount pending_amount = 0;

    {
        // Two passes because neither AvailableCoins mode sees everything:
        // with staking coins included it captures immature coinstakes but
        // skips depth-0 transactions entirely, and without them it captures
        // unconfirmed outputs but not immature coinstakes.
        std::vector<COutput> wide_outputs;
        pwalletMain->AvailableCoins(wide_outputs, false, nullptr, true);

        {
            std::vector<COutput> unconfirmed_outputs;
            pwalletMain->AvailableCoins(unconfirmed_outputs, false, nullptr, false);
            wide_outputs.insert(wide_outputs.end(), unconfirmed_outputs.begin(),
                                unconfirmed_outputs.end());
        }

        std::set<std::pair<const CWalletTx*, unsigned int>> seen;

        for (const COutput& out : wide_outputs) {
            const auto outpoint = std::make_pair(out.tx, out.i);

            if (confirmed_set.count(outpoint) || !seen.insert(outpoint).second) continue;

            const std::optional<CKeyID> key_id = spendable_key_of(out);

            if (key_id
                && pwalletMain->ClassifySeedPhraseKey(*key_id) != SeedPhraseKeyClass::COVERED)
            {
                ++pending_utxos;
                pending_amount += out.tx->vout[out.i].nValue;
            }
        }
    }

    // Select the smallest candidates first (mirrors consolidateunspent), but
    // guarantee the batch can pay its own fee: while it cannot, swap the
    // largest unselected candidate in for the smallest selected one. Without
    // this, a wallet whose smallest max_inputs outputs are all dust would
    // wedge the sweep forever while larger outputs sit beyond the cap. The
    // window math lives in SweepSwapCount (unit-tested).
    const size_t total = candidates.size();
    const size_t select_count = std::min<size_t>(total, max_inputs);

    // A conservative fee ceiling for a batch of select_count inputs, used
    // only to drive the swap loop; the precise fee is computed below from
    // the final input set.
    const int64_t fee_ceiling_bytes = (int64_t)select_count * 180 + 2 * 34 + 10;
    CTransaction txDummy;
    const int64_t fee_ceiling =
        std::max(GetMinFee(txDummy, 1000, GMF_SEND, fee_ceiling_bytes),
                 nTransactionFee * (1 + fee_ceiling_bytes / 1000));

    std::vector<int64_t> candidate_values;
    candidate_values.reserve(total);
    for (const auto& candidate : candidates) candidate_values.push_back(candidate.first);

    const size_t swaps = SweepSwapCount(candidate_values, select_count, fee_ceiling);

    std::set<std::pair<const CWalletTx*, unsigned int>> setCoins;
    CAmount nAmount = 0;
    unsigned int nBytesInputs = 0;

    const auto add_input = [&](const COutput& out) {
        setCoins.insert(std::make_pair(out.tx, out.i));
        nAmount += out.tx->vout[out.i].nValue;

        // Byte accounting for the fee estimate, as in consolidateunspent.
        CTxDestination address;
        CPubKey pubkey;
        const CKeyID* key_id = nullptr;

        if (ExtractDestination(out.tx->vout[out.i].scriptPubKey, address)) {
            key_id = std::get_if<CKeyID>(&address);
        }

        if (key_id && pwalletMain->GetPubKey(*key_id, pubkey)) {
            nBytesInputs += (pubkey.IsCompressed() ? 148 : 180);
        } else {
            // Unreachable for the CKeyID-classified candidates this sweep
            // selects, but if it ever fires, assume the worst-case size so
            // the fee estimate stays conservative.
            nBytesInputs += 180;
        }
    };

    for (size_t i = swaps; i < select_count; ++i) add_input(candidates[i].second);
    for (size_t i = total - swaps; i < total; ++i) add_input(candidates[i].second);

    const unsigned int input_count = setCoins.size();

    // Everything not selected remains for later runs.
    uint64_t remaining_utxos = 0;
    CAmount remaining_amount = 0;

    for (size_t i = 0; i < swaps; ++i) {
        ++remaining_utxos;
        remaining_amount += candidates[i].first;
    }
    for (size_t i = select_count; i < total - swaps; ++i) {
        ++remaining_utxos;
        remaining_amount += candidates[i].first;
    }

    // Fee to avoid change, as in consolidateunspent (which reserves two
    // output slots as headroom even though only one output is produced).
    const int64_t nBytes = nBytesInputs + 2 * 34 + 10;
    const int64_t nMinFee = GetMinFee(txDummy, 1000, GMF_SEND, nBytes);
    const int64_t nFee = nTransactionFee * (1 + nBytes / 1000);
    const int64_t nFeeRequired = std::max(nMinFee, nFee);

    // Even with the largest candidates swapped in, the batch cannot pay its
    // own fee: the wallet's whole uncovered balance is effectively dust.
    // This holds for a dry run too -- the preview must surface the same
    // failure the real run would hit.
    if (input_count > 0 && nAmount <= nFeeRequired) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            strprintf("The sweepable uncovered outputs total %s, not enough to pay the %s "
                      "transaction fee even with the largest outputs selected. Nothing can "
                      "be swept.",
                      FormatMoney(nAmount), FormatMoney(nFeeRequired)));
    }

    // Resolve and validate the destination for real runs AND dry runs (a
    // preview that skips validation is a trap): a supplied phrase-covered
    // wallet address, or a key reserved from the pool -- kept only when the
    // sweep actually commits, returned otherwise.
    CTxDestination sweep_dest;
    CReserveKey dest_reserve(pwalletMain);
    bool dest_from_pool = false;

    if (!params[0].isNull()) {
        sweep_dest = DecodeDestination(params[0].get_str());

        if (!IsValidDestination(sweep_dest)) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
                               "Invalid Gridcoin address: " + params[0].get_str());
        }

        const CKeyID* dest_key_id = std::get_if<CKeyID>(&sweep_dest);

        if (!dest_key_id || !pwalletMain->HaveKey(*dest_key_id)
            || pwalletMain->ClassifySeedPhraseKey(*dest_key_id) != SeedPhraseKeyClass::COVERED)
        {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
                "The destination must be an address in this wallet whose key is covered by the "
                "seed phrase (see getseedphraseinfo).");
        }
    } else {
        CPubKey dest_pubkey;

        if (!dest_reserve.GetReservedKey(dest_pubkey)) {
            throw JSONRPCError(RPC_WALLET_KEYPOOL_RAN_OUT,
                               "Keypool ran out, please call keypoolrefill first");
        }

        if (pwalletMain->ClassifySeedPhraseKey(dest_pubkey.GetID())
            != SeedPhraseKeyClass::COVERED)
        {
            // Return the key to the pool: this RPC must not manufacture
            // uncovered keys while telling the user coverage is broken.
            dest_reserve.ReturnKey();
            throw JSONRPCError(RPC_WALLET_ERROR,
                "The keypool produced a key that is not covered by the seed phrase (the active "
                "HD master is not the phrase master). Run restoreseedphrase to re-attach the "
                "phrase master, then run keypoolrefill.");
        }

        sweep_dest = dest_pubkey.GetID();
        dest_from_pool = true;
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("complete", remaining_utxos == 0 && pending_utxos == 0);
    result.pushKV("swept_utxos", (uint64_t)input_count);
    result.pushKV("swept_amount", ValueFromAmount(nAmount));

    if (dry_run || input_count == 0) {
        if (dest_from_pool) dest_reserve.ReturnKey();

        result.pushKV("fee", ValueFromAmount(input_count ? nFeeRequired : 0));
        result.pushKV("destination", EncodeDestination(sweep_dest));
        result.pushKV("remaining_utxos", remaining_utxos);
        result.pushKV("remaining_amount", ValueFromAmount(remaining_amount));
        result.pushKV("pending_utxos", pending_utxos);
        result.pushKV("pending_amount", ValueFromAmount(pending_amount));
        result.pushKV("dry_run", dry_run);

        return result;
    }

    CScript scriptDestPubKey;
    scriptDestPubKey.SetDestination(sweep_dest);

    std::vector<std::pair<CScript, int64_t>> vecSend;
    vecSend.push_back(std::make_pair(scriptDestPubKey, nAmount - nFeeRequired));

    // Any difference between the estimated and the converged fee comes back
    // to the sweep destination as a second (change) output.
    CCoinControl coinControl;
    coinControl.destChange = sweep_dest;

    CWalletTx wtxNew;
    CReserveKey reservekey(pwalletMain);
    int64_t nFeeActual = nFeeRequired;

    if (!pwalletMain->CreateTransaction(vecSend, setCoins, wtxNew, reservekey, nFeeActual, &coinControl)) {
        if (dest_from_pool) dest_reserve.ReturnKey();
        throw JSONRPCError(RPC_WALLET_ERROR, "Sweep transaction creation failed");
    }

    if (!pwalletMain->CommitTransaction(wtxNew, reservekey, &relay)) {
        if (dest_from_pool) dest_reserve.ReturnKey();
        throw JSONRPCError(RPC_WALLET_ERROR,
            "The sweep transaction was rejected. This might happen if some of the coins in your "
            "wallet were already spent.");
    }

    if (dest_from_pool) {
        dest_reserve.KeepKey();
        pwalletMain->SetAddressBookName(sweep_dest, "seed phrase sweep");
    }

    result.pushKV("fee", ValueFromAmount(nFeeActual));
    result.pushKV("destination", EncodeDestination(sweep_dest));
    result.pushKV("txid", wtxNew.GetHash().GetHex());
    result.pushKV("remaining_utxos", remaining_utxos);
    result.pushKV("remaining_amount", ValueFromAmount(remaining_amount));
    result.pushKV("pending_utxos", pending_utxos);
    result.pushKV("pending_amount", ValueFromAmount(pending_amount));
    result.pushKV("dry_run", dry_run);

    return result;
}

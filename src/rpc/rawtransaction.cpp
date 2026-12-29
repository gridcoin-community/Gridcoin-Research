// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chainparams.h"
#include "init.h"
#include "miner.h"
#include "net_processing.h"
#include "gridcoin/beacon.h"
#include "gridcoin/claim.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/mrc.h"
#include "gridcoin/project.h"
#include "gridcoin/pool.h"
#include "gridcoin/sidestake.h"
#include "gridcoin/staking/difficulty.h"
#include "gridcoin/superblock.h"
#include "gridcoin/support/block_finder.h"
#include "gridcoin/tx_message.h"
#include "gridcoin/voting/payloads.h"
#include "htlc.h"
#include "txmempool.h"
#include <key_io.h>
#include "merkleblock.h"
#include "node/blockstorage.h"
#include "policy/policy.h"
#include "policy/fees.h"
#include "primitives/transaction.h"
#include "protocol.h"
#include "rpc/util.h"
#include "server.h"
#include "streams.h"
#include "txdb.h"
#include <util/strencodings.h>
#include <util/string.h>
#include "validation.h"
#include "wallet/coincontrol.h"
#include "wallet/wallet.h"
#include <script.h>

#include <queue>
#include <stdexcept>

using namespace GRC;
using namespace std;

UniValue MRCToJson(const GRC::MRC& mrc);

std::vector<std::pair<std::string, std::string>> GetTxStakeBoincHashInfo(const CMerkleTx& mtx)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (!(mtx.IsCoinStake() || mtx.IsCoinBase())) {
        throw runtime_error("GetTxStakeBoincHashInfo: transaction is not a coinstake or coinbase");
    }

    std::vector<std::pair<std::string, std::string>> res;

    // Fetch BlockIndex for tx block
    CBlockIndex* pindex = nullptr;
    CBlock block;
    {
        BlockMap::iterator mi = mapBlockIndex.find(mtx.hashBlock);
        if (mi == mapBlockIndex.end())
        {
            res.push_back(std::make_pair(_("ERROR"), _("Block not in index")));
            return res;
        }

        pindex = mi->second;

        if (!ReadBlockFromDisk(block, pindex, Params().GetConsensus()))
        {
            res.push_back(std::make_pair(_("ERROR"), _("Block read failed")));
            return res;
        }
    }

    const GRC::Claim& claim = block.GetClaim();
    const GRC::MintSummary mint = block.GetMint();

    res.push_back(std::make_pair(_("Height"), ToString(pindex->nHeight)));
    res.push_back(std::make_pair(_("Block Version"), ToString(block.nVersion)));
    res.push_back(std::make_pair(_("Difficulty"), RoundToString(GRC::GetBlockDifficulty(block.nBits),8)));
    res.push_back(std::make_pair(_("CPID"), claim.m_mining_id.ToString()));
    res.push_back(std::make_pair(_("Interest"), FormatMoney(claim.m_block_subsidy)));

    if (pindex->Magnitude() > 0)
    {
        res.push_back(std::make_pair(_("Boinc Reward"), FormatMoney(claim.m_research_subsidy)));
        res.push_back(std::make_pair(_("Magnitude"), RoundToString(pindex->Magnitude(), 8)));
    }

    res.push_back(std::make_pair(_("Fees Collected"), FormatMoney(mint.m_fees)));
    res.push_back(std::make_pair(_("Is Superblock"), (claim.ContainsSuperblock() ? "Yes" : "No")));

    if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE))
    {
        if (claim.ContainsSuperblock())
            res.push_back(std::make_pair(_("Superblock Binary Size"), ToString(GetSerializeSize(claim.m_superblock, 1, 1))));

        res.push_back(std::make_pair(_("Quorum Hash"), claim.m_quorum_hash.ToString()));
        res.push_back(std::make_pair(_("Client Version"), claim.m_client_version));
        res.push_back(std::make_pair(_("Organization"), claim.m_organization));
    }

    return res;
}

void ScriptPubKeyToJSON(const CScript& scriptPubKey, UniValue& out, bool fIncludeHex)
{
    txnouttype type;
    vector<CTxDestination> addresses;
    int nRequired;

    out.pushKV("asm", scriptPubKey.ToString());

    if (fIncludeHex)
        out.pushKV("hex", HexStr(scriptPubKey));

    if (!ExtractDestinations(scriptPubKey, type, addresses, nRequired))
    {
        out.pushKV("type", GetTxnOutputType(type));
        return;
    }

    out.pushKV("reqSigs", nRequired);
    out.pushKV("type", GetTxnOutputType(type));

    UniValue a(UniValue::VARR);
    for (auto const& addr : addresses)
        a.push_back(EncodeDestination(addr));
    out.pushKV("addresses", a);
}

namespace {
UniValue LegacyContractPayloadToJson(const GRC::ContractPayload& payload)
{
    UniValue out(UniValue::VOBJ);

    out.pushKV("key", payload->LegacyKeyString());
    out.pushKV("value", payload->LegacyValueString());

    return out;
}

UniValue BeaconToJson(const GRC::ContractPayload& payload)
{
    const auto& beacon = payload.As<GRC::BeaconPayload>();

    UniValue out(UniValue::VOBJ);

    out.pushKV("version", (int)beacon.m_version);
    out.pushKV("cpid", beacon.m_cpid.ToString());
    out.pushKV("public_key", HexStr(beacon.m_beacon.m_public_key));

    return out;
}

UniValue RawClaimToJson(const GRC::ContractPayload& payload)
{
    const auto& claim = payload.As<GRC::Claim>();

    UniValue json(UniValue::VOBJ);

    json.pushKV("version", (int)claim.m_version);
    json.pushKV("mining_id", claim.m_mining_id.ToString());
    json.pushKV("client_version", claim.m_client_version);
    json.pushKV("organization", claim.m_organization);
    json.pushKV("block_subsidy", ValueFromAmount(claim.m_block_subsidy));
    json.pushKV("research_subsidy", ValueFromAmount(claim.m_research_subsidy));
    json.pushKV("magnitude", claim.m_magnitude);
    json.pushKV("magnitude_unit", claim.m_magnitude_unit);
    json.pushKV("signature", EncodeBase64(claim.m_signature.data(), claim.m_signature.size()));
    json.pushKV("quorum_hash", claim.m_quorum_hash.ToString());
    json.pushKV("quorum_address", claim.m_quorum_address);

    return json;
}

UniValue MessagePayloadToJson(const GRC::ContractPayload& payload)
{
    const auto& tx_message = payload.As<GRC::TxMessage>();

    return tx_message.m_message;
}

UniValue PollPayloadToJson(const GRC::ContractPayload& payload)
{
    const auto& poll = payload.As<GRC::PollPayload>();

    // Note: we don't include the claim data here to avoid dumping potentially
    // large output for clients that don't need it. Use the getvotingclaim RPC
    // to fetch the claim.
    //
    UniValue out(UniValue::VOBJ);

    out.pushKV("version", (int)poll.m_version);

    // A REMOVE by txid (version 4, from v15) carries only the poll's id.
    if (poll.m_version == GRC::PollPayload::REMOVE_BY_TXID_VERSION) {
        out.pushKV("poll_txid", poll.m_poll_txid.ToString());
        return out;
    }

    out.pushKV("title", poll.m_poll.m_title);
    out.pushKV("question", poll.m_poll.m_question);
    out.pushKV("url", poll.m_poll.m_url);
    out.pushKV("type", (int)poll.m_poll.m_type.Raw());
    out.pushKV("weight_type", (int)poll.m_poll.m_weight_type.Raw());
    out.pushKV("response_type", (int)poll.m_poll.m_response_type.Raw());
    out.pushKV("duration_days", (int)poll.m_poll.m_duration_days);

    UniValue choices(UniValue::VARR);

    for (size_t i = 0; i < poll.m_poll.Choices().size(); ++i) {
        UniValue choice(UniValue::VOBJ);
        choice.pushKV("id", (int)i);
        choice.pushKV("label", poll.m_poll.Choices().At(i)->m_label);

        choices.push_back(choice);
    }

    out.pushKV("choices", choices);

    return out;
}

UniValue ProjectToJson(const GRC::ContractPayload& payload)
{
    const auto& project = payload.As<GRC::Project>();

    UniValue out(UniValue::VOBJ);

    out.pushKV("version", (int)project.m_version);
    out.pushKV("name", project.m_name);
    out.pushKV("url", project.m_url);

    return out;
}

UniValue VotePayloadToJson(const GRC::ContractPayload& payload)
{
    const auto& vote = payload.As<GRC::Vote>();

    UniValue responses(UniValue::VARR);

    for (const auto& offset : vote.m_responses) {
        responses.push_back((int)offset);
    }

    // Note: we don't include the claim data here to avoid dumping potentially
    // large output for clients that don't need it. Use the getvotingclaim RPC
    // to fetch the claim.
    //
    UniValue out(UniValue::VOBJ);

    out.pushKV("version", (int)vote.m_version);
    out.pushKV("poll_txid", vote.m_poll_txid.ToString());
    out.pushKV("responses", responses);

    return out;
}

UniValue SideStakePayloadToJson (const GRC::ContractPayload& payload)
{
    const auto& sidestake = payload.As<GRC::SideStakePayload>();

    UniValue out(UniValue::VOBJ);

    out.pushKV("address", EncodeDestination(sidestake.m_entry.m_destination));
    out.pushKV("allocation", sidestake.m_entry.m_allocation.ToPercent());
    out.pushKV("description", sidestake.m_entry.m_description);
    out.pushKV("status", sidestake.m_entry.StatusToString());

    return out;
}

UniValue PoolRegisterPayloadToJson(const GRC::ContractPayload& payload)
{
    const auto& pool = payload.As<GRC::PoolRegisterPayload>();

    UniValue out(UniValue::VOBJ);

    out.pushKV("cpid", pool.m_cpid.ToString());
    out.pushKV("name", pool.m_name);
    out.pushKV("url", pool.m_url);
    out.pushKV("operator_pubkey", pool.m_operator_key.IsValid()
                                      ? HexStr(pool.m_operator_key)
                                      : std::string{});
    out.pushKV("signature", HexStr(pool.m_signature));

    return out;
}

UniValue PoolApprovePayloadToJson(const GRC::ContractPayload& payload)
{
    const auto& approve = payload.As<GRC::PoolApprovePayload>();

    UniValue out(UniValue::VOBJ);

    out.pushKV("cpid", approve.m_cpid.ToString());

    // The authorized-operator-key field is only meaningful for OPEN
    // payloads; ADD/REMOVE serialize 20 bytes without it. Emit only
    // when valid so JSON output isn't cluttered with empty hex strings
    // for the common ADD/REMOVE paths.
    if (approve.m_authorized_operator_key.IsValid()) {
        out.pushKV("authorized_operator_pubkey", HexStr(approve.m_authorized_operator_key));
    }

    return out;
}

UniValue LegacyVotePayloadToJson(const GRC::ContractPayload& payload)
{
    const auto& vote = payload.As<GRC::LegacyVote>();

    UniValue out(UniValue::VOBJ);

    out.pushKV("key", vote.m_key);
    out.pushKV("mining_id", vote.m_mining_id.ToString());
    out.pushKV("amount", vote.m_amount);
    out.pushKV("magnitude", vote.m_magnitude);
    out.pushKV("responses", vote.m_responses);

    return out;
}
} // Anonymous namespace

UniValue ContractToJson(const GRC::Contract& contract)
{
    UniValue out(UniValue::VOBJ);

    out.pushKV("version", (int)contract.m_version);
    out.pushKV("type", contract.m_type.ToString());
    out.pushKV("action", contract.m_action.ToString());

    switch (contract.m_type.Value()) {
        case GRC::ContractType::BEACON:
            out.pushKV("body", BeaconToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::CLAIM:
            out.pushKV("body", RawClaimToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::MESSAGE:
            out.pushKV("body", MessagePayloadToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::POLL:
            out.pushKV("body", PollPayloadToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::PROJECT:
            out.pushKV("body", ProjectToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::VOTE:
            if (contract.m_version >= 2) {
                out.pushKV("body", VotePayloadToJson(contract.SharePayload()));
            } else {
                out.pushKV("body", LegacyVotePayloadToJson(contract.SharePayload()));
            }
            break;
        case GRC::ContractType::MRC:
            out.pushKV("body", MRCToJson(contract.CopyPayloadAs<GRC::MRC>()));
            break;
        case GRC::ContractType::SIDESTAKE:
            out.pushKV("body", SideStakePayloadToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::POOL_REGISTER:
            out.pushKV("body", PoolRegisterPayloadToJson(contract.SharePayload()));
            break;
        case GRC::ContractType::POOL_APPROVE:
            out.pushKV("body", PoolApprovePayloadToJson(contract.SharePayload()));
            break;
        default:
            out.pushKV("body", LegacyContractPayloadToJson(contract.SharePayload()));
            break;
    }

    return out;
}

void TxToJSON(const CTransaction& tx, const uint256 hashBlock, UniValue& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    entry.pushKV("txid", tx.GetHash().GetHex());
    entry.pushKV("version", tx.nVersion);
    entry.pushKV("size", (int)::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION));
    entry.pushKV("time", (int)tx.nTime);
    entry.pushKV("locktime", (int)tx.nLockTime);
    entry.pushKV("hashboinc", tx.hashBoinc);

    UniValue contracts(UniValue::VARR);

    for (const auto& contract : tx.GetContracts()) {
        contracts.push_back(ContractToJson(contract));
    }

    entry.pushKV("contracts", contracts);

    UniValue vin(UniValue::VARR);
    for (auto const& txin : tx.vin)
    {
        UniValue in(UniValue::VOBJ);

        if (tx.IsCoinBase())
            in.pushKV("coinbase", HexStr(txin.scriptSig));

        else
        {
            in.pushKV("txid", txin.prevout.hash.GetHex());

            in.pushKV("vout", (int)txin.prevout.n);
            UniValue o(UniValue::VOBJ);
            o.pushKV("asm", txin.scriptSig.ToString());
            o.pushKV("hex", HexStr(txin.scriptSig));
            in.pushKV("scriptSig", o);
        }
        in.pushKV("sequence", (int)txin.nSequence);
        vin.push_back(in);
    }
    entry.pushKV("vin", vin);
    UniValue vout(UniValue::VARR);
    for (unsigned int i = 0; i < tx.vout.size(); i++)
    {
        const CTxOut& txout = tx.vout[i];
        UniValue out(UniValue::VOBJ);
        out.pushKV("value", ValueFromAmount(txout.nValue));
        out.pushKV("n", (int)i);
        UniValue o(UniValue::VOBJ);
        ScriptPubKeyToJSON(txout.scriptPubKey, o, true);
        out.pushKV("scriptPubKey", o);
        vout.push_back(out);
    }
    entry.pushKV("vout", vout);

    if (!hashBlock.IsNull())
    {
        entry.pushKV("blockhash", hashBlock.GetHex());
        BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
        if (mi != mapBlockIndex.end() && mi->second) {
            CBlockIndex* pindex = mi->second;
            if (pindex->IsInMainChain())
            {
                entry.pushKV("confirmations", 1 + nBestHeight - pindex->nHeight);
                entry.pushKV("time", (int)pindex->nTime);
                entry.pushKV("blocktime", (int)pindex->nTime);
            }
            else
                entry.pushKV("confirmations", 0);
        }
    }
}

static const RPCHelpMan getrawtransaction_help{
    "getrawtransaction",
    "Return raw transaction data.\n"
    "\n"
    "If verbose is false, returns a serialized, hex-encoded string for <txid>.\n"
    "If verbose is true, returns an object with information about <txid>.",
    {
        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Transaction id."},
        {"verbose", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, return an object instead of a hex string. Numeric values are also accepted "
            "(any non-zero number is treated as true). Default: false."},
    },
    RPCResults{
        RPCResult{RPCResult::Type::STR_HEX, "",
            "Hex-encoded serialized transaction (verbose=false)."},
        RPCResult{RPCResult::Type::OBJ, "", "Decoded transaction (verbose=true).",
            {
                {RPCResult::Type::STR_HEX, "hex", "Serialized hex of the transaction."},
                {RPCResult::Type::ELISION, "", "Remaining fields match TxToJSON's shape."},
            }},
    },
    RPCExamples{
        HelpExampleCli("getrawtransaction", "\"<txid>\"") +
        HelpExampleCli("getrawtransaction", "\"<txid>\" true") +
        HelpExampleRpc("getrawtransaction", "\"<txid>\", true")},
};
const RPCHelpMan& getrawtransaction_helpman() { return getrawtransaction_help; }

UniValue getrawtransaction(const UniValue& params)
{
    uint256 hash;
    hash.SetHex(params[0].get_str());

    // Accept either a bool (true) or a num (>=1) to indicate verbose output. Adapted from Bitcoin 20180820.
    bool fVerbose = false;
    if (!params[1].isNull())
    {
        fVerbose = params[1].isNum() ? (params[1].get_int() != 0) : params[1].get_bool();
    }

    LOCK(cs_main);

    CTransaction tx;
    uint256 hashBlock;
    if (!GetTransaction(hash, tx, hashBlock))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "No information available about transaction");

    CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
    ssTx << tx;
    string strHex = HexStr(ssTx);

    if (!fVerbose)
        return strHex;

    UniValue result(UniValue::VOBJ);
    result.pushKV("hex", strHex);
    TxToJSON(tx, hashBlock, result);
    return result;
}

static const RPCHelpMan gettxoutproof_help{
    "gettxoutproof",
    "Returns a hex-encoded proof that one or more transactions were included in a block.\n"
    "\n"
    "NOTE: Gridcoin always maintains a full transaction index, so this works for\n"
    "any confirmed transaction. A blockhash may be supplied to look in a specific\n"
    "block instead of resolving the containing block automatically.",
    {
        {"txids", RPCArg::Type::ARR, RPCArg::Optional::NO, "The txids to filter.",
            {
                {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "A transaction hash."},
            }},
        {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED,
            "If specified, looks for txid in the block with this hash."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "",
        "A serialized, hex-encoded proof."},
    RPCExamples{
        HelpExampleCli("gettxoutproof", "'[\"<txid>\"]'") +
        HelpExampleCli("gettxoutproof", "'[\"<txid>\"]' \"<blockhash>\"") +
        HelpExampleRpc("gettxoutproof", "[\"<txid>\"], \"<blockhash>\"")},
};
const RPCHelpMan& gettxoutproof_helpman() { return gettxoutproof_help; }

UniValue gettxoutproof(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VARR, UniValue::VSTR }, true);

    // allow_null above is for the optional blockhash; txids is required, so
    // reject an explicit null with a proper RPC_INVALID_PARAMETER rather than
    // letting get_array() throw a generic RPC_MISC_ERROR.
    if (params[0].isNull())
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Parameter 'txids' is required");

    UniValue txids = params[0].get_array();
    if (txids.empty())
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Parameter 'txids' cannot be empty");

    std::set<uint256> setTxids;
    for (unsigned int idx = 0; idx < txids.size(); idx++) {
        const UniValue& utxid = txids[idx];
        uint256 hash = ParseHashV(utxid, "txid");
        if (setTxids.count(hash))
            throw JSONRPCError(RPC_INVALID_PARAMETER, string("Invalid parameter, duplicated txid: ") + utxid.get_str());
        setTxids.insert(hash);
    }

    LOCK(cs_main);

    CBlockIndex* pblockindex = nullptr;

    if (!params[1].isNull()) {
        uint256 hashBlock = ParseHashV(params[1], "blockhash");
        BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
        if (mi == mapBlockIndex.end() || !mi->second)
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        pblockindex = mi->second;
    } else {
        // Resolve the containing block from the FIRST provided txid, so the
        // chosen block is deterministic and depends on caller input order rather
        // than the sorted-set ordering of the txids.
        uint256 firstTxid = ParseHashV(txids[0], "txid");
        CTransaction tx;
        uint256 hashBlock;
        if (GetTransaction(firstTxid, tx, hashBlock) && !hashBlock.IsNull()) {
            BlockMap::iterator mi = mapBlockIndex.find(hashBlock);
            if (mi != mapBlockIndex.end() && mi->second)
                pblockindex = mi->second;
        }
    }

    if (!pblockindex)
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
            "Transaction not yet in block, or in a block that is not in the main chain");

    // Reject non-main-chain blocks from BOTH the explicit-blockhash and the
    // auto-resolution (GetTransaction) paths: a proof for a side-chain block
    // would always be rejected by verifytxoutproof, so don't emit one.
    if (!pblockindex->IsInMainChain())
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block is not in the main chain");

    CBlock block;
    if (!ReadBlockFromDisk(block, pblockindex, Params().GetConsensus()))
        throw JSONRPCError(RPC_INTERNAL_ERROR, "Can't read block from disk");

    unsigned int ntxFound = 0;
    for (const CTransaction& tx : block.vtx)
        if (setTxids.count(tx.GetHash()))
            ntxFound++;
    if (ntxFound != setTxids.size())
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
            "Not all transactions found in specified or retrieved block");

    CDataStream ssMB(SER_NETWORK, PROTOCOL_VERSION);
    CMerkleBlock mb(block, setTxids);
    ssMB << mb;

    return HexStr(ssMB);
}

static const RPCHelpMan verifytxoutproof_help{
    "verifytxoutproof",
    "Verifies that a proof points to transactions in a block, returning the transaction(s) it\n"
    "commits to, or an empty array if the proof is invalid, and throwing an RPC error if the\n"
    "block is not in our best chain.",
    {
        {"proof", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "The hex-encoded proof generated by gettxoutproof."},
    },
    RPCResult{RPCResult::Type::ARR, "",
        "The txid(s) which the proof commits to, or empty array if the proof cannot be validated.",
        {
            {RPCResult::Type::STR_HEX, "", "A committed transaction hash."},
        }},
    RPCExamples{
        HelpExampleCli("verifytxoutproof", "\"<proof>\"") +
        HelpExampleRpc("verifytxoutproof", "\"<proof>\"")},
};
const RPCHelpMan& verifytxoutproof_helpman() { return verifytxoutproof_help; }

UniValue verifytxoutproof(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR });

    CMerkleBlock merkleBlock;

    try {
        CDataStream ssMB(ParseHex(params[0].get_str()), SER_NETWORK, PROTOCOL_VERSION);
        ssMB >> merkleBlock;
    } catch (const std::exception&) {
        throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "Proof could not be deserialized");
    }

    UniValue res(UniValue::VARR);

    std::vector<uint256> vMatch;
    std::vector<unsigned int> vIndex;
    if (merkleBlock.txn.ExtractMatches(vMatch, vIndex) != merkleBlock.header.hashMerkleRoot)
        return res;

    LOCK(cs_main);

    BlockMap::iterator mi = mapBlockIndex.find(merkleBlock.header.GetHash());
    if (mi == mapBlockIndex.end() || !mi->second || !mi->second->IsInMainChain())
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found in chain");
    CBlockIndex* const pindex = mi->second;

    // Bind the proof's tree SHAPE to the real block. A partial merkle tree's
    // nTransactions fixes its width/height; without checking it against the real
    // block's transaction count an attacker can craft a proof (e.g.
    // nTransactions=1, vBits=[true], vHash=[merkleRoot]) whose ExtractMatches
    // returns an INTERNAL node as both the computed root and a "matched txid",
    // forging an inclusion claim. (Bitcoin Core commit ed82f17000.)
    CBlock block;
    if (!ReadBlockFromDisk(block, pindex, Params().GetConsensus()))
        throw JSONRPCError(RPC_INTERNAL_ERROR, "Failed to read block from disk");
    if (block.vtx.size() != merkleBlock.txn.GetNumTransactions())
        return res; // proof shape does not match the real block -> reject

    for (const uint256& hash : vMatch)
        res.push_back(hash.GetHex());

    return res;
}

static const RPCHelpMan listunspent_help{
    "listunspent",
    "Returns array of unspent transaction outputs with between minconf and maxconf (inclusive) confirmations.\n"
    "Optionally filtered to only include txouts paid to specified addresses.",
    {
        {"minconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The minimum confirmations to filter (default: 1)."},
        {"maxconf", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "The maximum confirmations to filter (default: 9999999)."},
        {"addresses", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
            "Filter to only include UTXOs paid to these addresses.",
            {
                {"address", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "An address."},
            }},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::STR_HEX, "txid", "Transaction id."},
                    {RPCResult::Type::NUM, "vout", "Output index."},
                    {RPCResult::Type::STR_HEX, "scriptPubKey", "Output script (hex)."},
                    {RPCResult::Type::STR_AMOUNT, "amount", "Output amount."},
                    {RPCResult::Type::NUM, "confirmations", "Confirmation count."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listunspent", "") +
        HelpExampleCli("listunspent", "6 9999999 \"[\\\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\\\"]\"") +
        HelpExampleRpc("listunspent", "6, 9999999, [\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\"]")},
};
const RPCHelpMan& listunspent_helpman() { return listunspent_help; }

UniValue listunspent(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VNUM, UniValue::VNUM, UniValue::VARR });

    int nMinDepth = 1;
    if (params.size() > 0)
        nMinDepth = params[0].get_int();

    int nMaxDepth = 9999999;
    if (params.size() > 1)
        nMaxDepth = params[1].get_int();

    set<CTxDestination> setAddress;
    if (params.size() > 2)
    {
        UniValue inputs = params[2].get_array();
        for (unsigned int ix = 0; ix < inputs.size(); ix++)
        {
            CTxDestination address = DecodeDestination(inputs[ix].get_str());
            if (!IsValidDestination(address))
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, string("Invalid Gridcoin address: ")+inputs[ix].get_str());
            if (setAddress.count(address))
                throw JSONRPCError(RPC_INVALID_PARAMETER, string("Invalid parameter, duplicated address: ")+inputs[ix].get_str());
           setAddress.insert(address);
        }
    }

    UniValue results(UniValue::VARR);

    vector<COutput> vecOutputs;

    pwalletMain->AvailableCoins(vecOutputs, false, nullptr, false);

    LOCK(pwalletMain->cs_wallet);

    for (auto const& out : vecOutputs)
    {
        if (out.nDepth < nMinDepth || out.nDepth > nMaxDepth)
            continue;

        if(setAddress.size())
        {
            CTxDestination address;
            if(!ExtractDestination(out.tx->vout[out.i].scriptPubKey, address))
                continue;

            if (!setAddress.count(address))
                continue;
        }

        int64_t nValue = out.tx->vout[out.i].nValue;
        const CScript& pk = out.tx->vout[out.i].scriptPubKey;
        UniValue entry(UniValue::VOBJ);
        entry.pushKV("txid", out.tx->GetHash().GetHex());
        entry.pushKV("vout", out.i);
        CTxDestination address;
        if (ExtractDestination(out.tx->vout[out.i].scriptPubKey, address))
        {
            entry.pushKV("address", EncodeDestination(address));

            auto item = pwalletMain->mapAddressBook.find(address);

            if (item != pwalletMain->mapAddressBook.end())
            {
                entry.pushKV("label", item->second.name);

                if (gArgs.GetBoolArg("-enableaccounts", false))
                    entry.pushKV("account", item->second.name);
            }
        }
        entry.pushKV("scriptPubKey", HexStr(pk));
        entry.pushKV("amount", ValueFromAmount(nValue));
        entry.pushKV("confirmations", out.nDepth);
        results.push_back(entry);
    }

    return results;
}


static const RPCHelpMan consolidateunspent_help{
    "consolidateunspent",
    "Performs a single transaction to consolidate UTXOs to/on a given address.\n"
    "\n"
    "The optional UTXO-size parameter results in consolidating UTXOs to generate the largest output possible\n"
    "less than that size, or the total value of the specified maximum number of smallest inputs, whichever is less.\n"
    "\n"
    "The script is designed to be run repeatedly and will become a no-op once no UTXOs meet the criteria, making\n"
    "it ideal for automated periodic scripting.\n"
    "\n"
    "The address MUST exist in your wallet beforehand. To consolidate the entire wallet to one address, run\n"
    "consolidateunspent <addr> <amount-equal-or-larger-than-balance> 200 true repeatedly.",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address target for consolidation. Must exist in the wallet."},
        {"utxo_size", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED,
            "Target consolidation output size. Omit or pass null for no size limit."},
        {"max_inputs", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Defaults and is clamped to the value returned by GetMaxInputsForConsolidationTxn() to prevent "
            "transaction failures. Must not be negative (omit or pass null for the default maximum). "
            "0 or 1 selects fewer than two inputs, so the call does nothing."},
        {"sweep_all_addresses", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, source inputs from all wallet addresses (output still goes to <address>). "
            "Otherwise only the source address contributes inputs."},
        {"sweep_change", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, consolidate change associated with the address. Forced true when sweep_all_addresses is true."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Consolidation result detail; see source for the exact shape."}}},
    RPCExamples{
        HelpExampleCli("consolidateunspent", "\"<address>\" 10000 200 false false") +
        HelpExampleRpc("consolidateunspent", "\"<address>\", 10000, 200, false, false")},
};
const RPCHelpMan& consolidateunspent_helpman() { return consolidateunspent_help; }

UniValue consolidateunspent(const UniValue& params)
{
    UniValue result(UniValue::VOBJ);

    std::string sAddress = params[0].get_str();
    CTxDestination OptimizeAddress = DecodeDestination(sAddress);

    int64_t nConsolidateLimit = 0;
    unsigned int nInputNumberLimit = GetMaxInputsForConsolidationTxn();

    bool sweep_all_addresses = false;

    // Note this value is ignored if sweep_all_addresses is set to true.
    bool sweep_change = false;

    if (params.size() > 1 && !params[1].isNull()) nConsolidateLimit = AmountFromValue(params[1]);

    // A wrong type is RPC_TYPE_ERROR rather than get_int()'s generic RPC_MISC_ERROR, and a negative is rejected
    // instead of wrapping to UINT_MAX on assignment to nInputNumberLimit and being clamped to the maximum below.
    if (params.size() > 2 && !params[2].isNull())
    {
        int32_t nParsedLimit = 0;
        if (!params[2].isNum() || !ParseInt32(params[2].getValStr(), &nParsedLimit)) {
            throw JSONRPCError(RPC_TYPE_ERROR, "max_inputs must be a JSON integer in the 32-bit range.");
        }
        if (nParsedLimit < 0) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "max_inputs cannot be negative.");
        }
        nInputNumberLimit = static_cast<unsigned int>(nParsedLimit);
    }

    if (params.size() > 3 && !params[3].isNull()) sweep_all_addresses = params[3].get_bool();

    if (params.size() > 4 && !params[4].isNull() && !sweep_all_addresses) sweep_change = params[4].get_bool();

    // Clamp InputNumberLimit to GetMaxInputsForConsolidationTxn(). Above that number of inputs risks an invalid transaction
    // due to the size.
    nInputNumberLimit = std::min<unsigned int>(nInputNumberLimit, GetMaxInputsForConsolidationTxn());

    if (!IsValidDestination(OptimizeAddress))
    {
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, string("Invalid Gridcoin address: ") + sAddress);
    }

    // Refused as the other spends are, locked or unlocked for staking only,
    // unless this thread may use the keys, and before the wallet is searched
    // for inputs.
    EnsureWalletIsUnlocked();

    // Set the consolidation transaction address to the specified output address.
    CScript scriptDestPubKey;
    scriptDestPubKey.SetDestination(OptimizeAddress);

    std::vector<COutput> vecInputs;

    // A convenient way to do a sort without the bother of writing a comparison operator.
    // The map does it for us! It must be a multimap, because it is highly likely one or
    // more UTXOs will have the same nValue.
    std::multimap<int64_t, COutput> mInputs;

    // Announced after this scope unlocks: the relay path reached from
    // CommitTransaction takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391). Declared before the guard so it
    // outlives it.
    DeferredRelay relay;

    // Have to lock both main and wallet.
    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Get the current UTXOs.
    pwalletMain->AvailableCoins(vecInputs, false, nullptr, false);

    // Filter outputs in the wallet that are the candidate inputs by matching address and insert into sorted multimap.
    for (auto const& out : vecInputs)
    {
        CTxDestination out_address;

        int64_t nOutValue = out.tx->vout[out.i].nValue;

        // If we can't resolve the address, then move on.
        if (!ExtractDestination(out.tx->vout[out.i].scriptPubKey, out_address)) continue;

        // If the UTXO matches the consolidation address or all sweep_all_addresses is true then add to the inputs
        // map for consolidation. Note that the value of sweep_change is ignored and all change will be swept.
        if (out_address == OptimizeAddress || sweep_all_addresses)
        {
            mInputs.insert(std::make_pair(nOutValue, out));
        }
        // If sweep_change is true... and ...
        // If the UTXO is change (we already know it "ISMINE") then iterate through the inputs to the transaction
        // that created the change. This loop has the effect of matching the change to the address of the first
        // input's address of the transaction that created the change. It is possible that the change could have been
        // created from a transaction whose inputs can from multiple addresses within one's wallet. In this case,
        // a choice has to be made. This is similar to listaddressgroupings and is a decent approach...
        else if (sweep_change && pwalletMain->IsChange(out.tx->vout[out.i]))
        {
            // Iterate through the inputs of the transaction that created the change. Note that this has to be implemented
            // as a work queue, because change can stake, and so the input here could still be change, etc. You have to
            // continue walking up the tree of transactions until you get to a non-change source address. If the non-change
            // source address matches the consolidation address, the UTXO is included.

            // The work queue.
            std::queue<std::vector<CTxIn>> vin_queue;

            // The initial population of the queue is the input vector of the transaction that created the change UTXO.
            vin_queue.push(out.tx->vin);


            // Keep track of the vin vectors processed on the queue and limit to a reasonable value of 25 to prevent
            // excessively long execution times. This introduces the possibility of failing to resolve a change parent
            // address that has been through many stakes, but I am concerned about the processing time.
            unsigned int vins_emplaced = 0;

            while (!vin_queue.empty() && vins_emplaced <= 25)
            {
                // Pull the first unit of work.
                std::vector<CTxIn> v_change_input = vin_queue.front();
                vin_queue.pop();

                for (const auto& change_input : v_change_input)
                {
                    // Get the COutPoint of this transaction input.
                    COutPoint prevout = change_input.prevout;

                    CTxDestination change_input_address;

                    // Get the transaction that generated this output, which was the input to
                    // the transaction that created the change.
                    CWalletTx tx_change_input = pwalletMain->mapWallet[prevout.hash];

                    // Get the corresponding output of that transaction (this is the same as the input to the
                    // referenced transaction). We need this to resolve the address.
                    CTxOut prev_ctxout = tx_change_input.vout[prevout.n];

                    // If this is still change then place the input vector of this transaction onto the queue.
                    if (pwalletMain->IsChange(prev_ctxout))
                    {
                        vin_queue.emplace(tx_change_input.vin);
                        ++vins_emplaced;
                    }

                    // If not change, then get the address of that output and if it matches the OptimizeAddress add the UTXO
                    // to the inputs map for consolidation.
                    if (ExtractDestination(prev_ctxout.scriptPubKey, change_input_address))
                    {
                        if (change_input_address == OptimizeAddress)
                        {
                            // Insert the ORIGINAL change UTXO into the input map for the consolidation.
                            mInputs.insert(std::make_pair(nOutValue, out));

                            // We do not need/want to add it more than once, and we do not need to continue processing the
                            // queue if a linkage is found.
                            break;
                        }
                    }
                } // for (const auto& change_input : v_change_input)
            } // while (!vin_queue.empty())
        } // else if (pwalletMain->IsChange(out.tx->vout[out.i]))
    } // for (auto const& out : vecInputs)

    CWalletTx wtxNew;

    set<pair<const CWalletTx*,unsigned int>> setCoins;

    unsigned int iInputCount = 0;
    CAmount nAmount = 0;
    unsigned int nBytesInputs = 0;

    // Construct the inputs to the consolidation transaction. Either all of the inputs from above, or 200,
    // or when the total reaches/exceeds nConsolidateLimit, whichever is more limiting. The map allows us
    // to elegantly select the UTXOs from the smallest upwards.
    for (auto const& out : mInputs)
    {
        int64_t nUTXOValue = out.second.tx->vout[out.second.i].nValue;

        if (iInputCount == nInputNumberLimit || ((nAmount + nUTXOValue) > nConsolidateLimit && nConsolidateLimit != 0)) break;

        // This has been moved after the break to change the behavior so that the
        // consolidation is limited to the set of UTXOs SMALLER than the nConsolidateLimit
        // in the case that the next UTXO would go OVER the limit. The prior behavior
        // would include that next UTXO and produce a UTXO larger than desired.
        // Both methods have undesirable corner cases:
        // Old behavior corner case... UTXO 1 to n gets to nConsolidateLimit - epsilon,
        // and the next one is the rest of the value on the address, which causes
        // undesired complete consolidation of the address.
        // New behavior corner case... UTXO 1 to n are all very small and total value
        // adds up to a small fraction of nConsolidateLimit. Next UTXO is similar to
        // nConsolidateLimit, but is not included, which means the output UTXO is limited
        // to the consolidation of the smaller UTXOs and produces a UTXO that is much
        // smaller than desired. To consolidate the next UTXO would require changing the
        // input parameters to the function.
        // Feedback from users indicate the latter is preferable to the former. The only way
        // to solve both is to include a "change" UTXO to true up the mismatch. This is
        // overly complex and not worth the implementation time.

        nAmount += nUTXOValue;

        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: consolidateunspent: input value = %f, confirmations = %" PRId64,
                 ((double) out.first) / (double) COIN, out.second.nDepth);

        setCoins.insert(make_pair(out.second.tx, out.second.i));

        ++iInputCount;

        // For fee calculation. This is similar to the calculation in coincontroldialog.cpp.
        CTxDestination address;

        if (ExtractDestination(out.second.tx->vout[out.second.i].scriptPubKey, address))
        {
            CPubKey pubkey;
            try {
                if (pwalletMain->GetPubKey(std::get<CKeyID>(address), pubkey))
                {
                    nBytesInputs += (pubkey.IsCompressed() ? 148 : 180);
                }
                // in all error cases, simply assume 148 here
                else
                {
                    nBytesInputs += 148;
                }
            } catch (const std::bad_variant_access&) {
                nBytesInputs += 148;
            }
        }
        else nBytesInputs += 148;
    }

    // If number of inputs that meet criteria is less than two, then do nothing.
    if (iInputCount < 2)
    {
        result.pushKV("result", false);
        result.pushKV("UTXOs consolidated", (uint64_t) 0);

        return result;
    }

    CReserveKey reservekey(pwalletMain);


    // Fee calculation to avoid change.

    CTransaction txDummy;

    // Bytes
    // ----- The inputs to the tx - The one output.
    int64_t nBytes = nBytesInputs + 2 * 34 + 10;

    // Min Fee
    int64_t nMinFee = GetMinFee(txDummy, 1000, GMF_SEND, nBytes);

    int64_t nFee = nTransactionFee * (1 + (int64_t) nBytes / 1000);

    int64_t nFeeRequired = std::max(nMinFee, nFee);

    vector<pair<CScript, int64_t> > vecSend;

    // Reduce the out value for the transaction by nFeeRequired from the total of the inputs to provide a fee
    // to the staker. The fee has been calculated so that no change should be produced from the CreateTransaction
    // call. Just in case, the input address is specified as the return address via coincontrol.
    vecSend.push_back(std::make_pair(scriptDestPubKey, nAmount - nFeeRequired));

    CCoinControl coinControl;

    // Send the change back to the same address.
    coinControl.destChange = OptimizeAddress;

    if (!pwalletMain->CreateTransaction(vecSend, setCoins, wtxNew, reservekey, nFeeRequired, &coinControl))
    {
        string strError;
        if (nAmount + nFeeRequired > pwalletMain->GetBalance())
            strError = strprintf(_("Error: This transaction requires a transaction fee of at least %s because of its amount,"
                                   " complexity, or use of recently received funds "), FormatMoney(nFeeRequired));
        else
            strError = _("Error: Transaction creation failed  ");
        LogPrintf("consolidateunspent: %s", strError);
        return strError;
    }

    if (!pwalletMain->CommitTransaction(wtxNew, reservekey, &relay))
        return _("Error: The transaction was rejected.  This might happen if some of the coins in your wallet were already"
                 " spent, such as if you used a copy of wallet.dat and coins were spent in the copy but not marked as spent"
                 " here.");

    result.pushKV("result", true);
    result.pushKV("utxos_consolidated", (uint64_t) iInputCount);
    result.pushKV("output_utxo_value", FormatMoney(nAmount - nFeeRequired));
    result.pushKV("fee", FormatMoney(nFeeRequired));
    result.pushKV("txid", wtxNew.GetHash().GetHex());

    return result;
}

static const RPCHelpMan splitunspent_help{
    "splitunspent",
    "Performs a single transaction to split all spendable UTXOs on a given address into uniform pieces\n"
    "sent back to the same address. Any remainder is returned to the same address as change, so the\n"
    "entire balance stays on the address. This is the inverse of consolidateunspent.\n"
    "\n"
    "At most one of piece_size and piece_count may be provided (nonzero); for the one not used\n"
    "pass 0 or null, or omit it. piece_size reads its token with the amount grammar, so any number\n"
    "or string an amount parse reads as exactly zero (\"0\", \"0.0\", \"-0\") is the unset sentinel;\n"
    "piece_count accepts only a JSON integer or null.\n"
    "With piece_size, the balance is split into as many pieces of that value as fit after the fee.\n"
    "With piece_count, the balance less the fee is divided into that many equal pieces. With neither,\n"
    "pieces are sized to the efficiency-optimal stake output value for the current network difficulty,\n"
    "the same size stake splitting (-enablestakesplit) would produce. In all modes a small additional\n"
    "change UTXO may be created holding the remainder.\n"
    "\n"
    "Pieces must be at least the stake-split minimum: the greater of -minstakesplitvalue and 800 GRC,\n"
    "applied whether or not stake splitting is enabled. The staker never splits below this size, so\n"
    "smaller pieces only bloat the UTXO set. The fee is the greater of the normal size-based fee and\n"
    "one transaction fee (-paytxfee, default 0.001 GRC) per piece, the same total as splitting the\n"
    "pieces off one at a time; it is taken from the remainder, never from the pieces. At most 599\n"
    "pieces are created per call, one less than the consolidation input limit, so a split plus its\n"
    "change output remains reversible by a single consolidateunspent. The address must hold no more\n"
    "UTXOs than the single-transaction input limit (see consolidateunspent to reduce the UTXO count\n"
    "first).",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The Gridcoin address whose UTXOs will be split. Pieces and change return to this address."},
        {"piece_size", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED,
            "Target value of each piece. 0, null or omitted means unset; use piece_count or the "
            "optimal-size default."},
        {"piece_count", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Number of pieces to create, as a JSON integer (strings are not accepted). 0, null or "
            "omitted means unset; use piece_size or the optimal-size default."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "result", "True if a split transaction was created; false with only "
                                              "utxos_swept when there is nothing to split."},
            {RPCResult::Type::NUM, "utxos_swept", "Number of UTXOs consumed as inputs."},
            {RPCResult::Type::NUM, "pieces_created", /*optional=*/true, "Number of uniform pieces created."},
            {RPCResult::Type::STR_AMOUNT, "piece_value", /*optional=*/true, "Value of each piece."},
            {RPCResult::Type::STR_AMOUNT, "change_value", /*optional=*/true, "Remainder returned to the address as change."},
            {RPCResult::Type::STR_AMOUNT, "fee", /*optional=*/true, "Fee paid for the whole transaction."},
            {RPCResult::Type::STR_HEX, "txid", /*optional=*/true, "Transaction id."},
        }},
    RPCExamples{
        HelpExampleCli("splitunspent", "\"<address>\"") +
        HelpExampleCli("splitunspent", "\"<address>\" 1000") +
        HelpExampleCli("splitunspent", "\"<address>\" 0 10") +
        HelpExampleRpc("splitunspent", "\"<address>\", 0, 10")},
};
const RPCHelpMan& splitunspent_helpman() { return splitunspent_help; }

UniValue splitunspent(const UniValue& params)
{
    UniValue result(UniValue::VOBJ);

    std::string sAddress = params[0].get_str();
    CTxDestination SplitAddress = DecodeDestination(sAddress);

    if (!IsValidDestination(SplitAddress))
    {
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, string("Invalid Gridcoin address: ") + sAddress);
    }

    int64_t nPieceSize = 0;
    int nPieceCount = 0;

    // 0 is the unset sentinel and must be handled before conversion, because AmountFromValue
    // throws on any value <= 0. Read the token the same way AmountFromValue reads it, so the
    // sentinel is honored in either JSON form: 0 and "0" both mean unset.
    if (params.size() > 1 && !params[1].isNull())
    {
        int64_t nParsed = 0;

        if (!((params[1].isNum() || params[1].isStr())
              && ParseFixedPoint(params[1].getValStr(), 8, &nParsed) && nParsed == 0))
        {
            nPieceSize = AmountFromValue(params[1]);
        }
    }

    // piece_count is a JSON integer or null only (see the help). Check it here rather than letting
    // get_int() throw, so a wrong type is RPC_TYPE_ERROR -- the family piece_size's AmountFromValue
    // uses -- instead of a generic RPC_MISC_ERROR. ParseInt32 also rejects a number that is not an
    // integer (2.5, 10.0), which get_int() reported as "out of range".
    if (params.size() > 2 && !params[2].isNull())
    {
        int32_t nParsedCount = 0;
        if (!params[2].isNum() || !ParseInt32(params[2].getValStr(), &nParsedCount)) {
            throw JSONRPCError(RPC_TYPE_ERROR, "piece_count must be a JSON integer in the 32-bit range.");
        }
        nPieceCount = nParsedCount;
    }

    if (nPieceCount < 0)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "piece_count cannot be negative.");
    }

    if (nPieceSize != 0 && nPieceCount != 0)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           "At most one of piece_size and piece_count may be provided (nonzero).");
    }

    CScript scriptDestPubKey;
    scriptDestPubKey.SetDestination(SplitAddress);

    std::vector<COutput> vecInputs;

    // Announced after this scope unlocks: the relay path reached from
    // CommitTransaction takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391). Declared before the guard so it
    // outlives it.
    DeferredRelay relay;

    // Have to lock both main and wallet.
    LOCK2(cs_main, pwalletMain->cs_wallet);

    // The stake-split minimum and the efficiency-optimal stake output size for current network
    // conditions. These honor -minstakesplitvalue and -stakingefficiency (with their floors and
    // clamps) whether or not stake splitting is enabled.
    int64_t nMinPieceSize = 0;
    double dEfficiency = 0;
    const int64_t nOptimalPieceSize = GetOptimalStakeSplitValue(nMinPieceSize, dEfficiency);

    // With neither piece_size nor piece_count given, split at the optimal size.
    const bool fOptimalSizeMode = (nPieceSize == 0 && nPieceCount == 0);

    if (fOptimalSizeMode)
    {
        nPieceSize = nOptimalPieceSize;
    }
    else if (nPieceSize != 0 && nPieceSize < nMinPieceSize)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("piece_size must be at least %s GRC, the greater of -minstakesplitvalue and "
                                     "the stake-split minimum of %s GRC. The staker never splits UTXOs below this "
                                     "size; smaller pieces only bloat the UTXO set. Omit both piece_size and "
                                     "piece_count to split at the current efficiency-optimal size of %s GRC.",
                                     FormatMoney(nMinPieceSize), FormatMoney(MIN_STAKE_SPLIT_VALUE_GRC * COIN),
                                     FormatMoney(nOptimalPieceSize)));
    }

    // Get the current UTXOs. Only fOnlyConfirmed departs from the defaults, and it gates on
    // CWalletTx::IsTrusted() rather than on confirmation count alone: IsTrusted demands three
    // confirmations for anything not from this wallet, so passing false admits shallow incoming
    // payments as well as unconfirmed ones. This matches consolidateunspent. Immature
    // coinbase/coinstake outputs, non-final transactions and conflicts are excluded regardless.
    pwalletMain->AvailableCoins(vecInputs, /*fOnlyConfirmed=*/false, /*coinControl=*/nullptr,
                                /*fIncludeStakingCoins=*/false);

    CWalletTx wtxNew;

    set<pair<const CWalletTx*,unsigned int>> setCoins;

    unsigned int iInputCount = 0;
    CAmount nAmount = 0;
    unsigned int nBytesInputs = 0;

    // Sweep ALL spendable UTXOs whose destination matches the split address.
    for (auto const& out : vecInputs)
    {
        CTxDestination out_address;

        if (!ExtractDestination(out.tx->vout[out.i].scriptPubKey, out_address)) continue;

        if (out_address != SplitAddress) continue;

        nAmount += out.tx->vout[out.i].nValue;

        setCoins.insert(make_pair(out.tx, out.i));

        ++iInputCount;

        // For fee calculation. This is similar to the calculation in coincontroldialog.cpp.
        CPubKey pubkey;
        try {
            if (pwalletMain->GetPubKey(std::get<CKeyID>(out_address), pubkey))
            {
                nBytesInputs += (pubkey.IsCompressed() ? 148 : 180);
            }
            // in all error cases, simply assume 148 here
            else
            {
                nBytesInputs += 148;
            }
        } catch (const std::bad_variant_access&) {
            nBytesInputs += 148;
        }
    }

    // Nothing to split. Note that unlike consolidateunspent, a single input is a valid split source.
    if (iInputCount == 0)
    {
        result.pushKV("result", false);
        result.pushKV("utxos_swept", (uint64_t) 0);

        return result;
    }

    if (iInputCount > GetMaxInputsForConsolidationTxn())
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("Address has %u spendable UTXOs, which exceeds the maximum of %u inputs for a "
                                     "single transaction. Run consolidateunspent on the address first.",
                                     iInputCount, GetMaxInputsForConsolidationTxn()));
    }

    if (pwalletMain->IsLocked())
    {
        throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED, "Error: Wallet locked, unable to create transaction.");
    }

    // A capability scope open on this thread lets a staking-only wallet through.
    if (!pwalletMain->CanUseKeys())
    {
        throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED,
                           "Error: Wallet unlocked for staking only, unable to create transaction.");
    }

    // Base serialized overhead of a Gridcoin v2 transaction: nVersion (4) + nTime (4) + vin count varint
    // + vout count varint + nLockTime (4) + empty contract vector (1) = 15 bytes minimum, padded to 25
    // to cover compact-size growth when the output count reaches 253.
    const int64_t nBaseOverhead = 25;
    const int64_t nBytesPerOutput = 34;

    // The maximum number of pieces that fit in a standard transaction, holding back a 5000 byte safety
    // margin and one output slot for the change output, and capped at one less than the consolidation
    // input limit so that the pieces plus the change output remain reversible by a single
    // consolidateunspent.
    const int64_t nMaxPieces =
        std::min(((int64_t) MAX_STANDARD_TX_SIZE - 5000 - nBaseOverhead - (int64_t) nBytesInputs) / nBytesPerOutput - 1,
                 (int64_t) GetMaxInputsForConsolidationTxn() - 1);

    if (nMaxPieces < 1)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           "The inputs leave no room for outputs in a standard transaction. Run consolidateunspent "
                           "on the address first.");
    }

    CTransaction txDummy;

    // Fee for a transaction with the swept inputs, nOutputs pieces, and one change output.
    const auto FeeForOutputs = [&](int64_t nOutputs) {
        int64_t nBytes = nBytesInputs + nBytesPerOutput * (nOutputs + 1) + nBaseOverhead;

        int64_t nMinFee = GetMinFee(txDummy, 1000, GMF_SEND, nBytes);

        int64_t nFee = nTransactionFee * (1 + nBytes / 1000);

        return std::max(nMinFee, nFee);
    };

    // Fee for a split into nOutputs pieces: the greater of the size-based fee for the whole transaction
    // and one transaction fee per piece, the same total fee as splitting each piece off with its own
    // transaction, so batching carries no fee discount.
    const auto FeeForPieces = [&](int64_t nOutputs) {
        return std::max(FeeForOutputs(nOutputs), nOutputs * nTransactionFee);
    };

    // One extra fee tier is deliberately left in the change so that if CreateTransaction internally
    // raises the fee by a tier, the change absorbs it rather than going negative and aborting.
    const int64_t nFeeSlack = nTransactionFee;

    int64_t nPieces = 0;
    int64_t nFeeRequired = 0;

    if (nPieceSize != 0)
    {
        // Size mode: as many pieces of nPieceSize as fit after the fee and slack. The nMaxPieces
        // clamp must be applied in BOTH passes.
        nPieces = std::min(nAmount / nPieceSize, nMaxPieces);

        nFeeRequired = FeeForPieces(nPieces);

        nPieces = std::min((nAmount - nFeeRequired - nFeeSlack) / nPieceSize, nMaxPieces);

        if (nPieces < 1)
        {
            if (fOptimalSizeMode)
            {
                throw JSONRPCError(RPC_INVALID_PARAMETER,
                                   strprintf("The spendable balance on the address (%s) is already at or below the "
                                             "efficiency-optimal UTXO size of %s GRC for current network conditions. "
                                             "There is nothing to split.",
                                             FormatMoney(nAmount), FormatMoney(nPieceSize)));
            }

            throw JSONRPCError(RPC_INVALID_PARAMETER,
                               strprintf("The spendable balance on the address (%s) is too small to create one piece "
                                         "of %s after the fee.", FormatMoney(nAmount), FormatMoney(nPieceSize)));
        }

        // Recompute with the final (equal or smaller) piece count. The fee only shrinks here.
        nFeeRequired = FeeForPieces(nPieces);
    }
    else
    {
        // Count mode: divide the balance less the fee and slack into nPieceCount equal pieces.
        nPieces = nPieceCount;

        if (nPieces > nMaxPieces)
        {
            throw JSONRPCError(RPC_INVALID_PARAMETER,
                               strprintf("piece_count %" PRId64 " exceeds the maximum of %" PRId64 " pieces for a "
                                         "single split with these inputs. The count is limited by the standard "
                                         "transaction size and capped at one less than the consolidation input "
                                         "limit, so that the pieces plus the change output remain reversible by a "
                                         "single consolidateunspent.", nPieces, nMaxPieces));
        }

        nFeeRequired = FeeForPieces(nPieces);

        if (nAmount <= nFeeRequired + nFeeSlack)
        {
            throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS,
                               strprintf("The spendable balance on the address (%s) does not cover the transaction "
                                         "fee (%s).", FormatMoney(nAmount), FormatMoney(nFeeRequired + nFeeSlack)));
        }

        nPieceSize = (nAmount - nFeeRequired - nFeeSlack) / nPieces;

        if (nPieceSize < nMinPieceSize)
        {
            throw JSONRPCError(RPC_INVALID_PARAMETER,
                               strprintf("Splitting the spendable balance on the address (%s) into %" PRId64 " pieces "
                                         "results in pieces below the minimum piece size of %s GRC. The largest "
                                         "viable piece_count is %" PRId64 ".",
                                         FormatMoney(nAmount), nPieces, FormatMoney(nMinPieceSize),
                                         (nAmount - nFeeRequired - nFeeSlack) / nMinPieceSize));
        }
    }

    CReserveKey reservekey(pwalletMain);

    vector<pair<CScript, int64_t> > vecSend;

    for (int64_t i = 0; i < nPieces; ++i)
    {
        vecSend.push_back(std::make_pair(scriptDestPubKey, nPieceSize));
    }

    CCoinControl coinControl;

    // Send the change (remainder plus fee slack) back to the same address.
    coinControl.destChange = SplitAddress;

    // The per-piece fee is enforced as a fee floor; CreateTransaction can still raise the fee
    // above it if the size-based fee requires, with the slack left in the change absorbing it.
    if (!pwalletMain->CreateTransaction(vecSend, setCoins, wtxNew, reservekey, nFeeRequired, &coinControl,
                                        /*change_back_to_input_address=*/false,
                                        /*nEnforcedMinFee=*/nPieces * nTransactionFee))
    {
        throw JSONRPCError(RPC_WALLET_ERROR, "Error: Transaction creation failed.");
    }

    if (!pwalletMain->CommitTransaction(wtxNew, reservekey, &relay))
    {
        throw JSONRPCError(RPC_WALLET_ERROR,
                           "Error: The transaction was rejected. This might happen if some of the coins in your "
                           "wallet were already spent, such as if you used a copy of wallet.dat and coins were "
                           "spent in the copy but not marked as spent here.");
    }

    result.pushKV("result", true);
    result.pushKV("utxos_swept", (uint64_t) iInputCount);
    result.pushKV("pieces_created", (uint64_t) nPieces);
    result.pushKV("piece_value", FormatMoney(nPieceSize));
    result.pushKV("change_value", FormatMoney(nAmount - nPieces * nPieceSize - nFeeRequired));
    result.pushKV("fee", FormatMoney(nFeeRequired));
    result.pushKV("txid", wtxNew.GetHash().GetHex());

    return result;
}

/* MultiSig Tool for consolidating multisig transactions
 *
 * In order to do the best possible calculation and prediction of end result you need to understand transaction serialization.
 * It was brought to my attention that no one could understand where the numbers actually came from. With multisig transactions
 * there are many similarities to standard transactions. Here I'll break down all aspects of a serialized hex transaction.
 * I plan to break it down into sections for easier understanding since its quite detailed. Some details I'm unaware of though.
 * It is important to note that padding at new areas start with OP_0 aka 0x00 and padding at end of an area ends with OP_INVALIDOPCODE 0xff.
 * Last information to know is that I will use byte size in calculations but explain in hex sizes here. Byte size is typically Hex size / 2.
 *
 * Much of the space in the transaction is used up by signatures and redeemscript. I'll show the layout of both for the curious.
 *
 * Canonical Standard Per Signature:
 *  47  30  44  02  20 (..) 02  20 (..) 01
 * <sl><ch><tl><dp><rl><rd><dp><sl><sd><st>
 *
 * sl: Canonical signature data length (typically 71-73 bytes in length as the ECDSA is 32 bytes and in some cases it can be longer).
 * ch: 0x30 hex signifies Canonical signature.
 * tl: Total length in hex of combined data padding, R & S data.
 * dp: Padding of 0x02 between data points.
 * rl: R length in hex. R is used for Public Key Recovery.
 * rd: R Data; Typically 32 bytes in length.
 * sl: S length in hex. S is signature
 * sd: S Data; Typically 32 bytes in length.
 * st: Signature type.
 *
 * Note: I'm not going into excessive details of the canonical signatures as there are many references to explain more in depth then needed for this function.
 * We will say that the base size of a single signature is 1 + 73
 * After the signatures are 2 OP codes (2 bytes) for a multisignature tx.
 *
 * Base Signatures formula simplified: BSS = (74 * number_signatures_required) + 2
 *
 * Redeemscript:
 *  52  21 (..) 21 (..) 21 (..)... 53  ae
 * <sr><pl><pk><pl><pk><pl><pk>...<ts><cm>
 *
 * sr: Signatures required in OP code
 * pl: Pubkey length
 * pk: Pubkey
 * ts: Total signable pubkeys in OP code
 * cm: OP code OP_CHECKMULTISIG
 *
 * The wallet/user will provide us with the redeemscript so we will know the size of the script in bytes and we add 4 bytes padding in the tx.
 *
 * Standard transaction begin with:
 *   02    000000   ########    01
 * <txver><padding><MISCDATA><#ofvins>
 *
 * The start of a transaction contains the tx version of the transaction followed by 3 bytes of OP_0 which is padding.
 * MISCDATA then is placed (likely the transaction time etc) followed by the amount of inputs in the transaction.
 * We can count on the size to be unchanged since no other data will be placed in that area.
 *
 * The start of the transaction will be 9 bytes.
 *
 * Vin data in a transaction is stored as the following:
 * (....)  02    000000     fc00   (.......)(................)ffffffff
 * <txid><vout#><padding><MISCDATA><sigdata><redeemscriptdata><padding>
 *
 * txid: the txid on the input being used
 * vout#: the vout on the txid
 * padding: 3 bytes of 0x00 at beginning of vin and 4 bytes of 0xff to signify sequence at end of each vin (
 * MISCDATA: Unknown but consistent across the board.
 * sigdata: Signature data from canonical signature as mentioned above.
 * redeemscript: redeemscript of the multisignature address so the wallet/network knows which addresses are involved in multisignature address.
 *
 * From this we can gather that the vin size will be 32 + 1 + 3 + 2 + BSS + RSS + 4.
 * Or simplified to total vin size of all vins: TVIS = (38 + BSS + RSS + 4) * number_inputs
 *
 * Vout data in transaction is simply put since it is returning to the same address.
 *     1     (...10...) 000000   17  a9  14 (......) 87 0000000000
 * <#ofvouts><MISCDATA><padding><ss><op><ds><script><op><padding>
 *
 * MISCDATA: From testing; This can be bigger but only when multiple outputs are present. Here it is 5 bytes.
 * padding: Start is 3 bytes of 0x00 / end is 5 bytes of 0x00
 * ss: Size of the script with op codes. 17 is 23 bytes
 * op: OP code a9 meaning OP_HASH160 / Op code 87 means OP_EQUAL
 * ds: Size of script. 14 is 20 bytes
 * script: Script for the output
 *
 * From this we can gather that the vout size will be TVOUTS = 1 + 5 + 3 + 23 + 5
 * Or simplified TVOUTS = 37 bytes
 *
 * We can calculate the max amount of inputs that can be used in a consolidation transaction.
 * We have to respect that the gui has a limit of 32767 max characters. To be safe set max hex size of 30000 or 15000 bytes.
 *
 * Formula:
 * 15000 = ((38 + BSS + RSS + 4) * X) + 37
 *
 * Example of a 2 of 3 multisig.
 * RSS = 105 bytes
 * BSS = 150 bytes
 *
 * 15000 = ((38 + 150 + 105 + 4) * X) + 37
 * 15000 = (297 * X) + 37
 * 15000 = 297X + 37
 * 15000 - 37 = 297X + 37 - 37
 * 14963 = 297X
 * -----   ----
 * 297     297
 * 50.38047138 = X
 *
 * We will round up since we will be within the 32766 comfortably
 * 51 = X = max inputs
*/
static const RPCHelpMan consolidatemsunspent_help{
    "consolidatemsunspent",
    "Search a block range for a multisig address with unspent UTXOs and consolidate them into a transaction\n"
    "ready for signing, returning to the same address in a consolidated amount. The command determines the\n"
    "multisig type and ensures the transaction does not exceed any size limits due to inputs.",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO, "Multi-signature address."},
        {"block_start", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block number to start search from."},
        {"block_end", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block number to end search on."},
        {"max_grc", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Highest UTXO value to include in search results, in halfords (default: 0 = unlimited)."},
        {"max_inputs", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Maximum inputs desired. If the calculated max inputs is less than this argument, it is overridden. "
            "Must not be negative; 0 means the calculated maximum."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "",
            "Consolidation result detail including the unsigned transaction; see source for shape."}}},
    RPCExamples{
        HelpExampleCli("consolidatemsunspent", "\"<ms_address>\" 1000000 1100000 0 50") +
        HelpExampleRpc("consolidatemsunspent", "\"<ms_address>\", 1000000, 1100000, 0, 50")},
};
const RPCHelpMan& consolidatemsunspent_helpman() { return consolidatemsunspent_help; }

UniValue consolidatemsunspent(const UniValue& params)
{
    UniValue result(UniValue::VOBJ);

    // Variables & Parameters
    int nBlockCurrent = 0;
    CAmount nMaxValue = 0;
    int nMaxInputs = 0;
    int nBase = 0;
    double dEqResult = 0;
    unsigned int nRedeemScriptSize = 0;
    std::unordered_multimap<int64_t, std::pair<uint256, unsigned int>> umultimapInputs;
    std::vector<int> vOpCodes;

    std::string sAddress = params[0].get_str();
    int nBlockStart = params[1].get_int();
    int nBlockEnd = params[2].get_int();

    if (params.size() > 3)
        nMaxValue = params[3].get_int64();

    if (params.size() > 4)
        nMaxInputs = params[4].get_int();

    // A negative survives the nEqMaxInputs rewrite below and disables the fill loop's input cap.
    if (nMaxInputs < 0)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "max_inputs cannot be negative.");

    // Parameter Sanity Check
    {
        LOCK(cs_main);
        if (nBlockStart < 1 || nBlockStart > nBestHeight || nBlockStart > nBlockEnd)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid block-start");

        if (nBlockEnd < 1 || nBlockEnd > nBestHeight || nBlockEnd <= nBlockStart)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid block-end");
    }

    if (nMaxValue < 0)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Value must not be less than 0");

    CTxDestination Address = DecodeDestination(sAddress);

    // Check if the address is valid
    if (!IsValidDestination(Address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin Address");

    {
        // This new method we should lock wallet as well with cs_main to make sure we don't deadlock
        LOCK2(cs_main, pwalletMain->cs_wallet);

        // Check The OP codes to determine how many signatures are needed.
        // redeemScript is formatted as such <OP_CODE>21<pubkey>21<pubkey>..........<OP_CODE><OP_CHECKMULTISIG>
        // We are doing that here with this code since it's already in the wallet and verified. This saves cycles.
        bool fOPCodeSuccess = false;
        CScript CSDestSubscript;

        // Gather the Redeemscript for calculations
        CScript CSDest;
        txnouttype WhichType;
        vector<valtype> vSolutions;

        CSDest.SetDestination(Address);

        // Solve the solutions for Destination script
        if (!Solver(CSDest, WhichType, vSolutions))
            throw JSONRPCError(RPC_WALLET_ERROR, "Solver failed to get solutions for CScript() of Gridcoin Address");

        // Get the CScript subscript aka redeemScript from wallet which requires CScriptID supplied by vSolutions[0].
        // Only a script-hash address has one, and only its solution is a script's 20-byte hash.
        if (WhichType != TX_SCRIPTHASH
            || !pwalletMain->GetCScript(CScriptID(uint160(vSolutions[0])), CSDestSubscript))
            throw JSONRPCError(RPC_WALLET_ERROR, "Failed to retrieve redeemScript from wallet.");

        // Set the redeemScript size in bytes.
        nRedeemScriptSize = CSDestSubscript.size();

        try
        {
            CScript::const_iterator script = CSDestSubscript.begin();
            CScript::const_iterator scriptend = CSDestSubscript.end();
            opcodetype Whatopcode;
            valtype vValue;

            while (script < scriptend)
            {
                if (!CSDestSubscript.GetOp(script, Whatopcode, vValue))
                    break;

                // We just care about the OP Codes here for signatures required and total signatures for informational purposes
                switch (Whatopcode)
                {
                case OP_1:
                case OP_2:
                case OP_3:
                case OP_4:
                case OP_5:
                case OP_6:
                case OP_7:
                case OP_8:
                case OP_9:
                case OP_10:
                case OP_11:
                case OP_12:
                case OP_13:
                case OP_14:
                case OP_15:
                case OP_16:
                {
                    vOpCodes.push_back(((int)Whatopcode - (int)(OP_1 - 1)));
                }
                    break;

                default:
                    break;
                }
            }

            // Pretty specific expected behaviour and we should fail under any other circumstance.
            if (!vOpCodes.empty() && vOpCodes.size() == 2 && (vOpCodes[0] <= vOpCodes[1]))
                fOPCodeSuccess = true;
        }

        catch (...)
        {
            throw JSONRPCError(RPC_WALLET_ERROR, "Exception: Unable to retrieve OP codes from redeemScript");
        }

        if (!fOPCodeSuccess)
            throw JSONRPCError(RPC_WALLET_ERROR, "Failure: Unable to retrieve OP codes from redeemScript. Redeemscript was not found in wallet.");

        // We need to determine max inputs; Max ser size we will use is 15000 which is 30000 hex size.
        // Not adding the vout of 37 bytes here since it must be subtracted from both side of equation to balance.
        nBase = (38 + ((74 * vOpCodes[0]) + 2) + ((int)nRedeemScriptSize + 4));
        dEqResult = (15000 - 37) / (double)nBase;

        // Round up
        int nEqMaxInputs = std::ceil(dEqResult);

        if (nMaxInputs == 0 || nMaxInputs > nEqMaxInputs)
            nMaxInputs = nEqMaxInputs;

        CBlockIndex* pblkindex = GRC::BlockFinder::FindByHeight((nBlockStart - 1));

        if (!pblkindex)
            throw JSONRPCError(RPC_PARSE_ERROR, "Block not found");

        bool fComplete = false;

        while (pblkindex->nHeight < nBlockEnd)
        {
            if (fComplete)
                break;

            pblkindex = pblkindex->pnext;
            nBlockCurrent = pblkindex->nHeight;

            CBlock block;

            if (!ReadBlockFromDisk(block, pblkindex, Params().GetConsensus()))
                throw JSONRPCError(RPC_PARSE_ERROR, "Unable to read block from disk!");

            for (unsigned int i = 1; i < block.vtx.size(); i++)
            {
                if (fComplete)
                    break;

                // Load Transaction
                CTransaction tx;
                CTxDB txdb("r");
                CTxIndex txindex;
                uint256 hash;

                hash = block.vtx[i].GetHash();

                // In case a fail here we can just continue though it shouldn't happen
                if (!ReadTxFromDisk(tx, txdb, COutPoint(hash, 0), txindex))
                    continue;

                // Extract the address from the transaction
                for (unsigned int j = 0; j < tx.vout.size(); j++)
                {
                    if (fComplete)
                        break;

                    const CTxOut& txout = tx.vout[j];
                    CTxDestination txaddress;

                    // Pass failures here though we shouldn't have any failures
                    if (!ExtractDestination(txout.scriptPubKey, txaddress))
                        continue;

                    // If we found a match to multisig address do our work
                    if (txaddress == Address)
                    {
                        // Check if this output is already spent
                        COutPoint dummy = COutPoint(tx.GetHash(), j);

                        // This is spent so move along
                        if (!txindex.vSpent[dummy.n].IsNull())
                            continue;

                        // Check if the value exceeds the max-grc range we requested
                        if (nMaxValue != 0 && txout.nValue > nMaxValue)
                            continue;

                        // Add to our input list
                        umultimapInputs.insert(std::make_pair(txout.nValue, std::make_pair(tx.GetHash(), j)));

                        // shouldn't ever surpass this but let's just be safe!
                        if (umultimapInputs.size() >= (unsigned int) nMaxInputs)
                            fComplete = true;
                    }
                }
            }
        }
    }

    if (umultimapInputs.empty())
        throw JSONRPCError(RPC_INVALID_REQUEST, "Search resulted in no results");

    // Parse the inputs and make a raw transaction
    CMutableTransaction rawtx;
    CAmount nTotal = 0;

    // Inputs
    for (const auto& inputs : umultimapInputs)
    {
        nTotal += inputs.first;

        CTxIn in(COutPoint(inputs.second.first, inputs.second.second));

        rawtx.vin.push_back(in);
    }

    CAmount nFee = 0;
    CAmount nMinFee = 0;
    CAmount nTxFee = 0;
    CAmount nOutput = 0;
    int64_t nInputs = umultimapInputs.size();
    // Add vout to the nBase amount
    int64_t nBytes = (nBase * nInputs) + 37;
    nMinFee = GetMinFee(CTransaction(rawtx), 1000, GMF_SEND, nBytes);
    nFee = nTransactionFee * (1 + nBytes / 1000);
    nTxFee = std::max(nMinFee, nFee);
    nOutput = nTotal - nTxFee;
    std::string sHash = "";

    // Make the output
    CScript scriptPubKey;

    scriptPubKey.SetDestination(Address);

    CTxOut out(nOutput, scriptPubKey);

    rawtx.vout.push_back(out);

    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);

    ss << rawtx;

    sHash = HexStr(ss);
    std::string sMultisigtype = ToString(vOpCodes[0]);
    sMultisigtype.append("_of_");
    sMultisigtype.append(ToString(vOpCodes[1]));

    result.pushKV("multi_sig_type", sMultisigtype);
    result.pushKV("block_start", nBlockStart);
    result.pushKV("block_end", nBlockEnd);
    // Let rpc caller know this was the last block we were in especially if the target amount of inputs was met before end block
    result.pushKV("last_block_checked", nBlockCurrent);
    result.pushKV("number_of_inputs", nInputs);
    result.pushKV("maximum_possible_inputs", nMaxInputs);
    result.pushKV("total_grc_in", ValueFromAmount(nTotal));
    result.pushKV("fee", nTxFee);
    result.pushKV("output_amount", ValueFromAmount(nOutput));
    result.pushKV("estimated_signed_hex_size", (nBytes * 2));
    result.pushKV("estimated_signed_binary_size", nBytes);
    result.pushKV("rawtx", sHash);

    return result;
}

static const RPCHelpMan scanforunspent_help{
    "scanforunspent",
    "Search a block range for a specified address with unspent UTXOs and display them as JSON,\n"
    "with the option of exporting to a file.\n"
    "\n"
    "The export and type arguments must be supplied together (4-argument form is rejected).",
    {
        {"address", RPCArg::Type::STR, RPCArg::Optional::NO, "Multi-signature address."},
        {"block_start", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block number to start search from."},
        {"block_end", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block number to end search on."},
        {"export", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, export results to a file in backup-dir/rpc as multisigaddress-datetime.<type>."},
        {"type", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Export file type: \"xml\", \"txt\", or \"json\". Required when export is true."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Scan result detail; see source for the exact shape."}}},
    RPCExamples{
        HelpExampleCli("scanforunspent", "\"<ms_address>\" 1000000 1100000") +
        HelpExampleCli("scanforunspent", "\"<ms_address>\" 1000000 1100000 true json") +
        HelpExampleRpc("scanforunspent", "\"<ms_address>\", 1000000, 1100000, true, \"json\"")},
};
const RPCHelpMan& scanforunspent_helpman() { return scanforunspent_help; }

UniValue scanforunspent(const UniValue& params)
{
    // Preserve the legacy "either 3 or 5 args (4 rejected)" pattern: the dispatcher's
    // IsValidNumArgs check allows 3..5 (declared in the helpman), and a body-level check
    // rejects size==4 since params[4] is read whenever params.size() > 3.
    if (params.size() == 4)
        throw runtime_error(scanforunspent_helpman().ToString());

    // Parameters
    bool fExport = false;

    std::string sAddress = params[0].get_str();
    int nBlockStart = params[1].get_int();
    int nBlockEnd = params[2].get_int();
    int nType = 0;

    if (params.size() > 3)
    {
        fExport = params[3].get_bool();

        if (params[4].get_str() == "xml")
            nType = 0;

        else if (params[4].get_str() == "txt")
            nType = 1;

        else if (params[4].get_str() == "json")
            nType = 2;

        else
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid export type");
    }

    // Parameter Sanity Check
    {
        LOCK(cs_main);
        if (nBlockStart < 1 || nBlockStart > nBestHeight || nBlockStart > nBlockEnd)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid block-start");

        if (nBlockEnd < 1 || nBlockEnd > nBestHeight || nBlockEnd <= nBlockStart)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid block-end");
    }

    CTxDestination Address = DecodeDestination(sAddress);

    if (!IsValidDestination(Address))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid Gridcoin Address");

    // Store as: TXID, VOUT, nValue, nHeight
    std::vector<std::pair<std::pair<uint256, unsigned int>, std::pair<int64_t, int>>> Multisig;

    {
        LOCK(cs_main);

        CBlockIndex* pblkindex = GRC::BlockFinder::FindByHeight((nBlockStart - 1));

        if (!pblkindex)
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");

        while (pblkindex->nHeight < nBlockEnd)
        {
            pblkindex = pblkindex->pnext;

            CBlock block;

            if (!ReadBlockFromDisk(block, pblkindex, Params().GetConsensus()))
                throw JSONRPCError(RPC_PARSE_ERROR, "Unable to read block from disk!");

            for (unsigned int i = 1; i < block.vtx.size(); i++)
            {
                // Load Transaction
                CTransaction tx;
                CTxDB txdb("r");
                CTxIndex txindex;
                uint256 hash;

                hash = block.vtx[i].GetHash();

                // In case a fail here we can just continue though it shouldn't happen
                if (!ReadTxFromDisk(tx, txdb, COutPoint(hash, 0), txindex))
                    continue;

                // Extract the address from the transaction
                for (unsigned int j = 0; j < tx.vout.size(); j++)
                {
                    const CTxOut& txout = tx.vout[j];
                    CTxDestination txaddress;

                    // Pass failures here though we shouldn't have any failures
                    if (!ExtractDestination(txout.scriptPubKey, txaddress))
                        continue;

                    // If we found a match to multisig address do our work
                    if (txaddress == Address)
                    {
                        // Check if this output is already spent
                        COutPoint dummy = COutPoint(tx.GetHash(), j);

                        // This is spent so move along
                        if (!txindex.vSpent[dummy.n].IsNull())
                            continue;

                        // Add to vector
                        Multisig.push_back(std::make_pair(std::make_pair(tx.GetHash(), j), std::make_pair(txout.nValue, pblkindex->nHeight)));
                    }
                }
            }
        }
    }

    UniValue result(UniValue::VARR);
    UniValue res(UniValue::VOBJ);
    UniValue txres(UniValue::VARR);

    res.pushKV("Block Start", nBlockStart);
    res.pushKV("Block End", nBlockEnd);
    // Check the end results
    if (Multisig.empty())
        res.pushKV("Result", "No utxos found in specified range");

    else
    {
        std::stringstream exportoutput;
        std::string spacing = "  ";

        if (fExport)
        {
            if (nType == 0)
                exportoutput << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<id>\n";

            else if (nType == 1)
                exportoutput << "TXID / VOUT / Value / HEIGHT\n";

        }

        int nCount = 0;
        int64_t nValue = 0;

        // Process the map
        for (const auto& data : Multisig)
        {
            nCount++;

            nValue += data.second.first;

            UniValue txdata(UniValue::VOBJ);

            txdata.pushKV("txid", data.first.first.ToString());
            txdata.pushKV("vout", (int)data.first.second);
            txdata.pushKV("value", ValueFromAmount(data.second.first));
            txdata.pushKV("height", data.second.second);

            txres.push_back(txdata);
            // Parse into type file here

            if (fExport)
            {
                if (nType == 0)
                {
                    exportoutput << spacing << "<tx id=\"" << nCount << "\">\n";
                    exportoutput << spacing << spacing << "<txid>" << data.first.first.ToString() << "</txid>\n";
                    exportoutput << spacing << spacing << "<vout>" << data.first.second << "</vout>\n";
                    exportoutput << spacing << spacing << "<value>" << std::fixed << setprecision(8) << data.second.first / (double)COIN << "</value>\n";
                    exportoutput << spacing << spacing << "<height>" << data.second.second << "</height>\n";
                    exportoutput << spacing << "</tx>\n";
                }

                else if (nType == 1)
                    exportoutput << data.first.first.ToString() << " / " << data.first.second << " / " << std::fixed << setprecision(8) << data.second.first / (double)COIN << " / " << data.second.second << "\n";
            }
        }

        res.pushKV("Block Start", nBlockStart);
        res.pushKV("Block End", nBlockEnd);
        res.pushKV("Total UTXO Count", nCount);
        res.pushKV("Total Value", ValueFromAmount(nValue));

        if (fExport)
        {
            // Complete xml file if its xml
            if (nType == 0)
                exportoutput << "</id>\n";

            fsbridge::ofstream dataout;

            // We will place this in wallet backups as a safer location then in main data directory
            fs::path exportpath;

            std::string exportfile = params[0].get_str() + "-" + std::string(FormatISO8601DateTimeDashSep(GetTime()))
                    + "." + params[4].get_str();

            std::string backupdir = gArgs.GetArg("-backupdir", "");

            if (backupdir.empty())
                exportpath = GetDataDir() / "walletbackups" / "rpc" / exportfile;

            else
                exportpath = fs::path(backupdir) / exportfile;

            fs::create_directory(exportpath.parent_path());

            dataout.open(exportpath);

            if (!dataout)
            {
                res.pushKV("Export failed", "Failed to open stream for export file");

                fExport = false;
            }

            else
            {
                if (nType == 0 || nType == 1)
                {
                    const std::string& out = exportoutput.str();

                    dataout << out;
                }

                else
                    dataout << txres.write(2);

                dataout.close();
            }

        }
    }

    if (!txres.empty())
        result.push_back(txres);

    result.push_back(res);

    return result;
}

static const RPCHelpMan createrawtransaction_help{
    "createrawtransaction",
    "Create a transaction spending the given inputs and creating new outputs.\n"
    "Outputs can be addresses or data. Returns hex-encoded raw transaction.\n"
    "Note that the transaction's inputs are not signed, and it is not stored in the wallet\n"
    "or transmitted to the network.",
    {
        {"inputs", RPCArg::Type::ARR, RPCArg::Optional::NO,
            "A JSON array of input objects.",
            {
                {"", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "An input",
                    {
                        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The transaction id."},
                        {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "The output number."},
                    }},
            }},
        {"outputs", RPCArg::Type::OBJ, RPCArg::Optional::NO,
            "A JSON object whose keys are Gridcoin addresses (values: GRC amount) or the special key \"data\" "
            "with a hex-encoded value.",
            {
                {"address", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED, "GRC amount to send to this address."},
                {"data", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "Hex-encoded data for an OP_RETURN output."},
            }},
    },
    RPCResult{RPCResult::Type::STR_HEX, "", "Hex-encoded serialized raw transaction."},
    RPCExamples{
        HelpExampleCli("createrawtransaction",
            "\"[{\\\"txid\\\":\\\"<txid>\\\",\\\"vout\\\":0}]\" \"{\\\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\\\":0.01}\"") +
        HelpExampleRpc("createrawtransaction",
            "[{\"txid\":\"<txid>\",\"vout\":0}], {\"SBMNrHuBvrbGTwqCnZHZhQpsbTyYYmY2Dz\":0.01}")},
};
const RPCHelpMan& createrawtransaction_helpman() { return createrawtransaction_help; }

UniValue createrawtransaction(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VARR, UniValue::VOBJ });

    UniValue inputs = params[0].get_array();
    UniValue sendTo = params[1].get_obj();

    CMutableTransaction rawTx;

    for (unsigned int idx = 0; idx<inputs.size(); idx++)
    {
        const UniValue& input = inputs[idx];
        const UniValue& o = input.get_obj();

        UniValue txid_v = find_value(o, "txid");
        if (!txid_v.isStr())
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid parameter, missing txid key");
        string txid = txid_v.get_str();
        if (!IsHex(txid))
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid parameter, expected hex txid");

        UniValue vout_v = find_value(o, "vout");
        if (!vout_v.isNum())
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid parameter, missing vout key");
        int nOutput = vout_v.get_int();
        if (nOutput < 0)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid parameter, vout must be positive");

        CTxIn in(COutPoint(uint256S(txid), nOutput));
        rawTx.vin.push_back(in);
    }

    set<CTxDestination> setAddress;
    vector<string> addrList = sendTo.getKeys();
    for (auto const& name_: addrList)
    {
        if (name_ == "data")
        {
            std::vector<unsigned char> data = ParseHexV(sendTo[name_],"Data");
            CTxOut out(0, CScript() << OP_RETURN << data);
            rawTx.vout.push_back(out);
        }
        else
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

            CTxOut out(nAmount, scriptPubKey);
            rawTx.vout.push_back(out);
        }
    }

    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << rawTx;
    return HexStr(ss);
}

static const RPCHelpMan fundrawtransaction_help{
    "fundrawtransaction",
    "Add inputs to a transaction until it has enough in value to meet its out value.\n"
    "This will not modify existing inputs, and will add one change output to the outputs.\n"
    "The inputs added will not be signed; use signrawtransaction for that.\n"
    "\n"
    "Note: The transaction must have no existing inputs. Unlike Bitcoin Core's fundrawtransaction,\n"
    "this command does not yet support adding funds to a transaction that already has inputs.\n"
    "\n"
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"hexstring", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex string of the raw transaction."},
        {"options", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "",
            {
                {"changeAddress", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "Address to receive the change."},
                {"changePosition", RPCArg::Type::NUM, RPCArg::Optional::OMITTED, "Index of the change output."},
                {"includeWatching", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
                    "Also select inputs which are watch-only. Default: false."},
            }},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "hex", "The resulting raw transaction."},
            {RPCResult::Type::STR_AMOUNT, "fee", "Fee in GRC the resulting transaction pays."},
            {RPCResult::Type::NUM, "changepos", "Position of the added change output, or -1."},
        }},
    RPCExamples{
        HelpExampleCli("fundrawtransaction", "\"<hex>\"") +
        HelpExampleRpc("fundrawtransaction", "\"<hex>\"")},
};
const RPCHelpMan& fundrawtransaction_helpman() { return fundrawtransaction_help; }

UniValue fundrawtransaction(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR });

    // parse hex string from parameter
    vector<unsigned char> txData(ParseHex(params[0].get_str()));
    CDataStream ssData(txData, SER_NETWORK, PROTOCOL_VERSION);
    CTransaction tx;
    try {
        ssData >> tx;
    }
    catch (std::exception& e) {
        throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "TX decode failed");
    }

    if (tx.vout.size() == 0)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "TX must have at least one output");

    // Unlike Bitcoin Core, we don't yet support funding transactions that
    // already have inputs, since computing their value requires UTXO lookups.
    if (tx.vin.size() > 0)
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            "fundrawtransaction does not yet support transactions with existing inputs. "
            "Use createrawtransaction with outputs only.");

    // Parse options
    CCoinControl coinControl;
    int changePosition = -1;
    bool includeWatching = false;

    if (params.size() > 1 && !params[1].isNull())
    {
        RPCTypeCheck({ params[1] }, { UniValue::VOBJ });
        UniValue options = params[1].get_obj();

        UniValue changeAddressValue = find_value(options, "changeAddress");
        if (!changeAddressValue.isNull())
        {
            CTxDestination dest = DecodeDestination(changeAddressValue.get_str());
            if (!IsValidDestination(dest))
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "changeAddress must be a valid Gridcoin address");
            coinControl.destChange = dest;
        }

        UniValue changePosValue = find_value(options, "changePosition");
        if (!changePosValue.isNull())
        {
            changePosition = changePosValue.get_int();
            if (changePosition < 0)
                throw JSONRPCError(RPC_INVALID_PARAMETER, "changePosition must be >= 0");
        }

        UniValue includeWatchingValue = find_value(options, "includeWatching");
        if (!includeWatchingValue.isNull())
        {
            if (!includeWatchingValue.isBool())
                throw JSONRPCError(RPC_INVALID_PARAMETER, "includeWatching must be a boolean");
            includeWatching = includeWatchingValue.get_bool();
        }
    }

    coinControl.fAllowWatchOnly = includeWatching;

    LOCK2(cs_main, pwalletMain->cs_wallet);
    EnsureWalletIsUnlocked();

    int64_t nFeeOut = 0;
    int nChangePosOut = -1;
    string strFailReason;

    if (!pwalletMain->FundTransaction(tx, nFeeOut, nChangePosOut, strFailReason, &coinControl))
        throw JSONRPCError(RPC_WALLET_ERROR, strFailReason);

    // If user requested a specific change position, move change output there.
    // Post-F3 CTransaction fields are const, so operate on a CMutableTransaction
    // copy and reassign.
    if (changePosition >= 0 && nChangePosOut >= 0 && changePosition != nChangePosOut)
    {
        if (changePosition >= (int)tx.vout.size())
            throw JSONRPCError(RPC_INVALID_PARAMETER, "changePosition out of bounds");

        CMutableTransaction mtx(tx);
        CTxOut changeOut = mtx.vout[nChangePosOut];
        mtx.vout.erase(mtx.vout.begin() + nChangePosOut);
        mtx.vout.insert(mtx.vout.begin() + changePosition, changeOut);
        tx = CTransaction(std::move(mtx));
        nChangePosOut = changePosition;
    }

    UniValue result(UniValue::VOBJ);
    CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
    ssTx << tx;
    result.pushKV("hex", HexStr(ssTx));
    result.pushKV("fee", ValueFromAmount(nFeeOut));
    result.pushKV("changepos", nChangePosOut);

    return result;
}

static const RPCHelpMan decoderawtransaction_help{
    "decoderawtransaction",
    "Return a JSON object representing the serialized, hex-encoded transaction.",
    {
        {"hex_string", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex-encoded transaction data."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Decoded transaction detail; same shape as TxToJSON."}}},
    RPCExamples{
        HelpExampleCli("decoderawtransaction", "\"<hex>\"") +
        HelpExampleRpc("decoderawtransaction", "\"<hex>\"")},
};
const RPCHelpMan& decoderawtransaction_helpman() { return decoderawtransaction_help; }

UniValue decoderawtransaction(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR });

    vector<unsigned char> txData(ParseHex(params[0].get_str()));

    LOCK(cs_main);

    CDataStream ssData(txData, SER_NETWORK, PROTOCOL_VERSION);
    CTransaction tx;
    try {
        ssData >> tx;
    }
    catch (std::exception &e) {
        throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "TX decode failed");
    }

    UniValue result(UniValue::VOBJ);
    TxToJSON(tx, uint256(), result);

    return result;
}

static const RPCHelpMan decodescript_help{
    "decodescript",
    "Decode a hex-encoded script.",
    {
        {"hex_string", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex-encoded script data (empty is allowed)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Script detail and (when applicable) HTLC analysis; see source."}}},
    RPCExamples{
        HelpExampleCli("decodescript", "\"<hex>\"") +
        HelpExampleRpc("decodescript", "\"<hex>\"")},
};
const RPCHelpMan& decodescript_helpman() { return decodescript_help; }

UniValue decodescript(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR });

    UniValue r(UniValue::VOBJ);
    CScript script;
    if (params[0].get_str().size() > 0){
        vector<unsigned char> scriptData(ParseHexV(params[0], "argument"));
        script = CScript(scriptData.begin(), scriptData.end());
    } else {
        // Empty scripts are valid
    }
    ScriptPubKeyToJSON(script, r, false);

    // Detect HTLC scripts
    vector<unsigned char> htlc_hash;
    CPubKey htlc_receiver, htlc_sender;
    int64_t htlc_timeout;
    HTLCForm htlc_form;
    if (ParseHTLCScript(script, htlc_hash, htlc_receiver, htlc_sender, htlc_timeout, htlc_form)) {
        UniValue htlc(UniValue::VOBJ);
        htlc.pushKV("hash", HexStr(htlc_hash));
        htlc.pushKV("receiver_pubkey", HexStr(htlc_receiver));
        htlc.pushKV("sender_pubkey", HexStr(htlc_sender));
        htlc.pushKV("timeout", htlc_timeout);

        // A contract in the earlier form takes a preimage of any size, so it has no size to show.
        if (htlc_form == HTLCForm::SECRET_32) {
            htlc.pushKV("preimage_size", static_cast<int64_t>(HTLC_PREIMAGE_SIZE));
        }

        r.pushKV("htlc", htlc);
    }

    r.pushKV("p2sh", EncodeDestination(script.GetID()));
    return r;
}

// Shared helper for signrawtransactionwithkey, signrawtransactionwithwallet,
// and the deprecated signrawtransaction.
static UniValue SignRawTransactionHelper(const string& hexTx,
                                         const UniValue& prevTxsUnival,
                                         const CKeyStore& keystore,
                                         const string& strHashType)
{
    vector<unsigned char> txData(ParseHex(hexTx));
    CDataStream ssData(txData, SER_NETWORK, PROTOCOL_VERSION);
    vector<CTransaction> txVariants;
    while (!ssData.empty())
    {
        try {
            CTransaction tx;
            ssData >> tx;
            txVariants.push_back(tx);
        }
        catch (std::exception &e) {
            throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "TX decode failed");
        }
    }

    if (txVariants.empty())
        throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "Missing transaction");

    // mergedTx will end up with all the signatures; it
    // starts as a clone of the rawtx:
    CMutableTransaction mergedTx(txVariants[0]);
    bool fComplete = true;

    // Fetch previous transactions (inputs):
    map<COutPoint, CScript> mapPrevOut;
    for (unsigned int i = 0; i < mergedTx.vin.size(); i++)
    {
        CMutableTransaction tempTx;
        MapPrevTx mapPrevTx;
        CTxDB txdb("r");
        map<uint256, CTxIndex> unused;
        bool fInvalid;

        // FetchInputs aborts on failure, so we go one at a time.
        tempTx.vin.push_back(mergedTx.vin[i]);
        CValidationState fetch_state;
        CTransaction tempTxConst(tempTx);
        FetchInputs(tempTxConst, fetch_state, txdb, unused, false, false, mapPrevTx, fInvalid);

        // Copy results into mapPrevOut:
        for (auto const& txin : tempTx.vin)
        {
            const uint256& prevHash = txin.prevout.hash;
            if (mapPrevTx.count(prevHash) && mapPrevTx[prevHash].second.vout.size()>txin.prevout.n)
                mapPrevOut[txin.prevout] = mapPrevTx[prevHash].second.vout[txin.prevout.n].scriptPubKey;
        }
    }

    // Add previous txouts given in the RPC call:
    if (!prevTxsUnival.isNull())
    {
        UniValue prevTxs = prevTxsUnival.get_array();
        for (unsigned int idx = 0; idx < prevTxs.size(); idx++)
        {
            const UniValue&p = prevTxs[idx];
            if (!p.isObject())
                throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "expected object with {\"txid'\",\"vout\",\"scriptPubKey\"}");

            UniValue prevOut = p.get_obj();

            RPCTypeCheckObj(prevOut, {
                { "txid", UniValue::VSTR },
                { "vout", UniValue::VNUM },
                { "scriptPubKey", UniValue::VSTR },
            });

            string txidHex = find_value(prevOut, "txid").get_str();
            if (!IsHex(txidHex))
                throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "txid must be hexadecimal");
            uint256 txid;
            txid.SetHex(txidHex);

            int nOut = find_value(prevOut, "vout").get_int();
            if (nOut < 0)
                throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "vout must be positive");

            string pkHex = find_value(prevOut, "scriptPubKey").get_str();
            if (!IsHex(pkHex))
                throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "scriptPubKey must be hexadecimal");
            vector<unsigned char> pkData(ParseHex(pkHex));
            CScript scriptPubKey(pkData.begin(), pkData.end());

            COutPoint outpoint(txid, nOut);
            if (mapPrevOut.count(outpoint))
            {
                // Complain if scriptPubKey doesn't match
                if (mapPrevOut[outpoint] != scriptPubKey)
                {
                    string err("Previous output scriptPubKey mismatch:\n");
                    err = err + mapPrevOut[outpoint].ToString() + "\nvs:\n"+
                        scriptPubKey.ToString();
                    throw JSONRPCError(RPC_DESERIALIZATION_ERROR, err);
                }
            }
            else
                mapPrevOut[outpoint] = scriptPubKey;
        }
    }

    // Parse sighash type
    int nHashType = SIGHASH_ALL;
    if (!strHashType.empty())
    {
        static std::map<std::string, int> mapSigHashValues = {
            { "ALL"                , SIGHASH_ALL                           },
            { "ALL|ANYONECANPAY"   , SIGHASH_ALL | SIGHASH_ANYONECANPAY    },
            { "NONE"               , SIGHASH_NONE                          },
            { "NONE|ANYONECANPAY"  , SIGHASH_NONE | SIGHASH_ANYONECANPAY   },
            { "SINGLE"             , SIGHASH_SINGLE                        },
            { "SINGLE|ANYONECANPAY", SIGHASH_SINGLE | SIGHASH_ANYONECANPAY },
        };

        if (mapSigHashValues.count(strHashType))
            nHashType = mapSigHashValues[strHashType];
        else
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid sighash param");
    }

    bool fHashSingle = ((nHashType & ~SIGHASH_ANYONECANPAY) == SIGHASH_SINGLE);

    // Sign what we can:
    for (unsigned int i = 0; i < mergedTx.vin.size(); i++)
    {
        CTxIn& txin = mergedTx.vin[i];
        if (mapPrevOut.count(txin.prevout) == 0)
        {
            fComplete = false;
            continue;
        }
        const CScript& prevPubKey = mapPrevOut[txin.prevout];

        txin.scriptSig.clear();
        SignatureData sigdata;
        // Only sign SIGHASH_SINGLE if there's a corresponding output:
        if (!fHashSingle || (i < mergedTx.vout.size()))
        {
            MutableTransactionSignatureCreator creator(mergedTx, i, nHashType);
            ProduceSignature(keystore, creator, prevPubKey, sigdata);
        }
        UpdateInput(txin, sigdata);

        // ... and merge in other signatures:
        for (auto const& txv : txVariants)
        {
            txin.scriptSig = CombineSignatures(prevPubKey, mergedTx, i, txin.scriptSig, txv.vin[i].scriptSig);
        }
        if (!VerifyScript(txin.scriptSig, prevPubKey, STANDARD_SCRIPT_VERIFY_FLAGS, mergedTx, i))
            fComplete = false;
    }

    UniValue result(UniValue::VOBJ);
    CDataStream ssTx(SER_NETWORK, PROTOCOL_VERSION);
    ssTx << mergedTx;
    result.pushKV("hex", HexStr(ssTx));
    result.pushKV("complete", fComplete);

    return result;
}

static const RPCHelpMan signrawtransactionwithkey_help{
    "signrawtransactionwithkey",
    "Sign inputs for a raw (serialized, hex-encoded) transaction using the provided private keys.\n"
    "The second argument is an array of base58-encoded private keys that will be the only keys used to sign.",
    {
        {"hexstring", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The transaction hex string."},
        {"privkeys", RPCArg::Type::ARR, RPCArg::Optional::NO,
            "A JSON array of base58-encoded private keys for signing.",
            {{"privatekey", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "A private key."}}},
        {"prevtxs", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
            "JSON array of previous dependent transaction outputs.",
            {
                {"", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "",
                    {
                        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Transaction id."},
                        {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Output number."},
                        {"scriptPubKey", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex-encoded script."},
                    }},
            }},
        {"sighashtype", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Signature hash type. One of: ALL, NONE, SINGLE, ALL|ANYONECANPAY, NONE|ANYONECANPAY, "
            "SINGLE|ANYONECANPAY (default: ALL)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "hex", "Hex-encoded raw transaction with signature(s)."},
            {RPCResult::Type::BOOL, "complete", "True if the transaction has a complete set of signatures."},
        }},
    RPCExamples{
        HelpExampleCli("signrawtransactionwithkey", "\"<hex>\" \"[\\\"<wif>\\\"]\"") +
        HelpExampleRpc("signrawtransactionwithkey", "\"<hex>\", [\"<wif>\"]")},
};
const RPCHelpMan& signrawtransactionwithkey_helpman() { return signrawtransactionwithkey_help; }

UniValue signrawtransactionwithkey(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR, UniValue::VARR, UniValue::VARR, UniValue::VSTR }, true);

    LOCK(cs_main);

    // Build temporary keystore from provided private keys
    CBasicKeyStore tempKeystore;
    UniValue keys = params[1].get_array();
    for (unsigned int idx = 0; idx < keys.size(); idx++)
    {
        UniValue k = keys[idx];
        CKey key = DecodeSecret(k.get_str());
        if (!key.IsValid()) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid private key");
        }
        tempKeystore.AddKey(key);
    }

    UniValue prevTxs = (params.size() > 2 && !params[2].isNull()) ? params[2] : UniValue();
    string strHashType = (params.size() > 3 && !params[3].isNull()) ? params[3].get_str() : "";

    return SignRawTransactionHelper(params[0].get_str(), prevTxs, tempKeystore, strHashType);
}

static const RPCHelpMan signrawtransactionwithwallet_help{
    "signrawtransactionwithwallet",
    "Sign inputs for a raw (serialized, hex-encoded) transaction using wallet keys.\n"
    "\n"
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"hexstring", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The transaction hex string."},
        {"prevtxs", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
            "JSON array of previous dependent transaction outputs.",
            {
                {"", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "",
                    {
                        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Transaction id."},
                        {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Output number."},
                        {"scriptPubKey", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex-encoded script."},
                    }},
            }},
        {"sighashtype", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Signature hash type. One of: ALL, NONE, SINGLE, ALL|ANYONECANPAY, NONE|ANYONECANPAY, "
            "SINGLE|ANYONECANPAY (default: ALL)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "hex", "Hex-encoded raw transaction with signature(s)."},
            {RPCResult::Type::BOOL, "complete", "True if the transaction has a complete set of signatures."},
        }},
    RPCExamples{
        HelpExampleCli("signrawtransactionwithwallet", "\"<hex>\"") +
        HelpExampleRpc("signrawtransactionwithwallet", "\"<hex>\"")},
};
const RPCHelpMan& signrawtransactionwithwallet_helpman() { return signrawtransactionwithwallet_help; }

UniValue signrawtransactionwithwallet(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR, UniValue::VARR, UniValue::VSTR }, true);

    LOCK2(cs_main, pwalletMain->cs_wallet);
    EnsureWalletIsUnlocked();

    UniValue prevTxs = (params.size() > 1 && !params[1].isNull()) ? params[1] : UniValue();
    string strHashType = (params.size() > 2 && !params[2].isNull()) ? params[2].get_str() : "";

    return SignRawTransactionHelper(params[0].get_str(), prevTxs, *pwalletMain, strHashType);
}

static const RPCHelpMan signrawtransaction_help{
    "signrawtransaction",
    "DEPRECATED. Sign inputs for a raw (serialized, hex-encoded) transaction.\n"
    "Use signrawtransactionwithkey or signrawtransactionwithwallet instead.\n"
    "\n"
    "If the optional private-keys array is provided, those are the only keys used to sign;\n"
    "otherwise the wallet's keys are used.\n"
    "\n"
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"hexstring", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The transaction hex string."},
        {"prevtxs", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
            "JSON array of previous dependent transaction outputs (may be null).",
            {
                {"", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "",
                    {
                        {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Transaction id."},
                        {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Output number."},
                        {"scriptPubKey", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex-encoded script."},
                    }},
            }},
        {"privkeys", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
            "JSON array of base58-encoded private keys for signing (may be null).",
            {{"privatekey", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "A private key."}}},
        {"sighashtype", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Signature hash type. One of: ALL, NONE, SINGLE, ALL|ANYONECANPAY, NONE|ANYONECANPAY, "
            "SINGLE|ANYONECANPAY (default: ALL)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "hex", "Hex-encoded raw transaction with signature(s)."},
            {RPCResult::Type::BOOL, "complete", "True if the transaction has a complete set of signatures."},
        }},
    RPCExamples{
        HelpExampleCli("signrawtransaction", "\"<hex>\"") +
        HelpExampleRpc("signrawtransaction", "\"<hex>\"")},
};
const RPCHelpMan& signrawtransaction_helpman() { return signrawtransaction_help; }

UniValue signrawtransaction(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR, UniValue::VARR, UniValue::VARR, UniValue::VSTR }, true);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    // Determine keystore: explicit keys or wallet
    UniValue prevTxs = (params.size() > 1 && !params[1].isNull()) ? params[1] : UniValue();
    string strHashType = (params.size() > 3 && !params[3].isNull()) ? params[3].get_str() : "";

    if (params.size() > 2 && !params[2].isNull())
    {
        CBasicKeyStore tempKeystore;
        UniValue keys = params[2].get_array();
        for (unsigned int idx = 0; idx < keys.size(); idx++)
        {
            UniValue k = keys[idx];
            CKey key = DecodeSecret(k.get_str());
            if (!key.IsValid()) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid private key");
            }
            tempKeystore.AddKey(key);
        }
        return SignRawTransactionHelper(params[0].get_str(), prevTxs, tempKeystore, strHashType);
    }
    else
    {
        EnsureWalletIsUnlocked();
        return SignRawTransactionHelper(params[0].get_str(), prevTxs, *pwalletMain, strHashType);
    }
}

static const RPCHelpMan sendrawtransaction_help{
    "sendrawtransaction",
    "Submit a raw (serialized, hex-encoded) transaction to the local node and network.",
    {
        {"hex_string", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hex-encoded transaction data."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "", "The transaction id."},
    RPCExamples{
        HelpExampleCli("sendrawtransaction", "\"<hex>\"") +
        HelpExampleRpc("sendrawtransaction", "\"<hex>\"")},
};
const RPCHelpMan& sendrawtransaction_helpman() { return sendrawtransaction_help; }

UniValue sendrawtransaction(const UniValue& params)
{
    RPCTypeCheck(params, { UniValue::VSTR });

    // Canonical lock order: cs_main -> cs_wallet, acquired as sequenced LOCKs
    // (rather than a LOCK2) so the analyzer sees the order at acquisition time.
    // cs_wallet is held for this RPC's own wallet work; AcceptToMemoryPool's
    // synchronous signal dispatch also takes cs_wallet recursively under
    // cs_main. The legacy cs_setpwalletRegistered hop is gone (issue #3030).
    // Declared before the guard so it announces after that guard releases: the
    // relay path takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391).
    DeferredRelay relay;

    LOCK(cs_main);
    LOCK(pwalletMain->cs_wallet);

    // parse hex string from parameter
    vector<unsigned char> txData(ParseHex(params[0].get_str()));
    CDataStream ssData(txData, SER_NETWORK, PROTOCOL_VERSION);
    CTransaction tx;

    // deserialize binary data stream
    try {
        ssData >> tx;
    }
    catch (std::exception &e) {
        throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "TX decode failed");
    }
    uint256 hashTx = tx.GetHash();

    // See if the transaction is already in a block
    // or in the memory pool:
    CTransaction existingTx;
    uint256 hashBlock;
    if (GetTransaction(hashTx, existingTx, hashBlock))
    {
        if (!hashBlock.IsNull())
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, string("transaction already in block ")+hashBlock.GetHex());
        // Not in block, but already in the memory pool; will drop
        // through to re-relay it.
    }
    else
    {
        // push to local node
        CValidationState state;
        if (!AcceptToMemoryPool(mempool, tx, state, nullptr))
            throw JSONRPCError(RPC_DESERIALIZATION_ERROR, "TX rejected");
    }
    relay.AddTransaction(tx, hashTx);

    // Locally originated via RPC: register for rebroadcast / restart persistence
    // (no-op if it did not enter the pool). See CTxMemPool::m_unbroadcast.
    mempool.AddUnbroadcast(hashTx);

    return hashTx.GetHex();
}

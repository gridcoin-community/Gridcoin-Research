// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "alert.h"
#include "chainparams.h"
#include "blockchain.h"
#include "wallet/wallet.h"
#include "gridcoin/pool.h"
#include "gridcoin/protocol.h"
#include "gridcoin/project.h"
#include "gridcoin/autogreylist.h"
#include "gridcoin/scraper/scraper_registry.h"
#include "gridcoin/sidestake.h"
#include "node/blockstorage.h"
#include "node/chainman.h"
#include "net_processing.h"
#include "txmempool.h"
#include <util/string.h>
#include <util/time.h>
#include "gridcoin/mrc.h"
#include "gridcoin/staking/chain_trust.h"
#include "gridcoin/support/block_finder.h"
#include "gridcoin/support/xml.h"
#include <rpc/util.h>

#include <univalue.h>
#include <stdexcept>

extern CCriticalSection cs_ConvergedScraperStatsCache;
extern ConvergedScraperStats ConvergedScraperStatsCache;

using namespace std;

extern UniValue MagnitudeReport(const GRC::Cpid cpid) EXCLUSIVE_LOCKS_REQUIRED(cs_main);
extern UniValue SuperblockReport(int lookback = 14, bool displaycontract = false, std::string cpid = "") EXCLUSIVE_LOCKS_REQUIRED(cs_main);
extern GRC::Superblock ScraperGetSuperblockContract(bool bStoreConvergedStats = false,
                                                    bool bContractDirectFromStatsUpdate = false,
                                                    bool bFromHousekeeping = false);
extern ScraperPendingBeaconMap GetPendingBeaconsForReport();
extern ScraperPendingBeaconMap GetVerifiedBeaconsForReport(bool from_global = false);
extern UniValue GetJSONVersionReport(const int64_t lookback, const bool full_version) EXCLUSIVE_LOCKS_REQUIRED(cs_main);
double CoinToDouble(double surrogate);
extern void TxToJSON(const CTransaction& tx, const uint256 hashBlock, UniValue& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_main);
UniValue ContractToJson(const GRC::Contract& contract);

UniValue MRCToJson(const GRC::MRC& mrc) {
    UniValue json(UniValue::VOBJ);

    json.pushKV("version", (int)mrc.m_version);

    json.pushKV("cpid", mrc.m_mining_id.ToString());
    json.pushKV("client_version", mrc.m_client_version);
    json.pushKV("organization", mrc.m_organization);

    json.pushKV("research_subsidy", ValueFromAmount(mrc.m_research_subsidy));
    json.pushKV("fee", ValueFromAmount(mrc.m_fee));

    json.pushKV("magnitude", mrc.m_magnitude);
    json.pushKV("magnitude_unit", mrc.m_magnitude_unit);

    json.pushKV("last_block_hash", mrc.m_last_block_hash.GetHex());
    json.pushKV("signature", EncodeBase64(mrc.m_signature.data(), mrc.m_signature.size()));

    return json;
}

UniValue ClaimToJson(const GRC::Claim& claim, CBlockIndex* pindex) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    UniValue json(UniValue::VOBJ);

    json.pushKV("version", (int)claim.m_version);
    json.pushKV("mining_id", claim.m_mining_id.ToString());
    json.pushKV("client_version", claim.m_client_version);
    json.pushKV("organization", claim.m_organization);

    json.pushKV("block_subsidy", ValueFromAmount(claim.m_block_subsidy));
    json.pushKV("research_subsidy", ValueFromAmount(claim.m_research_subsidy));

    // Version 11 blocks remove magnitude and magnitude unit from claims:
    if (pindex->nVersion >= 11) {
        json.pushKV("magnitude", pindex->Magnitude());
        json.pushKV("magnitude_unit", GRC::Tally::GetMagnitudeUnit(pindex));
    } else {
        json.pushKV("magnitude", claim.m_magnitude);
        json.pushKV("magnitude_unit", claim.m_magnitude_unit);
    }

    json.pushKV("m_mrc_tx_map_size", (uint64_t) claim.m_mrc_tx_map.size());
    UniValue mrcs(UniValue::VARR);
    if (claim.m_version >= 4) {
        CTxDB txdb("r");

        for (const auto& [_, tx_hash] : claim.m_mrc_tx_map) {
            CTxIndex txindex;
            if (!txdb.ReadTxIndex(tx_hash, txindex)) {
                continue;
            }

            CTransaction tx;
            if (!ReadTxFromDisk(tx, txindex.pos)) {
                continue;
            }

            for (const auto& contract : tx.GetContracts()) {
                if (contract.m_type != GRC::ContractType::MRC) {
                    continue;
                }

                mrcs.push_back(MRCToJson(contract.CopyPayloadAs<GRC::MRC>()));
            }
        }
    }

    json.pushKV("mrcs", mrcs);

    json.pushKV("signature", EncodeBase64(claim.m_signature.data(), claim.m_signature.size()));

    json.pushKV("quorum_hash", claim.m_quorum_hash.ToString());
    json.pushKV("quorum_address", claim.m_quorum_address);

    return json;
}

UniValue SuperblockToJson(const GRC::Superblock& superblock)
{
    UniValue magnitudes(UniValue::VOBJ);

    for (const auto& cpid_iter : superblock.m_cpids) {
        magnitudes.pushKV(cpid_iter.Cpid().ToString(), cpid_iter.Magnitude().Floating());
    }

    UniValue projects(UniValue::VOBJ);

    for (const auto& project_pair : superblock.m_projects) {
        UniValue project(UniValue::VOBJ);

        project.pushKV("average_rac", project_pair.second.m_average_rac);
        project.pushKV("rac", project_pair.second.m_rac);
        project.pushKV("total_credit", project_pair.second.m_total_credit);

        projects.pushKV(project_pair.first, project);
    }

    UniValue beacons(UniValue::VARR);

    for (const auto& key_id : superblock.m_verified_beacons.m_verified) {
        beacons.push_back(key_id.ToString());
    }

    UniValue project_greylist_status(UniValue::VARR);

    for (const auto& project : superblock.m_project_status.m_project_status) {
        UniValue status(UniValue::VOBJ);

        // construct a dummy project entry to use the status to string.
        auto dummy = GRC::ProjectEntry(GRC::ProjectEntry::CURRENT_VERSION, project.first, "foo", false, false, project.second, 0);

        status.pushKV("project", project.first);
        status.pushKV("status", dummy.StatusToString());

        project_greylist_status.push_back(status);
    }

    UniValue project_all_cpid_total_credits(UniValue::VARR);

    for (const auto& project : superblock.m_projects_all_cpids_total_credits.m_projects_all_cpid_total_credits) {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("project", project.first);
        entry.pushKV("all_cpid_total_credit", project.second);

        project_all_cpid_total_credits.push_back(entry);
    }

    UniValue json(UniValue::VOBJ);

    json.pushKV("version", (int)superblock.m_version);
    json.pushKV("magnitudes", magnitudes);
    json.pushKV("projects", projects);
    json.pushKV("beacons", beacons);
    json.pushKV("project_greylist_status", project_greylist_status);
    json.pushKV("project_all_cpid_total_credits", project_all_cpid_total_credits);

    return json;
}

UniValue SuperblockToJson(const GRC::SuperblockPtr& superblock)
{
    return SuperblockToJson(*superblock);
}

UniValue blockToJSON(const CBlock& block, CBlockIndex* blockindex, bool fPrintTransactionDetail) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    UniValue result(UniValue::VOBJ);

    result.pushKV("hash", block.GetHash().GetHex());

    const GRC::MintSummary mint = block.GetMint();

    CMerkleTx txGen(block.vtx[0]);
    txGen.SetMerkleBranch(&block);

    result.pushKV("confirmations", txGen.GetDepthInMainChain());
    result.pushKV("size", (int)::GetSerializeSize(block, SER_NETWORK, PROTOCOL_VERSION));
    result.pushKV("height", blockindex->nHeight);
    result.pushKV("version", block.nVersion);
    result.pushKV("merkleroot", block.hashMerkleRoot.GetHex());
    result.pushKV("mint", ValueFromAmount(mint.m_total));
    result.pushKV("MoneySupply", ValueFromAmount(blockindex->nMoneySupply));
    result.pushKV("time", block.GetBlockTime());
    result.pushKV("nonce", (uint64_t)block.nNonce);
    result.pushKV("bits", strprintf("%08x", block.nBits));
    result.pushKV("difficulty", GRC::GetDifficulty(blockindex));
    result.pushKV("blocktrust", leftTrim(blockindex->GetBlockTrust().GetHex(), '0'));
    result.pushKV("chaintrust", leftTrim(GetChainTrust(blockindex).GetHex(), '0'));

    if (blockindex->pprev)
        result.pushKV("previousblockhash", blockindex->pprev->GetBlockHash().GetHex());
    if (blockindex->pnext)
        result.pushKV("nextblockhash", blockindex->pnext->GetBlockHash().GetHex());

    const GRC::Claim& claim = block.GetClaim();

    std::string PoRNarr = "";
    if (blockindex->IsProofOfStake() && claim.HasResearchReward()) {
        PoRNarr = "proof-of-research";
    }

    result.pushKV("flags", strprintf("%s%s",
        blockindex->IsProofOfStake() ? "proof-of-stake" : "proof-of-work",
        blockindex->GeneratedStakeModifier()? " stake-modifier": "") + " " + PoRNarr);

    result.pushKV("proofhash", blockindex->hashProof.GetHex());
    result.pushKV("entropybit", (int)blockindex->GetStakeEntropyBit());
    result.pushKV("modifier", strprintf("%016" PRIx64, blockindex->nStakeModifier));

    UniValue txinfo(UniValue::VARR);

    for (auto const& tx : block.vtx)
    {
        if (fPrintTransactionDetail)
        {
            UniValue entry(UniValue::VOBJ);

            entry.pushKV("txid", tx.GetHash().GetHex());
            TxToJSON(tx, uint256(), entry);

            txinfo.push_back(entry);
        }
        else
            txinfo.push_back(tx.GetHash().GetHex());
    }

    result.pushKV("tx", txinfo);

    if (block.IsProofOfStake())
        result.pushKV("signature", HexStr(block.vchBlockSig));

    result.pushKV("claim", ClaimToJson(block.GetClaim(), blockindex));

    if (LogInstance().WillLogCategory(BCLog::LogFlags::NET)) result.pushKV("BoincHash",block.vtx[0].hashBoinc);

    if (fPrintTransactionDetail && blockindex->IsSuperblock()) {
        result.pushKV("superblock", SuperblockToJson(block.GetSuperblock()));
    }

    result.pushKV("fees_collected", ValueFromAmount(mint.m_fees));

    if (block.nVersion >= 12) {
        GRC::MRCFees mrc_fees = block.GetMRCFees();

        result.pushKV("mrc_foundation_fees", ValueFromAmount(mrc_fees.m_mrc_foundation_fees));
        result.pushKV("mrc_staker_fees", ValueFromAmount(mrc_fees.m_mrc_staker_fees));
    }

    result.pushKV("IsSuperBlock", blockindex->IsSuperblock());
    result.pushKV("IsContract", blockindex->IsContract());

    return result;
}

static const RPCHelpMan dumpcontracts_help{
    "dumpcontracts",
    "Dump serialized or minimal textual contract data gathered from the chain to a specified file.",
    {
        {"contract_type", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Contract type to gather data from. Use \"*\" for all. Valid contract types: "
            "beacon, claim, message, poll, project, protocol, scraper, vote, mrc, sidestake."},
        {"file", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Output file. A bare filename is written under the data directory; an absolute or relative path with a parent is written verbatim."},
        {"txids_only", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, output txids and other minimal info in text. Default: false."},
        {"low_height", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Low height. Default: genesis."},
        {"high_height", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "High height. Default: current head."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM_TIME, "timestamp", "Block time of the high-height block."},
            {RPCResult::Type::NUM, "low_height", "Lower bound of the scanned range."},
            {RPCResult::Type::NUM, "high_height", "Upper bound of the scanned range."},
            {RPCResult::Type::STR, "contract_type", "Contract type filter that was applied."},
            {RPCResult::Type::NUM, "number_of_blocks_processed_containing_contract_type", "Count of blocks that contained at least one matching contract."},
            {RPCResult::Type::NUM, "number_of_contracts_exported", "Count of contracts written to the output file."},
            {RPCResult::Type::NUM, "number_of_beacons_verified", /*optional=*/true,
                "Verified-beacon count; present only when contract_type == \"beacon\"."},
            {RPCResult::Type::STR, "exported_to_file", "Resolved path of the output file."},
        }},
    RPCExamples{
        HelpExampleCli("dumpcontracts", "\"beacon\" \"beacons.txt\"") +
        HelpExampleCli("dumpcontracts", "\"*\" \"all_contracts.txt\" true") +
        HelpExampleRpc("dumpcontracts", "\"beacon\", \"beacons.txt\"")},
};
const RPCHelpMan& dumpcontracts_helpman() { return dumpcontracts_help; }

UniValue dumpcontracts(const UniValue& params)
{
    std::string contract_type_string = params[0].get_str();
    std::optional<GRC::Contract::Type> contract_type;

    if (contract_type_string != "*") {
        contract_type = GRC::Contract::Type::Parse(params[0].get_str());

        if (*contract_type == GRC::ContractType::UNKNOWN)
            throw runtime_error("Invalid contract type");
    }

    fs::path path = fs::path(params[1].get_str());
    if (path.empty()) throw runtime_error("Invalid path.");

    fs::path DefaultPathDataDir = GetDataDir();

    // If provided filename does not have a path, then append parent path, otherwise leave alone.
    if (path.parent_path().empty())
        path = DefaultPathDataDir / path;

    if (fs::exists(path))
    {
        throw runtime_error("File already exists at location. Please delete or rename old file first.");
    }

    bool txids_only = false;
    if (params.size() > 2) {
        txids_only = params[2].get_bool();
    }

    int low_height = 0;
    int high_height = 0;

    if (params.size() > 3)
    {
        low_height = params[3].get_int();
    }

    if (params.size() > 4)
    {
        const int requested_high_height = params[4].get_int();

        // A negative high_height is kept so the range check below refuses it; std::max would turn it into
        // low_height, and 0 means the tip.
        high_height = requested_high_height < 0 ? requested_high_height
                                                : std::max(low_height, requested_high_height);
    }

    UniValue report(UniValue::VOBJ);
    int64_t high_height_time = 0;
    int num_blocks = 0;
    int num_contracts = 0;
    int num_verified_beacons = 0;

    CBlock block;

    LOCK(cs_main);

    if (!pindexBest)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "There is no chain tip to dump contracts from.");
    }

    // Set default high_height here if not specified above now that lock on cs_main is taken.
    if (!high_height)
    {
        high_height = pindexBest->nHeight;
    }

    // Both heights must be on the chain, otherwise the rewind loops below run off the end of the chain
    // and dereference a null block index. This is checked before the output file is created.
    if (low_height < 0 || low_height > pindexBest->nHeight)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("low_height %d is not on the chain: heights run from 0 to %d",
                                     low_height, pindexBest->nHeight));
    }

    if (high_height < 0 || high_height > pindexBest->nHeight)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("high_height %d is not on the chain: heights run from 0 to %d",
                                     high_height, pindexBest->nHeight));
    }

    CBlockIndex* pblockindex = pindexBest;

    // Rewind to high height to get time.
    for (; pblockindex; pblockindex = pblockindex->pprev)
    {
        if (pblockindex->nHeight == high_height) break;
    }

    high_height_time = pblockindex->nTime;

    // Continue rewinding to low height.
    for (; pblockindex; pblockindex = pblockindex->pprev)
    {
        if (pblockindex->nHeight == low_height) break;
    }

    // From this point we have to go down two somewhat different paths based on whether a minimalist text output
    // is desired or the full serialization output.
    if (txids_only) {
        fsbridge::ofstream file;
        file.open(path, std::ios_base::out | std::ios_base::app);

        std::stringstream ss;

        file << "high_height_time,low_height,high_height,num_blocks\n";
        file << high_height_time << ","
             << low_height << ","
             << high_height << ",";

        ss << "txid,contract_type,contract_version,contract_action\n";

        while (pblockindex != nullptr && pblockindex->nHeight <= high_height) {

            ReadBlockFromDisk(block, pblockindex, Params().GetConsensus());

            bool include_element_in_export = false;

            for (auto& tx : block.vtx) {
                for (const auto& contract : tx.GetContracts()) {
                    if (!contract_type || contract.m_type == contract_type) {
                        LogPrintf("INFO: %s: txid %s, contract type %s, contract version %u, contract action %s\n",
                                  __func__,
                                  tx.GetHash().GetHex(),
                                  contract.m_type.ToString(),
                                  contract.m_version,
                                  contract.m_action.ToString());
                        ss << tx.GetHash().GetHex() << ","
                           << contract.m_type.ToString() << ","
                           << contract.m_version << ","
                           << contract.m_action.ToString() << "\n";
                        include_element_in_export = true;
                        ++num_contracts;
                    }
                }
            }

            if (include_element_in_export) ++num_blocks;

            pblockindex = pblockindex->pnext;
        }

        file << num_blocks << "\n";
        file << ss.str();
    } else {
        CAutoFile file(fsbridge::fopen(path, "wb"), SER_DISK, PROTOCOL_VERSION);

        CDataStream ss(SER_DISK, PROTOCOL_VERSION);

        file << high_height_time
             << low_height
             << high_height;

        while (pblockindex != nullptr && pblockindex->nHeight <= high_height) {

            ReadBlockFromDisk(block, pblockindex, Params().GetConsensus());

            bool include_element_in_export = false;

            // Initialize a new export element from the current block index
            GRC::ExportContractElement element(pblockindex);

            // Put the contracts and the containing transactions in the export element.
            for (auto& tx : block.vtx) {
                for (const auto& contract : tx.GetContracts()) {
                    if (!contract_type || contract.m_type == contract_type) {
                        element.m_ctx.push_back(std::make_pair(contract, tx));
                        include_element_in_export = true;
                        ++num_contracts;
                    }
                }
            }

            if (pblockindex->IsSuperblock() && (contract_type == GRC::ContractType::BEACON || !contract_type)) {
                GRC::SuperblockPtr psuperblock = block.GetSuperblock(pblockindex);

                for (const auto& key : psuperblock->m_verified_beacons.m_verified) {
                    element.m_verified_beacons.push_back(key);
                    ++num_verified_beacons;
                }

                // We have to include superblocks in the export even if no beacons were activated, because
                // pending beacons are checked for expiration and marked expired on the same trigger.
                include_element_in_export = true;
            }

            if (include_element_in_export)
            {
                // Serialize the export element to the datastream.
                ss << element;

                ++num_blocks;
            }

            pblockindex = pblockindex->pnext;
        }

        file << num_blocks;
        file << ss;
    }

    // These are for informational purposes only to the caller.
    report.pushKV("timestamp", high_height_time);
    report.pushKV("low_height", low_height);
    report.pushKV("high_height", high_height);
    report.pushKV("contract_type", contract_type_string);
    report.pushKV("number_of_blocks_processed_containing_contract_type", num_blocks);
    report.pushKV("number_of_contracts_exported", num_contracts);
    if (contract_type == GRC::ContractType::BEACON) report.pushKV("number_of_beacons_verified", num_verified_beacons);
    report.pushKV("exported_to_file", path.string());

    return report;
}

static const RPCHelpMan getmrcinfo_help{
    "getmrcinfo",
    "Display MRC (Manual Research Claim) summary statistics for the given CPID and block range.",
    {
        {"detailed_mrc_info", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, output detailed per-MRC info. Default: false."},
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID to scope to. Defaults to the current wallet CPID. Use \"*\" for all CPIDs "
            "(network-wide). Block-level MRC summary statistics are specific to the scope "
            "specified by this CPID."},
        {"low_height", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Low height for scope. Defaults to V12 block height."},
        {"high_height", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "High height for scope. Defaults to current block."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "MRC summary report (see getmrcinfo output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "report fields"},
        }},
    RPCExamples{
        HelpExampleCli("getmrcinfo", "") +
        HelpExampleCli("getmrcinfo", "true \"*\"") +
        HelpExampleRpc("getmrcinfo", "")},
};
const RPCHelpMan& getmrcinfo_helpman() { return getmrcinfo_help; }

UniValue getmrcinfo(const UniValue& params)
{
    bool output_mrc_details = false;
    bool output_all_cpids = false;

    if (params.size() > 0) {
        output_mrc_details = params[0].get_bool();
    }

    GRC::MiningId mining_id;

    LOCK(cs_main);

    if (params.size() > 1) {
        std::string cpid_string = params[1].get_str();

        if (cpid_string == "*") {
            output_all_cpids = true;
        } else {
            mining_id = GRC::MiningId::Parse(cpid_string);
        }
    } else {
        mining_id = GRC::Researcher::Get()->Id();
    }

    if (!output_all_cpids && !mining_id.Valid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid CPID.");
    }

    GRC::CpidOption cpid = mining_id.TryCpid();

    if (!output_all_cpids && !cpid) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "No data for non-cruncher.");
    }

    // No MRC's below V12 block height.
    int low_height = Params().GetConsensus().BlockV12Height;
    int high_height = 0;

    if (params.size() > 2) {
        // If specified low height is lower than V12 height, set to V12 height.
        low_height = std::max(params[2].get_int(), low_height);
    }

    if (params.size() > 3) {
        // High height can't be lower than the low height.
        high_height = std::max(low_height, params[3].get_int());
    }

    UniValue report(UniValue::VOBJ);
    UniValue block_output_array(UniValue::VARR);

    uint64_t total_mrcs_paid = 0;
    uint64_t total_mrcs_fee_boosted = 0;

    CAmount mrc_total_research_rewards = 0;
    CAmount mrc_total_foundation_fees = 0;
    CAmount mrc_total_staker_fees = 0;
    CAmount mrc_total_calculated_minimum_fees = 0;
    CAmount mrc_total_fee_boost = 0;

    CBlock block;
    UniValue block_output(UniValue::VOBJ);

    // Set default high_height here if not specified above now that lock on cs_main is taken.
    if (!high_height) {
        high_height = pindexBest->nHeight;
    }

    CBlockIndex* blockindex = pindexBest;

    // Rewind to low height.
    for (; blockindex; blockindex = blockindex->pprev) {
        if (blockindex->nHeight == low_height) break;
    }

    while (blockindex && blockindex->nHeight <= high_height) {
        CAmount mrc_research_rewards = 0;

        for (const auto& mrc_context : blockindex->m_mrc_researchers) {
            if (output_all_cpids || mrc_context->m_cpid == *cpid) {
                mrc_research_rewards += mrc_context->m_research_subsidy;
            }
        }

        if (!mrc_research_rewards) {
            blockindex = blockindex->pnext;
            continue;
        }

        ReadBlockFromDisk(block, blockindex, Params().GetConsensus());

        // Get the claim which is where MRCs are actually paid.
        GRC::Claim claim = block.GetClaim();

        GRC::MRCFees mrc_fees;
        CAmount mrc_fee_boost = 0;
        uint64_t mrcs_paid = 0;
        uint64_t mrcs_fee_boosted = 0;

        if (output_all_cpids) {
            mrc_fees = block.GetMRCFees();
            mrc_fee_boost = mrc_fees.m_mrc_foundation_fees
                    + mrc_fees.m_mrc_staker_fees
                    - mrc_fees.m_mrc_minimum_calc_fees;

            mrcs_paid = claim.m_mrc_tx_map.size(); // This also matches the size of the blockindex->m_mrc_researchers

            if (output_mrc_details) {
                UniValue mrc_requests_output_array(UniValue::VARR);
                uint64_t mrc_requests = 0;

                block_output.pushKV("hash", block.GetHash().GetHex());
                block_output.pushKV("height", blockindex->nHeight);
                block_output.pushKV("mrc_research_rewards", ValueFromAmount(mrc_research_rewards));
                block_output.pushKV("mrc_foundation_fees", ValueFromAmount(mrc_fees.m_mrc_foundation_fees));
                block_output.pushKV("mrc_staker_fees", ValueFromAmount(mrc_fees.m_mrc_staker_fees));
                block_output.pushKV("mrc_net_paid_to_researchers", ValueFromAmount(mrc_research_rewards
                                                                                   - mrc_fees.m_mrc_foundation_fees
                                                                                   - mrc_fees.m_mrc_staker_fees));
                block_output.pushKV("mrc_calculated_minimum_fees", ValueFromAmount(mrc_fees.m_mrc_minimum_calc_fees));
                block_output.pushKV("mrc_fee_boost", ValueFromAmount(mrc_fee_boost));
                block_output.pushKV("mrcs_paid", mrcs_paid);
                block_output.pushKV("claim", ClaimToJson(block.GetClaim(), blockindex));

                for (const auto& tx : block.vtx) {
                    for (const auto& contract : tx.GetContracts()) {
                        // We are only interested in MRC request contracts here.
                        if (contract.m_type != GRC::ContractType::MRC) continue;

                        GRC::MRC mrc = contract.CopyPayloadAs<GRC::MRC>();

                        ++mrc_requests;

                        CAmount mrc_calculated_min_fee = mrc.ComputeMRCFee();

                        UniValue mrc_output(UniValue::VOBJ);

                        mrc_output.pushKV("txid", tx.GetHash().GetHex());
                        mrc_output.pushKVs(MRCToJson(mrc));
                        mrc_output.pushKV("mrc_calculated_minimum_fee", ValueFromAmount(mrc_calculated_min_fee));

                        if (mrc.m_fee > mrc_calculated_min_fee) ++mrcs_fee_boosted;

                        mrc_requests_output_array.push_back(mrc_output);

                    } // contracts
                } // transaction

                block_output.pushKV("mrc_requests", mrc_requests_output_array);

                if (mrc_requests) {
                    block_output_array.push_back(block_output);
                }
            } else { // no details, but get the # of mrcs that had fee boosting
                for (const auto& tx : block.vtx) {
                    for (const auto& contract : tx.GetContracts()) {
                        // We are only interested in MRC request contracts here.
                        if (contract.m_type != GRC::ContractType::MRC) continue;

                        GRC::MRC mrc = contract.CopyPayloadAs<GRC::MRC>();

                        CAmount mrc_calculated_min_fee = mrc.ComputeMRCFee();

                        if (mrc.m_fee > mrc_calculated_min_fee) ++mrcs_fee_boosted;
                    } // contracts
                } // transaction
            } // output_mrc_details
        } else { // specific CPID
            UniValue mrc_requests_output_array(UniValue::VARR);

            for (const auto& tx : block.vtx) {
                for (const auto& contract : tx.GetContracts()) {
                    // We are only interested in MRC request contracts here.
                    if (contract.m_type != GRC::ContractType::MRC) continue;

                    GRC::MRC mrc = contract.CopyPayloadAs<GRC::MRC>();

                    if (mrc.m_mining_id != *cpid) continue;

                    ++mrcs_paid;

                    Fraction foundation_fee_fraction = FoundationSideStakeAllocation();

                    CAmount mrc_foundation_fee = mrc.m_fee * foundation_fee_fraction.GetNumerator()
                                                           / foundation_fee_fraction.GetDenominator();

                    mrc_fees.m_mrc_foundation_fees += mrc_foundation_fee;

                    mrc_fees.m_mrc_staker_fees += mrc.m_fee - mrc_foundation_fee;

                    CAmount mrc_calculated_min_fee = mrc.ComputeMRCFee();

                    mrc_fees.m_mrc_minimum_calc_fees += mrc_calculated_min_fee;
                    mrc_fee_boost += mrc.m_fee - mrc_calculated_min_fee;

                    UniValue mrc_output(UniValue::VOBJ);

                    mrc_output.pushKV("txid", tx.GetHash().GetHex());
                    mrc_output.pushKVs(MRCToJson(mrc));
                    mrc_output.pushKV("mrc_calculated_minimum_fee", ValueFromAmount(mrc_calculated_min_fee));

                    if (mrc.m_fee > mrc_calculated_min_fee) ++mrcs_fee_boosted;

                    mrc_requests_output_array.push_back(mrc_output);

                } // contracts
            } // transaction

            if (output_mrc_details) {
                block_output.pushKV("hash", block.GetHash().GetHex());
                block_output.pushKV("height", blockindex->nHeight);
                block_output.pushKV("mrc_research_rewards", ValueFromAmount(mrc_research_rewards));
                block_output.pushKV("mrc_foundation_fees", ValueFromAmount(mrc_fees.m_mrc_foundation_fees));
                block_output.pushKV("mrc_staker_fees", ValueFromAmount(mrc_fees.m_mrc_staker_fees));
                block_output.pushKV("mrc_net_paid_to_researchers", ValueFromAmount(mrc_research_rewards
                                                                                   - mrc_fees.m_mrc_foundation_fees
                                                                                   - mrc_fees.m_mrc_staker_fees));
                block_output.pushKV("mrc_calculated_minimum_fees", ValueFromAmount(mrc_fees.m_mrc_minimum_calc_fees));
                block_output.pushKV("mrc_fee_boost", ValueFromAmount(mrc_fee_boost));
                block_output.pushKV("mrcs_paid", mrcs_paid);
                block_output.pushKV("claim", ClaimToJson(block.GetClaim(), blockindex));

                block_output.pushKV("mrc_requests", mrc_requests_output_array);

                if (mrcs_paid) {
                    block_output_array.push_back(block_output);
                }
            }
        }

        mrc_total_foundation_fees += mrc_fees.m_mrc_foundation_fees;
        mrc_total_staker_fees += mrc_fees.m_mrc_staker_fees;
        mrc_total_calculated_minimum_fees += mrc_fees.m_mrc_minimum_calc_fees;
        mrc_total_fee_boost += mrc_fee_boost;
        total_mrcs_paid += mrcs_paid;
        total_mrcs_fee_boosted += mrcs_fee_boosted;
        mrc_total_research_rewards += mrc_research_rewards;
        blockindex = blockindex->pnext;
    } // while (pblockindex...)

    report.pushKV("total_mrcs_paid", total_mrcs_paid);
    report.pushKV("total_mrcs_fee_boosted", total_mrcs_fee_boosted);
    report.pushKV("mrc_total_research_rewards", ValueFromAmount(mrc_total_research_rewards));
    report.pushKV("mrc_total_foundation_fees", ValueFromAmount(mrc_total_foundation_fees));
    report.pushKV("mrc_total_staker_fees", ValueFromAmount(mrc_total_staker_fees));
    report.pushKV("mrc_total_net_paid_to_researchers", ValueFromAmount(mrc_total_research_rewards
                                                                       - mrc_total_foundation_fees
                                                                       - mrc_total_staker_fees));
    report.pushKV("mrc_total_calculated_minimum_fees", ValueFromAmount(mrc_total_calculated_minimum_fees));
    report.pushKV("mrc_total_fee_boost", ValueFromAmount(mrc_total_fee_boost));

    if (output_mrc_details) {
        report.pushKV("mrc_details_by_block", block_output_array);
    }

    return report;
}

static const RPCHelpMan showblock_help{
    "showblock",
    "Returns all information about the block at the given index.",
    {
        {"index", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block number."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Block details (see blockToJSON output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "block fields"},
        }},
    RPCExamples{
        HelpExampleCli("showblock", "1000") +
        HelpExampleRpc("showblock", "1000")},
};
const RPCHelpMan& showblock_helpman() { return showblock_help; }

UniValue showblock(const UniValue& params)
{
    int nHeight = params[0].get_int();

    LOCK(cs_main);

    if (nHeight < 0 || nHeight > nBestHeight)
        throw runtime_error("Block number out of range\n");

    CBlockIndex* pblockindex = GRC::BlockFinder::FindByHeight(nHeight);

    if (pblockindex == nullptr)
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
    CBlock block;
    ReadBlockFromDisk(block, pblockindex, Params().GetConsensus());
    return blockToJSON(block, pblockindex, false);
}

static const RPCHelpMan getbestblockhash_help{
    "getbestblockhash",
    "Returns the hash of the best block in the longest block chain.",
    {},
    RPCResult{RPCResult::Type::STR_HEX, "", "The block hash, hex-encoded."},
    RPCExamples{
        HelpExampleCli("getbestblockhash", "") +
        HelpExampleRpc("getbestblockhash", "")},
};
const RPCHelpMan& getbestblockhash_helpman() { return getbestblockhash_help; }

UniValue getbestblockhash(const UniValue& params)
{
    LOCK(cs_main);

    return hashBestChain.GetHex();
}

static const RPCHelpMan getblockcount_help{
    "getblockcount",
    "Returns the number of blocks in the longest block chain.",
    {},
    RPCResult{RPCResult::Type::NUM, "", "The current block count."},
    RPCExamples{
        HelpExampleCli("getblockcount", "") +
        HelpExampleRpc("getblockcount", "")},
};
const RPCHelpMan& getblockcount_helpman() { return getblockcount_help; }

UniValue getblockcount(const UniValue& params)
{
    LOCK(cs_main);

    return nBestHeight;
}

static const RPCHelpMan setmocktime_help{
    "setmocktime",
    "\nSet the node's mock time to the given timestamp (-regtest only).\n"
    "Adjusts the time returned by GetTime()/GetAdjustedTime() for testing; this does\n"
    "NOT change the system clock.",
    {
        {"timestamp", RPCArg::Type::NUM, RPCArg::Optional::NO, std::string(UNIX_EPOCH_TIME) + "\n"
         "Pass 0 to go back to using the system time."},
    },
    RPCResult{RPCResult::Type::NONE, "", ""},
    RPCExamples{
        HelpExampleCli("setmocktime", "1593912000") +
        HelpExampleRpc("setmocktime", "1593912000")},
};
const RPCHelpMan& setmocktime_helpman() { return setmocktime_help; }

UniValue setmocktime(const UniValue& params)
{
    if (!Params().IsMockableChain()) {
        // Match Gridcoin's other regtest-only RPCs (generate, generatesuperblock,
        // stakelimit): RPC_METHOD_NOT_FOUND maps to HTTP 404, unlike upstream's
        // std::runtime_error (HTTP 500).
        throw JSONRPCError(RPC_METHOD_NOT_FOUND, "setmocktime is only available on -regtest");
    }

    // Don't change mocktime in the middle of validation -- as upstream notes, it can
    // affect mempool time-based eviction, IsInitialBlockDownload() and fee estimation.
    // Hold cs_main to serialize against those readers.
    LOCK(cs_main);

    const int64_t nMockTime = params[0].get_int64();
    if (nMockTime < 0) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Mocktime cannot be negative");
    }
    SetMockTime(nMockTime);

    return NullUniValue;
}

static const RPCHelpMan getdifficulty_help{
    "getdifficulty",
    "Returns the difficulty as a multiple of the minimum difficulty.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "current", "Current difficulty."},
            {RPCResult::Type::NUM, "target", "Target difficulty."},
        }},
    RPCExamples{
        HelpExampleCli("getdifficulty", "") +
        HelpExampleRpc("getdifficulty", "")},
};
const RPCHelpMan& getdifficulty_helpman() { return getdifficulty_help; }

UniValue getdifficulty(const UniValue& params)
{
    LOCK(cs_main);

    UniValue obj(UniValue::VOBJ);
    obj.pushKV("current", GRC::GetCurrentDifficulty());
    obj.pushKV("target", GRC::GetTargetDifficulty());

    return obj;
}

static const RPCHelpMan settxfee_help{
    "settxfee",
    "Set the transaction fee per kB (rounded to the nearest 0.00000001 GRC). "
    "Overwrites the paytxfee parameter. "
    "At most 0.1 GRC per kB.",
    {
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::NO,
            "The transaction fee in GRC/kB."},
    },
    RPCResult{RPCResult::Type::BOOL, "", "Returns true if successful."},
    RPCExamples{
        HelpExampleCli("settxfee", "0.00001") +
        HelpExampleRpc("settxfee", "0.00001")},
};
const RPCHelpMan& settxfee_helpman() { return settxfee_help; }

UniValue settxfee(const UniValue& params)
{
    LOCK(cs_main);

    CTransaction txDummy;
    const CAmount nMinFee = GetBaseFee(txDummy, GMF_SEND);
    const CAmount amount = AmountFromValue(params[0]);
    if (amount < nMinFee) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("txfee %s below minimum %s",
                      FormatMoney(amount), FormatMoney(nMinFee)));
    }

    const CAmount max_rate = MaxTxFeeRate();
    if (amount > max_rate) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("txfee %s above maximum %s",
                      FormatMoney(amount), FormatMoney(max_rate)));
    }

    nTransactionFee = amount;
    return true;
}

// getrawmempool moved to rpc/mempool.cpp (mempool diagnostics, #3029 Phase 3).

static const RPCHelpMan getblockhash_help{
    "getblockhash",
    "Returns the hash of the block in the best-block-chain at the given index.",
    {
        {"index", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block number for requested hash."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "", "The block hash, hex-encoded."},
    RPCExamples{
        HelpExampleCli("getblockhash", "1000") +
        HelpExampleRpc("getblockhash", "1000")},
};
const RPCHelpMan& getblockhash_helpman() { return getblockhash_help; }

UniValue getblockhash(const UniValue& params)
{
    int nHeight = params[0].get_int();

    LOCK(cs_main);

    if (nHeight < 0 || nHeight > nBestHeight)
        throw runtime_error("Block number out of range.");

    LogPrint(BCLog::LogFlags::NOISY, "Getblockhash %d", nHeight);

    CBlockIndex* RPCpblockindex = GRC::BlockFinder::FindByHeight(nHeight);

    return RPCpblockindex->phashBlock->GetHex();
}

static const RPCHelpMan getblock_help{
    "getblock",
    "Returns details of a block with the given block-hash.",
    {
        {"hash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The block hash."},
        {"txinfo", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED, "Print more detailed tx info. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Block details (see blockToJSON output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "block fields"},
        }},
    RPCExamples{
        HelpExampleCli("getblock", "\"00000000000003a20def7a05a77361b9657ff954b2f2080e135ea6f5970da215\"") +
        HelpExampleRpc("getblock", "\"00000000000003a20def7a05a77361b9657ff954b2f2080e135ea6f5970da215\"")},
};
const RPCHelpMan& getblock_helpman() { return getblock_help; }

UniValue getblock(const UniValue& params)
{
    std::string strHash = params[0].get_str();
    uint256 hash = uint256S(strHash);

    LOCK(cs_main);

    if (mapBlockIndex.count(hash) == 0)
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");

    CBlock block;
    CBlockIndex* pblockindex = mapBlockIndex[hash];
    ReadBlockFromDisk(block, pblockindex, Params().GetConsensus());

    return blockToJSON(block, pblockindex, params.size() > 1 ? params[1].get_bool() : false);
}

static const RPCHelpMan getblockbynumber_help{
    "getblockbynumber",
    "Returns details of a block with the given block-number.",
    {
        {"number", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block height."},
        {"txinfo", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED, "Print more detailed tx info. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Block details (see blockToJSON output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "block fields"},
        }},
    RPCExamples{
        HelpExampleCli("getblockbynumber", "1000") +
        HelpExampleRpc("getblockbynumber", "1000")},
};
const RPCHelpMan& getblockbynumber_helpman() { return getblockbynumber_help; }

UniValue getblockbynumber(const UniValue& params)
{
    int nHeight = params[0].get_int();

    LOCK(cs_main);

    if (nHeight < 0 || nHeight > nBestHeight)
        throw runtime_error("Block number out of range");

    CBlock block;

    CBlockIndex* pblockindex = GRC::BlockFinder::FindByHeight(nHeight);
    ReadBlockFromDisk(block, pblockindex, Params().GetConsensus());

    return blockToJSON(block, pblockindex, params.size() > 1 ? params[1].get_bool() : false);
}

static const RPCHelpMan getblockbymintime_help{
    "getblockbymintime",
    "Returns details of the block at or just after the given timestamp.",
    {
        {"timestamp", RPCArg::Type::NUM, RPCArg::Optional::NO, "Unix timestamp (seconds)."},
        {"txinfo", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED, "Print more detailed tx info. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Block details (see blockToJSON output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "block fields"},
        }},
    RPCExamples{
        HelpExampleCli("getblockbymintime", "1577836800") +
        HelpExampleRpc("getblockbymintime", "1577836800")},
};
const RPCHelpMan& getblockbymintime_helpman() { return getblockbymintime_help; }

UniValue getblockbymintime(const UniValue& params)
{
    int64_t nTimestamp = params[0].get_int64();

    LOCK(cs_main);

    if (nTimestamp < pindexGenesisBlock->nTime || nTimestamp > pindexBest->nTime)
        throw runtime_error("Timestamp out of range. Cannot be below the time of the genesis block or above the time of the latest block");

    CBlock block;

    CBlockIndex* pblockindex = GRC::BlockFinder::FindByMinTime(nTimestamp);
    ReadBlockFromDisk(block, pblockindex, Params().GetConsensus());

    return blockToJSON(block, pblockindex, params.size() > 1 ? params[1].get_bool() : false);
}

static const RPCHelpMan getblocksbatch_help{
    "getblocksbatch",
    "Returns a JSON object with details of the requested blocks starting with the given block-number or hash.",
    {
        {"start", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The block number or hash for the block at the start of the batch."},
        {"count", RPCArg::Type::NUM, RPCArg::Optional::NO,
            "The number of blocks to return in the batch, limited to 1000."},
        {"txinfo", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Print more detailed tx info. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "block_count",
                "Number of blocks actually returned (may be less than the requested count if the chain head is reached)."},
            {RPCResult::Type::ARR, "blocks", "",
                {
                    {RPCResult::Type::ELISION, "", "block details; see 'getblock'"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getblocksbatch", "1000 10") +
        HelpExampleRpc("getblocksbatch", "1000, 10")},
};
const RPCHelpMan& getblocksbatch_helpman() { return getblocksbatch_help; }

UniValue getblocksbatch(const UniValue& params)
{
    g_timer.InitTimer(__func__, LogInstance().WillLogCategory(BCLog::LogFlags::RPC));

    UniValue result(UniValue::VOBJ);
    UniValue blocks(UniValue::VARR);

    int nHeight = 0;
    uint256 hash;
    bool block_hash_provided = false;

    // Validate parameters.
    try
    {
        // Have to do it this way, because the rpc param 0 must be left out of the special parameter handling in client.cpp.
        if (params[0].isNum())
        {
            nHeight = params[0].get_int();
        }
        else
        {
            nHeight = boost::lexical_cast<int>(params[0].get_str());
        }
    }
    catch (const boost::bad_lexical_cast& e)
    {
        std::string strHash = params[0].get_str();
        hash = uint256S(strHash);
        block_hash_provided = true;
    }
    catch (...)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Either a valid block number or block hash must be provided.");
    }

    // cs_main is needed for the block-validity checks below (nBestHeight /
    // mapBlockIndex) AND for the chain walk further down. Take it once here
    // to preserve the original error-message order (block-validity error
    // surfaces before batch-size error).
    LOCK(cs_main);

    if (!block_hash_provided)
    {
        if (nHeight < 0 || nHeight > nBestHeight)
        {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Starting block number out of range");
        }
    }
    else
    {
        if (mapBlockIndex.count(hash) == 0)
        {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Starting block for batch not found.");
        }

        // The batch is walked along the main chain from the starting block, so
        // a block that is in the index but off the main chain (a stale fork)
        // has no next block to go to.
        if (!mapBlockIndex[hash]->IsInMainChain())
        {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Starting block for batch is not in the main chain.");
        }
    }

    int batch_size = params[1].get_int();
    if (batch_size < 1 || batch_size > 1000)
    {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Batch size must be between 1 and 1000, inclusive.");
    }

    bool transaction_details = false;
    if (params.size() > 2) transaction_details = params[2].get_bool();

    g_timer.GetTimes("Finished validating parameters", __func__);

    CBlockIndex* pblockindex_head = nullptr;
    CBlockIndex* pblockindex = nullptr;

    // Find the starting block's index entry point by either rewinding from the head (if the block number was
    // provided), or directly from the mapBlockIndex, if the hash was provided.

    // Select the block index for the head of the chain.
    pblockindex_head = mapBlockIndex[hashBestChain];

    if (!block_hash_provided)
    {
        pblockindex = pblockindex_head;

        // Rewind to the block corresponding to the specified height.
        while (pblockindex->nHeight > nHeight)
        {
            pblockindex = pblockindex->pprev;
        }

    }
    else
    {
        pblockindex = mapBlockIndex[hash];
    }

    g_timer.GetTimes("Finished finding starting block", __func__);

    int i = 0;
    while (i < batch_size)
    {
        CBlock block;
        if (!ReadBlockFromDisk(block, pblockindex, Params().GetConsensus()))
        {
            throw runtime_error("Error reading block from specified batch.");
        }

        blocks.push_back(blockToJSON(block, pblockindex, transaction_details));
        ++i;

        if (pblockindex == pblockindex_head) break;

        pblockindex = pblockindex->pnext;
    }

    result.pushKV("block_count", i);
    result.pushKV("blocks", blocks);

    g_timer.GetTimes("Finished populating result for block batch", __func__);

    return result;
}

static const RPCHelpMan rainbymagnitude_help{
    "rainbymagnitude",
    "Rain coins by magnitude on the network.",
    {
        {"project_id", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Limits rain to a specific project. Use \"*\" for network-wide. "
            "Call \"listprojects\" for the IDs of eligible projects."},
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::NO,
            "Amount to rain (1000 GRC minimum)."},
        {"trial_run", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, perform a trial run instead of an actual transaction. Default: false."},
        {"output_details", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, output recipient details. "
            "Default: false (or true if trial_run is true)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Rain result (see rainbymagnitude output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "result fields"},
        }},
    RPCExamples{
        HelpExampleCli("rainbymagnitude", "\"*\" 1000 true") +
        HelpExampleRpc("rainbymagnitude", "\"*\", 1000, true")},
};
const RPCHelpMan& rainbymagnitude_helpman() { return rainbymagnitude_help; }

UniValue rainbymagnitude(const UniValue& params)
    {
    UniValue res(UniValue::VOBJ);
    UniValue details(UniValue::VARR);

    std::string sProject = params[0].get_str();

    LogPrint(BCLog::LogFlags::VERBOSE, "rainbymagnitude: sProject = %s", sProject.c_str());

    CAmount amount = AmountFromValue(params[1]);

    if (amount < 1000 * COIN)
    {
        throw runtime_error("Minimum amount to rain is 1000 GRC.");
    }

    std::string sMessage;

    bool trial_run = false;

    if (params.size() > 2)
    {
        trial_run = params[2].get_bool();
    }

    bool output_details = trial_run;

    if (params.size() > 3)
    {
        output_details = params[3].get_bool();
    }

    // Make sure statistics are up to date. This will do nothing if a convergence has already been cached and is clean.
    bool bStatsAvail = ScraperGetSuperblockContract(false, false).WellFormed();

    if (!bStatsAvail)
    {
        throw JSONRPCError(RPC_MISC_ERROR, "Wallet has not formed a convergence from statistics information.");
    }

    ScraperStats mScraperConvergedStats;
    {
        LOCK(cs_ConvergedScraperStatsCache);

        // Make a local copy of the cached stats in the convergence and release the lock.
        mScraperConvergedStats = ConvergedScraperStatsCache.mScraperConvergedStats.mScraperStats;
    }

    LogPrint(BCLog::LogFlags::VERBOSE, "rainbymagnitude: mScraperConvergedStats size = %u", mScraperConvergedStats.size());

    CAmount total_amount_1st_pass = 0;
    CAmount total_amount_2nd_pass = 0;

    double dTotalMagnitude = 0;

    statsobjecttype rainbymagmode = (sProject == "*" ? statsobjecttype::byCPID : statsobjecttype::byCPIDbyProject);

    const int64_t now = GetAdjustedTime(); // Time to calculate beacon expiration from

    //------- CPID -------------- beacon address -- Mag --- payment - suppressed
    std::map<GRC::Cpid, std::tuple<CTxDestination, double, CAmount, bool>> mCPIDRain;

    // BeaconRegistry::TryActive needs cs_main; held across the iteration
    // since each loop body does a TryActive lookup.
    LOCK(cs_main);

    for (const auto& entry : mScraperConvergedStats)
    {
        // Only consider entries along the specified dimension
        if (entry.first.objecttype == rainbymagmode)
        {
            GRC::Cpid CPIDKey;

            if (rainbymagmode == statsobjecttype::byCPIDbyProject)
            {
                std::vector<std::string> vObjectStatsKey = split(entry.first.objectID, ",");

                // Only process elements that match the specified project if in project level rain.
                if (vObjectStatsKey[0] != sProject) continue;

                CPIDKey = GRC::Cpid::Parse(vObjectStatsKey[1]);
            }
            else
            {
                CPIDKey = GRC::Cpid::Parse(entry.first.objectID);
            }

            double dCPIDMag = GRC::Magnitude::RoundFrom(entry.second.statsvalue.dMag).Floating();

            // Zero mag CPIDs do not get paid.
            if (!dCPIDMag) continue;

            CTxDestination address;

            // If the beacon is active get the address and insert an entry into the map for payment,
            // otherwise skip.
            if (const GRC::BeaconOption beacon = GRC::GetBeaconRegistry().TryActive(CPIDKey, now))
            {
                address = beacon->GetAddress();
            }
            else
            {
                continue;
            }

            // The last two elements of the tuple will be filled out when doing the passes for payment.
            mCPIDRain[CPIDKey] = std::make_tuple(address, dCPIDMag, CAmount {0}, false);

            // Increment the accumulated mag. This will be equal to the total mag of the valid CPIDs entered
            // into the RAIN map, and will be used to normalize the payments.
            dTotalMagnitude += dCPIDMag;
        }
    }

    if (mCPIDRain.empty() || !dTotalMagnitude)
    {
        throw JSONRPCError(RPC_MISC_ERROR, "No CPIDs to pay and/or total CPID magnitude is zero. This could be caused by an "
                                           "incorrect project specified.");
    }

    std::vector<std::pair<CScript, CAmount> > vecSend;
    unsigned int subcent_suppression_count = 0;

    for (auto& iter : mCPIDRain)
    {
        double& dCPIDMag = std::get<1>(iter.second);

        CAmount payment = roundint64((double) amount * dCPIDMag / dTotalMagnitude);

        std::get<2>(iter.second) = payment;

        // Do not allow payments less than one cent to prevent dust in the network.
        if (payment < CENT)
        {
            std::get<3>(iter.second) = true;

            ++subcent_suppression_count;
            continue;
        }

        total_amount_1st_pass += payment;
    }

    // Because we are suppressing payments of less than one cent to CPIDs, we need to renormalize the payments to ensure
    // the full amount is disbursed to the surviving CPID payees. This is going to be a small amount, but is worth doing.
    for (const auto& iter : mCPIDRain)
    {
        // Make it easier to read.
        const GRC::Cpid& cpid = iter.first;
        const CTxDestination& address = std::get<0>(iter.second);
        const double& magnitude = std::get<1>(iter.second);

        // This is not a const reference on purpose because it has to be renormalized.
        CAmount payment = std::get<2>(iter.second);
        const bool& suppressed = std::get<3>(iter.second);

        // Note the cast to double ensures that the calculations are reasonable over a wide dynamic range, without risk of
        // overflow on a large iter.second and amount without using bignum math. The slight loss of precision here is not
        // important. As above, with the renormalization here, we will round to the nearest Halford rather than truncating.
        payment = roundint64((double) payment * (double) amount / (double) total_amount_1st_pass);

        CScript scriptPubKey;
        scriptPubKey.SetDestination(address);

        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: %s: cpid = %s. address = %s, magnitude = %.2f, "
                                           "payment = %s, dust_suppressed = %u",
                 __func__, cpid.ToString(), EncodeDestination(address), magnitude, ValueFromAmount(payment).getValStr(), suppressed);

        if (output_details)
        {
            UniValue detail_entry(UniValue::VOBJ);

            detail_entry.pushKV("cpid", cpid.ToString());
            detail_entry.pushKV("address", EncodeDestination(address));
            detail_entry.pushKV("magnitude", magnitude);
            detail_entry.pushKV("amount", ValueFromAmount(payment));
            detail_entry.pushKV("suppressed", suppressed);

            details.push_back(detail_entry);
        }

        // If dust suppression flag is false, add to payment vector for sending.
        if (!suppressed)
        {
            vecSend.push_back(std::make_pair(scriptPubKey, payment));
            total_amount_2nd_pass += payment;
        }
    }

    if (total_amount_2nd_pass <= 0)
    {
        throw JSONRPCError(RPC_MISC_ERROR, "No payments above 0.01 GRC qualify. Please recheck your specified amount.");
    }

    // Announced after this scope unlocks: the relay path reached from
    // CommitTransaction takes a peer's cs_inventory, and SendMessages takes
    // cs_inventory and then cs_wallet (#3391). Declared before the guard so it
    // outlives it.
    DeferredRelay relay;

    // cs_main is already held from the beacon-lookup loop above; just take cs_wallet here.
    LOCK(pwalletMain->cs_wallet);

    CWalletTx wtx;
    wtx.mapValue["comment"] = "Rain By Magnitude";

    // The fixed "Rain By Magnitude" MESSAGE contract is attached only while the
    // block this transaction is bound for still accepts one.
    //
    // The string is not user-controlled, so it is no part of the abuse this
    // branch closes -- but CheckContracts rejects MESSAGE by TYPE, not by
    // payload, so carrying it past the disable height would stop rain working
    // altogether. Dropping it unconditionally instead would change what rain puts
    // on chain the moment this merges, and the whole branch is built the other
    // way round: every behaviour change waits on the height.
    //
    // Nothing is lost when it does go. The identifying string still reaches
    // wtx.mapValue["comment"] above -- wallet metadata, and the copy the sender
    // could actually read back; the on-chain one was write-only in practice. A
    // purpose-specific rain contract remains the eventual home for this and is
    // not this change.
    //
    // nBestHeight is read under the cs_main held from the beacon-lookup loop
    // above, so it cannot move between here and CreateTransaction below.
    if (IsMessageContractEnabled(nBestHeight + 1)) {
        CMutableTransaction mtx;
        mtx.vContracts.emplace_back(GRC::MakeContract<GRC::TxMessage>(
            GRC::ContractAction::ADD,
            "Rain By Magnitude"));
        static_cast<CTransaction&>(wtx) = CTransaction(std::move(mtx));
    }

    EnsureWalletIsUnlocked();

    // Check funds
    CAmount balance = pwalletMain->GetBalance();

    if (total_amount_2nd_pass > balance)
    {
        throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS, "Wallet has insufficient funds for specified rain.");
    }

    // Send
    CReserveKey keyChange(pwalletMain);

    int64_t nFeeRequired = 0;
    bool fCreated = pwalletMain->CreateTransaction(vecSend, wtx, keyChange, nFeeRequired);

    LogPrintf("Rain By Magnitude Transaction Created.");

    if (!fCreated)
    {
        if (total_amount_2nd_pass + nFeeRequired > balance)
        {
            throw JSONRPCError(RPC_WALLET_INSUFFICIENT_FUNDS, "Wallet has insufficient funds for specified rain.");
        }

        throw JSONRPCError(RPC_WALLET_ERROR, "Transaction creation failed");
    }

    if (!trial_run)
    {
        // Rain the recipients
        if (!pwalletMain->CommitTransaction(wtx, keyChange, &relay))
        {
            error("%s: Rain by magnitude transaction commit failed.", __func__);

            throw JSONRPCError(RPC_WALLET_ERROR, "Rain by magnitude transaction commit failed.");
        }

        res.pushKV("status", "transaction sent");
        res.pushKV("txid", wtx.GetHash().GetHex());
    }
    else
    {
        res.pushKV("status", "trial run - nothing sent");
    }

    res.pushKV("amount", ValueFromAmount(total_amount_2nd_pass));
    res.pushKV("fee", ValueFromAmount(nFeeRequired));
    res.pushKV("recipients", (uint64_t) vecSend.size());
    res.pushKV("suppressed_subcent_recipients", (uint64_t) subcent_suppression_count);

    if (output_details)
    {
        res.pushKV("recipient_details", details);
    }

    return res;
}

static const RPCHelpMan advertisebeacon_help{
    "advertisebeacon",
    "Advertise a beacon. Requires wallet to be fully unlocked.",
    {
        {"force", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, generate new beacon keys and send a new beacon even when an active "
            "or pending beacon exists for your CPID. Useful if you lose a wallet with your "
            "original beacon keys; not necessary otherwise. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "result", "\"SUCCESS\" on success."},
            {RPCResult::Type::STR, "cpid", "The CPID associated with the beacon."},
            {RPCResult::Type::STR_HEX, "public_key", "The beacon's public key."},
            {RPCResult::Type::STR, "verification_code", "The beacon's verification code."},
        }},
    RPCExamples{
        HelpExampleCli("advertisebeacon", "") +
        HelpExampleCli("advertisebeacon", "true") +
        HelpExampleRpc("advertisebeacon", "")},
};
const RPCHelpMan& advertisebeacon_helpman() { return advertisebeacon_help; }

UniValue advertisebeacon(const UniValue& params)
{
    if (OutOfSyncByAge()) {
        throw JSONRPCError(RPC_MISC_ERROR, "The wallet must be in sync to advertise a beacon.");
    }

    EnsureWalletIsUnlocked();

    const bool force = params.size() >= 1 ? params[0].get_bool() : false;

    LOCK2(cs_main, pwalletMain->cs_wallet);

    GRC::AdvertiseBeaconResult result = GRC::Researcher::Get()->AdvertiseBeacon(force, /*renewal_access=*/nullptr);

    if (auto public_key_option = result.TryPublicKey()) {
        const GRC::Beacon beacon(std::move(*public_key_option));

        UniValue res(UniValue::VOBJ);

        res.pushKV("result", "SUCCESS");
        res.pushKV("cpid", GRC::Researcher::Get()->Id().ToString());
        res.pushKV("public_key", HexStr(beacon.m_public_key));
        res.pushKV("verification_code", beacon.GetVerificationCode());

        return res;
    }

    switch (result.Error()) {
        case GRC::BeaconError::NONE:
            break; // suppress warning
        case GRC::BeaconError::INSUFFICIENT_FUNDS:
            throw JSONRPCError(
                RPC_WALLET_INSUFFICIENT_FUNDS,
                "Available balance too low to send a beacon transaction");
        case GRC::BeaconError::MISSING_KEY:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "Beacon private key missing or invalid");
        case GRC::BeaconError::NO_CPID:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "No CPID detected. Cannot send a beacon in non-cruncher mode");
        case GRC::BeaconError::NOT_NEEDED:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "An active beacon already exists for this CPID");
        case GRC::BeaconError::PENDING:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "A beacon advertisement is already pending for this CPID");
        case GRC::BeaconError::TX_FAILED:
            throw JSONRPCError(
                RPC_WALLET_ERROR,
                "Unable to send beacon transaction. See debug.log");
        case GRC::BeaconError::V14_NOT_ENABLED:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "v3 beacons are not yet active (requires block version 14)");
        case GRC::BeaconError::WALLET_LOCKED:
            throw JSONRPCError(
                RPC_WALLET_UNLOCK_NEEDED,
                "Wallet locked. Unlock it fully to send a beacon transaction");
        case GRC::BeaconError::ALEADY_IN_MEMPOOL:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "Beacon transaction for this CPID is already in the mempool. If it is this wallet's "
                "advertisement, advertising again an hour after sending replaces it");
        case GRC::BeaconError::OUT_OF_SYNC:
            throw JSONRPCError(RPC_MISC_ERROR, "The wallet must be in sync to advertise a beacon.");
        case GRC::BeaconError::KEY_HELD_BY_ANOTHER_CPID:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "The beacon registry knows this beacon key under another CPID. Generate a new beacon key and use "
                "that one.");
    }

    throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
}

static const RPCHelpMan beaconauth_help{
    "beaconauth",
    "Generate a beacon key pair and return the public key hex. "
    "Use the public key to obtain a BOINC account ownership proof from a project "
    "that supports the ownership proof extension, then call advertisebeaconv3 with "
    "the proof to send the beacon. Requires wallet to be fully unlocked.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "result", "\"SUCCESS\" on success."},
            {RPCResult::Type::STR, "cpid", "The CPID associated with the beacon."},
            {RPCResult::Type::STR_HEX, "public_key", "The beacon's public key."},
            {RPCResult::Type::STR, "verification_code", "The beacon's verification code."},
            {RPCResult::Type::BOOL, "covered_by_seed_phrase", /*optional=*/true,
                "Whether the new beacon key is recoverable from the wallet's seed phrase "
                "(present only on phrase-backed wallets)."},
        }},
    RPCExamples{
        HelpExampleCli("beaconauth", "") +
        HelpExampleRpc("beaconauth", "")},
};
const RPCHelpMan& beaconauth_helpman() { return beaconauth_help; }

UniValue beaconauth(const UniValue& params)
{
    EnsureWalletIsUnlocked();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const GRC::ResearcherPtr researcher = GRC::Researcher::Get();
    const GRC::CpidOption cpid = researcher->Id().TryCpid();

    if (!cpid) {
        throw JSONRPCError(
            RPC_INVALID_REQUEST,
            "No CPID detected. Cannot generate beacon keys in non-cruncher mode");
    }

    GRC::AdvertiseBeaconResult result = GRC::GenerateBeaconKey(*cpid);

    if (auto public_key_option = result.TryPublicKey()) {
        const GRC::Beacon beacon(std::move(*public_key_option));

        UniValue res(UniValue::VOBJ);

        res.pushKV("result", "SUCCESS");
        res.pushKV("cpid", cpid->ToString());
        res.pushKV("public_key", HexStr(beacon.m_public_key));
        res.pushKV("verification_code", beacon.GetVerificationCode());

        // When the wallet is phrase-backed, report whether the freshly
        // generated beacon key is recoverable from the seed phrase, so a
        // migrating cruncher can verify the rotation target before
        // advertising it.
        if (pwalletMain->HasSeedPhrase()) {
            res.pushKV("covered_by_seed_phrase",
                       pwalletMain->ClassifySeedPhraseKey(beacon.m_public_key.GetID())
                           == CWallet::SeedPhraseKeyClass::COVERED);
        }

        return res;
    }

    switch (result.Error()) {
        case GRC::BeaconError::NONE:
            break; // suppress warning
        case GRC::BeaconError::MISSING_KEY:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "Failed to generate beacon key");
        default:
            break;
    }

    throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
}

static const RPCHelpMan advertisebeaconv3_help{
    "advertisebeaconv3",
    "Send a v3 beacon with a BOINC account ownership proof. Requires wallet to be fully unlocked.",
    {
        {"ownership_proof_xml", RPCArg::Type::STR, RPCArg::Optional::NO,
            "The XML block returned by the BOINC project's proof-of-account-ownership page. "
            "Must contain <master_url>, <msg>, and <signature> elements. The <msg> field "
            "should have the format \"{account_id} {beacon_public_key_hex}\" "
            "(the project generates this when you enter the beacon public key from beaconauth)."},
        {"force", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, send the beacon even when an active or pending beacon already exists "
            "for your CPID. Useful if you lose a wallet with your original beacon keys; not "
            "necessary otherwise. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "result", "\"SUCCESS\" on success."},
            {RPCResult::Type::STR, "cpid", "The CPID associated with the beacon."},
            {RPCResult::Type::STR_HEX, "public_key", "The beacon's public key."},
            {RPCResult::Type::STR, "verification_code", "The beacon's verification code."},
        }},
    RPCExamples{
        HelpExampleCli("advertisebeaconv3", "\"<xml>...</xml>\"") +
        HelpExampleRpc("advertisebeaconv3", "\"<xml>...</xml>\"")},
};
const RPCHelpMan& advertisebeaconv3_helpman() { return advertisebeaconv3_help; }

UniValue advertisebeaconv3(const UniValue& params)
{
    if (OutOfSyncByAge()) {
        throw JSONRPCError(RPC_MISC_ERROR, "The wallet must be in sync to advertise a beacon.");
    }

    EnsureWalletIsUnlocked();

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const GRC::ResearcherPtr researcher = GRC::Researcher::Get();
    const GRC::CpidOption cpid = researcher->Id().TryCpid();

    if (!cpid) {
        throw JSONRPCError(
            RPC_INVALID_REQUEST,
            "No CPID detected. Cannot send a beacon in non-cruncher mode");
    }

    const bool force = params.size() >= 2 ? params[1].get_bool() : false;

    // Parse the XML block from the BOINC project.
    const std::string xml = params[0].get_str();

    const std::string master_url = TrimString(ExtractXML(xml, "<master_url>", "</master_url>"));
    const std::string msg = TrimString(ExtractXML(xml, "<msg>", "</msg>"));
    const std::string sig_b64 = TrimString(ExtractXML(xml, "<signature>", "</signature>"));

    if (master_url.empty() || msg.empty() || sig_b64.empty()) {
        throw JSONRPCError(
            RPC_INVALID_PARAMETER,
            "Failed to parse ownership proof XML. Expected <master_url>, <msg>, "
            "and <signature> elements.");
    }

    // Parse the msg field: "{account_id} {beacon_public_key_hex}"
    const size_t space_pos = msg.find(' ');

    if (space_pos == std::string::npos || space_pos + 1 >= msg.size()) {
        throw JSONRPCError(
            RPC_INVALID_PARAMETER,
            "Invalid <msg> format. Expected \"{account_id} {beacon_public_key_hex}\"");
    }

    uint32_t account_id = 0;
    if (!ParseUInt32(msg.substr(0, space_pos), &account_id) || account_id == 0) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid account ID in <msg> field");
    }

    const std::string public_key_hex = msg.substr(space_pos + 1);
    const std::vector<uint8_t> pubkey_bytes = ParseHex(public_key_hex);
    CPubKey beacon_pubkey(pubkey_bytes);

    if (!beacon_pubkey.IsValid()) {
        throw JSONRPCError(
            RPC_INVALID_PARAMETER,
            "Invalid beacon public key in <msg> field");
    }

    // Verify that the wallet holds the private key for this beacon.
    if (!pwalletMain->HaveKey(beacon_pubkey.GetID())) {
        throw JSONRPCError(
            RPC_INVALID_ADDRESS_OR_KEY,
            "Wallet does not contain the private key for this beacon public key. "
            "Did you run beaconauth first?");
    }

    bool b64_invalid = false;
    const std::vector<uint8_t> rsa_sig_bytes = DecodeBase64(sig_b64.c_str(), &b64_invalid);

    if (b64_invalid || rsa_sig_bytes.empty()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid base64 in <signature> field");
    }

    GRC::Beacon beacon(beacon_pubkey);
    GRC::OwnershipProof proof;
    proof.m_master_url = master_url;
    proof.m_account_id = account_id;
    proof.m_rsa_signature = rsa_sig_bytes;

    GRC::AdvertiseBeaconResult result = GRC::SendBeaconContractV3(*cpid, beacon, std::move(proof), force);

    if (auto public_key_option = result.TryPublicKey()) {
        UniValue res(UniValue::VOBJ);

        res.pushKV("result", "SUCCESS");
        res.pushKV("cpid", cpid->ToString());
        res.pushKV("public_key", HexStr(*public_key_option));
        res.pushKV("verification_code", beacon.GetVerificationCode());

        return res;
    }

    switch (result.Error()) {
        case GRC::BeaconError::NONE:
            break; // suppress warning
        case GRC::BeaconError::INSUFFICIENT_FUNDS:
            throw JSONRPCError(
                RPC_WALLET_INSUFFICIENT_FUNDS,
                "Available balance too low to send a beacon transaction");
        case GRC::BeaconError::MISSING_KEY:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "Beacon private key missing or invalid");
        case GRC::BeaconError::NO_CPID:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "No CPID detected. Cannot send a beacon in non-cruncher mode");
        case GRC::BeaconError::NOT_NEEDED:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "An active beacon already exists for this CPID");
        case GRC::BeaconError::PENDING:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "A beacon advertisement is already pending for this CPID");
        case GRC::BeaconError::TX_FAILED:
            throw JSONRPCError(
                RPC_WALLET_ERROR,
                "Unable to send beacon transaction. See debug.log");
        case GRC::BeaconError::V14_NOT_ENABLED:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "v3 beacons are not yet active (requires block version 14)");
        case GRC::BeaconError::WALLET_LOCKED:
            throw JSONRPCError(
                RPC_WALLET_UNLOCK_NEEDED,
                "Wallet locked. Unlock it fully to send a beacon transaction");
        case GRC::BeaconError::ALEADY_IN_MEMPOOL:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "Beacon transaction for this CPID is already in the mempool. If it is this wallet's "
                "advertisement, advertising again an hour after sending replaces it");
        case GRC::BeaconError::OUT_OF_SYNC:
            throw JSONRPCError(RPC_MISC_ERROR, "The wallet must be in sync to advertise a beacon.");
        case GRC::BeaconError::KEY_HELD_BY_ANOTHER_CPID:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "The beacon registry knows this beacon key under another CPID. Generate a new beacon key and use "
                "that one.");
    }

    throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
}

static const RPCHelpMan revokebeacon_help{
    "revokebeacon",
    "Revoke a beacon. Requires wallet to be fully unlocked.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID associated with the beacon to revoke. If omitted, uses the current CPID."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "result", "\"SUCCESS\" on success."},
            {RPCResult::Type::STR, "cpid", "The CPID associated with the revoked beacon."},
            {RPCResult::Type::STR_HEX, "public_key", "The revoked beacon's public key."},
        }},
    RPCExamples{
        HelpExampleCli("revokebeacon", "") +
        HelpExampleRpc("revokebeacon", "")},
};
const RPCHelpMan& revokebeacon_helpman() { return revokebeacon_help; }

UniValue revokebeacon(const UniValue& params)
{
    if (OutOfSyncByAge()) {
        throw JSONRPCError(RPC_MISC_ERROR, "The wallet must be in sync to revoke a beacon.");
    }

    EnsureWalletIsUnlocked();

    const GRC::CpidOption cpid = params.size() == 1
        ? GRC::MiningId::Parse(params[0].get_str()).TryCpid()
        : GRC::Researcher::Get()->Id().TryCpid();

    if (!cpid) {
        throw JSONRPCError(
            params.size() == 1 ? RPC_INVALID_PARAMETER : RPC_INVALID_REQUEST,
            params.size() == 1 ? "Invalid CPID." : "No CPID configured for this wallet.");
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const GRC::AdvertiseBeaconResult result = GRC::Researcher::Get()->RevokeBeacon(*cpid);

    if (auto public_key_option = result.TryPublicKey()) {
        UniValue res(UniValue::VOBJ);

        res.pushKV("result", "SUCCESS");
        res.pushKV("cpid", cpid->ToString());
        res.pushKV("public_key", HexStr(*public_key_option));

        return res;
    }

    switch (result.Error()) {
        case GRC::BeaconError::NONE:
            break; // suppress warning
        case GRC::BeaconError::INSUFFICIENT_FUNDS:
            throw JSONRPCError(
                RPC_WALLET_INSUFFICIENT_FUNDS,
                "Available balance too low to send a beacon transaction");
        case GRC::BeaconError::MISSING_KEY:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "Beacon private key missing or invalid for CPID");
        case GRC::BeaconError::NO_CPID:
            throw JSONRPCError(RPC_INVALID_REQUEST, "No active beacon for CPID");
        case GRC::BeaconError::NOT_NEEDED:
            throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
        case GRC::BeaconError::PENDING:
            throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
        case GRC::BeaconError::TX_FAILED:
            throw JSONRPCError(
                RPC_WALLET_ERROR,
                "Unable to send beacon transaction. See debug.log");
        case GRC::BeaconError::V14_NOT_ENABLED:
            throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
        case GRC::BeaconError::WALLET_LOCKED:
            throw JSONRPCError(
                RPC_WALLET_UNLOCK_NEEDED,
                "Wallet locked. Unlock it fully to send a beacon transaction");
        case GRC::BeaconError::ALEADY_IN_MEMPOOL:
            throw JSONRPCError(
                RPC_INVALID_REQUEST,
                "Beacon transaction for this CPID is already in the mempool");
        case GRC::BeaconError::OUT_OF_SYNC:
            throw JSONRPCError(RPC_MISC_ERROR, "The wallet must be in sync to revoke a beacon.");
        case GRC::BeaconError::KEY_HELD_BY_ANOTHER_CPID:
            throw JSONRPCError(
                RPC_INVALID_ADDRESS_OR_KEY,
                "The beacon registry knows this beacon key under another CPID. Generate a new beacon key and use "
                "that one.");
    }

    throw JSONRPCError(RPC_INTERNAL_ERROR, "Unexpected error occurred");
}

static const RPCHelpMan beaconreport_help{
    "beaconreport",
    "Displays the list of valid beacons in the network.",
    {
        {"active_only", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, return only active (non-expired) beacons. "
            "Default: false (also includes expired beacons)."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::STR, "cpid", "CPID for the beacon."},
                    {RPCResult::Type::STR, "address", "Beacon payout address."},
                    {RPCResult::Type::NUM_TIME, "timestamp", "Beacon timestamp."},
                    {RPCResult::Type::STR_HEX, "hash", "Beacon hash."},
                    {RPCResult::Type::STR_HEX, "prev_beacon_hash", "Previous beacon hash in the chainlet."},
                    {RPCResult::Type::NUM, "status", "Beacon status raw value."},
                    {RPCResult::Type::STR, "status_text", "Beacon status text."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("beaconreport", "") +
        HelpExampleCli("beaconreport", "true") +
        HelpExampleRpc("beaconreport", "")},
};
const RPCHelpMan& beaconreport_helpman() { return beaconreport_help; }

UniValue beaconreport(const UniValue& params)
{
    bool active_only = false;

    if (params.size() == 1)
    {
        active_only = params[0].getBool();
    }

    UniValue results(UniValue::VARR);

    std::vector<std::pair<GRC::Cpid, GRC::Beacon_ptr>> active_beacon_ptrs;

    int64_t now = GetAdjustedTime();

    // Minimize the lock on cs_main.
    {
        LOCK(cs_main);

        const auto& beacon_map = GRC::GetBeaconRegistry().Beacons();

        active_beacon_ptrs.reserve(beacon_map.size());
        active_beacon_ptrs.assign(beacon_map.begin(), beacon_map.end());
    }

    for (const auto& beacon_pair : active_beacon_ptrs)
    {
        UniValue entry(UniValue::VOBJ);

        if (active_only && beacon_pair.second->Expired(now)) continue;

        entry.pushKV("cpid", beacon_pair.first.ToString());
        entry.pushKV("address", EncodeDestination(beacon_pair.second->GetAddress()));
        entry.pushKV("timestamp", beacon_pair.second->m_timestamp);
        entry.pushKV("hash", beacon_pair.second->m_hash.GetHex());
        entry.pushKV("prev_beacon_hash", beacon_pair.second->m_previous_hash.GetHex());
        entry.pushKV("status", beacon_pair.second->m_status.Raw());
        entry.pushKV("status_text", beacon_pair.second->StatusToString());

        results.push_back(entry);
    }

    return results;
}

static const RPCHelpMan beaconconvergence_help{
    "beaconconvergence",
    "Displays verified and pending beacons from the scraper or subscriber viewpoint. "
    "Output has three sections: verified_beacons_from_scraper_global (the scraper's "
    "local verified-beacon map; empty on non-scraper nodes), "
    "verified_beacons_from_latest_convergence (verified beacons from the latest "
    "all-scrapers convergence, to be activated in the next superblock), and "
    "pending_beacons_from_GetConsensusBeaconList (pending beacons; subject to a one-hour "
    "ladder, so this lags the pendingbeaconreport RPC).",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "verified_beacons_from_scraper_global", "",
                {
                    {RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::STR, "cpid", "CPID."},
                            {RPCResult::Type::STR, "verification_code", "Verification code."},
                            {RPCResult::Type::NUM_TIME, "timestamp", "Beacon timestamp."},
                        }},
                }},
            {RPCResult::Type::ARR, "verified_beacons_from_latest_convergence", "",
                {
                    {RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::STR, "cpid", "CPID."},
                            {RPCResult::Type::STR, "verification_code", "Verification code."},
                            {RPCResult::Type::NUM_TIME, "timestamp", "Beacon timestamp."},
                        }},
                }},
            {RPCResult::Type::ARR, "pending_beacons_from_GetConsensusBeaconList", "",
                {
                    {RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::STR, "cpid", "CPID."},
                            {RPCResult::Type::STR, "verification_code", "Verification code."},
                            {RPCResult::Type::NUM_TIME, "timestamp", "Beacon timestamp."},
                        }},
                }},
        }},
    RPCExamples{
        HelpExampleCli("beaconconvergence", "") +
        HelpExampleRpc("beaconconvergence", "")},
};
const RPCHelpMan& beaconconvergence_helpman() { return beaconconvergence_help; }

UniValue beaconconvergence(const UniValue& params)
{
    UniValue results(UniValue::VOBJ);

    UniValue verified_from_global(UniValue::VARR);
    ScraperPendingBeaconMap verified_beacons_from_global = GetVerifiedBeaconsForReport(true);

    for (const auto& verified_beacon_pair : verified_beacons_from_global)
    {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("cpid", verified_beacon_pair.second.cpid);
        entry.pushKV("verification_code", verified_beacon_pair.first);
        entry.pushKV("timestamp", verified_beacon_pair.second.timestamp);

        verified_from_global.push_back(entry);
    }

    results.pushKV("verified_beacons_from_scraper_global", verified_from_global);

    UniValue verified_from_convergence(UniValue::VARR);
    ScraperPendingBeaconMap verified_beacons_from_convergence = GetVerifiedBeaconsForReport(false);

    for (const auto& verified_beacon_pair : verified_beacons_from_convergence)
    {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("cpid", verified_beacon_pair.second.cpid);
        entry.pushKV("verification_code", verified_beacon_pair.first);
        entry.pushKV("timestamp", verified_beacon_pair.second.timestamp);

        verified_from_convergence.push_back(entry);
    }

    results.pushKV("verified_beacons_from_latest_convergence", verified_from_convergence);

    UniValue pending(UniValue::VARR);
    ScraperPendingBeaconMap pending_beacons = GetPendingBeaconsForReport();

    for (const auto& beacon_pair : pending_beacons)
    {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("cpid", beacon_pair.second.cpid);
        entry.pushKV("verification_code", beacon_pair.first);
        entry.pushKV("timestamp", beacon_pair.second.timestamp);

        pending.push_back(entry);
    }

    results.pushKV("pending_beacons_from_GetConsensusBeaconList", pending);

    return results;
}

static const RPCHelpMan pendingbeaconreport_help{
    "pendingbeaconreport",
    "Displays pending beacons directly from the beacon registry.",
    {},
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::STR, "cpid", "CPID."},
                    {RPCResult::Type::STR, "key_id", "Beacon key id."},
                    {RPCResult::Type::STR, "address", "Beacon payout address."},
                    {RPCResult::Type::NUM_TIME, "timestamp", "Beacon timestamp."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("pendingbeaconreport", "") +
        HelpExampleRpc("pendingbeaconreport", "")},
};
const RPCHelpMan& pendingbeaconreport_helpman() { return pendingbeaconreport_help; }

UniValue pendingbeaconreport(const UniValue& params)
{
    UniValue results(UniValue::VARR);

    std::vector<std::pair<CKeyID, GRC::Beacon_ptr>> pending_beacons;

    // Minimize the lock on cs_main.
    {
        LOCK(cs_main);

        const auto& pending_beacon_map = GRC::GetBeaconRegistry().PendingBeacons();

        pending_beacons.reserve(pending_beacon_map.size());
        pending_beacons.assign(pending_beacon_map.begin(), pending_beacon_map.end());
    }

    for (const auto& pending_beacon_pair : pending_beacons)
    {
        UniValue entry(UniValue::VOBJ);

        const CKeyID& key_id = pending_beacon_pair.first;
        CTxDestination address(key_id);

        entry.pushKV("cpid", pending_beacon_pair.second->m_cpid.ToString());
        entry.pushKV("key_id", pending_beacon_pair.first.ToString());
        entry.pushKV("address", EncodeDestination(address));
        entry.pushKV("timestamp", pending_beacon_pair.second->m_timestamp);

        results.push_back(entry);
    }

    return results;
}

static const RPCHelpMan beaconstatus_help{
    "beaconstatus",
    "Displays the status of your beacon, or of the specified beacon on the network.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID to look up. Defaults to the current wallet CPID."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "active", "Active beacons for this CPID.",
                {
                    {RPCResult::Type::ELISION, "", "beacon entry (cpid, active, pending, expired, renewable, timestamp, address, public_key, private_key_available, magnitude, verification_code, is_mine)"},
                }},
            {RPCResult::Type::ARR, "pending", "Pending beacons for this CPID.",
                {
                    {RPCResult::Type::ELISION, "", "beacon entry (same fields as active)"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("beaconstatus", "") +
        HelpExampleRpc("beaconstatus", "")},
};
const RPCHelpMan& beaconstatus_helpman() { return beaconstatus_help; }

UniValue beaconstatus(const UniValue& params)
{
    const GRC::MiningId mining_id = params.size() > 0
        ? GRC::MiningId::Parse(params[0].get_str())
        : GRC::Researcher::Get()->Id();

    if (!mining_id.Valid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid CPID.");
    }

    const GRC::CpidOption cpid = mining_id.TryCpid();

    if (!cpid) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "No beacon for non-cruncher.");
    }

    const int64_t now = GetAdjustedTime();
    const bool is_mine = GRC::Researcher::Get()->Id() == *cpid;

    UniValue res(UniValue::VOBJ);
    UniValue active(UniValue::VARR);
    UniValue pending(UniValue::VARR);

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const GRC::BeaconRegistry& beacons = GRC::GetBeaconRegistry();

    if (const GRC::BeaconOption beacon = beacons.Try(*cpid)) {
        UniValue entry(UniValue::VOBJ);
        entry.pushKV("cpid", cpid->ToString());
        entry.pushKV("active", !beacon->Expired(now));
        entry.pushKV("pending", false);
        entry.pushKV("expired", beacon->Expired(now));
        entry.pushKV("renewable", beacon->Renewable(now));
        entry.pushKV("timestamp", TimestampToHRDate(beacon->m_timestamp));
        entry.pushKV("address", EncodeDestination(beacon->GetAddress()));
        entry.pushKV("public_key", HexStr(beacon->m_public_key));
        entry.pushKV("private_key_available", beacon->WalletHasPrivateKey(pwalletMain));
        entry.pushKV("magnitude", GRC::Quorum::GetMagnitude(*cpid).Floating());
        entry.pushKV("verification_code", beacon->GetVerificationCode());
        entry.pushKV("is_mine", is_mine);

        active.push_back(entry);
    }

    for (const auto& beacon_ptr : beacons.FindPending(*cpid)) {
        UniValue entry(UniValue::VOBJ);
        entry.pushKV("cpid", cpid->ToString());
        entry.pushKV("active", false);
        entry.pushKV("pending", true);
        entry.pushKV("expired", beacon_ptr->Expired(now));
        entry.pushKV("renewable", false);
        entry.pushKV("timestamp", TimestampToHRDate(beacon_ptr->m_timestamp));
        entry.pushKV("address", EncodeDestination(beacon_ptr->GetAddress()));
        entry.pushKV("public_key", HexStr(beacon_ptr->m_public_key));
        entry.pushKV("private_key_available", beacon_ptr->WalletHasPrivateKey(pwalletMain));
        entry.pushKV("magnitude", 0);
        entry.pushKV("verification_code", beacon_ptr->GetVerificationCode());
        entry.pushKV("is_mine", is_mine);

        pending.push_back(entry);
    }

    res.pushKV("active", active);
    res.pushKV("pending", pending);

    return res;
}

static const RPCHelpMan beaconaudit_help{
    "beaconaudit",
    "Conduct a consistency audit for beacon contracts and the beacon chain for the given CPID. "
    "Currently limited to looking at multiple renewals for the same CPID in the same block and "
    "reporting inconsistencies between the normal contract order and the historical beacon entries "
    "(beacon chainlet) for the CPID.",
    {
        {"errors_only", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, return only errors. Default: true."},
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID to audit. Defaults to the current wallet CPID. Use \"*\" for all active CPIDs."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Audit report (see beaconaudit output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "audit fields"},
        }},
    RPCExamples{
        HelpExampleCli("beaconaudit", "") +
        HelpExampleCli("beaconaudit", "true \"*\"") +
        HelpExampleRpc("beaconaudit", "")},
};
const RPCHelpMan& beaconaudit_helpman() { return beaconaudit_help; }

UniValue beaconaudit(const UniValue& params)
{
    bool errors_only = true;
    bool global = false;

    GRC::MiningId mining_id;

    if (params.size() > 0) {
        errors_only = params[0].get_bool();
    }

    if (params.size() > 1) {
        if (params[1].get_str() == "*") {
            global = true;
        } else {
            mining_id = GRC::MiningId::Parse(params[1].get_str());
        }
    } else {
        mining_id = GRC::Researcher::Get()->Id();
    }

    if (!global && !mining_id.Valid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid CPID.");
    }

    const GRC::CpidOption cpid = mining_id.TryCpid();

    if (!global && !cpid) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "No beacon for non-cruncher.");
    }

    LOCK(cs_main);

    // Only allow auditing when at or above block V11 threshold.
    if (!IsV11Enabled(pindexBest->nHeight)) {
        throw JSONRPCError(RPC_INVALID_REQUEST, "This function cannot be called when the wallet height is below the block V11"
                                                "threshold.");
    }

    // Find Fern starting block.
    CBlockIndex* block_index = GRC::BlockFinder::FindByHeight(Params().GetConsensus().BlockV11Height);

    std::set<GRC::Cpid> cpids;

    typedef std::tuple<GRC::Contract, CTransaction, unsigned int, CBlockIndex*> BeaconContext;

    std::multimap<GRC::Cpid, BeaconContext> beacon_contracts;

    // This form of block index traversal starts at the first V11 block and continues to pIndexBest (inclusive).
    while (block_index) {
        CBlock block;

        if (!ReadBlockFromDisk(block, block_index, Params().GetConsensus())) {
            throw JSONRPCError(RPC_DATABASE_ERROR, "Unable to read block from disk. Your blockchain files are corrupted.");
        }

        std::set<GRC::Cpid> cpids_in_block;
        std::multimap<GRC::Cpid, BeaconContext> beacon_contracts_in_block;

        for (unsigned int i = 0; i < block.vtx.size(); ++i) {

            for (const auto& tx_contract: block.vtx[i].GetContracts()) {
                if (tx_contract.m_type != GRC::ContractType::BEACON) continue;

                GRC::BeaconPayload beacon_payload = tx_contract.CopyPayloadAs<GRC::BeaconPayload>();

                // If not global (all cpids) and payload cpid does not match input parameter (specified cpid), continue.
                if (!global && beacon_payload.m_cpid != *cpid) continue;

                cpids_in_block.insert(beacon_payload.m_cpid);

                BeaconContext beacon_context {tx_contract, block.vtx[i], i, block_index};

                beacon_contracts_in_block.insert({ beacon_payload.m_cpid, beacon_context });
            }
        }

        for (const auto& cpid_in_block : cpids_in_block) {
            if (beacon_contracts_in_block.count(cpid_in_block) > 1) {
                cpids.insert(cpid_in_block);

                auto beacons_to_insert = beacon_contracts_in_block.equal_range(cpid_in_block);

                for (auto iter = beacons_to_insert.first; iter != beacons_to_insert.second; ++iter) {
                    beacon_contracts.insert({ iter->first, iter->second });
                }
            }
        }

        // If we are at pIndexBest (i.e. no pnext), then break.
        if (block_index->pnext) {
            block_index = block_index->pnext;
        } else {
            break;
        }
    }

    LogPrintf("INFO: %s: number of cpids = %u, number of beacon contracts = %u",
              __func__,
              cpids.size(),
              beacon_contracts.size());

    UniValue res(UniValue::VOBJ);
    UniValue beacons_to_output(UniValue::VARR);

    GRC::BeaconRegistry& beacon_registry = GRC::GetBeaconRegistry();

    for (const auto& cpid_to_output : cpids) {
        UniValue beacon_contracts_output(UniValue::VARR);
        auto beacon_contracts_to_output = beacon_contracts.equal_range(cpid_to_output);

        uint256 prev_block_hash, prev_renewal_hash, prev_renewal_hash_report;

        for (auto beacon_contract_to_output = beacon_contracts_to_output.first;
             beacon_contract_to_output != beacon_contracts_to_output.second;
             ++beacon_contract_to_output) {
            bool prev_hash_mismatch_error = false;
            bool no_historical_entry_error = false;

            size_t i = std::distance(beacon_contracts_to_output.first, beacon_contract_to_output);

            UniValue beacon_contract_output(UniValue::VOBJ);

            uint256 beacon_hash = get<1>(beacon_contract_to_output->second).GetHash();

            GRC::Contract::Action action = get<0>(beacon_contract_to_output->second).m_action;

            const GRC::BeaconPayload& beacon_payload = get<0>(beacon_contract_to_output->second).CopyPayloadAs<GRC::BeaconPayload>();

            GRC::BeaconOption historical_beacon_entry =
                beacon_registry.FindHistorical(get<1>(beacon_contract_to_output->second).GetHash());

            if (historical_beacon_entry) {
                if (action == GRC::ContractAction::ADD && historical_beacon_entry->m_status == GRC::BeaconStatusForStorage::RENEWAL) {
                    if (i && prev_block_hash == get<3>(beacon_contract_to_output->second)->GetBlockHash()
                        && prev_renewal_hash != historical_beacon_entry->m_previous_hash) {
                        prev_hash_mismatch_error = true;
                    }

                    prev_renewal_hash_report = prev_renewal_hash;
                    prev_renewal_hash = beacon_hash;
                    prev_block_hash = get<3>(beacon_contract_to_output->second)->GetBlockHash();
                }
            } else {
                no_historical_entry_error = true;
            }

            if (!errors_only || prev_hash_mismatch_error || no_historical_entry_error) {
                beacon_contract_output.pushKV("height", get<3>(beacon_contract_to_output->second)->nHeight);
                beacon_contract_output.pushKV("vtx_index", (uint64_t) get<2>(beacon_contract_to_output->second));
                beacon_contract_output.pushKV("txid", beacon_hash.ToString());
                beacon_contract_output.pushKV("tx_time", (int64_t) get<1>(beacon_contract_to_output->second).nTime);
                beacon_contract_output.pushKV("tx_time_string", FormatISO8601DateTime(get<1>(beacon_contract_to_output->second).nTime));
                beacon_contract_output.pushKV("action", action.ToString());

                beacon_contract_output.pushKV("same_block_renewal_prev_hash_mismatch", prev_hash_mismatch_error);

                if (prev_hash_mismatch_error) {
                    beacon_contract_output.pushKV("previous_renewal_hash_via_contract_traversal",
                                                  prev_renewal_hash_report.ToString());
                    beacon_contract_output.pushKV("previous_renewal_hash_by_historical_beacon_entry",
                                                  historical_beacon_entry->m_previous_hash.ToString());
                }

                if (!no_historical_entry_error) {
                    beacon_contract_output.pushKV("status", historical_beacon_entry->StatusToString());
                } else {
                    beacon_contract_output.pushKV("status", "no historical entry");
                }

                beacon_contracts_output.push_back(beacon_contract_output);
            }
        }

        UniValue beacon(UniValue::VOBJ);

        if (!beacon_contracts_output.empty()) {
            beacon.pushKV("cpid", cpid_to_output.ToString());
            beacon.pushKV("contracts", beacon_contracts_output);
            beacons_to_output.push_back(beacon);
        }
    }

    res.pushKV("cpids_with_more_than_one_beacon_contract_in_block", beacons_to_output);

    return res;
}

static const RPCHelpMan explainmagnitude_help{
    "explainmagnitude",
    "Itemize a CPID's magnitude contribution by project.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID to explain magnitude for. Defaults to the current wallet CPID."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::STR, "project", "Project name (or \"total\" for the summary row)."},
                    {RPCResult::Type::NUM, "rac", "Recent average credit for the project."},
                    {RPCResult::Type::NUM, "magnitude", "Magnitude contribution from the project."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("explainmagnitude", "") +
        HelpExampleRpc("explainmagnitude", "")},
};
const RPCHelpMan& explainmagnitude_helpman() { return explainmagnitude_help; }

UniValue explainmagnitude(const UniValue& params)
{
    const GRC::MiningId mining_id = params.size() > 0
        ? GRC::MiningId::Parse(params[0].get_str())
        : GRC::Researcher::Get()->Id();

    if (!mining_id.Valid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid CPID.");
    }

    const GRC::CpidOption cpid = mining_id.TryCpid();

    if (!cpid) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "No data for non-cruncher.");
    }

    UniValue res(UniValue::VARR);
    double total_rac = 0;
    double total_magnitude = 0;

    for (const auto& project : GRC::Quorum::ExplainMagnitude(*cpid)) {
        total_rac += project.m_rac;
        total_magnitude += project.m_magnitude;

        UniValue entry(UniValue::VOBJ);

        entry.pushKV("project", project.m_name);
        entry.pushKV("rac", project.m_rac);
        entry.pushKV("magnitude", project.m_magnitude);

        res.push_back(entry);
    }

    UniValue total(UniValue::VOBJ);

    total.pushKV("project", "total");
    total.pushKV("rac", total_rac);
    total.pushKV("magnitude", total_magnitude);

    res.push_back(total);

    return res;
}

static const RPCHelpMan lifetime_help{
    "lifetime",
    "Display research rewards for the lifetime of a CPID.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID to look up. Defaults to the current wallet CPID."},
    },
    RPCResult{RPCResult::Type::OBJ_DYN, "", "Block height -> research subsidy (GRC) for each block that paid the CPID research rewards: for staking the block, or for an MRC (Manual Research Claim) in it.",
        {
            {RPCResult::Type::STR_AMOUNT, "height", "Research subsidy (GRC) paid in that block. The subsidy of an MRC is given before the MRC fee; the researcher receives it less the fee."},
        }},
    RPCExamples{
        HelpExampleCli("lifetime", "") +
        HelpExampleRpc("lifetime", "")},
};
const RPCHelpMan& lifetime_helpman() { return lifetime_help; }

UniValue lifetime(const UniValue& params)
{
    const GRC::MiningId mining_id = params.size() > 0
        ? GRC::MiningId::Parse(params[0].get_str())
        : GRC::Researcher::Get()->Id();

    if (!mining_id.Valid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid CPID.");
    }

    const GRC::CpidOption cpid = mining_id.TryCpid();

    if (!cpid) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "No data for non-cruncher.");
    }

    UniValue results(UniValue::VOBJ);

    LOCK(cs_main);

    for (const CBlockIndex* pindex = pindexGenesisBlock;
        pindex;
        pindex = pindex->pnext)
    {
        CAmount research_subsidy = 0;

        if (pindex->GetMiningId() == *cpid) {
            research_subsidy += pindex->ResearchSubsidy();
        }

        for (const auto& mrc_researcher : pindex->m_mrc_researchers) {
            if (mrc_researcher->m_cpid == *cpid) {
                research_subsidy += mrc_researcher->m_research_subsidy;
            }
        }

        if (research_subsidy > 0) {
            results.pushKV(ToString(pindex->nHeight), ValueFromAmount(research_subsidy));
        }
    }

    return results;
}

static const RPCHelpMan magnitude_help{
    "magnitude",
    "Display magnitude information for the specified CPID, or for the current wallet CPID if omitted.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "CPID to look up. Defaults to the current wallet CPID."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "Magnitude report (see MagnitudeReport output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "report fields"},
        }},
    RPCExamples{
        HelpExampleCli("magnitude", "") +
        HelpExampleRpc("magnitude", "")},
};
const RPCHelpMan& magnitude_helpman() { return magnitude_help; }

UniValue magnitude(const UniValue& params)
{
    const GRC::MiningId mining_id = params.size() > 0
        ? GRC::MiningId::Parse(params[0].get_str())
        : GRC::Researcher::Get()->Id();

    if (!mining_id.Valid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid CPID.");
    }

    if (const GRC::CpidOption cpid = mining_id.TryCpid()) {
        LOCK(cs_main);

        return MagnitudeReport(*cpid);
    }

    throw JSONRPCError(RPC_INVALID_PARAMETER, "No data for non-cruncher.");
}

static const RPCHelpMan resetcpids_help{
    "resetcpids",
    "Reload CPIDs from the config file.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "Reset", "Always 1 on success."},
        }},
    RPCExamples{
        HelpExampleCli("resetcpids", "") +
        HelpExampleRpc("resetcpids", "")},
};
const RPCHelpMan& resetcpids_helpman() { return resetcpids_help; }

UniValue resetcpids(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    LOCK(cs_main);

    std::string error_msg;

    if (!gArgs.ReadConfigFiles(error_msg, true))
    {
        throw JSONRPCError(RPC_MISC_ERROR, error_msg);
    }

    GRC::Researcher::Reload();

    res.pushKV("Reset", 1);

    return res;
}

static const RPCHelpMan superblockage_help{
    "superblockage",
    "Display information regarding superblock age.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "Superblock Age", "Age in seconds of the current superblock."},
            {RPCResult::Type::STR, "Superblock Timestamp", "Human-readable timestamp of the current superblock."},
            {RPCResult::Type::NUM, "Superblock Block Number", "Block height at which the current superblock was committed."},
            {RPCResult::Type::NUM, "Pending Superblock Height", "Block height of the pending superblock, if any."},
        }},
    RPCExamples{
        HelpExampleCli("superblockage", "") +
        HelpExampleRpc("superblockage", "")},
};
const RPCHelpMan& superblockage_helpman() { return superblockage_help; }

UniValue superblockage(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    // Hold cs_main only long enough to read the current and pending
    // superblocks. SuperblockPtr is a refcounted handle to immutable data;
    // copying it out lets the formatting / pushKV calls run lock-free.
    GRC::SuperblockPtr superblock;
    int64_t pending_height = 0;
    {
        LOCK(cs_main);
        superblock = GRC::Quorum::CurrentSuperblock();
        pending_height = GRC::Quorum::PendingSuperblock().m_height;
    }

    res.pushKV("Superblock Age", superblock.Age(GetAdjustedTime()));
    res.pushKV("Superblock Timestamp", TimestampToHRDate(superblock.m_timestamp));
    res.pushKV("Superblock Block Number", superblock.m_height);
    res.pushKV("Pending Superblock Height", pending_height);

    return res;
}

static const RPCHelpMan superblocks_help{
    "superblocks",
    "Display data on recent superblocks.",
    {
        {"lookback", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Number of superblocks to show. Default: 14."},
        {"displaycontract", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Display the superblock contract. Default: false."},
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Show magnitude for a CPID across recent superblocks."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::ELISION, "", "superblock entry; shape depends on options"},
        }},
    RPCExamples{
        HelpExampleCli("superblocks", "") +
        HelpExampleCli("superblocks", "5 true") +
        HelpExampleRpc("superblocks", "")},
};
const RPCHelpMan& superblocks_helpman() { return superblocks_help; }

UniValue superblocks(const UniValue& params)
{
    UniValue res(UniValue::VARR);

    int lookback = 14;
    bool displaycontract = false;
    std::string cpid = "";

    if (params.size() > 0)
    {
        lookback = params[0].get_int();
        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: superblocks: lookback %i", lookback);
    }

    if (params.size() > 1)
    {
        displaycontract = params[1].get_bool();
        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: superblocks: display contract %i", displaycontract);
    }

    if (params.size() > 2)
    {
        cpid = params[2].get_str();
        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: superblocks: CPID %s", cpid);
    }

    LOCK(cs_main);

    res = SuperblockReport(lookback, displaycontract, cpid);

    return res;
}

//!
//! \brief Send a transaction that contains an administrative contract.
//!
//! Before invoking this command, import the master key used to sign and verify
//! transactions that contain administrative contracts. The label is optional:
//!
//!     importprivkey <private_key_hex> master
//!
//! Send some coins to the master key address if necessary:
//!
//!     sendtoaddress <address> <amount>
//!
//! To whitelist a project:
//!
//!     addkey add project projectname url (< v2)
//!
//!     addkey add project projectname url gdpr_controls (v2)
//!
//!     addkey add project projectname url gdpr_controls manual_greylist (v3)
//!
//! To de-whitelist a project:
//!
//!     addkey delete project projectname 1 (<= v2)
//!
//!     addkey delete project projectname (>= v3)
//!
//! Key examples:
//!
//!     To add:
//!
//!     v1: addkey add project milkyway@home http://milkyway.cs.rpi.edu/milkyway/@
//!     v2: addkey add project milkyway@home http://milkyway.cs.rpi.edu/milkyway/@ true
//!
//!     To manually greylist:
//!
//!     v3: addkey add project milkyway@home http://milkyway.cs.rpi.edu/milkyway/@ true true
//!
//!     To delete:
//!
//!     v1 or v2: addkey delete project milkyway@home
//!     v1 or v2: addkey delete project milkyway@home 1 (last parameter is a dummy)
//!     v2: addkey delete project milkyway@home 1 false (last two parameters are dummies)
//!     v3: addkey delete project milkyway@home (the dummy parameters are no longer needed for v3 deletes)
//!
//! GRC will only memorize the *last* value it finds for a key in the highest
//! block.
//!
static const RPCHelpMan addkey_help{
    "addkey",
    "Add or delete an administrative key in the Gridcoin contract system.\n"
    "Requires the wallet to be unlocked and the caller to hold the master key.\n"
    "The set of required and optional parameters depends on the key type, the "
    "action, and the currently-active protocol version. Parameter 5 carries "
    "different meanings for project (GDPR bool) and sidestake (description); "
    "parameters 6-7 apply only to <keytype>=project and are gated by protocol "
    "flags (v2 project contracts, v4 project contracts, block v13). See the "
    "per-parameter descriptions below.",
    {
        {"action", RPCArg::Type::STR, RPCArg::Optional::NO,
            "'add' or 'delete'."},
        {"keytype", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Contract type. One of: project, scraper, protocol, sidestake."},
        {"keyname", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Key name. For project: project short name. For scraper: Gridcoin "
            "address. For protocol: parameter key. For sidestake: Gridcoin "
            "destination address."},
        {"keyvalue", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Key value. Optional for project/scraper/sidestake delete; "
            "required otherwise. For project add: stats URL. For scraper "
            "add: 'true'|'false'|'explorer' (v13) or 'true'|'false' "
            "(pre-v13). For protocol: parameter value. For sidestake add: "
            "allocation percentage (0-100)."},
        {"type_specific", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Project add (v2 contracts and later): 'true' if GDPR "
            "stats-export protection is enforced, otherwise 'false'. "
            "Sidestake add: optional free-text description (any string). "
            "Pre-v2 / delete actions: ignored."},
        {"requires_external_adapter", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "project only, requires v4 project contracts: 'true' if the "
            "project requires an external adapter to collect stats, otherwise "
            "'false'. Pre-v4: reused for the manual greylist status (see next "
            "parameter)."},
        {"status", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "project only, requires v13 blocks: 'man_greylist' or "
            "'auto_greylist_override'. Omit for no manual status."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::OBJ, "contract", /*optional=*/false,
                "JSON serialization of the contract that was broadcast.", /*inner=*/{}},
            {RPCResult::Type::STR_HEX, "txid",
                "Transaction id of the contract-bearing transaction."},
        }},
    RPCExamples{
        HelpExampleCli("addkey",
            "add project milkyway@home http://milkyway.cs.rpi.edu/milkyway/@ true false")
      + HelpExampleCli("addkey",
            "delete project milkyway@home")
      + HelpExampleRpc("addkey",
            "\"add\", \"project\", \"milkyway@home\", "
            "\"http://milkyway.cs.rpi.edu/milkyway/@\", \"true\", \"false\"")
    }
};
const RPCHelpMan& addkey_helpman() { return addkey_help; }

UniValue addkey(const UniValue& params)
{
    // Absolute min/max across all (action, keytype, protocol-version) shapes
    // are enforced by `CRPCTable::execute`'s pre-dispatch IsValidNumArgs check
    // (the helpman declares 3..7). Shape-specific enforcement happens below,
    // once we've read the action and key type and can consult the live
    // protocol flags.
    bool project_v2_enabled = false;
    bool project_v4_enabled = false;
    bool block_v13_enabled = false;
    uint32_t contract_version = 0;

    {
        LOCK(cs_main);

        project_v2_enabled = IsProjectV2Enabled(nBestHeight);
        project_v4_enabled = IsProjectV4Enabled(nBestHeight);

        block_v13_enabled = IsV13Enabled(nBestHeight);
        contract_version = block_v13_enabled ? 3 : 2;
    }

    GRC::ContractAction action = GRC::ContractAction::UNKNOWN;
    GRC::Contract::Type type = GRC::ContractType::UNKNOWN;

    if (params[0].get_str() == "add") {
        action = GRC::ContractAction::ADD;
    } else if (params[0].get_str() == "delete") {
        action = GRC::ContractAction::REMOVE;
    }

    type = GRC::Contract::Type::Parse(params[1].get_str());

    size_t required_param_count = 4;
    size_t param_count_max = 4;

    // We only need to specify five parameters if v2 project contracts are enabled AND the action is add AND
    // the key type is project.
    if (project_v2_enabled
            && action == GRC::ContractAction::ADD
            && type == GRC::ContractType::PROJECT) {
        required_param_count = 5;

        if (block_v13_enabled) {
            param_count_max = 6;

            if (project_v4_enabled) {
                required_param_count = 6;
                param_count_max = 7;
            }
        } else {
            param_count_max = 5;
        }
    }

    if ((type == GRC::ContractType::PROJECT || type == GRC::ContractType::SCRAPER)
            && action == GRC::ContractAction::REMOVE) {
        required_param_count = 3;

        // This is for compatibility with scripts for project and scraper administration that may put something in the
        // fourth parameter because it was originally required even though ignored. The same principal applies
        // to v2, where the last two parameters for a remove can be supplied, but they will be ignored.
        if (project_v2_enabled) {
            param_count_max = 5;
        }
    }

    // For add a mandatory sidestake, the 4th parameter is the allocation and the description (5th parameter) is optional.
    if (type == GRC::ContractType::SIDESTAKE) {
        if (action == GRC::ContractAction::ADD) {
            required_param_count = 4;
            param_count_max = 5;
        } else {
            required_param_count = 3;
            param_count_max = 3;
        }
    }

    if (params.size() < required_param_count || params.size() > param_count_max) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("addkey %s %s: expected %u..%u parameters, got %u. "
                      "Check protocol version gating for this key type.",
                      params[0].get_str(), params[1].get_str(),
                      (unsigned)required_param_count, (unsigned)param_count_max,
                      (unsigned)params.size()));
    }

    // The shared helper, not a bare IsLocked(): addkey builds an administrative
    // contract, and every sibling admin RPC refuses a staking-only wallet with
    // a message that says so. Without this it reached the builder and failed
    // with a generic "transaction creation failed".
    EnsureWalletIsUnlocked();

    if (!(type == GRC::ContractType::PROJECT
          || type == GRC::ContractType::SCRAPER
          || type == GRC::ContractType::PROTOCOL
          || type == GRC::ContractType::SIDESTAKE)) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid contract type for addkey.");
    }

    if (action == GRC::ContractAction::UNKNOWN) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Action must be 'add' or 'delete'.");
    }

    GRC::Contract contract;

    switch (type.Value()) {
    case GRC::ContractType::PROJECT:
    {
        if (action == GRC::ContractAction::ADD) {
            bool gdpr_export_control = false;
            GRC::ProjectEntryStatus status = GRC::ProjectEntryStatus::UNKNOWN;

            if (block_v13_enabled) {
                bool requires_ext_adapter = false;
                uint32_t payload_version = 3;

                // We must do our own conversion to boolean here, because the 5th parameter can either be
                // a boolean for project or a string for sidestake, which means the client.cpp entry cannot contain a
                // unicode type specifier for the 5th parameter.
                if (ToLower(params[4].get_str()) == "true") {
                    gdpr_export_control = true;
                } else if (ToLower(params[4].get_str()) != "false") {
                    // Neither true or false - throw an exception.
                    throw JSONRPCError(RPC_INVALID_PARAMETER, "GDPR export parameter invalid. Must be true or false.");
                }

                if (project_v4_enabled) {
                    payload_version = 4;

                    if (params.size() == 6) {
                        if (ToLower(params[5].get_str()) == "true"){
                            requires_ext_adapter = true;
                        }
                    } else if (ToLower(params[5].get_str()) != "false") {
                        // Neither true or false - throw an exception.
                        throw JSONRPCError(RPC_INVALID_PARAMETER, "Requires external adapter parameter invalid. "
                                                                  "Must be true or false.");
                    }

                    if (params.size() == 7) {
                        if (ToLower(params[6].get_str()) == "man_greylist") {
                            status = GRC::ProjectEntryStatus::MAN_GREYLISTED;
                        } else if (ToLower(params[6].get_str()) == "auto_greylist_override") {
                            status = GRC::ProjectEntryStatus::AUTO_GREYLIST_OVERRIDE;
                        } else {
                            throw JSONRPCError(RPC_INVALID_PARAMETER, "project status specifier, if provided, "
                                                                      "must be either man_greylist "
                                                                      "or auto_greylist_override");
                        }
                    }
                } else {
                    if (params.size() == 6) {
                        if (ToLower(params[5].get_str()) == "man_greylist") {
                            status = GRC::ProjectEntryStatus::MAN_GREYLISTED;
                        } else if (ToLower(params[5].get_str()) == "auto_greylist_override") {
                            status = GRC::ProjectEntryStatus::AUTO_GREYLIST_OVERRIDE;
                        } else {
                            throw JSONRPCError(RPC_INVALID_PARAMETER, "project status specifier, if provided, must "
                                                                      "be either man_greylist "
                                                                      "or auto_greylist_override");
                        }
                    }
                }

                contract = GRC::MakeContract<GRC::Project>(
                            contract_version,
                            action,
                            payload_version,      // Contract payload version number, 3 or 4
                            params[2].get_str(),  // Name
                            params[3].get_str(),  // URL
                            gdpr_export_control,  // GDPR stats export protection enforced boolean
                            requires_ext_adapter, // Requires external adapter flag
                            status);   // manual greylist flag

            } else if (project_v2_enabled) {
                // We must do our own conversion to boolean here, because the 5th parameter can either be
                // a boolean for project or a string for sidestake, which means the client.cpp entry cannot contain a
                // unicode type specifier for the 5th parameter.
                if (ToLower(params[4].get_str()) == "true") {
                    gdpr_export_control = true;
                } else if (ToLower(params[4].get_str()) != "false") {
                    // Neither true or false - throw an exception.
                    throw JSONRPCError(RPC_INVALID_PARAMETER, "GDPR export parameter invalid. Must be true or false.");
                }

                contract = GRC::MakeContract<GRC::Project>(
                            contract_version,
                            action,
                            uint32_t{2},          // Contract payload version number, 2
                            params[2].get_str(),  // Name
                            params[3].get_str(),  // URL
                            gdpr_export_control); // GDPR stats export protection enforced boolean

            } else {
                contract = GRC::MakeContract<GRC::Project>(
                            contract_version,
                            action,
                            params[2].get_str(),  // Name
                            params[3].get_str()); // URL
            }
        } else if (action == GRC::ContractAction::REMOVE) {
            if (block_v13_enabled) {
                uint32_t payload_version = 3;

                if (project_v4_enabled) {
                    payload_version = 4;
                }

                contract = GRC::MakeContract<GRC::Project>(
                            contract_version,
                            action,
                            payload_version,                   // Contract payload version number, 3 or 4
                            params[2].get_str(),               // Name
                            std::string{},                     // URL ignored
                            false,                             // GDPR status irrelevant
                            false,                             // Requires external adapter flag irrelevant
                            GRC::ProjectEntryStatus::UNKNOWN); // manual greylisting or auto greylist override irrelevant

            } else if (project_v2_enabled) {
                contract = GRC::MakeContract<GRC::Project>(
                            contract_version,
                            action,
                            uint32_t{2},          // Contract payload version number, 2
                            params[2].get_str(),  // Name
                            std::string{},        // URL ignored
                            false);               // GDPR status irrelevant

            } else {
                contract = GRC::MakeContract<GRC::Project>(
                            contract_version,
                            action,
                            params[2].get_str(),  // Name
                            std::string{});       // URL ignored
           }
        }
        break;
    }
    case GRC::ContractType::SCRAPER:
    {
        std::string status_string = ToLower(params[3].get_str());
        GRC::ScraperEntryStatus status = GRC::ScraperEntryStatus::UNKNOWN;

        CTxDestination scraper_address = DecodeDestination(params[2].get_str());
        if (!IsValidDestination(scraper_address)) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Address specified for the scraper is invalid.");
        }

        if (block_v13_enabled) { // Contract version will be 3.
            CKeyID key_id = std::get<CKeyID>(scraper_address);

            if (action == GRC::ContractAction::ADD) {
                if (status_string == "false") {
                    status = GRC::ScraperEntryStatus::NOT_AUTHORIZED;
                } else if (status_string == "true") {
                    status = GRC::ScraperEntryStatus::AUTHORIZED;
                } else if (status_string == "explorer") {
                    status = GRC::ScraperEntryStatus::EXPLORER;
                } else {
                    JSONRPCError(RPC_INVALID_PARAMETER, "Status specified for the scraper is invalid.");
                }
            } else if (action == GRC::ContractAction::REMOVE) {
                status = GRC::ScraperEntryStatus::DELETED;
            }

            contract = GRC::MakeContract<GRC::ScraperEntryPayload>(
                        contract_version,
                        action,
                        uint32_t {2}, // Contract payload version number
                        key_id,
                        status);

        } else { // Block v13 not enabled. (Contract version will be 2.)
            if (action == GRC::ContractAction::ADD && !(status_string == "false" || status_string == "true")) {
                JSONRPCError(RPC_INVALID_PARAMETER, "Status specified for the scraper is invalid.");
            } else if (action == GRC::ContractAction::REMOVE) {
                status_string = "false";
            }

            // This form of ScraperEntryPayload generation matches the payload constructor that uses the Parse
            // function to convert legacy arguments into a native scraper entry.
            contract = GRC::MakeContract<GRC::ScraperEntryPayload>(
                        contract_version,
                        action,
                        EncodeDestination(scraper_address),
                        status_string);
        }
        break;
    }
    case GRC::ContractType::PROTOCOL:
    {
        // An entry for a scraper setting must hold a value the scraper can use. From block version 15 a contract
        // that adds one that does not is invalid, and addkey refuses it at any height.
        if (action == GRC::ContractAction::ADD && GRC::IsScraperProtocolKey(params[2].get_str())) {
            std::string reason;

            if (!GRC::CheckScraperEntryValue(params[2].get_str(), params[3].get_str(), reason)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Protocol entry %s = %s refused: %s",
                                                                    params[2].get_str(),
                                                                    params[3].get_str(),
                                                                    reason));
            }
        }

        if (block_v13_enabled) {
            GRC::ProtocolEntryStatus status = GRC::ProtocolEntryStatus::UNKNOWN;

            if (action == GRC::ContractAction::ADD) {
                status = GRC::ProtocolEntryStatus::ACTIVE;
            } else if (action == GRC::ContractAction::REMOVE) {
                status = GRC::ProtocolEntryStatus::DELETED;
            }

            contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                        contract_version,
                        action,
                        uint32_t {2},         // Contract payload version number
                        params[2].get_str(),  // key
                        params[3].get_str(),  // value
                        status);
        } else {
            contract = GRC::MakeLegacyContract(
                type.Value(),
                action,
                params[2].get_str(),   // key
                params[3].get_str());  // value
        }
        break;
    }
    case GRC::ContractType::SIDESTAKE:
    {
        if (block_v13_enabled) {
            CTxDestination sidestake_address = DecodeDestination(params[2].get_str());
            if (!IsValidDestination(sidestake_address)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Address specified for the sidestake is invalid.");
            }

            std::string description;
            if (params.size() > 4) {
                description = params[4].get_str();
            }

            // We have to do our own conversion here because the 4th parameter type specifier cannot be set other
            // than string in the client.cpp file.
            double allocation = 0.0;
            if (params.size() > 3 && !ParseDouble(params[3].get_str(), &allocation)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid allocation specified.");
            }

            allocation /= 100.0;

            if (allocation > 1.0) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Allocation specified is greater than 100.0%.");
            }

            contract = GRC::MakeContract<GRC::SideStakePayload>(
                contract_version,                                            // Contract version number (3+)
                action,                                                      // Contract action
                uint32_t {1},                                                // Contract payload version number
                sidestake_address,                                           // Sidestake destination
                allocation,                                                  // Sidestake allocation
                description,                                                 // Sidestake description
                GRC::MandatorySideStake::MandatorySideStakeStatus::MANDATORY // sidestake status
                );
        } else {
             throw JSONRPCError(RPC_INVALID_PARAMETER, "Sidestake contracts are not valid for block version less than v13.");
        }

        break;
    }
    case GRC::ContractType::BEACON:
        [[fallthrough]];
    case GRC::ContractType::CLAIM:
        [[fallthrough]];
    case GRC::ContractType::MESSAGE:
        [[fallthrough]];
    case GRC::ContractType::MRC:
        [[fallthrough]];
    case GRC::ContractType::POLL:
        [[fallthrough]];
    case GRC::ContractType::VOTE:
        [[fallthrough]];
    // POOL_REGISTER and POOL_APPROVE have their own dedicated RPCs
    // (registerpool / approvepool / removepool); they are not routed through
    // addkey. Listed here only to satisfy -Wswitch coverage.
    case GRC::ContractType::POOL_REGISTER:
        [[fallthrough]];
    case GRC::ContractType::POOL_APPROVE:
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid contract type for addkey.");
    case GRC::ContractType::UNKNOWN:
        [[fallthrough]];
    case GRC::ContractType::OUT_OF_BOUND:
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid contract type.");
    }

    if (!contract.RequiresMasterKey()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Not an admin contract type.");
    }

    std::pair<CWalletTx, std::string> result;
    {
        // GRC::SendContract is EXCLUSIVE_LOCKS_REQUIRED(cs_main) (Phase 2).
        // Scope kept narrow to avoid blocking other RPCs across the wider
        // construction work above.
        LOCK(cs_main);
        result = GRC::SendContract(contract);
    }
    std::string error = result.second;

    if (!error.empty()) {
        throw JSONRPCError(RPC_WALLET_ERROR, std::move(error));
    }

    UniValue res(UniValue::VOBJ);

    res.pushKV("contract", ContractToJson(contract));
    res.pushKV("txid", result.first.GetHash().ToString());

    return res;
}

// -----------------------------------------------------------------------------
// On-chain pool registration (issue #1783)
// -----------------------------------------------------------------------------

namespace {

//!
//! \brief Reject pool-mutating RPCs before V15 activation.
//!
//! Pre-V15 every POOL contract is rejected by ValidateAtHeight, but the
//! register/approve/remove/authorize RPCs would still build, sign, and
//! broadcast a transaction that the mempool then bounces with a generic
//! "coins already spent" — confusing, and it leaves a dead tx in the wallet.
//! Fail early with a precise message instead.
//!
void EnsurePoolRegistrationActive()
{
    int tip_height = 0;
    {
        LOCK(cs_main);
        tip_height = nBestHeight;
    }

    if (IsV15Enabled(tip_height)) {
        return;
    }

    const int v15_height = GetBlockV15Height();
    if (v15_height == std::numeric_limits<int>::max()) {
        throw JSONRPCError(RPC_INVALID_REQUEST,
            "On-chain pool registration (block version 15) is not active on this "
            "network yet; no activation height has been scheduled.");
    }

    throw JSONRPCError(RPC_INVALID_REQUEST,
        strprintf("On-chain pool registration (block version 15) is not active until "
                  "block %d (current height %d).", v15_height, tip_height));
}

GRC::Cpid ParseCpidArg(const UniValue& v)
{
    const std::string cpid_str = v.get_str();
    GRC::Cpid cpid = GRC::Cpid::Parse(cpid_str);

    // Cpid::Parse returns the zero CPID on malformed input. The zero CPID is
    // technically representable but is never a real BOINC external CPID, so
    // we reject it as an invalid argument.
    if (cpid == GRC::Cpid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            "Invalid CPID hex (must be 32 hex characters and not all zero).");
    }

    return cpid;
}

std::string PoolStatusName(const GRC::PoolStatus status)
{
    switch (status) {
        case GRC::PoolStatus::UNKNOWN:      return "UNKNOWN";
        case GRC::PoolStatus::PENDING:      return "PENDING";
        case GRC::PoolStatus::ACTIVE:       return "ACTIVE";
        case GRC::PoolStatus::DELETED:      return "DELETED";
        case GRC::PoolStatus::OUT_OF_BOUND: break;
    }
    return "UNKNOWN";
}

UniValue PoolToJson(const GRC::Pool& pool, int tip_height)
{
    UniValue out(UniValue::VOBJ);
    out.pushKV("cpid", pool.m_cpid.ToString());
    out.pushKV("name", pool.m_name);
    out.pushKV("url", pool.m_url);
    out.pushKV("operator_pubkey", pool.m_operator_key.IsValid()
                                      ? HexStr(pool.m_operator_key)
                                      : std::string{});
    out.pushKV("status", PoolStatusName(pool.m_status.Value()));
    out.pushKV("timestamp", pool.m_timestamp);

    // Grandfathered builtin slots carry a SYNTHETIC anchor hash
    // (Hash("POOL_BUILTIN_SEED:" + cpid)) rather than an on-chain transaction
    // hash: as contract_txid for an unclaimed seed, and as previous_contract_txid
    // on the first real claim of a builtin. getrawtransaction/gettransaction will
    // not find such a hash. Surface "builtin" (slot is grandfathered) and
    // "seed_anchored" (the current contract_txid is the synthetic seed, i.e. the
    // slot is still unclaimed) so callers can tell these apart from real entries.
    const bool is_builtin = GRC::GetPoolRegistry().IsBuiltin(pool.m_cpid);
    out.pushKV("builtin", is_builtin);
    out.pushKV("seed_anchored",
               is_builtin && pool.m_hash == GRC::PoolRegistry::BuiltinSeedHash(pool.m_cpid));
    out.pushKV("contract_txid", pool.m_hash.GetHex());
    out.pushKV("previous_contract_txid", pool.m_previous_hash.GetHex());

    // OPEN authorization fields. Empty pubkey means no OPEN has been
    // issued (or it was consumed by a POOL_REGISTER ADD).
    if (pool.m_authorized_operator_key.IsValid()) {
        out.pushKV("authorized_operator_pubkey", HexStr(pool.m_authorized_operator_key));
        out.pushKV("authorization_height", pool.m_authorization_height);
        out.pushKV("authorization_expired",
                   GRC::PoolRegistry::IsAuthorizationExpired(pool, tip_height));
    }

    // PENDING entries can be query-time expired after
    // consensus.PendingPoolRetention blocks; the chained entry remains
    // in storage but consensus treats it as absent for takeover checks.
    if (pool.m_status == GRC::PoolStatus::PENDING) {
        out.pushKV("pending_expired",
                   GRC::PoolRegistry::IsPendingExpired(pool, tip_height));
    }

    return out;
}

} // anonymous namespace

static const RPCHelpMan registerpool_help{
    "registerpool",
    "Register a Gridcoin mining pool on chain. Generates a fresh operator key "
    "from the wallet keypool, signs the registration payload with it, and "
    "broadcasts a POOL_REGISTER contract. The entry lands in PENDING status; "
    "a foundation-signed approvepool is required to flip it to ACTIVE. "
    "Requires the wallet to be unlocked.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::NO,
            "32-character hex CPID identifying the pool's BOINC account."},
        {"name", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Display name (e.g. \"grcpool.com\")."},
        {"url", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Pool website URL."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "cpid", "CPID the pool registered with."},
            {RPCResult::Type::STR, "name", "Pool display name."},
            {RPCResult::Type::STR, "url", "Pool website URL."},
            {RPCResult::Type::STR_HEX, "operator_pubkey", "Operator public key generated for this registration."},
            {RPCResult::Type::STR, "status", "Registry status of the new entry (PENDING)."},
            {RPCResult::Type::OBJ, "contract", "The broadcast POOL_REGISTER contract.",
                {
                    {RPCResult::Type::ELISION, "", "contract fields"},
                }},
            {RPCResult::Type::STR_HEX, "txid", "Transaction hash carrying the contract."},
        }},
    RPCExamples{
        HelpExampleCli("registerpool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\" \"grcpool.com\" \"https://grcpool.com\"") +
        HelpExampleRpc("registerpool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\", \"grcpool.com\", \"https://grcpool.com\"")},
};
const RPCHelpMan& registerpool_helpman() { return registerpool_help; }

UniValue registerpool(const UniValue& params)
{
    EnsurePoolRegistrationActive();
    EnsureWalletIsUnlocked();

    const GRC::Cpid cpid = ParseCpidArg(params[0]);
    const std::string name = params[1].get_str();
    const std::string url  = params[2].get_str();

    if (name.empty() || name.size() > GRC::PoolRegisterPayload::MAX_NAME_SIZE) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("Name must be non-empty and at most %u characters.",
                      (unsigned)GRC::PoolRegisterPayload::MAX_NAME_SIZE));
    }
    if (url.empty() || url.size() > GRC::PoolRegisterPayload::MAX_URL_SIZE) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("URL must be non-empty and at most %u characters.",
                      (unsigned)GRC::PoolRegisterPayload::MAX_URL_SIZE));
    }

    CPubKey operator_pubkey;
    CKey operator_privkey;
    // Reserve (do NOT yet commit) a fresh operator key. CReserveKey returns the
    // key to the keypool from its destructor unless KeepKey() is called, so any
    // throw before the broadcast succeeds (the builtin pre-flight auth check
    // below, a signing failure, or a SendContract error) leaves the keypool and
    // address book untouched. The previous GetKeyFromPool + SetAddressBookName
    // here committed both BEFORE those checks, so every failed attempt against a
    // not-yet-OPENed builtin slot leaked a keypool key and a stray address-book
    // label.
    CReserveKey reserve_key(pwalletMain);

    {
        LOCK2(cs_main, pwalletMain->cs_wallet);

        // GetReservedKey falls back to the wallet default key on an empty pool;
        // reject that so we never reuse the user's default address as a pool
        // operator identity (preserving GetKeyFromPool(..., false)'s
        // fail-on-empty-pool behavior).
        if (!reserve_key.GetReservedKey(operator_pubkey)
            || operator_pubkey == pwalletMain->vchDefaultKey) {
            throw JSONRPCError(RPC_WALLET_KEYPOOL_RAN_OUT,
                "Failed to allocate a new operator key from the wallet keypool. "
                "Call keypoolrefill and retry.");
        }

        if (!pwalletMain->GetKey(operator_pubkey.GetID(), operator_privkey)) {
            throw JSONRPCError(RPC_WALLET_ERROR,
                "Wallet returned a fresh pubkey but its private key is unavailable.");
        }
    }

    // Pre-flight UX check (finding R): for builtin pool slots the
    // IsBuiltin Path 2 guard in BlockValidate will reject any
    // POOL_REGISTER ADD whose payload key doesn't match a live
    // Foundation OPEN authorization. Surface that here so the user
    // doesn't waste fee estimation + signing on a tx the mempool will
    // reject anyway. Non-builtin CPIDs go through the standard first-
    // claim path and don't need this check.
    {
        GRC::Pool_ptr existing = GRC::GetPoolRegistry().Try(cpid);
        if (existing && GRC::GetPoolRegistry().IsBuiltin(cpid)) {
            const bool path1_claimed_operational =
                existing->m_status != GRC::PoolStatus::DELETED
                && existing->m_operator_key.IsValid();

            if (!path1_claimed_operational) {
                int tip_height = 0;
                {
                    LOCK(cs_main);
                    tip_height = nBestHeight;
                }
                const bool auth_present = existing->m_authorized_operator_key.IsValid();
                const bool auth_expired = auth_present
                    && GRC::PoolRegistry::IsAuthorizationExpired(*existing, tip_height);
                const bool auth_matches = auth_present
                    && existing->m_authorized_operator_key == operator_pubkey;

                if (!auth_present) {
                    throw JSONRPCError(RPC_INVALID_PARAMETER,
                        strprintf("CPID %s is a builtin pool slot. Foundation must broadcast "
                                  "POOL_APPROVE OPEN authorizing your operator pubkey before you "
                                  "can register. Operator pubkey for this attempt: %s",
                                  cpid.ToString(), HexStr(operator_pubkey)));
                }
                if (auth_expired) {
                    throw JSONRPCError(RPC_INVALID_PARAMETER,
                        strprintf("CPID %s is a builtin pool slot whose OPEN authorization has "
                                  "expired (issued at height %d, retention %d blocks). Ask "
                                  "Foundation to re-OPEN.",
                                  cpid.ToString(), existing->m_authorization_height,
                                  GetPendingPoolRetention()));
                }
                if (!auth_matches) {
                    throw JSONRPCError(RPC_INVALID_PARAMETER,
                        strprintf("CPID %s is a builtin pool slot authorized to a different "
                                  "operator pubkey than the one this wallet just allocated. "
                                  "Authorized: %s. This wallet: %s.",
                                  cpid.ToString(),
                                  HexStr(existing->m_authorized_operator_key),
                                  HexStr(operator_pubkey)));
                }
            }
        }
    }

    GRC::PoolRegisterPayload payload(cpid, name, url, operator_pubkey);

    // Bind the action (ADD) and the predecessor hash into the operator
    // signature so it can't be replayed with the action flipped or against a
    // different predecessor state. The predecessor is the current entry's hash
    // (the seed hash for a builtin claim, the prior entry for a rotation /
    // re-registration) or null for a brand-new CPID — matching exactly what
    // ApplyRegister records as m_previous_hash and what VerifyRegisterAuth
    // recomputes at validation. (If a competing contract for this CPID lands
    // between here and block validation, the predecessor moves and this tx is
    // rejected — the operator simply re-issues; that is the intended freshness.)
    uint256 register_prev_hash;
    if (GRC::Pool_ptr existing = GRC::GetPoolRegistry().Try(cpid)) {
        register_prev_hash = existing->m_hash;
    }

    if (!payload.Sign(operator_privkey, GRC::ContractAction::ADD, register_prev_hash)) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "Failed to sign the pool registration payload with the operator key.");
    }

    GRC::Contract contract = GRC::MakeContract<GRC::PoolRegisterPayload>(
        GRC::ContractAction::ADD, std::move(payload));

    std::pair<CWalletTx, std::string> result;
    {
        LOCK(cs_main);
        result = GRC::SendContract(contract);
    }

    if (!result.second.empty()) {
        throw JSONRPCError(RPC_WALLET_ERROR, std::move(result.second));
    }

    // Broadcast succeeded — now commit the operator key: remove it from the
    // keypool permanently and label it for the wallet UI. Doing this only after
    // SendContract means every earlier failure path returns the key to the pool
    // via CReserveKey's destructor (no leaked key, no stray label).
    reserve_key.KeepKey();
    pwalletMain->SetAddressBookName(operator_pubkey.GetID(),
                                    "Pool operator key (" + name + ")");

    UniValue res(UniValue::VOBJ);
    res.pushKV("cpid", cpid.ToString());
    res.pushKV("name", name);
    res.pushKV("url", url);
    res.pushKV("operator_pubkey", HexStr(operator_pubkey));
    res.pushKV("status", "PENDING");
    res.pushKV("contract", ContractToJson(contract));
    res.pushKV("txid", result.first.GetHash().ToString());
    return res;
}

namespace {

const char* PoolApproveActionName(const GRC::ContractAction action)
{
    switch (action) {
    case GRC::ContractAction::ADD:    return "approve";
    case GRC::ContractAction::REMOVE: return "remove";
    case GRC::ContractAction::OPEN:   return "open";
    default:                          return "unknown";
    }
}

UniValue SendPoolApprove(const GRC::Cpid& cpid,
                         const GRC::ContractAction action,
                         CPubKey authorized_operator_key = CPubKey{})
{
    EnsurePoolRegistrationActive();

    // Use EnsureWalletIsUnlocked() rather than a bare IsLocked() check so a
    // staking-only unlock (UnlockScope::StakingOnly) is rejected up front,
    // matching registerpool / withdrawpool. A bare IsLocked() returns false
    // when unlocked-for-staking-only, letting this master-key, coin-spending
    // RPC proceed and fail with a less precise error deeper in SendContract.
    EnsureWalletIsUnlocked();

    GRC::PoolApprovePayload payload = (action == GRC::ContractAction::OPEN)
        ? GRC::PoolApprovePayload(cpid, std::move(authorized_operator_key))
        : GRC::PoolApprovePayload(cpid);

    GRC::Contract contract = GRC::MakeContract<GRC::PoolApprovePayload>(
        action, std::move(payload));

    // POOL_APPROVE returns true from RequiresMasterKey(); the network rejects
    // the broadcast unless the wallet holds a UTXO at the foundation master
    // address (HasMasterKeyInput, validation.cpp). Surfacing that early would
    // be nicer but matches addkey's behaviour of trusting SendContract to
    // raise the failure.
    if (!contract.RequiresMasterKey()) {
        throw JSONRPCError(RPC_INTERNAL_ERROR,
            "Internal error: POOL_APPROVE contract did not opt into master-key authority.");
    }

    std::pair<CWalletTx, std::string> result;
    {
        LOCK(cs_main);
        result = GRC::SendContract(contract);
    }

    if (!result.second.empty()) {
        throw JSONRPCError(RPC_WALLET_ERROR, std::move(result.second));
    }

    UniValue res(UniValue::VOBJ);
    res.pushKV("cpid", cpid.ToString());
    res.pushKV("action", PoolApproveActionName(action));
    res.pushKV("contract", ContractToJson(contract));
    res.pushKV("txid", result.first.GetHash().ToString());
    return res;
}

} // anonymous namespace

static const RPCHelpMan approvepool_help{
    "approvepool",
    "Foundation-only. Broadcasts a POOL_APPROVE contract that flips the named "
    "CPID's pool entry to ACTIVE. The contract requires the master key as a "
    "transaction input (HasMasterKeyInput in validation.cpp). Requires the "
    "wallet to be unlocked and to hold a UTXO at the foundation master address.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::NO,
            "32-character hex CPID of the pool to approve."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "cpid", "CPID of the approved pool."},
            {RPCResult::Type::STR, "action", "Always \"approve\"."},
            {RPCResult::Type::OBJ, "contract", "The broadcast POOL_APPROVE contract.",
                {
                    {RPCResult::Type::ELISION, "", "contract fields"},
                }},
            {RPCResult::Type::STR_HEX, "txid", "Transaction hash carrying the contract."},
        }},
    RPCExamples{
        HelpExampleCli("approvepool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\"") +
        HelpExampleRpc("approvepool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\"")},
};
const RPCHelpMan& approvepool_helpman() { return approvepool_help; }

UniValue approvepool(const UniValue& params)
{
    return SendPoolApprove(ParseCpidArg(params[0]), GRC::ContractAction::ADD);
}

static const RPCHelpMan removepool_help{
    "removepool",
    "Foundation-only. Broadcasts a POOL_APPROVE REMOVE contract that flips the "
    "named CPID's pool entry to DELETED. The contract requires the master key "
    "as a transaction input. Requires the wallet to be unlocked and to hold a "
    "UTXO at the foundation master address.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::NO,
            "32-character hex CPID of the pool to de-list."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "cpid", "CPID of the de-listed pool."},
            {RPCResult::Type::STR, "action", "Always \"remove\"."},
            {RPCResult::Type::OBJ, "contract", "The broadcast POOL_APPROVE contract.",
                {
                    {RPCResult::Type::ELISION, "", "contract fields"},
                }},
            {RPCResult::Type::STR_HEX, "txid", "Transaction hash carrying the contract."},
        }},
    RPCExamples{
        HelpExampleCli("removepool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\"") +
        HelpExampleRpc("removepool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\"")},
};
const RPCHelpMan& removepool_helpman() { return removepool_help; }

UniValue removepool(const UniValue& params)
{
    return SendPoolApprove(ParseCpidArg(params[0]), GRC::ContractAction::REMOVE);
}

static const RPCHelpMan withdrawpool_help{
    "withdrawpool",
    "Operator self-withdrawal. Broadcasts an operator-signed POOL_REGISTER REMOVE "
    "contract that flips the named CPID's pool entry to DELETED. Unlike removepool "
    "(Foundation master-key authority), this is signed by the pool operator's own "
    "key and requires no master key - the wallet must hold the private key for the "
    "operator pubkey currently registered for the CPID. Requires the wallet to be "
    "unlocked. A withdrawn builtin slot returns to requiring a fresh Foundation "
    "POOL_APPROVE OPEN before it can be re-claimed.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::NO,
            "32-character hex CPID of the pool to withdraw."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "cpid", "CPID of the withdrawn pool."},
            {RPCResult::Type::STR, "action", "Always \"remove\"."},
            {RPCResult::Type::STR_HEX, "operator_pubkey", "Operator public key that signed the withdrawal."},
            {RPCResult::Type::STR, "status", "Registry status of the entry after withdrawal (DELETED)."},
            {RPCResult::Type::OBJ, "contract", "The broadcast POOL_REGISTER contract.",
                {
                    {RPCResult::Type::ELISION, "", "contract fields"},
                }},
            {RPCResult::Type::STR_HEX, "txid", "Transaction hash carrying the contract."},
        }},
    RPCExamples{
        HelpExampleCli("withdrawpool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\"") +
        HelpExampleRpc("withdrawpool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\"")},
};
const RPCHelpMan& withdrawpool_helpman() { return withdrawpool_help; }

UniValue withdrawpool(const UniValue& params)
{
    EnsurePoolRegistrationActive();
    EnsureWalletIsUnlocked();

    const GRC::Cpid cpid = ParseCpidArg(params[0]);

    // The withdrawal targets a live registration this wallet owns. Resolve the
    // currently-registered operator key for the CPID: consensus
    // (VerifyRegisterAuth's standard takeover path) verifies the REMOVE
    // signature against THIS key, not against whatever the payload carries, so
    // only the registering operator can withdraw.
    GRC::Pool_ptr existing = GRC::GetPoolRegistry().Try(cpid);
    if (!existing || existing->m_status == GRC::PoolStatus::DELETED) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("CPID %s has no active pool registration to withdraw.", cpid.ToString()));
    }
    if (!existing->m_operator_key.IsValid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            strprintf("CPID %s is an unclaimed builtin pool slot - there is no operator "
                      "registration to withdraw. Foundation removepool de-lists builtins.",
                      cpid.ToString()));
    }

    const CPubKey operator_pubkey = existing->m_operator_key;
    CKey operator_privkey;
    {
        LOCK2(cs_main, pwalletMain->cs_wallet);
        if (!pwalletMain->GetKey(operator_pubkey.GetID(), operator_privkey)) {
            throw JSONRPCError(RPC_WALLET_ERROR,
                strprintf("This wallet does not hold the operator private key registered for "
                          "CPID %s (operator pubkey %s); only the registering operator can "
                          "withdraw it.", cpid.ToString(), HexStr(operator_pubkey)));
        }
    }

    // Carry the existing descriptive fields so the DELETED record ApplyRegister
    // writes stays faithful to the registration being withdrawn. WellFormed
    // (REMOVE) still requires a non-empty name and a fully-valid operator key;
    // the URL is not required for REMOVE.
    GRC::PoolRegisterPayload payload(cpid, existing->m_name, existing->m_url, operator_pubkey);

    // Bind action (REMOVE) + predecessor hash into the signature, exactly as
    // registerpool does for ADD and as VerifyRegisterAuth recomputes. The
    // predecessor is the entry being superseded. (If a competing contract for
    // this CPID lands between here and block validation, the predecessor moves
    // and this tx is rejected — the operator simply re-issues.)
    const uint256 register_prev_hash = existing->m_hash;

    if (!payload.Sign(operator_privkey, GRC::ContractAction::REMOVE, register_prev_hash)) {
        throw JSONRPCError(RPC_WALLET_ERROR,
            "Failed to sign the pool withdrawal payload with the operator key.");
    }

    GRC::Contract contract = GRC::MakeContract<GRC::PoolRegisterPayload>(
        GRC::ContractAction::REMOVE, std::move(payload));

    std::pair<CWalletTx, std::string> result;
    {
        LOCK(cs_main);
        result = GRC::SendContract(contract);
    }

    if (!result.second.empty()) {
        throw JSONRPCError(RPC_WALLET_ERROR, std::move(result.second));
    }

    UniValue res(UniValue::VOBJ);
    res.pushKV("cpid", cpid.ToString());
    res.pushKV("action", "remove");
    res.pushKV("operator_pubkey", HexStr(operator_pubkey));
    res.pushKV("status", "DELETED");
    res.pushKV("contract", ContractToJson(contract));
    res.pushKV("txid", result.first.GetHash().ToString());
    return res;
}

static const RPCHelpMan authorizepool_help{
    "authorizepool",
    "Foundation-only. Broadcasts a POOL_APPROVE OPEN contract that pre-authorizes "
    "the given operator pubkey to claim a builtin pool slot via a subsequent "
    "POOL_REGISTER ADD. The contract requires the master key as a transaction "
    "input. The authorization expires after consensus.PendingPoolRetention "
    "blocks (~20 days at ~60s spacing) if not consumed by a matching "
    "POOL_REGISTER ADD; Foundation may re-OPEN at any time to refresh. "
    "Requires the wallet to be unlocked and to hold a UTXO at the foundation "
    "master address.",
    {
        {"cpid", RPCArg::Type::STR, RPCArg::Optional::NO,
            "32-character hex CPID of the builtin slot to open for claim."},
        {"operator_pubkey_hex", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "Hex-encoded compressed secp256k1 pubkey the legitimate operator will submit POOL_REGISTER with."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "cpid", "CPID of the opened builtin slot."},
            {RPCResult::Type::STR, "action", "Always \"open\"."},
            {RPCResult::Type::OBJ, "contract", "The broadcast POOL_APPROVE contract.",
                {
                    {RPCResult::Type::ELISION, "", "contract fields"},
                }},
            {RPCResult::Type::STR_HEX, "txid", "Transaction hash carrying the contract."},
        }},
    RPCExamples{
        HelpExampleCli("authorizepool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\" \"02a1b2...\"") +
        HelpExampleRpc("authorizepool", "\"7d0d73fe026d66fd4ab8d5d8da32a611\", \"02a1b2...\"")},
};
const RPCHelpMan& authorizepool_helpman() { return authorizepool_help; }

UniValue authorizepool(const UniValue& params)
{
    const GRC::Cpid cpid = ParseCpidArg(params[0]);

    const std::string pubkey_hex = params[1].get_str();
    if (!IsHex(pubkey_hex)) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            "operator_pubkey_hex must be a hex string.");
    }
    const std::vector<unsigned char> pubkey_bytes = ParseHex(pubkey_hex);
    CPubKey authorized_key(pubkey_bytes);
    if (!authorized_key.IsValid()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
            "operator_pubkey_hex did not decode to a valid secp256k1 pubkey.");
    }

    return SendPoolApprove(cpid, GRC::ContractAction::OPEN, std::move(authorized_key));
}

static const RPCHelpMan listpools_help{
    "listpools",
    "Return every pool entry in the on-chain PoolRegistry.",
    {
        {"include_inactive", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, include PENDING and DELETED entries alongside ACTIVE ones. Default: false."},
    },
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "Pool registry entry.",
                {
                    {RPCResult::Type::STR, "cpid", "CPID the pool registered with."},
                    {RPCResult::Type::STR, "name", "Pool display name."},
                    {RPCResult::Type::STR, "url", "Pool website URL."},
                    {RPCResult::Type::STR_HEX, "operator_pubkey", "Operator public key."},
                    {RPCResult::Type::STR, "status", "PENDING, ACTIVE, DELETED, or UNKNOWN."},
                    {RPCResult::Type::NUM_TIME, "timestamp", "Contract timestamp."},
                    {RPCResult::Type::BOOL, "builtin", "True if this is a grandfathered builtin pool slot."},
                    {RPCResult::Type::BOOL, "seed_anchored",
                        "True if contract_txid is a synthetic builtin-seed anchor (unclaimed builtin) rather than an on-chain txid."},
                    {RPCResult::Type::STR_HEX, "contract_txid",
                        "Transaction hash of the current registry entry (a synthetic seed anchor when seed_anchored is true)."},
                    {RPCResult::Type::STR_HEX, "previous_contract_txid",
                        "Transaction hash of the prior entry revision (a synthetic seed anchor on the first claim of a builtin)."},
                    {RPCResult::Type::STR_HEX, "authorized_operator_pubkey", /*optional=*/true,
                        "Operator pubkey pre-authorized by a Foundation POOL_APPROVE OPEN, when one is outstanding."},
                    {RPCResult::Type::NUM, "authorization_height", /*optional=*/true,
                        "Block height the OPEN authorization was recorded at."},
                    {RPCResult::Type::BOOL, "authorization_expired", /*optional=*/true,
                        "Whether the OPEN authorization has passed the PendingPoolRetention window."},
                    {RPCResult::Type::BOOL, "pending_expired", /*optional=*/true,
                        "For PENDING entries, whether the entry has passed the PendingPoolRetention window."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listpools", "") +
        HelpExampleCli("listpools", "true") +
        HelpExampleRpc("listpools", "true")},
};
const RPCHelpMan& listpools_helpman() { return listpools_help; }

UniValue listpools(const UniValue& params)
{
    const bool include_inactive = params.size() >= 1 ? params[0].get_bool() : false;

    UniValue res(UniValue::VARR);

    {
        LOCK(cs_main);

        const int tip_height = nBestHeight;

        for (const GRC::Pool& pool : GRC::GetPoolRegistry().Entries()) {
            if (!include_inactive && pool.m_status != GRC::PoolStatus::ACTIVE) {
                continue;
            }

            res.push_back(PoolToJson(pool, tip_height));
        }
    }

    return res;
}

static const RPCHelpMan currentcontractaverage_help{
    "currentcontractaverage",
    "Display information on your current contract average with regards to the superblock contract.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::OBJ, "contract", "Serialized superblock contract.",
                {
                    {RPCResult::Type::ELISION, "", "superblock fields"},
                }},
            {RPCResult::Type::NUM, "beacon_count", "Total beacon count."},
            {RPCResult::Type::NUM, "avg_mag", "Average magnitude."},
            {RPCResult::Type::NUM, "beacon_participant_count", "Number of participating beacons."},
            {RPCResult::Type::BOOL, "superblock_valid", "Whether the superblock is well-formed."},
            {RPCResult::Type::STR_HEX, "quorum_hash", "Quorum hash for the superblock."},
            {RPCResult::Type::NUM, "size", "Serialized size of the superblock in bytes."},
        }},
    RPCExamples{
        HelpExampleCli("currentcontractaverage", "") +
        HelpExampleRpc("currentcontractaverage", "")},
};
const RPCHelpMan& currentcontractaverage_helpman() { return currentcontractaverage_help; }

UniValue currentcontractaverage(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    const GRC::Superblock superblock = GRC::Quorum::CreateSuperblock();

    res.pushKV("contract", SuperblockToJson(superblock));
    res.pushKV("beacon_count", (uint64_t)superblock.m_cpids.TotalCount());
    res.pushKV("avg_mag", superblock.m_cpids.AverageMagnitude());
    res.pushKV("beacon_participant_count", (uint64_t)superblock.m_cpids.size());
    res.pushKV("superblock_valid", superblock.WellFormed());
    res.pushKV("quorum_hash", superblock.GetHash().ToString());
    res.pushKV("size", (uint64_t)GetSerializeSize(superblock, SER_NETWORK, PROTOCOL_VERSION));

    return res;
}

static const RPCHelpMan debug_help{
    "debug",
    "Enable or disable the VERBOSE logging category (aka old debug) on the fly. "
    "This is deprecated by the \"logging verbose\" command.",
    {
        {"enable", RPCArg::Type::BOOL, RPCArg::Optional::NO, "true to enable, false to disable."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "Logging category VERBOSE (aka old debug) ", "\"Enabled.\" or \"Disabled.\"."},
        }},
    RPCExamples{
        HelpExampleCli("debug", "true") +
        HelpExampleRpc("debug", "true")},
};
const RPCHelpMan& debug_helpman() { return debug_help; }

UniValue debug(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    if(params[0].get_bool())
    {
        LogInstance().EnableCategory(BCLog::LogFlags::VERBOSE);
    }
    else
    {
        LogInstance().DisableCategory(BCLog::LogFlags::VERBOSE);
    }

    res.pushKV("Logging category VERBOSE (aka old debug) ", LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE) ? "Enabled." : "Disabled.");

    return res;
}

static const RPCHelpMan listprojects_help{
    "listprojects",
    "Displays information about whitelisted projects.",
    {
        {"show_all", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "True to show all projects, including greylisted and deleted. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ_DYN, "", "",
        {
            {RPCResult::Type::OBJ, "project_name", "Per-project metadata.",
                {
                    {RPCResult::Type::ELISION, "", "version, display_name, url, base_url, display_url, stats_url, [gdpr_controls], [requires_external_adapter], time, status"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listprojects", "") +
        HelpExampleCli("listprojects", "true") +
        HelpExampleRpc("listprojects", "")},
};
const RPCHelpMan& listprojects_helpman() { return listprojects_help; }

UniValue listprojects(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    GRC::Project::ProjectFilterFlag filter = GRC::Project::ProjectFilterFlag::ACTIVE;

    if (params.size() && params[0].get_bool() == true) {
        filter = GRC::Project::ProjectFilterFlag::ALL;
    }

    for (const auto& project : GRC::GetWhitelist().Snapshot(GRC::GreylistState::AUTHORITATIVE, filter).Sorted()) {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("version", (int)project.m_version);
        entry.pushKV("display_name", project.DisplayName());
        entry.pushKV("url", project.m_url);
        entry.pushKV("base_url", project.BaseUrl());
        entry.pushKV("display_url", project.DisplayUrl());
        entry.pushKV("stats_url", project.StatsUrl());

        if (project.HasGDPRControls()) {
            entry.pushKV("gdpr_controls", *project.HasGDPRControls());
        }

        if (project.RequiresExtAdapter()) {
            entry.pushKV("requires_external_adapter", *project.RequiresExtAdapter());
        }

        entry.pushKV("time", DateTimeStrFormat(project.m_timestamp));
        entry.pushKV("status", project.StatusToString());

        res.pushKV(project.m_name, entry);
    }

    return res;
}

static const RPCHelpMan getrawprojectstatus_help{
    "getrawprojectstatus",
    "Displays the RAW, contract-applied status of each project, read directly from the registry's LevelDB "
    "storage and bypassing the in-memory AutoGreylist overlay.\n"
    "\n"
    "listprojects reports the OVERLAID status: a project that meets auto-greylisting criteria displays as "
    "\"Automatically Greylisted\" regardless of the status its administrative contract actually set. This "
    "command instead reports the true contract status, the ground truth for verifying what addkey set. The raw "
    "status is therefore never \"Automatically Greylisted\" -- that is an in-memory overlay status only.",
    {},
    RPCResult{RPCResult::Type::OBJ_DYN, "", "Project short name -> raw contract state.",
        {
            {RPCResult::Type::OBJ, "project_name", "",
                {
                    {RPCResult::Type::NUM, "version", "Contract payload version of the project entry."},
                    {RPCResult::Type::STR, "display_name", "Human-readable project name."},
                    {RPCResult::Type::STR, "url", "Project statistics URL as stored in the contract."},
                    {RPCResult::Type::STR, "status", "Raw contract status, one of the locale-independent strings "
                        "\"Active\", \"Manually Greylisted\", \"Active by Greylist Override\", or \"Deleted\"."},
                    {RPCResult::Type::BOOL, "gdpr_controls", /*optional=*/true,
                        "Whether GDPR stats-export protection is enforced (omitted for pre-v2 entries)."},
                    {RPCResult::Type::BOOL, "requires_external_adapter", /*optional=*/true,
                        "Whether the project requires an external adapter to collect stats (omitted for pre-v4 "
                        "entries)."},
                    {RPCResult::Type::STR, "time", "Timestamp of the contract that set this entry."},
                    {RPCResult::Type::STR_HEX, "current_project_entry_tx_hash",
                        "Transaction hash of the current (HEAD) project contract."},
                    {RPCResult::Type::STR, "previous_project_entry_tx_hash",
                        "Transaction hash of the previous entry in the chainlet, or \"null\" if this is the first."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getrawprojectstatus", "")
      + HelpExampleRpc("getrawprojectstatus", "")},
};
const RPCHelpMan& getrawprojectstatus_helpman() { return getrawprojectstatus_help; }

UniValue getrawprojectstatus(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    for (const auto& iter : GRC::GetWhitelist().GetProjectsFromDisk()) {
        const auto& project = iter.second;

        UniValue entry(UniValue::VOBJ);

        entry.pushKV("version", (int)project->m_version);
        entry.pushKV("display_name", project->DisplayName());
        entry.pushKV("url", project->m_url);
        // Emit the untranslated (locale-independent) status string: this is a machine-readable diagnostic, so the
        // value must be stable across GUI locales (the no-arg StatusToString() defaults to the translated form).
        entry.pushKV("status", project->StatusToString(project->m_status.Value(), false));

        if (project->HasGDPRControls().has_value()) {
            entry.pushKV("gdpr_controls", *project->HasGDPRControls());
        }

        if (project->RequiresExtAdapter().has_value()) {
            entry.pushKV("requires_external_adapter", *project->RequiresExtAdapter());
        }

        entry.pushKV("time", DateTimeStrFormat(project->m_timestamp));
        entry.pushKV("current_project_entry_tx_hash", project->m_hash.ToString());

        if (project->m_previous_hash.IsNull()) {
            entry.pushKV("previous_project_entry_tx_hash", "null");
        } else {
            entry.pushKV("previous_project_entry_tx_hash", project->m_previous_hash.ToString());
        }

        res.pushKV(iter.first, entry);
    }

    return res;
}

static const RPCHelpMan getautogreylist_help{
    "getautogreylist",
    "Displays information about projects that meet auto greylisting criteria.",
    {
        {"show_all", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "True to show all projects, including those that do not meet greylisting criteria. Default: false."},
        {"show_history", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "True to show greylist history for each project. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "auto_greylist_projects", "Projects considered for auto-greylisting.",
                {
                    {RPCResult::Type::ELISION, "", "project entry; zero-credit-days, whitelist-activity-score, criteria flag, optional history"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getautogreylist", "") +
        HelpExampleCli("getautogreylist", "true true") +
        HelpExampleRpc("getautogreylist", "")},
};
const RPCHelpMan& getautogreylist_helpman() { return getautogreylist_help; }

UniValue getautogreylist(const UniValue& params)
{
    bool show_all_projects = false;
    bool show_history = false;

    if (params.size()) {
        show_all_projects = params[0].get_bool();
    }

    if (params.size() >= 2) {
        show_history = params[1].get_bool();
    }

    UniValue res(UniValue::VOBJ);

    std::shared_ptr<GRC::AutoGreylistService> greylist_ptr = GRC::GetAutoGreylistCache();

    UniValue autogreylist(UniValue::VARR);

    // Emits one candidate entry; generic because the V1 (GreylistCandidateEntry) and V2
    // (GreylistCandidateV2) types expose the same reporting surface. Taken by forwarding
    // reference: V2 candidates bind const (their accessors are const), while the V1 arm
    // passes a member of its already-copied iteration pair non-const (V1's accessors are
    // not const) -- no additional candidate copy in either arm.
    const auto emit_entry = [&](const std::string& name, auto& candidate) {
        if (!show_all_projects && !candidate.m_meets_greylisting_crit) {
            return;
        }

        UniValue entry(UniValue::VOBJ);

        entry.pushKV("project:", name);
        entry.pushKV("zcd", candidate.GetZCD());
        entry.pushKV("was", candidate.GetWAS().ToDouble());
        entry.pushKV("meets_greylist_criteria", candidate.m_meets_greylisting_crit);

        if (show_history) {
            UniValue entry_history(UniValue::VARR);

            for (const auto& hist_entry : candidate.GetUpdateHistory()) {
                UniValue historical_entry(UniValue::VOBJ);

                historical_entry.pushKV("superblocks_from_baseline", hist_entry.m_sb_from_baseline_processed);

                if (hist_entry.m_total_credit) {
                    historical_entry.pushKV("total_credit", *hist_entry.m_total_credit);
                } else {
                    historical_entry.pushKV("total_credit", "NA");
                }

                entry_history.push_back(historical_entry);
            }

            entry.pushKV("history", entry_history);
        }

        autogreylist.push_back(entry);
    };

    // Above the redesign gate ComputeReport is a value return (no shared greylist state is
    // mutated by this RPC); below the gate it preserves the pre-redesign behavior verbatim,
    // including the explicit V1 cache refresh that RPC always performed. It requires cs_main
    // (it reads the current superblock and, above the gate, walks the chain) -- which the
    // pre-redesign code needed too but never took.
    GRC::GreylistComputation report;
    {
        LOCK(cs_main);

        report = greylist_ptr->ComputeReport();

        if (report.m_version != GRC::GreylistVersion::V2) {
            // Below the gate: the pre-redesign display, from the freshly refreshed V1
            // cache. The iteration stays INSIDE this cs_main scope: V1's iterators are
            // handed out with the internal lock released, and their documented safety
            // contract is that every V1 producer is cs_main-serialized -- which protects
            // this loop only while cs_main is actually held across it. Const-reference
            // iteration with ONE explicit candidate copy per emitted row (the copy is
            // required because the frozen V1 type's reporting accessors are non-const).
            for (const auto& iter : *greylist_ptr) {
                auto candidate = iter.second;
                emit_entry(iter.first, candidate);
            }
        }
    }

    if (report.m_version == GRC::GreylistVersion::V2) {
        // Above the gate: fresh V2 candidate detail from the value-returned report -- no
        // shared state, no lock needed. Doubles as an operator-visible cross-check of the
        // recorded superblock project status.
        for (const auto& iter : report.m_candidates) {
            emit_entry(iter.first, iter.second);
        }
    }

    res.pushKV("auto_greylist_projects", autogreylist);

    return res;
}

static const RPCHelpMan listscrapers_help{
    "listscrapers",
    "Displays information about scrapers recognized by the network.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "current_scraper_entries", "Scraper registry entries.",
                {
                    {RPCResult::Type::ELISION, "", "scraper entry; address, transaction hashes, timestamp, status"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listscrapers", "") +
        HelpExampleRpc("listscrapers", "")},
};
const RPCHelpMan& listscrapers_helpman() { return listscrapers_help; }

UniValue listscrapers(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);
    UniValue scraper_entries(UniValue::VARR);

    for (const auto& scraper : GRC::GetScraperRegistry().Scrapers()) {
        UniValue entry(UniValue::VOBJ);

        CTxDestination address(scraper.first);

        entry.pushKV("scraper_address", EncodeDestination(address));
        entry.pushKV("current_scraper_entry_tx_hash", scraper.second->m_hash.ToString());
        if (scraper.second->m_previous_hash.IsNull()) {
            entry.pushKV("previous_scraper_entry_tx_hash", "null");
        } else {
            entry.pushKV("previous_scraper_entry_tx_hash", scraper.second->m_previous_hash.ToString());
        }

        entry.pushKV("scraper_entry_timestamp", scraper.second->m_timestamp);
        entry.pushKV("scraper_entry_time", DateTimeStrFormat(scraper.second->m_timestamp));
        entry.pushKV("scraper_entry_status", scraper.second->StatusToString());

        scraper_entries.push_back(entry);
    }

    res.pushKV("current_scraper_entries", scraper_entries);

    return res;
}

static const RPCHelpMan listprotocolentries_help{
    "listprotocolentries",
    "Displays the protocol entries on the network.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "current_protocol_entries", "Active protocol entries.",
                {
                    {RPCResult::Type::ELISION, "", "protocol entry; key, value, transaction hashes, timestamp, status"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listprotocolentries", "") +
        HelpExampleRpc("listprotocolentries", "")},
};
const RPCHelpMan& listprotocolentries_helpman() { return listprotocolentries_help; }

UniValue listprotocolentries(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);
    UniValue scraper_entries(UniValue::VARR);

    for (const auto& protocol : GRC::GetProtocolRegistry().ProtocolEntries()) {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("protocol_entry_key", protocol.first);
        entry.pushKV("protocol_entry_value", protocol.second->m_value);
        entry.pushKV("current_protocol_entry_tx_hash", protocol.second->m_hash.ToString());
        if (protocol.second->m_previous_hash.IsNull()) {
            entry.pushKV("previous_protocol_entry_tx_hash", "null");
        } else {
            entry.pushKV("previous_protocol_entry_tx_hash", protocol.second->m_previous_hash.ToString());
        }

        entry.pushKV("protocol_entry_timestamp", protocol.second->m_timestamp);
        entry.pushKV("protocol_entry_time", DateTimeStrFormat(protocol.second->m_timestamp));
        entry.pushKV("protocol_entry_status", protocol.second->StatusToString());

        scraper_entries.push_back(entry);
    }

    res.pushKV("current_protocol_entries", scraper_entries);

    return res;
}

static const RPCHelpMan listsidestakes_help{
    "listsidestakes",
    "Displays all active sidestakes (mandatory and local/voluntary).",
    {
        {"type", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "Filter by type: \"mandatory\", \"local\", or \"all\". Default: \"all\"."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "sidestake_entries", "Active sidestake entries.",
                {
                    {RPCResult::Type::ELISION, "", "sidestake entry; address, allocation, type, status, and contract metadata if mandatory; local entries additionally carry remainder, start_time, end_time (UTC epoch seconds, 0 = unset), *_utc renderings when set, and window_status (unbounded | live | not_yet_active | ended)"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listsidestakes", "") +
        HelpExampleCli("listsidestakes", "\"mandatory\"") +
        HelpExampleRpc("listsidestakes", "\"local\"")},
};
const RPCHelpMan& listsidestakes_helpman() { return listsidestakes_help; }

UniValue listsidestakes(const UniValue& params)
{
    std::string type_filter = "all";
    if (params.size() == 1) {
        type_filter = params[0].get_str();
        if (type_filter != "all" && type_filter != "mandatory" && type_filter != "local") {
            throw runtime_error("Invalid type filter. Must be \"all\", \"mandatory\", or \"local\".");
        }
    }

    GRC::SideStake::FilterFlag filter = GRC::SideStake::FilterFlag::ALL;
    if (type_filter == "mandatory") {
        filter = GRC::SideStake::FilterFlag::MANDATORY;
    } else if (type_filter == "local") {
        filter = GRC::SideStake::FilterFlag::LOCAL;
    }

    UniValue res(UniValue::VOBJ);
    UniValue entries(UniValue::VARR);

    for (const auto& sidestake : GRC::GetSideStakeRegistry().ActiveSideStakeEntries(filter, false)) {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("address", EncodeDestination(sidestake->GetDestination()));
        entry.pushKV("allocation_pct", sidestake->GetAllocation().ToPercent());
        entry.pushKV("type", sidestake->IsMandatory() ? "mandatory" : "local");
        entry.pushKV("description", sidestake->GetDescription());
        entry.pushKV("status", sidestake->StatusToString());

        if (!sidestake->IsMandatory()) {
            // The window is judged here only for display and accounting; the applied
            // decision happens in the miner on candidate block time. The RPC answers
            // out-of-window distinctly so a caller can tell "not stored inactive" from
            // "stored active but outside its dates" right now.
            entry.pushKV("remainder", sidestake->GetIsRemainder());

            const int64_t start_time = sidestake->GetStartTime();
            const int64_t end_time = sidestake->GetEndTime();

            entry.pushKV("start_time", start_time);
            entry.pushKV("end_time", end_time);

            if (start_time != 0) {
                entry.pushKV("start_time_utc", DateTimeStrFormat("%Y-%m-%dT%H:%M:%SZ", start_time));
            }

            if (end_time != 0) {
                entry.pushKV("end_time_utc", DateTimeStrFormat("%Y-%m-%dT%H:%M:%SZ", end_time));
            }

            const int64_t now = GetAdjustedTime();

            if (start_time != 0 && now < start_time) {
                entry.pushKV("window_status", "not_yet_active");
            } else if (end_time != 0 && now > end_time) {
                entry.pushKV("window_status", "ended");
            } else if (start_time == 0 && end_time == 0) {
                entry.pushKV("window_status", "unbounded");
            } else {
                entry.pushKV("window_status", "live");
            }
        }

        if (sidestake->IsMandatory()) {
            entry.pushKV("tx_hash", sidestake->GetHash().ToString());
            if (sidestake->GetPreviousHash().IsNull()) {
                entry.pushKV("previous_tx_hash", "null");
            } else {
                entry.pushKV("previous_tx_hash", sidestake->GetPreviousHash().ToString());
            }
            entry.pushKV("timestamp", sidestake->GetTimeStamp());
            entry.pushKV("time", DateTimeStrFormat(sidestake->GetTimeStamp()));
        }

        entries.push_back(entry);
    }

    res.pushKV("sidestake_entries", entries);

    return res;
}

static const RPCHelpMan listmandatorysidestakes_help{
    "listmandatorysidestakes",
    "Displays the mandatory sidestakes on the network. Equivalent to listsidestakes \"mandatory\".",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ARR, "sidestake_entries", "Mandatory sidestake entries.",
                {
                    {RPCResult::Type::ELISION, "", "see listsidestakes for entry shape"},
                }},
        }},
    RPCExamples{
        HelpExampleCli("listmandatorysidestakes", "") +
        HelpExampleRpc("listmandatorysidestakes", "")},
};
const RPCHelpMan& listmandatorysidestakes_helpman() { return listmandatorysidestakes_help; }

UniValue listmandatorysidestakes(const UniValue& params)
{
    UniValue filter_params(UniValue::VARR);
    filter_params.push_back("mandatory");

    return listsidestakes(filter_params);
}

static const RPCHelpMan network_help{
    "network",
    "Display information about the network health.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "total_magnitude", "Sum of all CPID magnitudes."},
            {RPCResult::Type::NUM, "average_magnitude", "Average CPID magnitude."},
            {RPCResult::Type::NUM, "magnitude_unit", "Current magnitude unit."},
            {RPCResult::Type::STR_AMOUNT, "research_paid_two_weeks", "Research subsidies paid in the past two weeks (GRC), to stakers and for MRCs (Manual Research Claims). The subsidy of an MRC is counted before the MRC fee."},
            {RPCResult::Type::STR_AMOUNT, "research_paid_daily_average", "Average daily research subsidy over the past two weeks (GRC)."},
            {RPCResult::Type::STR_AMOUNT, "research_paid_daily_limit", "Daily research subsidy emission limit (GRC)."},
            {RPCResult::Type::STR_AMOUNT, "total_money_supply", "Total money supply (GRC)."},
        }},
    RPCExamples{
        HelpExampleCli("network", "") +
        HelpExampleRpc("network", "")},
};
const RPCHelpMan& network_helpman() { return network_help; }

UniValue network(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    LOCK(cs_main);

    const int64_t now = pindexBest->nTime;
    const int64_t two_weeks_ago = now - (60 * 60 * 24 * 14);
    const double money_supply = pindexBest->nMoneySupply;
    const GRC::SuperblockPtr superblock = GRC::Quorum::CurrentSuperblock();

    int64_t two_week_research_subsidy = 0;

    for (const CBlockIndex* pindex = pindexBest;
        pindex && pindex->nTime > two_weeks_ago;
        pindex = pindex->pprev)
    {
        two_week_research_subsidy += pindex->ResearchSubsidy() + pindex->ResearchMRCSubsidy();
    }

    res.pushKV("total_magnitude", superblock->m_cpids.TotalMagnitude());
    res.pushKV("average_magnitude", superblock->m_cpids.AverageMagnitude());
    res.pushKV("magnitude_unit", GRC::Tally::GetMagnitudeUnit(pindexBest));
    res.pushKV("research_paid_two_weeks", ValueFromAmount(two_week_research_subsidy));
    res.pushKV("research_paid_daily_average", ValueFromAmount(two_week_research_subsidy / 14));
    res.pushKV("research_paid_daily_limit", ValueFromAmount(GRC::Tally::MaxEmission(now)));
    res.pushKV("total_money_supply", ValueFromAmount(money_supply));

    return res;
}

// Variadic: legacy body guarded only against params.size() < 1, so extra
// trailing args were accepted and silently ignored. MarkVariadic() keeps
// that lenience under M2's dispatcher pre-check.
static const RPCHelpMan parselegacysb_help = RPCHelpMan{
    "parselegacysb",
    "Convert a legacy superblock contract to JSON.",
    {
        {"contract", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Serialized legacy superblock contract string."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::OBJ, "contract", "Parsed superblock contract.",
                {
                    {RPCResult::Type::ELISION, "", "see SuperblockToJson output"},
                }},
            {RPCResult::Type::STR_HEX, "legacy_hash", "Hash of the legacy superblock contract."},
        }},
    RPCExamples{
        HelpExampleCli("parselegacysb", "\"<serialized_contract>\"") +
        HelpExampleRpc("parselegacysb", "\"<serialized_contract>\"")},
}.MarkVariadic();
const RPCHelpMan& parselegacysb_helpman() { return parselegacysb_help; }

UniValue parselegacysb(const UniValue& params)
{
    // Variadic positional: at least one arg (the contract) is required; the legacy body
    // guarded only params.size() < 1, accepting and ignoring extra trailing args. The
    // dispatcher pre-check is skipped via MarkVariadic(), so retain a body-level lower-bound
    // check here for the underflow case.
    if (params.size() < 1)
        throw runtime_error(parselegacysb_helpman().ToString());

    UniValue json(UniValue::VOBJ);

    GRC::Superblock superblock = GRC::Superblock::UnpackLegacy(params[0].get_str());

    json.pushKV("contract", SuperblockToJson(superblock));
    json.pushKV("legacy_hash", superblock.GetHash().ToString());

    return json;
}

static const RPCHelpMan projects_help{
    "projects",
    "Show the status of locally attached BOINC projects.",
    {},
    RPCResult{RPCResult::Type::ARR, "", "",
        {
            {RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::STR, "name", "Project name."},
                    {RPCResult::Type::STR, "url", "Project URL."},
                    {RPCResult::Type::STR, "cpid", "External CPID for the project."},
                    {RPCResult::Type::STR, "team", "BOINC team name."},
                    {RPCResult::Type::BOOL, "eligible", "True if the project is eligible for research rewards."},
                    {RPCResult::Type::BOOL, "whitelisted", "True if the project is on the whitelist."},
                    {RPCResult::Type::STR, "error", /*optional=*/true, "Reason the project is ineligible, when applicable."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("projects", "") +
        HelpExampleRpc("projects", "")},
};
const RPCHelpMan& projects_helpman() { return projects_help; }

UniValue projects(const UniValue& params)
{
    UniValue res(UniValue::VARR);
    const GRC::ResearcherPtr researcher = GRC::Researcher::Get();
    // AUTHORITATIVE: the rows come from the researcher's registry-backed project list, and
    // the ACTIVE default filter selects on status, so the greylist overlay affects membership
    // -- the committed superblock's state is the one that matches this data source.
    const GRC::WhitelistSnapshot whitelist = GRC::GetWhitelist().Snapshot(GRC::GreylistState::AUTHORITATIVE);

    for (const auto& project_pair : researcher->Projects()) {
        const GRC::MiningProject& project = project_pair.second;

        UniValue entry(UniValue::VOBJ);

        entry.pushKV("name", project.m_name);
        entry.pushKV("url", project.m_url);

        entry.pushKV("cpid", project.m_cpid.ToString());
        entry.pushKV("team", project.m_team);
        entry.pushKV("eligible", project.Eligible());
        entry.pushKV("whitelisted", project.Whitelisted(whitelist));

        if (!project.Eligible()) {
            entry.pushKV("error", project.ErrorMessage());
        }

        res.push_back(entry);
    }

    return res;
}

static const RPCHelpMan readdata_help{
    "readdata",
    "Reads generic data from disk from a specified key.",
    {
        {"key", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Generic key to read."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "Error", /*optional=*/true, "Error detail if the read failed."},
            {RPCResult::Type::STR, "Key", "Key that was read."},
            {RPCResult::Type::STR, "Result", "Stored value, or \"Failed to read from disk.\" on error."},
        }},
    RPCExamples{
        HelpExampleCli("readdata", "\"mykey\"") +
        HelpExampleRpc("readdata", "\"mykey\"")},
};
const RPCHelpMan& readdata_helpman() { return readdata_help; }

UniValue readdata(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    std::string sKey = params[0].get_str();
    std::string sValue = "?";

    //CTxDB txdb("cr");
    CTxDB txdb;

    if (!txdb.ReadGenericData(sKey, sValue))
    {
        res.pushKV("Error", sValue);

        sValue = "Failed to read from disk.";
    }

    res.pushKV("Key", sKey);
    res.pushKV("Result", sValue);

    return res;
}

static const RPCHelpMan sendblock_help{
    "sendblock",
    "Sends a block to the network.",
    {
        {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hash of the block to send to the network."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "Requesting", "The block hash being requested."},
            {RPCResult::Type::BOOL, "Result", "Whether the request was issued."},
        }},
    RPCExamples{
        HelpExampleCli("sendblock", "\"00000000000003a20def7a05a77361b9657ff954b2f2080e135ea6f5970da215\"") +
        HelpExampleRpc("sendblock", "\"00000000000003a20def7a05a77361b9657ff954b2f2080e135ea6f5970da215\"")},
};
const RPCHelpMan& sendblock_helpman() { return sendblock_help; }

UniValue sendblock(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    uint256 hash = uint256S(params[0].get_str());
    bool fResult = AskForOutstandingBlocks(hash);

    res.pushKV("Requesting", hash.ToString());
    res.pushKV("Result", fResult);

    return res;
}

static const RPCHelpMan superblockaverage_help{
    "superblockaverage",
    "Displays average information for the current superblock.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "beacon_count", "Total beacons in the current superblock."},
            {RPCResult::Type::NUM, "beacon_participant_count", "Number of beacons in the current superblock with research credit."},
            {RPCResult::Type::NUM, "average_magnitude", "Average magnitude per participant."},
            {RPCResult::Type::BOOL, "superblock_valid", "True if the current superblock is well-formed."},
            {RPCResult::Type::NUM, "Superblock Age", "Age in seconds of the current superblock."},
            {RPCResult::Type::BOOL, "Dire Need of Superblock", "True if a new superblock is overdue."},
        }},
    RPCExamples{
        HelpExampleCli("superblockaverage", "") +
        HelpExampleRpc("superblockaverage", "")},
};
const RPCHelpMan& superblockaverage_helpman() { return superblockaverage_help; }

UniValue superblockaverage(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    LOCK(cs_main);

    const GRC::SuperblockPtr superblock = GRC::Quorum::CurrentSuperblock();
    const int64_t now = GetAdjustedTime();

    res.pushKV("beacon_count", (uint64_t)superblock->m_cpids.TotalCount());
    res.pushKV("beacon_participant_count", (uint64_t)superblock->m_cpids.size());
    res.pushKV("average_magnitude", superblock->m_cpids.AverageMagnitude());
    res.pushKV("superblock_valid", superblock->WellFormed());
    res.pushKV("Superblock Age", superblock.Age(now));
    res.pushKV("Dire Need of Superblock", GRC::Quorum::SuperblockNeeded(now));

    return res;
}

static const RPCHelpMan versionreport_help{
    "versionreport",
    "Display the software versions of nodes that recently staked.",
    {
        {"lookback", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Number of blocks to tally from the chain head. Default: BLOCKS_PER_DAY."},
        {"full", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "Classify by commit suffix. Default: false."},
    },
    RPCResult{RPCResult::Type::ANY, "", "Per-version tally (see GetJSONVersionReport)."},
    RPCExamples{
        HelpExampleCli("versionreport", "") +
        HelpExampleCli("versionreport", "1440 true") +
        HelpExampleRpc("versionreport", "1440, true")},
};
const RPCHelpMan& versionreport_helpman() { return versionreport_help; }

UniValue versionreport(const UniValue& params)
{
    const int64_t lookback = params.size() > 0
        ? std::max(params[0].get_int(), 1)
        : BLOCKS_PER_DAY;

    const bool full_version = params.size() > 1
        ? params[1].get_bool()
        : false;

    LOCK(cs_main);

    return GetJSONVersionReport(lookback, full_version);
}

static const RPCHelpMan writedata_help{
    "writedata",
    "Writes a value to the specified generic-data key on disk.",
    {
        {"key", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Key where the value will be written."},
        {"value", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Value to be written at the specified key."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR, "Result", "\"Success.\", \"Unable to write.\", or \"Unable to Commit.\""},
        }},
    RPCExamples{
        HelpExampleCli("writedata", "\"mykey\" \"myvalue\"") +
        HelpExampleRpc("writedata", "\"mykey\", \"myvalue\"")},
};
const RPCHelpMan& writedata_helpman() { return writedata_help; }

UniValue writedata(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    std::string sKey = params[0].get_str();
    std::string sValue = params[1].get_str();
    //CTxDB txdb("rw");
    CTxDB txdb;
    txdb.TxnBegin();
    std::string result = "Success.";

    if (!txdb.WriteGenericData(sKey, sValue))
        result = "Unable to write.";

    if (!txdb.TxnCommit())
        result = "Unable to Commit.";

    res.pushKV("Result", result);

    return res;
}

// Network RPC commands

static const RPCHelpMan askforoutstandingblocks_help{
    "askforoutstandingblocks",
    "Requests the network for outstanding blocks.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "Sent.", "Whether the request was issued."},
        }},
    RPCExamples{
        HelpExampleCli("askforoutstandingblocks", "") +
        HelpExampleRpc("askforoutstandingblocks", "")},
};
const RPCHelpMan& askforoutstandingblocks_helpman() { return askforoutstandingblocks_help; }

UniValue askforoutstandingblocks(const UniValue& params)
        {
    UniValue res(UniValue::VOBJ);

    bool fResult = AskForOutstandingBlocks(uint256());

    res.pushKV("Sent.", fResult);

    return res;
}

static const RPCHelpMan getblockchaininfo_help{
    "getblockchaininfo",
    "Displays data on the current blockchain.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM, "blocks", "Current best block height."},
            {RPCResult::Type::BOOL, "in_sync", "Whether the node is in sync."},
            {RPCResult::Type::STR_AMOUNT, "moneysupply", "Total money supply (GRC)."},
            {RPCResult::Type::OBJ, "difficulty", "",
                {
                    {RPCResult::Type::NUM, "current", "Current difficulty."},
                    {RPCResult::Type::NUM, "target", "Target difficulty."},
                }},
            {RPCResult::Type::BOOL, "testnet", "Whether this node is on testnet."},
            {RPCResult::Type::STR, "errors", "Any warnings or errors."},
        }},
    RPCExamples{
        HelpExampleCli("getblockchaininfo", "") +
        HelpExampleRpc("getblockchaininfo", "")},
};
const RPCHelpMan& getblockchaininfo_helpman() { return getblockchaininfo_help; }

UniValue getblockchaininfo(const UniValue& params)
{
    LOCK(cs_main);

    UniValue res(UniValue::VOBJ), diff(UniValue::VOBJ);

    res.pushKV("blocks", nBestHeight);
    res.pushKV("in_sync", !OutOfSyncByAge());
    res.pushKV("moneysupply", ValueFromAmount(pindexBest->nMoneySupply));
    diff.pushKV("current", GRC::GetCurrentDifficulty());
    diff.pushKV("target", GRC::GetTargetDifficulty());
    res.pushKV("difficulty", diff);
    res.pushKV("testnet", OnTestnet());
    res.pushKV("errors", GetWarnings("statusbar"));

    return res;
}


static const RPCHelpMan currenttime_help{
    "currenttime",
    "Displays the UTC Unix time as well as the date and time in UTC.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM_TIME, "Unix", "Current adjusted Unix time."},
            {RPCResult::Type::STR, "UTC", "Human-readable UTC timestamp."},
        }},
    RPCExamples{
        HelpExampleCli("currenttime", "") +
        HelpExampleRpc("currenttime", "")},
};
const RPCHelpMan& currenttime_helpman() { return currenttime_help; }

UniValue currenttime(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    res.pushKV("Unix", GetAdjustedTime());
    res.pushKV("UTC", TimestampToHRDate(GetAdjustedTime()));

    return res;
}

static const RPCHelpMan networktime_help{
    "networktime",
    "Displays the current network time.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::NUM_TIME, "Network Time", "Current adjusted network time."},
        }},
    RPCExamples{
        HelpExampleCli("networktime", "") +
        HelpExampleRpc("networktime", "")},
};
const RPCHelpMan& networktime_helpman() { return networktime_help; }

UniValue networktime(const UniValue& params)
{
    UniValue res(UniValue::VOBJ);

    res.pushKV("Network Time", GetAdjustedTime());

    return res;
}

UniValue SuperblockReport(int lookback, bool displaycontract, std::string cpid)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    UniValue results(UniValue::VARR);

    CBlockIndex* pblockindex = pindexBest;
    if (!pblockindex) return results;

    const GRC::CpidOption cpid_parsed = GRC::MiningId::Parse(cpid).TryCpid();

    for (int i = 0; i < lookback; )
    {
        if (pblockindex->IsInMainChain() && pblockindex->IsSuperblock())
        {
            const GRC::ClaimOption claim = GetClaimByIndex(pblockindex);

            if (claim && claim->ContainsSuperblock())
            {
                const GRC::Superblock& superblock = *claim->m_superblock;

                UniValue c(UniValue::VOBJ);
                c.pushKV("height", ToString(pblockindex->nHeight));
                c.pushKV("block", pblockindex->GetBlockHash().GetHex());
                c.pushKV("date", TimestampToHRDate(pblockindex->nTime));
                c.pushKV("wallet_version", claim->m_client_version);

                c.pushKV("total_cpids", (int)superblock.m_cpids.TotalCount());
                c.pushKV("active_beacons", (int)superblock.m_cpids.size());
                c.pushKV("inactive_beacons", (int)superblock.m_cpids.Zeros());

                c.pushKV("total_magnitude", superblock.m_cpids.TotalMagnitude());
                c.pushKV("average_magnitude", superblock.m_cpids.AverageMagnitude());

                c.pushKV("total_projects", (int)superblock.m_projects.size());

                if (cpid_parsed)
                {
                    c.pushKV("magnitude", superblock.m_cpids.MagnitudeOf(*cpid_parsed).Floating());
                }

                if (displaycontract)
                    c.pushKV("contract_contents", SuperblockToJson(superblock));

                results.push_back(c);

                ++i;
            }
        }

        if (!pblockindex->pprev) break;
        pblockindex = pblockindex->pprev;

    }

    return results;
}

UniValue MagnitudeReport(const GRC::Cpid cpid) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    UniValue json(UniValue::VOBJ);

    const int64_t now = OutOfSyncByAge() ? pindexBest->nTime : GetAdjustedTime();
    const GRC::ResearchAccount& account = GRC::Tally::GetAccount(cpid);
    const GRC::AccrualComputer calc = GRC::Tally::GetComputer(cpid, now, pindexBest);

    json.pushKV("CPID", cpid.ToString());
    json.pushKV("Magnitude (Last Superblock)", GRC::Quorum::GetMagnitude(cpid).Floating());
    json.pushKV("Current Magnitude Unit", calc->MagnitudeUnit());

    json.pushKV("First Payment Time", TimestampToHRDate(account.FirstRewardTime()));
    json.pushKV("First Block Paid", account.FirstRewardBlockHash().ToString());
    json.pushKV("First Height Paid", (int)account.FirstRewardHeight());

    json.pushKV("Last Payment Time", TimestampToHRDate(account.LastRewardTime()));
    json.pushKV("Last Block Paid", account.LastRewardBlockHash().ToString());
    json.pushKV("Last Height Paid", (int)account.LastRewardHeight());

    json.pushKV("Accrual Days", calc->AccrualDays());
    json.pushKV("Owed", ValueFromAmount(calc->Accrual()));

    if (LogInstance().WillLogCategory(BCLog::LogFlags::VERBOSE)) {
        json.pushKV("Owed (raw)", ValueFromAmount(calc->RawAccrual()));
        json.pushKV("Owed (last superblock)", ValueFromAmount(account.m_accrual));
    }

    json.pushKV("Expected Earnings (14 days)", ValueFromAmount(calc->ExpectedDaily() * 14));
    json.pushKV("Expected Earnings (Daily)", ValueFromAmount(calc->ExpectedDaily()));

    json.pushKV("Lifetime Research Paid", ValueFromAmount(account.m_total_research_subsidy));
    // Lifetime Magnitude Sum is a uint64_t now (previously uint32_t, which
    // overflowed for long-lived researchers and lost the high bits when
    // narrowed to int here). UniValue::pushKV has a uint64_t overload, so
    // push the value directly to preserve the full unsigned range without
    // a signed-narrowing cast.
    json.pushKV("Lifetime Magnitude Sum", account.m_total_magnitude);
    json.pushKV("Lifetime Magnitude Average", account.AverageLifetimeMagnitude());
    json.pushKV("Lifetime Payments", (int)account.m_accuracy);

    json.pushKV("Lifetime Payments Per Day", ValueFromAmount(calc->PaymentPerDay()));
    json.pushKV("Lifetime Payments Per Day Limit", ValueFromAmount(calc->PaymentPerDayLimit()));

    return json;
}

UniValue GetJSONVersionReport(const int64_t lookback, const bool full_version)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const int64_t min_height = std::max<int64_t>(nBestHeight - lookback, 0);

    std::map<std::string, uint64_t> version_tally;

    for (const CBlockIndex* pindex = pindexBest;
        pindex && pindex->nHeight > min_height;
        pindex = pindex->pprev)
    {
        CBlock block;
        ReadBlockFromDisk(block, pindex, Params().GetConsensus());

        std::string version = block.PullClaim().m_client_version;

        if (version.empty()) {
            version = "unknown";
        } else if (!full_version) {
            // Ignore the source control version commit ID after the hyphen:
            const size_t separator_position = version.find('-');

            if (separator_position != std::string::npos) {
                version.erase(separator_position);
            }
        }

        ++version_tally[version];
    }

    UniValue json(UniValue::VARR);

    for (const auto& version_pair : version_tally) {
        UniValue entry(UniValue::VOBJ);

        entry.pushKV("version", version_pair.first);
        entry.pushKV("count", version_pair.second);
        entry.pushKV("percent", ((double)version_pair.second / lookback) * 100);

        json.push_back(entry);
    }

    return json;
}

// ppcoin: get information of sync-checkpoint
static const RPCHelpMan getcheckpoint_help{
    "getcheckpoint",
    "Show info of the synchronized checkpoint.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_HEX, "synccheckpoint", /*optional=*/true, "Checkpoint block hash."},
            {RPCResult::Type::NUM, "height", /*optional=*/true, "Checkpoint block height."},
            {RPCResult::Type::STR, "timestamp", /*optional=*/true, "Checkpoint block timestamp."},
        }},
    RPCExamples{
        HelpExampleCli("getcheckpoint", "") +
        HelpExampleRpc("getcheckpoint", "")},
};
const RPCHelpMan& getcheckpoint_helpman() { return getcheckpoint_help; }

UniValue getcheckpoint(const UniValue& params)
{
    UniValue result(UniValue::VOBJ);

    LOCK(cs_main);

    const CBlockIndex* pindexCheckpoint = Checkpoints::GetLastCheckpoint(mapBlockIndex);
    if (pindexCheckpoint != nullptr) {
        result.pushKV("synccheckpoint", pindexCheckpoint->GetBlockHash().ToString().c_str());
        result.pushKV("height", pindexCheckpoint->nHeight);
        result.pushKV("timestamp", DateTimeStrFormat(pindexCheckpoint->GetBlockTime()).c_str());
    }

    return result;
}

//Brod
static const RPCHelpMan rpc_reorganize_help{
    "reorganize",
    "Roll back the block chain to the specified block hash. "
    "The block hash must already be present in the block index.",
    {
        {"hash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The target block hash."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::BOOL, "RollbackChain", "Whether the reorganize succeeded."},
        }},
    RPCExamples{
        HelpExampleCli("reorganize", "\"00000000000003a20def7a05a77361b9657ff954b2f2080e135ea6f5970da215\"") +
        HelpExampleRpc("reorganize", "\"00000000000003a20def7a05a77361b9657ff954b2f2080e135ea6f5970da215\"")},
};
const RPCHelpMan& rpc_reorganize_helpman() { return rpc_reorganize_help; }

UniValue rpc_reorganize(const UniValue& params)
{
    UniValue results(UniValue::VOBJ);

    uint256 NewHash;
    NewHash.SetHex(params[0].get_str());

    bool fResult = ForceReorganizeToHash(NewHash);
    results.pushKV("RollbackChain",fResult);
    return results;
}

static const RPCHelpMan getburnreport_help{
    "getburnreport",
    "Scan for and aggregate network-wide amounts for provably-destroyed outputs.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::STR_AMOUNT, "total", "Total burned amount (GRC)."},
            {RPCResult::Type::STR_AMOUNT, "voluntary", "Voluntary burns not tied to a contract (GRC)."},
            {RPCResult::Type::OBJ_DYN, "contracts", "Per-contract-type burn totals.",
                {
                    {RPCResult::Type::STR_AMOUNT, "type", "Burn total for the contract type (GRC)."},
                }},
        }},
    RPCExamples{
        HelpExampleCli("getburnreport", "") +
        HelpExampleRpc("getburnreport", "")},
};
const RPCHelpMan& getburnreport_helpman() { return getburnreport_help; }

UniValue getburnreport(const UniValue& params)
{
    CBlock block;
    CAmount total_amount = 0;
    CAmount voluntary_amount = 0;
    std::map<GRC::ContractType, CAmount> contract_amounts;

    LOCK(cs_main);

    // For now, we only consider transaction outputs with scripts that a node
    // will immediately refuse to evaluate:
    //
    //  - The script begins with the OP_RETURN op code
    //  - The script exceeds the maximum size
    //
    // We can try additional heuristics in the future, but many of these will
    // be very difficult or expensive to recognize.
    //
    for (const CBlockIndex* pindex = pindexGenesisBlock; pindex; pindex = pindex->pnext) {
        if (!ReadBlockFromDisk(block, pindex, Params().GetConsensus())) {
            continue;
        }

        for (size_t i = pindex->IsProofOfStake() ? 2 : 1; i < block.vtx.size(); ++i) {
            const CTransaction& tx = block.vtx[i];

            for (const auto& output : tx.vout) {
                if (output.scriptPubKey.IsUnspendable()) {
                    total_amount += output.nValue;

                    if (!tx.GetContracts().empty()) {
                        contract_amounts[tx.vContracts[0].m_type.Value()] += output.nValue;
                    } else {
                        voluntary_amount += output.nValue;
                    }
                }
            }
        }
    }

    UniValue json(UniValue::VOBJ);

    json.pushKV("total", ValueFromAmount(total_amount));
    json.pushKV("voluntary", ValueFromAmount(voluntary_amount));

    UniValue contracts(UniValue::VOBJ);

    for (const auto& amount_pair : contract_amounts) {
        contracts.pushKV(
            GRC::Contract::Type(amount_pair.first).ToString(),
            ValueFromAmount(amount_pair.second));
    }

    json.pushKV("contracts", contracts);

    return json;
}

static const RPCHelpMan createmrcrequest_help{
    "createmrcrequest",
    "Create an MRC (Manual Research Claim) request. Requires an unlocked wallet.",
    {
        {"dry_run", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, calculate the reward and fee but do not send the contract. Default: false."},
        {"force", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, create the request even if it results in a reward loss or ban from the "
            "network. Default: false. Only works on testnet."},
        {"fee", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED,
            "If passed, use this fee instead of the calculated fee. Must not be lower than "
            "the calculated fee."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "MRC request result (see createmrcrequest output for the full schema).",
        {
            {RPCResult::Type::ELISION, "", "request fields (outstanding_request, limit, mrcs_in_queue, head_fee, pay_limit_position_fee, tail_fee, pos, txid (if not dry_run), mrc)"},
        }},
    RPCExamples{
        HelpExampleCli("createmrcrequest", "") +
        HelpExampleCli("createmrcrequest", "true") +
        HelpExampleRpc("createmrcrequest", "")},
};
const RPCHelpMan& createmrcrequest_helpman() { return createmrcrequest_help; }

UniValue createmrcrequest(const UniValue& params) {
    bool dry_run{false};
    bool force{false};
    CAmount provided_fee{0};

    if (params.size() > 0) {
        dry_run = params[0].get_bool();
    }

    if (params.size() > 1) {
        force = params[1].get_bool() && OnTestnet();
    }

    if (params.size() > 2) {
        // AmountFromValue accepts the fee as either a JSON number or string and
        // enforces the money range; it throws on anything invalid. A provided
        // fee is therefore always strictly positive, so the provided_fee != 0
        // "was a fee supplied" sentinel below still holds (the default is 0).
        provided_fee = AmountFromValue(params[2]);
    }

    LOCK(cs_main);

    CBlockIndex* pindex = mapBlockIndex[hashBestChain];

    EnsureWalletIsUnlocked();

    UniValue resp(UniValue::VOBJ);

    GRC::MRC mrc;
    CAmount reward{0};
    CAmount fee{0};

    if (!IsV12Enabled(pindex->nHeight)) {
        throw runtime_error("MRC requests require version 12 blocks to be active.");
    }

    // If the fee is provided, set the fee for the CreateMRC to this value to override the calculated fee.
    if (provided_fee != 0) {
        fee = provided_fee;
    }

    // If the fee is not overridden by the provided fee above (i.e. zero), it will be filled in
    // at the calculated mrc value by CreateMRC. CreateMRC also rechecks the bounds
    // of the provided fee.
    try {
        GRC::CreateMRC(pindex, mrc, reward, fee, pwalletMain);
    } catch (GRC::MRC_error& e) {
        throw runtime_error(e.what());
    }

    if (!dry_run && !force && reward == fee) {
        throw runtime_error("MRC request is in zero payout interval.");
    }

    int limit = static_cast<int>(GetMRCOutputLimit(pindex->nVersion, false));

    // This sorts the MRCs in descending order of MRC fees to allow determination of the payout limit fee.

    // ---------- mrc fee --- cpid ------ descending order
    // The fee-ordered MRC view comes straight from the mempool's m_mrc_by_fee
    // index (it replaced a full mempool scan + local multimap build).
    const std::vector<std::pair<CAmount, GRC::Cpid>> mrc_queue = mempool.GetMRCQueue();

    GRC::Cpid mrc_cpid;
    if (auto cpid = mrc.m_mining_id.TryCpid()) mrc_cpid = *cpid;

    const GRC::MRCQueuePosition queue_pos = GRC::MeasureMRCQueue(mrc_queue, mrc_cpid, mrc.m_fee, limit);

    if (!dry_run && !force) {
        if (queue_pos.found) {
            throw runtime_error("Outstanding MRC request already present in the mempool for CPID.");
        }

        if (queue_pos.pos >= limit) {
            throw runtime_error("MRC request queue is full.");
        }
    }

    resp.pushKV("outstanding_request", queue_pos.found);
    // Sadly, humans start indexing by 1.
    resp.pushKV("limit", limit);
    resp.pushKV("mrcs_in_queue", queue_pos.queue_length);
    resp.pushKV("head_fee", ValueFromAmount(queue_pos.head_fee));

    if (queue_pos.queue_length >= limit) {
        resp.pushKV("pay_limit_position_fee", ValueFromAmount(queue_pos.pay_limit_fee));
    } else {
        resp.pushKV("pay_limit_position_fee", "N/A");
    }

    resp.pushKV("tail_fee", ValueFromAmount(queue_pos.tail_fee));
    resp.pushKV("pos", queue_pos.pos + 1);

    if (!dry_run) {
        LOCK(pwalletMain->cs_wallet);

        CWalletTx wtx;
        std::string error;

        uint32_t contract_version = IsV13Enabled(nBestHeight) ? 3 : 2;

        std::tie(wtx, error) = GRC::SendContract(GRC::MakeContract<GRC::MRC>(contract_version,
                                                                             GRC::ContractAction::ADD,
                                                                             mrc));
        if (!error.empty()) {
            throw runtime_error(error);
        }
        resp.pushKV("txid", wtx.GetHash().ToString());
    }

    resp.pushKV("mrc", MRCToJson(mrc));

    return resp;
}

// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_CHAINPARAMS_H
#define BITCOIN_CHAINPARAMS_H

#include "chainparamsbase.h"
#include "consensus/params.h"
#include "protocol.h"
#include "sigscheme.h"
#include "util/check.h"

#include <array>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

typedef std::map<int, uint256> MapCheckpoints;
typedef std::map<int, std::vector<unsigned char>> MapMasterKeys;

class CBlock;

// Genesis block hashes (moved from main.h; issue #3125, workstream C5).

//Genesis - MainNet - Production Genesis: as of 10-20-2014:
static const uint256 hashGenesisBlock = uint256S("0x000005a247b397eadfefa58e872bc967c2614797bdc8d4d0e6b09fea5c191599");

//TestNet Genesis:
static const uint256 hashGenesisBlockTestNet = uint256S("0x00006e037d7b84104208ecf2a8638d23149d712ea810da604ee2f2cb39bae713");

//RegTest Genesis (deterministic; computed from the regtest premine
//coinbase + nTime=1296688602 + nNonce=0 + nVersion=14 under trivial powLimit):
static const uint256 hashGenesisBlockRegTest = uint256S("0x4692b9564c585f76f41e02e304767b2ad16f1d18f72efcf0a724efe01e065371");

//! Construct (and hash-assert) the genesis block for the active network,
//! including the regtest premine coinbase. Moved out of LoadBlockIndex
//! (issue #3125, workstream C5); the body lives in chainparams.cpp.
CBlock CreateGenesisBlock();

struct CCheckpointData {
    MapCheckpoints mapCheckpoints;

    int GetHeight() const {
        if (mapCheckpoints.empty()) return 0;
        const auto& final_checkpoint = mapCheckpoints.rbegin();
        return final_checkpoint->first /* height */;
    }
};

/**
 * CChainParams defines various tweakable parameters of a given instance of the
 * Gridcoin system. There are two: the main network on which people trade goods
 * and services and the public test network
 */
class CChainParams
{
public:
    enum Base58Type {
        PUBKEY_ADDRESS,
        SCRIPT_ADDRESS,
        SECRET_KEY,
        EXT_PUBLIC_KEY,
        EXT_SECRET_KEY,

        MAX_BASE58_TYPES
    };

    const Consensus::Params& GetConsensus() const { return consensus; }
    const CMessageHeader::MessageStartChars& MessageStart() const { return pchMessageStart; }
    const std::vector<unsigned char>& MasterKey(int height) const {
        for (auto it = masterkeys.rbegin(); it != masterkeys.rend(); ++it) {
            if (it->first <= height) return it->second;
        }

        assert(false && "No master key specified or height is negative.");
    }
    int GetDefaultPort() const { return nDefaultPort; }

    // const CBlock& GenesisBlock() const { return genesis; }
    /** If this chain is exclusively used for testing */
    bool IsTestChain() const { return m_is_test_chain; }
    /** If this chain allows time to be mocked */
    bool IsMockableChain() const { return m_is_mockable_chain; }
    /** Minimum free space (in GB) needed for data directory */
    uint64_t AssumedBlockchainSize() const { return m_assumed_blockchain_size; }
    /** Return the network string */
    std::string NetworkIDString() const { return strNetworkID; }
    const std::vector<unsigned char>& Base58Prefix(Base58Type type) const { return base58Prefixes[type]; }
    //! The prefix of this chain's Bech32m address strings (the addresses of the two post-quantum forms).
    const std::string& Bech32HRP() const { return bech32_hrp; }
    const CCheckpointData& Checkpoints() const { return checkpointData; }
    //! EXPERIMENTAL. The signature schemes of this chain and the heights their
    //! rules take effect at, as the chain's own parameters give them: the
    //! elliptic-curve scheme from the first block, and the post-quantum schemes
    //! from BlockV16Height. It does not follow the -blockv16height override.
    //! What signs or judges asks the free function SignatureSchemes() below,
    //! which does. The reference is good while this chain is the selected one.
    const sigscheme::Dispatcher& OwnSignatureSchemes() const { return *Assert(m_signature_schemes); }
protected:
    CChainParams() = default;

    //! Build this chain's schedule from its message start and BlockV16Height.
    //! Each chain's constructor calls it once both are set.
    void SetSignatureSchemes();

    Consensus::Params consensus;
    CMessageHeader::MessageStartChars pchMessageStart;
    int nDefaultPort;
    uint64_t m_assumed_blockchain_size;
    std::vector<unsigned char> base58Prefixes[MAX_BASE58_TYPES];
    std::string bech32_hrp;
    std::string strNetworkID;
    // CBlock genesis;
    bool m_is_test_chain;
    bool m_is_mockable_chain;
    CCheckpointData checkpointData;
    MapMasterKeys masterkeys;
    std::optional<sigscheme::Dispatcher> m_signature_schemes;
};

/**
 * Creates and returns a std::unique_ptr<CChainParams> of the chosen chain.
 * @returns a CChainParams* of the chosen chain.
 * @throws a std::runtime_error if the chain is not supported.
 */
std::unique_ptr<const CChainParams> CreateChainParams(const std::string& chain);

/**
 * Return the currently selected parameters. This won't change after app
 * startup, except for unit tests.
 */
const CChainParams &Params();

/**
 * Whether the currently selected chain is the test network. Derived from the
 * active chain params -- the single source of network identity, selected once
 * via SelectParams() from the -testnet/-chain arg, before AppInit2 runs. This
 * replaces the former fTestNet global: core code queries the network through
 * this, and the GUI queries it through interfaces::Node::isTestNet(), whose
 * implementation also calls this.
 */
inline bool OnTestnet()
{
    return Params().NetworkIDString() == CBaseChainParams::TESTNET;
}

/**
 * Whether the currently selected chain is the main network. Derived the same
 * way as OnTestnet(), and the correct test for anything that is meaningful
 * only on mainnet -- hardcoded mainnet peer addresses, for instance.
 *
 * !OnTestnet() is not that test. There are three networks, so it is true on
 * regtest as well, and code written when there were only two reads as if it
 * meant mainnet when it does not. See the seed handling in net.cpp for what
 * that cost, and validation.cpp's mainnet address decode for the same trap
 * caught earlier.
 */
inline bool OnMainnet()
{
    return Params().NetworkIDString() == CBaseChainParams::MAIN;
}

//! The hidden consensus-override arguments that ConsensusOverridesAllowed()
//! governs. Each is read through GetConsensusOverride().
inline constexpr std::array<const char*, 8> CONSENSUS_OVERRIDE_ARGS {
    "-blockv15height",
    "-blockv16height",
    "-messagecontractdisableheight",
    "-pendingpoolretention",
    "-pollmultiaddressheight",
    "-autogreylistdeepcopyheight",
    "-autogreylisttotalcreditfixheight",
    "-autogreylistredesignheight",
};

//! Set only by the unit-test fixture (src/test/test_gridcoin.cpp), whose
//! suites run on mainnet params and drive the overrides above. No
//! configuration or command-line argument reaches it.
extern bool g_unit_test_consensus_overrides;

/**
 * Whether the hidden consensus-override arguments are honoured. They exist for
 * testing on regtest and are never honoured on mainnet or testnet, whose
 * heights are the ones in chainparams. A node on a shared network that ran a
 * different height from its peers would fork off it.
 */
inline bool ConsensusOverridesAllowed()
{
    return Params().IsMockableChain() || g_unit_test_consensus_overrides;
}

//! The value of the hidden consensus-override argument \p arg where
//! ConsensusOverridesAllowed(), otherwise \p chainparams_value.
inline int64_t GetConsensusOverride(const std::string& arg, int64_t chainparams_value)
{
    return ConsensusOverridesAllowed() ? gArgs.GetArg(arg, chainparams_value) : chainparams_value;
}

/**
 * Sets the params returned by Params() to those for the given chain name.
 * @throws std::runtime_error when the chain is not supported.
 */
void SelectParams(const std::string& chain);

inline bool IsProtocolV2(int nHeight)
{
    return nHeight > Params().GetConsensus().ProtocolV2Height;
}

inline bool IsResearchAgeEnabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().ResearchAgeHeight;
}

inline bool IsV8Enabled(int nHeight)
{
    // Start creating V8 blocks after these heights.
    // In testnet the first V8 block was created on block height 320000.
    return nHeight > Params().GetConsensus().BlockV8Height;
}

inline bool IsV9Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().BlockV9Height;
}

inline bool IsV9Enabled_Tally(int nHeight)
{
    return nHeight >= Params().GetConsensus().BlockV9TallyHeight;
}

inline bool IsV10Enabled(int nHeight)
{
    // Testnet used a controlled switch by injecting a v10 block
    // using a modified client and different miner trigger rules,
    // hence the odd height.
    return nHeight >= Params().GetConsensus().BlockV10Height;
}

inline bool IsV11Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().BlockV11Height;
}

inline bool IsV12Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().BlockV12Height;
}

inline bool IsV13Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().BlockV13Height;
}

inline bool IsPollV3Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().PollV3Height;
}

inline bool IsProjectV2Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().ProjectV2Height;
}

inline bool IsPollMultiAddressEnabled(int nHeight)
{
    // The argument-driven override is for testing on regtest (see
    // ConsensusOverridesAllowed()).
    return nHeight >= GetConsensusOverride("-pollmultiaddressheight", Params().GetConsensus().PollMultiAddressHeight);
}

inline bool IsAutoGreylistAuditEnabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().AutoGreylistAuditHeight;
}

inline bool IsAutoGreylistDeepCopyEnabled(int nHeight)
{
    // The argument-driven override is for testing on regtest (see
    // ConsensusOverridesAllowed()).
    return nHeight >= GetConsensusOverride("-autogreylistdeepcopyheight", Params().GetConsensus().AutoGreylistDeepCopyHeight);
}

inline bool IsAutoGreylistTotalCreditFixEnabled(int nHeight)
{
    // The argument-driven override is for testing on regtest (see
    // ConsensusOverridesAllowed()).
    return nHeight >= GetConsensusOverride("-autogreylisttotalcreditfixheight", Params().GetConsensus().AutoGreylistTotalCreditFixHeight);
}

inline bool IsAutoGreylistRedesignEnabled(int nHeight)
{
    // The argument-driven override is for testing on regtest (see
    // ConsensusOverridesAllowed()).
    return nHeight >= GetConsensusOverride("-autogreylistredesignheight", Params().GetConsensus().AutoGreylistRedesignHeight);
}

inline bool IsSuperblockV3Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().SuperblockV3Height;
}

inline bool IsV14Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().BlockV14Height;
}

//!
//! \brief Effective V15 activation height. Returns the value passed via the
//! hidden `-blockv15height` arg if present (used by regtest runs to activate
//! POOL contracts at a low height), otherwise the consensus
//! value from chainparams (which defaults to std::numeric_limits<int>::max()
//! until pinned by a follow-up release). Out-of-line so gArgs / util/system.h
//! doesn't have to be pulled into this header.
//!
int GetBlockV15Height();

inline bool IsV15Enabled(int nHeight)
{
    return nHeight >= GetBlockV15Height();
}

//!
//! \brief The height of the v16 gate in effect: the hidden -blockv16height
//! argument where consensus overrides are allowed and it is set, otherwise the
//! chain's BlockV16Height (std::numeric_limits<int>::max() until a release
//! sets it). Out of line for the same reason as GetBlockV15Height().
//!
int GetBlockV16Height();

inline bool IsV16Enabled(int nHeight)
{
    return nHeight >= GetBlockV16Height();
}

//!
//! \brief The signature schemes in force on the selected chain. This is the
//! chain's own schedule (CChainParams::OwnSignatureSchemes()), unless the hidden
//! -blockv16height argument is honoured and set: the post-quantum schemes then
//! begin at that height, as IsV16Enabled() says. The node signs through it
//! (sigscheme_node.h). A schedule made for an override stays valid for the life
//! of the program. The chain's own is good while that chain is the selected
//! one, which outside the unit tests is from startup on.
//!
const sigscheme::Dispatcher& SignatureSchemes();

//!
//! \brief GetMessageContractDisableHeight. The block height at which transaction MESSAGE
//! contracts are no longer allowed. Returns the value passed via the hidden
//! `-messagecontractdisableheight` arg if present. Out-of-line so gArgs/ util/system.h
//! doesn't have to be pulled into this header.
//! \return
//!
int GetMessageContractDisableHeight();

inline bool IsMessageContractEnabled(int nHeight)
{
    return nHeight < GetMessageContractDisableHeight();
}

//!
//! \brief Effective PENDING / OPEN expiration window in blocks for POOL
//! contracts (issue #1783). Returns the value passed via the hidden
//! `-pendingpoolretention` arg if present (regtest only),
//! otherwise the consensus value from chainparams (28800 by default).
//! Consensus-affecting; see init.cpp warning and doc/consensus.md §11.
//! Out-of-line so gArgs / util/system.h doesn't have to be pulled into this
//! header.
//!
int GetPendingPoolRetention();

inline bool IsProjectV4Enabled(int nHeight)
{
    return nHeight >= Params().GetConsensus().ProjectV4Height;
}

inline int GetSuperblockAgeSpacing(int nHeight)
{
    return (OnTestnet() ? 86400 : (nHeight > 364500) ? 86400 : 43200);
}

inline int GetOrigNewbieSnapshotFixHeight()
{
    // This is the original hard fork point for the newbie accrual fix that didn't work.
    return OnTestnet() ? 1393000 : 2104000;
}

inline int GetNewbieSnapshotFixHeight()
{
    return OnTestnet() ? 1480000 : 2197000;
}

#endif // BITCOIN_CHAINPARAMS_H

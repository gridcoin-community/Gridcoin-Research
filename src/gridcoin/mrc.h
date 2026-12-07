// Copyright (c) 2014-2022 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_MRC_H
#define GRIDCOIN_MRC_H

#include "amount.h"
#include "gridcoin/contract/payload.h"
#include "gridcoin/contract/handler.h"
#include "gridcoin/cpid.h"
#include "gridcoin/superblock.h"
#include "serialize.h"
#include "sync.h"
#include "uint256.h"

#include <optional>
#include <stdexcept>

class CBlock;
class CPubKey;
class CWallet;
extern CCriticalSection cs_main;

namespace interfaces {
struct MRCSnapshot;
} // namespace interfaces

namespace GRC {
class MRC_error : public std::runtime_error
{
public:
    //! \p log false leaves the error to the exception alone: a trial claim's,
    //! whose caller reports it (see CreateMRC's quiet).
    explicit MRC_error(const std::string& str, bool log = true) : std::runtime_error("ERROR: " + str)
    {
        if (log) LogPrintf("ERROR: %s", str);
    }
};

//!
//! \brief Contains the reward claim context embedded in each generated block.
//!
//! Gridcoin blocks require some auxiliary information about claimed rewards to
//! facilitate and secure the reward protocol. Nodes embed the data represented
//! by a \c Claim instance in generated blocks to provide this context.
//!
class MRC : public IContractPayload
{
public:
    //!
    //! \brief Version number of the current format for a serialized reward
    //! claim block.
    //!
    //! CONSENSUS: Increment this value when introducing a breaking change and
    //! ensure that the serialization/deserialization routines also handle all
    //! of the previous versions.
    //!
    static constexpr uint32_t CURRENT_VERSION = 1;

    //!
    //! \brief The maximum length of a serialized client version in a claim.
    //!
    static constexpr size_t MAX_VERSION_SIZE = 30;

    //!
    //! \brief The maximum length of a serialized organization value in a claim.
    //!
    static constexpr size_t MAX_ORGANIZATION_SIZE = 50;

    //!
    //! \brief Number of places after the decimal point of serialized magnitude
    //! unit values.
    //!
    static constexpr size_t MAG_UNIT_PLACES = 6;

    //!
    //! \brief Version number of the serialized reward claim format.
    //!
    //! Defaults to the most recent version for a new claim instance.
    //!
    //! Version 1: Parsed from legacy "BoincBlock"-formatted string data stored
    //! in the \c hashBoinc field of a coinbase transaction.
    //!
    //! Version 2: Claim data serializable in binary format. Stored in a block
    //! as the first contract in the coinbase transaction.
    //!
    //! Version 3: Includes the coinstake transaction in the signature.
    //!
    uint32_t m_version = CURRENT_VERSION;

    //!
    //! \brief Indicates whether the claim is for a researcher or non-cruncher.
    //!
    //! If the claim declares research rewards, this field shall contain the
    //! external CPID of the researcher. For this case, it must match a CPID
    //! advertised in a verified beacon.
    //!
    MiningId m_mining_id;

    //!
    //! \brief The version string of the wallet software running on the node
    //! that submits the claim.
    //!
    //! Informational. This provides a rough metric of the distribution of
    //! the software versions installed on staking nodes. No protocol rule
    //! exists that depends on this value.
    //!
    //! Max length: 30 bytes. Blocks that contain a claim structure with a
    //! version field longer than 30 characters are rejected.
    //!
    std::string m_client_version;

    //!
    //! \brief A user-customizable field that may contain any arbitrary data.
    //!
    //! Informational. This field is intended to demonstrate an affiliation of
    //! a staked block with the staking party. For example, testnet guidelines
    //! recommend that participants set the organization value to recognizable
    //! identities to facilitate communication when needed.
    //!
    //! Max length: 50 bytes. Blocks that contain a claim structure with an
    //! organization field longer than 50 characters are rejected.
    //!
    std::string m_organization;

    //!
    //! \brief The value of the research rewards claimed by the node in units
    //! of 1/100000000 GRC.
    //!
    //! Contains a value of zero for non-cruncher claims.
    //!
    //! Claims do not strictly need to contain the block subsidy or research
    //! subsidy values. Nodes will calculate these values anyway to validate
    //! incoming reward claims and can index those calculated values without
    //! this field. It can be considered informational.
    //!
    CAmount m_research_subsidy = 0;

    //!
    //! \brief The value of the fees charged to the MRC claimant. These will be
    //! subtracted from the research subsidy and distributed to the staker and
    //! the foundation according to protocol rules encapsulated in ComputeMRCFee().
    //!
    CAmount m_fee = 0;

    //!
    //! \brief The researcher magnitude value from the superblock at the time
    //! of the claim.
    //!
    //! Informational. The magnitude value may better enable off-chain services
    //! like explorers to more easily produce historical logs of the researcher
    //! magnitudes over time. The protocol only checks that this magnitude does
    //! not exceed the magnitude in a superblock for the same CPID.
    //!
    //! Previous protocol versions used the magnitude in reward calculations.
    //!
    uint16_t m_magnitude = 0;

    //!
    //! \brief The magnitude ratio of the network at the time of the claim.
    //!
    //! Informational.
    //!
    double m_magnitude_unit = 0.0;

    //!
    //! \brief The hash of the last block (head of the chain) for the MRC
    //!
    uint256 m_last_block_hash;

    //!
    //! \brief Produced by signing the CPID and last block hash with a beacon
    //! public key.
    //!
    //! Nodes verify this signature with the CPID's stored beacon key to prevent
    //! unauthorized claim or replay of the research reward subsidy.
    //!
    std::vector<unsigned char> m_signature;

    //!
    //! \brief Initialize an empty, invalid reward claim object.
    //!
    MRC();

    //!
    //! \brief Initialize an empty, invalid reward claim object of the specified
    //! version.
    //!
    //! \param version Version number of the serialized reward claim format.
    //!
    MRC(uint32_t version);

    //!
    //! \brief Get the type of contract that this payload contains data for.
    //!
    GRC::ContractType ContractType() const override
    {
        return GRC::ContractType::MRC;
    }

    //!
    //! \brief Determine whether the object contains a well-formed payload.
    //!
    //! \param action The action declared for the contract that contains the
    //! payload. It may determine how to validate the payload.
    //!
    //! \return \c true if the payload is complete.
    //!
    bool WellFormed(const GRC::ContractAction action) const override
    {
        return WellFormed(); // MRCs like claims do not have contract actions.
    }

    //!
    //! \brief Determine whether the instance represents a complete claim.
    //!
    //! The result of this method call does NOT guarantee that the claim is
    //! valid. The return value of \c true only indicates that the instance
    //! received each of the pieces of data needed for a well-formed claim.
    //!
    //! \return \c true if the claim contains each of the required elements.
    //!
    bool WellFormed() const;

    //!
    //! \brief Get a string for the key used to construct a legacy contract.
    //!
    std::string LegacyKeyString() const override
    {
        return ""; // No legacy contract key representation exists.
    }

    //!
    //! \brief Get a string for the value used to construct a legacy contract.
    //!
    std::string LegacyValueString() const override
    {
        return ""; // No legacy contract value representation exists.
    }

    //!
    //! \brief Get the burn fee amount required to send a particular contract.
    //!
    //! \return Burn fee in units of 1/100000000 GRC.
    //!
    CAmount RequiredBurnAmount() const override
    {
        // Fee for the contract itself is 0.001 GRC.
        return COIN / 100;
    }

    //!
    //! \brief ComputeMRCFee
    //! \return Amount of fee in Halfords
    //!
    CAmount ComputeMRCFee() const EXCLUSIVE_LOCKS_REQUIRED(cs_main);

    //!
    //! \brief Sign an instance that claims research rewards.
    //!
    //! \param private_key: The private key of the beacon to sign the claim
    //! with.
    //!
    //! \return \c false if the claim does not contain a valid CPID or if the
    //! signing fails.
    //!
    bool Sign(CKey& private_key);

    //!
    //! \brief Validate the authenticity of a research reward claim by verifying
    //! the digital signature.
    //!
    //! \param public_key: The public key of the beacon that signed the claim.
    //! \param last_block_hash: Hash of the block that precedes the block that
    //! contains the claim.
    //!
    //! \return \c true if the signature check passes using the supplied key.
    //!
    bool VerifySignature(
        const CPubKey& public_key,
        const uint256& last_block_hash) const;

    //!
    //! \brief Compute a hash of the claim data.
    //!
    //! \return Hash of the data in the claim.
    //!
    uint256 GetHash() const;

    ADD_CONTRACT_PAYLOAD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(
        Stream& s,
        Operation ser_action,
        const ContractAction contract_action)
    {
        // Claim contracts do not use the contract action specifier:
        SerializationOp(s, ser_action);
    }

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(m_version);
        READWRITE(m_mining_id);
        READWRITE(LIMITED_STRING(m_client_version, MAX_VERSION_SIZE));
        READWRITE(LIMITED_STRING(m_organization, MAX_ORGANIZATION_SIZE));

        // Serialize research-related fields only for researcher claims:
        //
        if (m_mining_id.Which() == MiningId::Kind::CPID) {
            READWRITE(m_research_subsidy);
            READWRITE(m_fee);
        }

        READWRITE(m_signature);
        READWRITE(m_last_block_hash);
    }
}; // MRC

//!
//! \brief The MRCContractHandler class handles validation of MRC contracts. This is really for the purpose of contextual
//! validation of incoming MRC transactions checked in the AcceptToMemoryPool. The only virtual method that is implemented
//! here is validation, because in all other respects, transactions with an MRC contract are treated as normal transactions.
//! The other actions are really part of the claim on the block. Those are not handled through a handler, because they
//! are at a block level.
//!
class MRCContractHandler : public IContractHandler
{
public:
    // Reset is a noop for MRC's here.
    void Reset() override {}

    //!
    //! \brief Perform contextual validation for the provided contract.
    //!
    //! \param contract Contract to validate.
    //! \param tx       Transaction that contains the contract.
    //! \param DoS      Misbehavior score out.
    //!
    //! \return \c false If the contract fails validation.
    //!
    bool Validate(const Contract& contract, const CTransaction& tx, int& DoS) const override EXCLUSIVE_LOCKS_REQUIRED(cs_main);

    //!
    //! \brief Perform contextual validation for the provided contract including block context. This is used
    //! in ConnectBlock.
    //!
    //! \param ctx ContractContext to validate.
    //! \param DoS Misbehavior score out.
    //!
    //! \return  \c false If the contract fails validation.
    //!
    bool BlockValidate(const ContractContext& ctx, int& DoS) const override EXCLUSIVE_LOCKS_REQUIRED(cs_main);

    // Add is a noop here, because this is handled at the block level by the staker (in the miner) as with the claim.
    void Add(const ContractContext& ctx) override {}

    // Delete is a noop here, because this is handled at the block level by the staker (in the miner) as with the claim.
    void Delete(const ContractContext& ctx) override {}
};

//!
//! \brief
//!
//! The nTime of the pindex (head of the chain) is used as the time for the accrual calculations.


//!
//! \brief This is patterned after the CreateGridcoinReward, except that it is attached as a contract
//! to a regular transaction by a requesting node rather than bound to the block by the staker.
//! Note that the Researcher::Get() here is the requesting node, not the staker node. The nTime of the pindex
//! (head of the chain) is used as the time for the accrual calculations.
//!
//! \param pindexPrev: The index for the last block (head of the chain) when the MRC was created.
//! \param mrc: The MRC contract object itself (out parameter)
//! \param nReward: The research reward (out parameter)
//! \param fee: The MRC fees to be taken out of the research reward (in/out parameter)
//! \param pwallet: The wallet object
//! \param no_sign: If true, don't sign the MRC (trial run).
//! \param quiet: If true, report an error by the MRC_error alone, without its
//! default-level log line: a trial claim whose caller reports the error (the MRC
//! request page's quote, which the GUI state cache makes on every tip, where "no
//! positive research reward pending" is routine). The RPC and the submit log.
//! \return
//!
void CreateMRC(CBlockIndex* pindex, MRC& mrc, CAmount &nReward, CAmount &fee, CWallet* pwallet, bool no_sign = false,
               bool quiet = false);

//!
//! \brief Whether the claim as rebuilt now still meets the terms the user confirmed: the user pays no more than
//! confirmed_fee and receives no less than confirmed_net (the reward less the fee).
//!
bool MRCTermsHold(CAmount fee_now, CAmount reward_now, CAmount confirmed_fee, CAmount confirmed_net);

//!
//! \brief Find the block's claim that one of its payout outputs pays.
//!
//! The match is by payout destination, never by position into a list and
//! never by amount. The miner emits a block's claim payments iterating a map
//! keyed by CPID, so the outputs follow CPID order, while the block index
//! fills m_mrc_researchers walking the block's transactions, so that list
//! follows transaction order: in a block paying two or more claims the two
//! orders differ, and a position into either list can name the wrong claim.
//! Amounts are not unique either. What does identify an output is where the
//! payout goes: a claim is paid at the address of its CPID's beacon active
//! at the claim's last block - the same derivation the miner pays by
//! (CreateMRCRewards) and block validation checks (BlockRewardRules::
//! CheckMRCRewards) - so the block contract that derives the output's
//! script is the claim that output pays.
//!
//! Two claims of one block may share a payout address only below block
//! version 15, whose validation refuses it (MRCPaidAtNewAddress). Those rows
//! resolve through a documented deterministic tie-break: the k-th output on
//! the address pairs with the k-th matching contract sorted by CPID. The
//! tie-break gives history a stable answer; it is not an assumption about
//! the order of the block's transactions, the miner's emission, or the
//! block-index contexts.
//!
//! The registry stores only each CPID's CURRENT beacon, so a payout a
//! researcher received before renewing to a fresh address derives from
//! nothing any more: no contract of its block matches it, and matching
//! alone would leave the historical row unresolved. There alone the
//! resolution falls back to the miner's rule, replayable from the block
//! without beacon state: the payments emit iterating a map keyed by
//! CPID, so tail output k pays the block's k-th contract sorted by CPID.
//! The fallback applies only when no contract derives the script and
//! the block's contract count equals the tail's length; the row stays
//! unresolved rather than guessed when they disagree.
//!
//! \param block      The block whose MRC contracts are the candidates.
//! \param payout_tx  The transaction carrying the payout output (a block's
//!                   claims pay from its staking transaction).
//! \param vout       The output index to identify.
//! \param tail_begin The first output index of the block's payout tail: the
//!                   caller's test for "is this an MRC payment output at
//!                   all", the block-index context count's worth of trailing
//!                   outputs, as the wallet's classification counts them.
//!
//! \return The contract the output pays, or none when the output lies
//! outside the tail, when neither the payout-script match nor the
//! fallback names a contract, or when the tie-break ordinal has no
//! contract left.
//!
std::optional<MRC> MRCClaimPaidByOutput(const CBlock& block,
                                        const CTransaction& payout_tx,
                                        unsigned int vout,
                                        size_t tail_begin)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main);

//!
//! \brief The MRC request page's state at the chain tip, read in one cs_main hold:
//! the version gate, a trial claim at the given fee boost, the mempool MRC queue
//! measured against it, and the wallet's mature balance. The body of
//! interfaces::MRC::snapshot(), shared with the node's GUI state cache
//! (node/gui_cache.cpp), which pushes the unboosted quote. Defined in
//! gridcoin/interfaces.cpp, beside the MRC interface.
//!
//! \param wallet: The wallet the claim is for; not null.
//! \param fee_boost: Added to the minimum fee for the boosted trial; 0 for none.
//! \param no_sign: Build the trial claim unsigned. A quote needs no signature,
//! and a locked wallet cannot give one. The trial is quiet either way: its
//! errors go into the snapshot, not the log.
//! \param researcher_eligible: Active beacon, not non-cruncher, not pool. When
//! false the trial claim, the queue scan and the balance read are skipped.
//!
interfaces::MRCSnapshot BuildMRCSnapshot(CWallet* wallet, CAmount fee_boost, bool no_sign, bool researcher_eligible)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main);


} // namespace GRC

#endif // GRIDCOIN_MRC_H

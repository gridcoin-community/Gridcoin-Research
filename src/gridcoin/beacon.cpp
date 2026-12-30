// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <base58.h>
#include <key_io.h>
#include "chainparams.h"
#include "logging.h"
#include "gridcoin/beacon.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/researcher.h"
#include "node/ui_interface.h"
#include "sigscheme_node.h"
#include "util.h"
#include "wallet/wallet.h"

#include <algorithm>

using namespace GRC;
using LogFlags = BCLog::LogFlags;

namespace {
BeaconRegistry g_beacons;

//!
//! \brief Compute the hash of a beacon payload object.
//!
//! \param payload The beacon payload object to hash.
//!
uint256 HashBeaconPayload(const BeaconPayload& payload)
{
    CHashWriter hasher(SER_GETHASH, PROTOCOL_VERSION);

    // Ignore the contract action and hash the whole object:
    payload.Serialize(hasher, GRC::ContractAction::UNKNOWN);

    return hasher.GetHash();
}

//!
//! \brief Compute the hash that the signature of a beacon payload covers, for a contract of an action that acts on
//! a record.
//!
//! For a version 4 payload the hash covers the payload, the action and the record's hash. For a lower version it is
//! HashBeaconPayload(payload).
//!
//! \param payload     The beacon payload object to hash.
//! \param action      The action of the contract that carries the payload.
//! \param record_hash The hash of the record the contract acts on.
//!
uint256 HashBeaconPayload(const BeaconPayload& payload, const ContractAction action, const uint256& record_hash)
{
    if (payload.m_version < 4) {
        return HashBeaconPayload(payload);
    }

    CHashWriter hasher(SER_GETHASH, PROTOCOL_VERSION);

    payload.Serialize(hasher, GRC::ContractAction::UNKNOWN);
    hasher << static_cast<uint8_t>(action) << record_hash;

    return hasher.GetHash();
}
} // Anonymous namespace

// -----------------------------------------------------------------------------
// Global Functions
// -----------------------------------------------------------------------------

BeaconRegistry& GRC::GetBeaconRegistry()
{
    return g_beacons;
}

// -----------------------------------------------------------------------------
// Class: Beacon
// -----------------------------------------------------------------------------

Beacon::Beacon() : m_public_key(), m_timestamp(0), m_hash()
{
}

Beacon::Beacon(CPubKey public_key)
    : Beacon(std::move(public_key), 0, uint256 {})
{
}

Beacon::Beacon(CPubKey public_key, int64_t timestamp, uint256 hash)
    : m_cpid()
    , m_public_key(std::move(public_key))
    , m_timestamp(timestamp)
    , m_hash(hash)
    , m_previous_hash()
    , m_status(BeaconStatusForStorage::UNKNOWN)
{
}

Beacon Beacon::Parse(const std::string& value)
{
    // The legacy beacon string format looks like this:
    //
    //     BASE64(HEX(CPIDV2);HEX(RANDOM_HASH);BASE58(ADDRESS);HEX(PUBLIC_KEY))
    //
    // We ignore the first three legacy fields (CPID "v2" followed by 32 random
    // bytes followed by the beacon owner's default wallet address) and extract
    // the just beacon's public key.
    //
    const std::string decoded = DecodeBase64(value);

    // If the beacon data does not contain a valid public key, the beacon is
    // invalid:
    //
    const std::size_t key_start = decoded.rfind(';');

    if (key_start == std::string::npos) {
        return Beacon();
    }

    CPubKey public_key(ParseHex(decoded.substr(key_start + 1)));

    if (!public_key.IsValid()) {
        return Beacon();
    }

    return Beacon(std::move(public_key));
}

bool Beacon::WellFormed() const
{
    return m_public_key.IsValid();
}

std::pair<std::string, std::string> Beacon::KeyValueToString() const
{
    return std::make_pair(m_cpid.ToString(), EncodeDestination(GetAddress()));
}

std::string Beacon::StatusToString() const
{
    return StatusToString(m_status.Value());
}

std::string Beacon::StatusToString(const BeaconStatusForStorage& status, const bool& translated) const
{
    if (translated) {
        switch(status) {
        case BeaconStatusForStorage::UNKNOWN:         return _("Unknown");
        case BeaconStatusForStorage::PENDING:         return _("Pending");
        case BeaconStatusForStorage::ACTIVE:          return _("Active");
        case BeaconStatusForStorage::RENEWAL:         return _("Renewal");
        case BeaconStatusForStorage::EXPIRED_PENDING: return _("Expired while pending");
        case BeaconStatusForStorage::DELETED:         return _("Deleted");
        case BeaconStatusForStorage::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    } else {
        // The untranslated versions are really meant to serve as the string equivalent of the enum values.
        switch(status) {
        case BeaconStatusForStorage::UNKNOWN:         return "Unknown";
        case BeaconStatusForStorage::PENDING:         return "Pending";
        case BeaconStatusForStorage::ACTIVE:          return "Active";
        case BeaconStatusForStorage::RENEWAL:         return "Renewal";
        case BeaconStatusForStorage::EXPIRED_PENDING: return "Expired while pending";
        case BeaconStatusForStorage::DELETED:         return "Deleted";
        case BeaconStatusForStorage::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    }

    // This will never be reached. Put it in anyway to prevent control reaches end of non-void function warning
    // from some compiler versions.
    return std::string{};
}


int64_t Beacon::Age(const int64_t now) const
{
    return now - m_timestamp;
}

bool Beacon::Expired(const int64_t now) const
{
    if (Age(now) > MAX_AGE) {
        return true;
    }

    // Temporary transition to version 2 beacons after the block version 11
    // hard-fork:
    //
    // if (m_timestamp <= g_v11_timestamp) {
    //    return now - g_v11_timestamp > 14 * 86400;
    // }

    return false;
}

bool Beacon::Renewable(const int64_t now) const
{
    return (!Expired(now) && Age(now) > RENEWAL_AGE);
}

bool Beacon::Renewed() const
{
    return (m_status == BeaconStatusForStorage::RENEWAL && m_previous_hash != uint256());
}

CKeyID Beacon::GetId() const
{
    return m_public_key.GetID();
}

CTxDestination Beacon::GetAddress() const
{
    return CTxDestination(m_public_key.GetID());
}

std::string Beacon::GetVerificationCode() const
{
    const CKeyID key_id = GetId();

    return EncodeBase58(key_id.begin(), key_id.end());
}

bool Beacon::WalletHasPrivateKey(const CWallet* const wallet) const
{
    // We need this lock here because this function is being called from
    // the researcher model for the GUI beacon status.
    LOCK(wallet->cs_wallet);

    return wallet->HaveKey(m_public_key.GetID());
}

std::string Beacon::ToString() const
{
    return EncodeBase64(
        "0;0;"  // Unused: [CPIDv2];[nonce];
        + EncodeDestination(GetAddress())
        + ";"
        + HexStr(m_public_key));
}

bool Beacon::operator==(Beacon b)
{
    bool result = true;

    result &= (m_cpid == b.m_cpid);
    result &= (m_public_key == b.m_public_key);
    result &= (m_timestamp == b.m_timestamp);
    result &= (m_hash == b.m_hash);
    result &= (m_previous_hash == b.m_previous_hash);
    result &= (m_status == b.m_status);

    return result;
}

bool Beacon::operator!=(Beacon b)
{
    return !(*this == b);
}


// -----------------------------------------------------------------------------
// Class: BeaconPayload
// -----------------------------------------------------------------------------

constexpr uint32_t BeaconPayload::CURRENT_VERSION; // For clang

BeaconPayload::BeaconPayload()
{
}

BeaconPayload::BeaconPayload(const uint32_t version, const Cpid& cpid, Beacon beacon)
    : m_version(version)
    , m_cpid(cpid)
    , m_beacon(std::move(beacon))
{
}

BeaconPayload::BeaconPayload(const Cpid& cpid, Beacon beacon)
    : BeaconPayload(2, cpid, std::move(beacon))
{
}

BeaconPayload::BeaconPayload(const Cpid& cpid, Beacon beacon, OwnershipProof proof)
    : m_version(3)
    , m_cpid(cpid)
    , m_beacon(std::move(beacon))
    , m_ownership_proof(std::move(proof))
{
}

BeaconPayload BeaconPayload::Parse(const std::string& key, const std::string& value)
{
    const CpidOption cpid = MiningId::Parse(key).TryCpid();

    if (!cpid) {
        return BeaconPayload();
    }

    // Legacy beacon payloads always parse to version 1:
    return BeaconPayload(1, *cpid, Beacon::Parse(value));
}

bool BeaconPayload::Sign(CKey& private_key)
{
    if (!sigscheme::SignDigest(private_key, m_beacon.m_public_key, sigscheme::Role::OWN,
                               sigscheme::SignedKind::BEACON, sigscheme::NextBlockHeight(),
                               HashBeaconPayload(*this), m_signature)) {
        m_signature.clear();
        return false;
    }

    return true;
}

bool BeaconPayload::VerifySignature() const
{
    return m_beacon.m_public_key.Verify(HashBeaconPayload(*this), m_signature);
}

bool BeaconPayload::Sign(CKey& private_key, const ContractAction action, const uint256& record_hash)
{
    if (!sigscheme::SignDigest(private_key, m_beacon.m_public_key, sigscheme::Role::OWN,
                               sigscheme::SignedKind::BEACON, sigscheme::NextBlockHeight(),
                               HashBeaconPayload(*this, action, record_hash), m_signature)) {
        m_signature.clear();
        return false;
    }

    return true;
}

bool BeaconPayload::VerifySignature(const ContractAction action, const uint256& record_hash) const
{
    return m_beacon.m_public_key.Verify(HashBeaconPayload(*this, action, record_hash), m_signature);
}

// -----------------------------------------------------------------------------
// Class: PendingBeacon
// -----------------------------------------------------------------------------

PendingBeacon::PendingBeacon(const Cpid& cpid, Beacon beacon)
    : Beacon(std::move(beacon))
{
    m_cpid = cpid;
}

bool PendingBeacon::PendingExpired(const int64_t now) const
{
    return Age(now) > RETENTION_AGE;
}

// -----------------------------------------------------------------------------
// Class: BeaconRegistry
// -----------------------------------------------------------------------------
const BeaconRegistry::BeaconMap& BeaconRegistry::Beacons() const
{
    return m_beacons;
}

const BeaconRegistry::PendingBeaconMap& BeaconRegistry::PendingBeacons() const
{
    return m_pending;
}

const std::map<CKeyID, OwnershipProof>& BeaconRegistry::PendingOwnershipProofs() const
{
    return m_pending_ownership_proofs;
}

const OwnershipProof* BeaconRegistry::TryOwnershipProof(const CKeyID& key_id) const
{
    const auto iter = m_pending_ownership_proofs.find(key_id);

    if (iter == m_pending_ownership_proofs.end()) {
        return nullptr;
    }

    return &iter->second;
}

const std::set<Beacon_ptr>& BeaconRegistry::ExpiredBeacons() const
{
    return m_expired_pending;
}

BeaconOption BeaconRegistry::Try(const Cpid& cpid) const
{
    const auto iter = m_beacons.find(cpid);

    if (iter == m_beacons.end()) {
        return nullptr;
    }

    return iter->second;
}

BeaconOption BeaconRegistry::TryActive(const Cpid& cpid, const int64_t now) const
{
    if (const BeaconOption beacon = Try(cpid)) {
        if (!beacon->Expired(now)) {
            return beacon;
        }
    }

    return nullptr;
}

std::vector<Beacon_ptr> BeaconRegistry::FindPending(const Cpid& cpid) const
{
    // TODO: consider adding a lookup table for pending beacons keyed by CPID.
    // Since the protocol just needs to look up pending beacons by public key,
    // we just do a search here. Informational RPCs or local beacon management
    // only need to call this occasionally.

    std::vector<Beacon_ptr> found;

    for (const auto& pending_beacon_pair : m_pending) {
        const Beacon_ptr& beacon_ptr = pending_beacon_pair.second;

        if (beacon_ptr->m_cpid == cpid) {
            found.emplace_back(beacon_ptr);
        }
    }

    return found;
}

const BeaconOption BeaconRegistry::FindHistorical(const uint256& hash)
{
    auto beacon_iter = m_beacon_db.find(hash);

    if (beacon_iter != m_beacon_db.end()) {
        return beacon_iter->second;
    }

    return nullptr;
}

std::vector<Beacon_ptr> BeaconRegistry::DeletedEntries(const Cpid& cpid)
{
    std::vector<Beacon_ptr> deleted;

    const auto iter = m_deleted_by_cpid.find(cpid);

    if (iter == m_deleted_by_cpid.end()) {
        return deleted;
    }

    // A read: a passivated record stays passivated.
    for (const uint256& hash : iter->second) {
        if (Beacon_ptr record = m_beacon_db.peek(hash)) {
            deleted.push_back(std::move(record));
        }
    }

    return deleted;
}

bool BeaconRegistry::ContainsActive(const Cpid& cpid, const int64_t now) const
{
    if (const BeaconOption beacon = Try(cpid)) {
        return !beacon->Expired(now);
    }

    return false;
}

bool BeaconRegistry::ContainsActive(const Cpid& cpid) const
{
    return ContainsActive(cpid, GetAdjustedTime());
}

//!
//! \brief This resets the in-memory maps of the registry and the LevelDB backing storage.
//!
namespace {
std::pair<std::string, std::string> LastSuperblockKey()
{
    return std::make_pair(std::string("beacon_db"), std::string("last_superblock_hash"));
}

void StoreLastSuperblockHash(const uint256& hash)
{
    CTxDB txdb("rw");
    auto key = LastSuperblockKey();
    uint256 value = hash;
    txdb.WriteGenericSerializable(key, value);
}

std::optional<uint256> LoadLastSuperblockHash()
{
    CTxDB txdb("r");
    auto key = LastSuperblockKey();
    uint256 hash;

    if (!txdb.ReadGenericSerializable(key, hash)) {
        return std::nullopt;
    }

    return hash;
}

void EraseLastSuperblockHash()
{
    CTxDB txdb("rw");
    auto key = LastSuperblockKey();
    txdb.EraseGenericSerializable(key);
}
} // anonymous namespace

bool BeaconRegistry::SuperblockStateCurrent(const uint256& superblock_hash) const
{
    return !m_last_superblock_hash || *m_last_superblock_hash == superblock_hash;
}

void BeaconRegistry::Reset()
{
    m_beacons.clear();
    m_pending.clear();
    m_pending_ownership_proofs.clear();
    m_expired_pending.clear();
    m_replaced_by_last_superblock.clear();
    m_displaced_pending.clear();
    m_deletion_removed_pending.clear();
    m_deleted_by_cpid.clear();
    m_last_superblock_hash.reset();
    EraseLastSuperblockHash();
    m_beacon_db.clear();
}

//!
//! \brief Attempt to renew an existing beacon from a contract.
//!
//! \param payload Beacon contract message from a transaction.
//!
//! \return \c true if the supplied beacon contract matches an active beacon.
//! This updates the matched beacon with a new timestamp.
//!
bool BeaconRegistry::TryRenewal(Beacon_ptr& current_beacon_ptr, int& height, const BeaconPayload& payload)
{

    if (current_beacon_ptr->Expired(payload.m_beacon.m_timestamp)) {
        return false;
    }

    if (current_beacon_ptr->m_public_key != payload.m_beacon.m_public_key) {
        return false;
    }

    // Public key matches incoming. Process the renewal.

    PendingBeacon renewal(payload.m_cpid, payload.m_beacon);

    // Set the status to RENEWAL.
    renewal.m_status = BeaconStatusForStorage::RENEWAL;
    renewal.m_previous_hash = current_beacon_ptr->m_hash;

    // Put the renewal beacon into the db.
    if (!m_beacon_db.insert(renewal.m_hash, height, renewal))
    {
        LogPrint(LogFlags::BEACON, "INFO: %s: In renewal of beacon for cpid %s, address %s, hash %s, beacon db record "
                                   "already exists. This can be expected on a restart of the wallet to ensure multiple "
                                   "contracts in the same block get stored/replayed.",
                 __func__,
                 renewal.m_cpid.ToString(),
                 EncodeDestination(renewal.GetAddress()),
                 renewal.m_hash.GetHex());
    }

    // Get the iterator to the renewal beacon.
    auto renewal_iter = m_beacon_db.find(renewal.m_hash);

    // Place a smart shared pointer to the renewed beacon in the active beacons map. Note that the
    // subscript form of the insert with the same key replaces the current beacon entry with the
    //renewal.
    m_beacons[payload.m_cpid] = renewal_iter->second;

    return true;
}

std::optional<OwnershipProof> GRC::GetOwnershipProofFromTx(const CTransaction& tx, const CKeyID& beacon_id)
{
    for (const auto& contract : tx.GetContracts()) {
        if (contract.m_type != ContractType::BEACON
                || contract.m_action != ContractAction::ADD
                || contract.m_version < 2) {
            continue;
        }

        const auto payload = contract.SharePayloadAs<BeaconPayload>();

        if (payload->m_version >= 3
                && !payload->m_ownership_proof.Empty()
                && payload->m_beacon.GetId() == beacon_id) {
            return payload->m_ownership_proof;
        }
    }

    return std::nullopt;
}

bool BeaconRegistry::RestoreOwnershipProof(const Beacon_ptr& pending_beacon)
{
    const CKeyID beacon_id = pending_beacon->GetId();

    // The proof, if any, comes from this pending beacon's own advertisement.
    m_pending_ownership_proofs.erase(beacon_id);

    CTransaction tx;

    if (!CTxDB("r").ReadDiskTx(pending_beacon->m_hash, tx)) {
        LogPrintf("WARNING: %s: Unable to read the advertisement transaction %s of the pending beacon for cpid %s, "
                  "address %s.",
                  __func__,
                  pending_beacon->m_hash.GetHex(),
                  pending_beacon->m_cpid.ToString(),
                  EncodeDestination(pending_beacon->GetAddress()));

        return false;
    }

    std::optional<OwnershipProof> proof = GetOwnershipProofFromTx(tx, beacon_id);

    if (!proof) {
        return false;
    }

    m_pending_ownership_proofs[beacon_id] = std::move(*proof);

    LogPrint(LogFlags::BEACON, "INFO: %s: Restored ownership proof of pending beacon for cpid %s, address %s.",
             __func__,
             pending_beacon->m_cpid.ToString(),
             EncodeDestination(pending_beacon->GetAddress()));

    return true;
}

void BeaconRegistry::Add(const ContractContext& ctx)
{
    // Poor man's mock. This is to prevent the tests from polluting the LevelDB database
    int height = -1;

    if (ctx.m_pindex)
    {
        height = ctx.m_pindex->nHeight;
    }

    BeaconPayload payload = ctx->CopyPayloadAs<BeaconPayload>();

    // Get an iterator to any existing beacon with the same cpid already in the
    // m_beacons map. This could be a expired gap add or a forced advertisement.
    auto beacon_pair_iter = m_beacons.find(payload.m_cpid);

    Beacon_ptr current_beacon_ptr = nullptr;

    // Make sure the payload m_beacon has the correct time and transaction hash. From block version 15 a beacon is
    // stamped with the time of its block. Below it the transaction's time is used.
    // TODO: See if these are initialized correctly in the CopyPayloadAs.
    payload.m_beacon.m_timestamp = ctx.m_pindex && IsV15Enabled(ctx.m_pindex->nHeight)
        ? ctx.m_pindex->nTime
        : ctx.m_tx.nTime;
    payload.m_beacon.m_hash = ctx.m_tx.GetHash();

    // Is there an existing beacon in the map (renewal, expired new advertisement, or force advertisement)?
    bool current_beacon_present = (beacon_pair_iter != m_beacons.end());

    // If so, then get a smart pointer to it.
    if (current_beacon_present)
    {
        current_beacon_ptr = beacon_pair_iter->second;

        // Set the payload m_beacon's prev beacon ctx hash = to the existing beacon's hash.
        payload.m_beacon.m_previous_hash = current_beacon_ptr->m_hash;
    }
    else // Effectively Newbie.
    {
        payload.m_beacon.m_previous_hash = uint256 {};
    }

    // Legacy beacon contracts before block version 11--just load the beacon:
    //
    if (ctx->m_version == 1) {
        Beacon historical(payload.m_beacon);

        historical.m_cpid = payload.m_cpid;
        historical.m_status = BeaconStatusForStorage::ACTIVE;

        if (!m_beacon_db.insert(ctx.m_tx.GetHash(), height, historical))
        {
            LogPrint(LogFlags::BEACON, "INFO: %s: In activation of v1 beacon for cpid %s, address %s, hash %s, beacon db record "
                                       "already exists. This can be expected on a restart of the wallet to ensure multiple "
                                       "contracts in the same block get stored/replayed.",
                     __func__,
                     historical.m_cpid.ToString(),
                     EncodeDestination(historical.GetAddress()),
                     historical.m_hash.GetHex());
        }
        m_beacons[payload.m_cpid] = m_beacon_db.find(ctx.m_tx.GetHash())->second;
        return;
    }

    // For beacon renewals, check that the new beacon contains the same public
    // key. If it matches, we don't need to verify it again:
    //
    if (current_beacon_present && TryRenewal(current_beacon_ptr, height, payload)) {
        return;
    }

    // Otherwise, set the new beacon aside for scraper verification. The next
    // superblock will activate it if it matches a BOINC account:
    //
    // Make a pending beacon out of the payload.
    PendingBeacon pending(payload.m_cpid, std::move(payload.m_beacon));

    // Mark the status as PENDING.
    // TODO: Put this in the constructor?
    pending.m_status = BeaconStatusForStorage::PENDING;

    // Insert the entry into the db. A contract applied again (its record already stored) left its side links when it
    // was first applied, and the load rebuilds them from the record, so only a record stored here records them.
    const bool new_record = m_beacon_db.insert(ctx.m_tx.GetHash(), height, static_cast<Beacon>(pending));

    if (!new_record)
    {
        LogPrint(LogFlags::BEACON, "INFO: %s: In advertisement of beacon for cpid %s, address %s, hash %s, beacon db record "
                                   "already exists. This can be expected on a restart of the wallet to ensure multiple "
                                   "contracts in the same block get stored/replayed.",
                 __func__,
                 pending.m_cpid.ToString(),
                 EncodeDestination(pending.GetAddress()),
                 pending.m_hash.GetHex());
    }

    // Insert a pointer to the entry in the m_pending map.
    // Remember a pending beacon this advertisement displaces from the same key, so a revert from block version 15
    // can restore it.
    if (const auto displaced = m_pending.find(pending.GetId());
            new_record && displaced != m_pending.end() && displaced->second->m_hash != ctx.m_tx.GetHash()) {
        m_displaced_pending[ctx.m_tx.GetHash()] = displaced->second->m_hash;
    }

    m_pending[pending.GetId()] =  m_beacon_db.find(ctx.m_tx.GetHash())->second;

    // For v3 payloads, store the ownership proof in the side map keyed by
    // the pending beacon's key ID. The proof data is still valid in the
    // payload even though m_beacon was moved (m_ownership_proof wasn't).
    // An advertisement without a proof replaces any proof an earlier one
    // left under the same key.
    if (payload.m_version >= 3 && !payload.m_ownership_proof.Empty()) {
        m_pending_ownership_proofs[pending.GetId()] = std::move(payload.m_ownership_proof);
    } else {
        m_pending_ownership_proofs.erase(pending.GetId());
    }
}

void BeaconRegistry::Delete(const ContractContext& ctx)
{
    // Poor man's mock. This is to prevent the tests from polluting the LevelDB database
    int height = -1;

    if (ctx.m_pindex)
    {
        height = ctx.m_pindex->nHeight;
    }

    const auto payload = ctx->SharePayloadAs<BeaconPayload>();
    const uint256 deletion_hash = ctx.m_tx.GetHash();

    // From block version 15 a removal takes the CPID's active beacon only if it carries that beacon's key, judged when
    // it is applied, as it is in validation. A removal that does not carry the active beacon's key changes nothing
    // and stores nothing.
    if (ctx.m_pindex && IsV15Enabled(ctx.m_pindex->nHeight)) {
        const auto active = m_beacons.find(payload->m_cpid);

        if (active != m_beacons.end() && active->second->m_public_key != payload->m_beacon.m_public_key) {
            LogPrint(LogFlags::BEACON, "INFO: %s: Removal %s of cpid %s does not carry the key of the cpid's active "
                                       "beacon; it changes nothing.",
                     __func__,
                     deletion_hash.GetHex(),
                     payload->m_cpid.ToString());

            return;
        }
    }

    // Remember a pending beacon the deletion removes, so a revert from block version 15 can restore it.
    uint256 removed_pending_hash;

    if (const auto removed = m_pending.find(payload->m_beacon.GetId()); removed != m_pending.end()) {
        removed_pending_hash = removed->second->m_hash;
    }

    if (ctx->m_version >= 2) {
        m_pending.erase(payload->m_beacon.GetId());
        m_pending_ownership_proofs.erase(payload->m_beacon.GetId());
    }

    auto iter = m_beacons.find(payload->m_cpid);

    uint256 last_active_ctx_hash;

    // If the beacon exists in the active map, delete the entry.
    if (iter != m_beacons.end())
    {
        last_active_ctx_hash = iter->second->m_hash;

        m_beacons.erase(payload->m_cpid);
    }

    // If the beacon exists in the pending map, delete the entry.
    auto iter2 = m_pending.find(payload->m_beacon.m_public_key.GetID());

    if (iter2 != m_pending.end())
    {
        m_pending.erase(payload->m_beacon.m_public_key.GetID());
    }

    Beacon deleted_beacon(payload->m_beacon);

    deleted_beacon.m_cpid = payload->m_cpid;
    deleted_beacon.m_hash = ctx.m_tx.GetHash();
    deleted_beacon.m_previous_hash = last_active_ctx_hash;
    deleted_beacon.m_status = BeaconStatusForStorage::DELETED;

    // Insert the deleted beacon entry in the storage db. A deletion applied again (its record already stored) left
    // its link when it was first stored, and the load rebuilds it, so only a record stored here records it.
    if (m_beacon_db.insert(deleted_beacon.m_hash, height, deleted_beacon) && !removed_pending_hash.IsNull()) {
        m_deletion_removed_pending[deletion_hash] = removed_pending_hash;
    }

    std::vector<uint256>& deletions = m_deleted_by_cpid[payload->m_cpid];

    if (std::find(deletions.begin(), deletions.end(), deletion_hash) == deletions.end()) {
        deletions.push_back(deletion_hash);
    }

    // A beacon revocation changes the researcher's eligibility status,
    // so mark the context dirty to refresh the cached status.
    Researcher::MarkDirty();

    // Notify the GUI if present that beacons have changed.
    uiInterface.BeaconChanged();
}

void BeaconRegistry::Revert(const ContractContext& ctx)
{
    const auto payload = ctx->SharePayloadAs<BeaconPayload>();

    // Note that the contract actions are ADD and REMOVE.
    //
    // ADD results in pending beacons UNTIL they are activated OR renewals. So the result state recorded in the historical
    // table that is associated with the TRANSACTION HASH is PENDING or RENEWAL. The activations are done as part of the
    // superblock commit and are associated with the SB hash.
    //
    // REMOVE is the revoke beacon order.
    //
    // Below block version 15, Deactivate runs on a superblock revert BEFORE the block's transaction-level reverts;
    // from block version 15 it runs AFTER them, the inverse of block connection, which activates before it applies
    // the block's contracts (see DisconnectBlocksBatch).
    //
    // Revert the ADD action:
    if (ctx->m_action == ContractAction::ADD)
    {
        const uint256 tx_hash = ctx.m_tx.GetHash();

        // From block version 15 a revert takes this advertisement's own records. Below block version 15 the behaviour
        // is unchanged.
        const bool v15_rules = ctx.m_pindex && IsV15Enabled(ctx.m_pindex->nHeight);
        bool reverted = false;

        // If the ctx to revert was an ADD, and it was a version 1 contract, then just delete the record. There is no
        // pending state in version 1 beacons.
        if (ctx->m_version == 1)
        {
            m_beacons.erase(payload->m_cpid);
            m_beacon_db.erase(tx_hash);
            reverted = true;
        }

        // PENDING beacons: the reversion of activations is not handled here, but in Deactivate, called at the block
        // disconnect loop level. (See DisconnectBlocksBatch.)
        if (ctx->m_version >= 2) {
            auto pending_to_revert = m_pending.find(payload->m_beacon.GetId());

            const bool pending_to_revert_found = pending_to_revert != m_pending.end()
                && (!v15_rules || pending_to_revert->second->m_hash == tx_hash);

            if (pending_to_revert_found)
            {
                if (pending_to_revert->second->m_status != BeaconStatusForStorage::PENDING)
                {
                    error("%s: Transaction hash %s: Pending beacon to revert for cpid %s found in historical table "
                          "but status is not PENDING. Status is %i.",
                          __func__,
                          tx_hash.GetHex(),
                          pending_to_revert->second->m_cpid.ToString(),
                          pending_to_revert->second->m_status.Raw());
                }

                // Remove the found pending entry and its ownership proof if any.
                m_pending_ownership_proofs.erase(pending_to_revert->first);
                m_pending.erase(pending_to_revert);

                // Also remove this historical record, because in a revert it should not be retained.
                m_beacon_db.erase(tx_hash);
                reverted = true;

                // From block version 15 a pending beacon this advertisement displaced from the same key is pending
                // again.
                const auto displaced = m_displaced_pending.find(tx_hash);

                if (v15_rules && displaced != m_displaced_pending.end()) {
                    const auto displaced_entry = m_beacon_db.find(displaced->second);

                    if (displaced_entry != m_beacon_db.end()
                        && displaced_entry->second->m_status == BeaconStatusForStorage::PENDING) {
                        m_pending[displaced_entry->second->GetId()] = displaced_entry->second;
                        RestoreOwnershipProof(displaced_entry->second);
                    }
                }
            }
        }

        // RENEWAL beacons: a renewal is put directly into the active beacons map with a status of RENEWAL.
        auto iter = m_beacons.find(payload->m_cpid);

        if (iter != m_beacons.end() && iter->second->m_status == BeaconStatusForStorage::RENEWAL
            && (!v15_rules || iter->second->m_hash == tx_hash))
        {
            Beacon_ptr renewal = iter->second;

            // The renewal's hash is compared with the transaction's.
            if (renewal->m_hash != tx_hash)
            {
                error("%s: The hash of the renewal beacon for cpid %s to revert does not equal the hash of the provided "
                      "transaction context. The transaction context hash is %s; the identified beacon renewal "
                      "to revert hash is %s.",
                      __func__,
                      payload->m_cpid.ToString(),
                      tx_hash.GetHex(),
                      renewal->m_hash.GetHex());
            }

            // A renewed beacon has a non-null m_previous_hash referring to the prior record, which could itself be a
            // renewal, or the original advertisement. If found, resurrect that record.
            if (!renewal->m_previous_hash.IsNull())
            {
                Cpid cpid = iter->first;
                uint256 renewal_hash = renewal->m_hash;
                uint256 resurrect_hash = renewal->m_previous_hash;

                m_beacons.erase(iter);

                auto resurrect_iter = m_beacon_db.find(resurrect_hash);

                if (resurrect_iter != m_beacon_db.end())
                {
                    m_beacons[cpid] = resurrect_iter->second;
                }

                // Erase the renewal record in the db that was reverted. No reason to keep it.
                m_beacon_db.erase(renewal_hash);
                reverted = true;
            }
            else
            {
                // This else case should NOT happen because version 1 contracts were handled above. Log an error.
                error("%s: Transaction hash %s: The identified renewal beacon for cpid %s to revert "
                      "does not have a m_prev_beacon_hash.",
                      __func__,
                      tx_hash.GetHex(),
                      payload->m_cpid.ToString());
            }
        }

        // From block version 15 a revert erases the advertisement's record.
        if (v15_rules && !reverted && m_beacon_db.erase(tx_hash)) {
            error("%s: Transaction hash %s: Erased the record of the reverted advertisement for cpid %s.",
                  __func__,
                  tx_hash.GetHex(),
                  payload->m_cpid.ToString());
        }

        // A displacement link lives exactly as long as the advertisement's record, as the load rebuilds it. The test
        // must not load a passivated record, which would change what a later insert of that hash does.
        if (!m_beacon_db.contains(tx_hash)) {
            m_displaced_pending.erase(tx_hash);
        }
    } // if (ctx->m_action == ContractAction::ADD)

    // Revert a REMOVE action:
    //
    // In beacons, the only use-case for contract actions of remove are the beacon revocation or the old style
    // direct deletes for v1 contracts. In this case we need to resurrect the previous record pointed to by the
    // deleted record in the beacon db. This could be an ACTIVE, RENEWAL, or PENDING record. The EXPIRED_PENDING
    // records are handled in the Deactivate function, which is the block level Revert for the superblock reversion.
    if (ctx->m_action == ContractAction::REMOVE)
    {
        const uint256 deletion_hash = ctx.m_tx.GetHash();

        // From block version 15 the revert also brings back a pending beacon the deletion removed, and erases the
        // deletion's record, since a revert removes every record its block created. Below block version 15 the
        // earlier rule applies.
        const bool v15_rules = ctx.m_pindex && IsV15Enabled(ctx.m_pindex->nHeight);

        auto deleted_beacon_record = m_beacon_db.find(deletion_hash);

        if (deleted_beacon_record != m_beacon_db.end())
        {
            const uint256 restore_hash = deleted_beacon_record->second->m_previous_hash;
            auto record_to_restore = m_beacon_db.find(restore_hash);

            if (record_to_restore != m_beacon_db.end())
            {
                // Get a smart shared pointer to the beacon to restore
                Beacon_ptr beacon_to_restore_ptr = record_to_restore->second;

                // Check the beacon's status. If it was ACTIVE or RENEWAL, put it back in the m_beacons map
                // under the cpid.
                if (beacon_to_restore_ptr->m_status == BeaconStatusForStorage::ACTIVE
                        || beacon_to_restore_ptr->m_status == BeaconStatusForStorage::RENEWAL)
                {
                    m_beacons[beacon_to_restore_ptr->m_cpid] = beacon_to_restore_ptr;
                }
                else if (beacon_to_restore_ptr->m_status == BeaconStatusForStorage::PENDING)
                {
                    m_pending[beacon_to_restore_ptr->GetId()] = beacon_to_restore_ptr;
                    RestoreOwnershipProof(beacon_to_restore_ptr);
                }
                else
                {
                    error("%s: Transaction hash %s: In a revert of a beacon deletion for cpid %s, the beacon pointed to by "
                          "the deletion entry does not contain a status of ACTIVE, RENEWAL, or PENDING. The status is %i.",
                          __func__,
                          deletion_hash.GetHex(),
                          payload->m_cpid.ToString(),
                          beacon_to_restore_ptr->m_status.Raw());
                }
            }
            else if (!v15_rules || !restore_hash.IsNull())
            {
                // From block version 15 a deletion that removed no active beacon has a null back-link by design.
                error("%s: Transaction hash %s: In a revert of a beacon deletion for cpid %s, no previous beacon record "
                      "to restore was found.",
                      __func__,
                      deletion_hash.GetHex(),
                      payload->m_cpid.ToString());
            }

            if (v15_rules) {
                const auto removed = m_deletion_removed_pending.find(deletion_hash);

                if (removed != m_deletion_removed_pending.end()) {
                    const auto removed_entry = m_beacon_db.find(removed->second);

                    if (removed_entry != m_beacon_db.end()
                        && removed_entry->second->m_status == BeaconStatusForStorage::PENDING) {
                        m_pending[removed_entry->second->GetId()] = removed_entry->second;
                        RestoreOwnershipProof(removed_entry->second);
                    }

                    m_deletion_removed_pending.erase(removed);
                }

                m_beacon_db.erase(deletion_hash);

                const auto deletions = m_deleted_by_cpid.find(payload->m_cpid);

                if (deletions != m_deleted_by_cpid.end()) {
                    std::vector<uint256>& hashes = deletions->second;
                    hashes.erase(std::remove(hashes.begin(), hashes.end(), deletion_hash), hashes.end());

                    if (hashes.empty()) {
                        m_deleted_by_cpid.erase(deletions);
                    }
                }
            }
        }
    } // if (ctx->m_action == ContractAction::REMOVE)
}

void BeaconRegistry::SetDBHeight(int& height)
{
    m_beacon_db.StoreDBHeight(height);
}

int BeaconRegistry::GetDBHeight()
{
    int height = 0;

    m_beacon_db.LoadDBHeight(height);

    return height;
}

Beacon_ptr BeaconRegistry::GetBeaconChainletRoot(Beacon_ptr beacon,
                                                 std::shared_ptr<std::vector<std::pair<uint256, int64_t>>> beacon_chain_out)
{
    // NO_THREAD_SAFETY_ANALYSIS: lambda captures `this` and calls Reset()
    // which requires cs_main. The enclosing GetBeaconChainletRoot is
    // annotated EXCLUSIVE_LOCKS_REQUIRED(cs_main); the analyzer cannot see
    // hold-state through the lambda capture.
    const auto ChainletErrorHandle = [this](unsigned int i, Beacon_ptr beacon, std::string error_message) NO_THREAD_SAFETY_ANALYSIS {
        error("%s: Beacon chainlet is corrupted at link %u for cpid %s: timestamp = %" PRId64 ", ctx_hash = %s,"
              "prev_beacon_ctx_hash = %s, status = %s: %s.",
              __func__,
              i,
              beacon->m_cpid.ToString(),
              beacon->m_timestamp,
              beacon->m_hash.GetHex(),
              beacon->m_previous_hash.GetHex(),
              beacon->StatusToString(),
              error_message);

        std::string str_error = strprintf("ERROR: %s: Beacon chainlet is corrupted at link %u for cpid %s: timestamp = %"
                                          PRId64 ", ctx_hash = %s, prev_beacon_ctx_hash = %s, status = %s: %s.",
                                          __func__,
                                          i,
                                          beacon->m_cpid.ToString(),
                                          beacon->m_timestamp,
                                          beacon->m_hash.GetHex(),
                                          beacon->m_previous_hash.GetHex(),
                                          beacon->StatusToString(),
                                          error_message);

        Reset();

        uiInterface.ThreadSafeMessageBox(str_error, "Gridcoin", CClientUIInterface::MSG_ERROR);

        throw std::runtime_error(std::string {"The beacon registry is corrupted and will be rebuilt on the next start. "
                                             "Please restart."});
    };

    const auto ChainletLinkLog = [&beacon_chain_out](unsigned int i, Beacon_ptr beacon) {
        LogPrint(BCLog::LogFlags::ACCRUAL, "INFO %s: beacon chainlet link %u for cpid %s: timestamp = %" PRId64 ", ctx_hash = %s,"
                                           " prev_beacon_ctx_hash = %s, status = %s.",
                 __func__,
                 i,
                 beacon->m_cpid.ToString(),
                 beacon->m_timestamp,
                 beacon->m_hash.GetHex(),
                 beacon->m_previous_hash.GetHex(),
                 beacon->StatusToString());

        if (beacon_chain_out == nullptr) {
            return;
        }

        beacon_chain_out->push_back(std::make_pair(beacon->m_hash, beacon->m_timestamp));
    };

    unsigned int i = 0;

    // Given that we have had rare situations where somehow circularity has occurred in the beacon chainlet, which either
    // results in the current hash and previous hash being the same, or even suspected previous hash of another entry pointing
    // back to a beacon in a circular manner, this vector is used to detect the circularity.
    std::vector<uint256> encountered_hashes;

    // The chain head itself. (This uses a scope to separate beacon_iter.)
    {
        auto beacon_iter = m_beacon_db.find(beacon->m_hash);

        if (beacon_iter == m_beacon_db.end()) {
            // Beacon chainlet chainhead cannot be found. This is fatal.
            ChainletErrorHandle(i, beacon, "not found in the registry");
        }

        // Make sure status is renewed or active.
        if (beacon_iter->second->m_status != BeaconStatusForStorage::ACTIVE
            && beacon_iter->second->m_status != BeaconStatusForStorage::RENEWAL) {
            ChainletErrorHandle(i, beacon, "beacon status is not active or renewal");
        }

        encountered_hashes.push_back(beacon->m_hash);

        ChainletLinkLog(i, beacon);

        ++i;
    }

    // Walk back the entries in the historical beacon map linked by renewal prev tx hash until the first
    // beacon in the renewal chain is found (the original advertisement). The accrual starts no earlier
    // than here.
    while (beacon->Renewed())
    {
        // Select previous beacon in chainlet
        auto beacon_iter = m_beacon_db.find(beacon->m_previous_hash);

        if (beacon_iter == m_beacon_db.end()) {
            ChainletErrorHandle(i, beacon, "previous beacon not found in the registry");
        }

        if (std::find(encountered_hashes.begin(), encountered_hashes.end(), beacon->m_previous_hash) != encountered_hashes.end()) {
            // If circularity is found this is an indication of corruption of beacon state and is fatal.
            // Produce an error message, reset the beacon registry, and require a restart of the node.
            ChainletErrorHandle(i, beacon, "circularity encountered");
        }

        // Reassign previous beacon to beacon.
        beacon = beacon_iter->second;

        encountered_hashes.push_back(beacon->m_hash);

        if (beacon_chain_out != nullptr) {
            ChainletLinkLog(i, beacon);
        }

        ++i;
    }

    // Check of initial advertised beacon's previous hash. This should point to the pending beacon that was activated and not
    // anywhere else.
    {
        // Select previous beacon in chainlet
        auto beacon_iter = m_beacon_db.find(beacon->m_previous_hash);

        if (beacon_iter == m_beacon_db.end()) {
            ChainletErrorHandle(i, beacon, "previous beacon not found in the registry");
        }

        // Make sure status of previous beacon is pending.
        if (beacon_iter->second->m_status != BeaconStatusForStorage::PENDING) {
            ChainletErrorHandle(i, beacon, "previous beacon to the beacon marked active is not pending");
        }

        if (std::find(encountered_hashes.begin(), encountered_hashes.end(), beacon->m_previous_hash) != encountered_hashes.end()) {
            // If circularity is found this is an indication of corruption of beacon state and is fatal.
            // Produce an error message, reset the beacon registry, and require a restart of the node.
            ChainletErrorHandle(i, beacon, "circularity encountered");
        }

        // Note that we do not actually walk back to the pending beacon. The parameter beacon remains at the activated beacon.
    }

    return beacon;
}

bool BeaconRegistry::NeedsIsContractCorrection()
{
    return m_beacon_db.NeedsIsContractCorrection();
}

bool BeaconRegistry::SetNeedsIsContractCorrection(bool flag)
{
    return m_beacon_db.SetNeedsIsContractCorrection(flag);
}

bool BeaconRegistry::Validate(const Contract& contract, const CTransaction& tx, int& DoS) const
{
    // From block version 15 a beacon contract is judged at the time of its block. The memory pool does not know
    // that block yet, so it judges at the time of the tip, which the block's time is not before by much.
    const int64_t time = pindexBest && IsV15Enabled(nBestHeight + 1) ? pindexBest->nTime : tx.nTime;

    return ValidateAt(contract, tx, time, DoS);
}

bool BeaconRegistry::ValidateAt(const Contract& contract, const CTransaction& tx, const int64_t time, int& DoS) const
{
    if (contract.m_version <= 1) {
        return true;
    }

    const auto payload = contract.SharePayloadAs<BeaconPayload>();

    if (payload->m_version < 2) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT, "%s: Legacy beacon contract", __func__);
        return false;
    }

    if (!payload->WellFormed(contract.m_action.Value())) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT, "%s: Malformed beacon contract", __func__);
        return false;
    }

    if (!SignatureVerifies(contract, *payload)) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT, "%s: Invalid beacon signature", __func__);
        return false;
    }

    const BeaconOption current_beacon = Try(payload->m_cpid);

    if (!current_beacon || current_beacon->Expired(time)) {
        return true;
    }

    // Self-service beacon removal allowed when the signature matches the key
    // of the original beacon:
    if (contract.m_action == ContractAction::REMOVE) {
        if (current_beacon->m_public_key != payload->m_beacon.m_public_key) {
            DoS = 25;
            LogPrint(LogFlags::CONTRACT, "%s: Beacon key mismatch", __func__);
            return false;
        }

        return true;
    }

    // Self-service beacon replacement will be authenticated by the scrapers:
    if (current_beacon->m_public_key != payload->m_beacon.m_public_key) {
        return true;
    }

    // Transition to version 2 beacons after the block version 11 threshold.
    // Legacy beacons are not renewable:
    if (current_beacon->m_timestamp <= g_v11_timestamp) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT, "%s: Can't renew legacy beacon", __func__);
        return false;
    }

    if (!current_beacon->Renewable(time)) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT,
            "%s: Beacon for CPID %s is not renewable. Age: %" PRId64,
            __func__,
            payload->m_cpid.ToString(),
            current_beacon->Age(time));

        return false;
    }

    return true;
}

bool BeaconRegistry::BlockValidate(const ContractContext& ctx, int& DoS) const
{
    // Reject v3 beacon payloads (ownership proofs) before v14 activation.
    if (ctx.m_contract.m_version >= 2) {
        const auto payload = ctx.m_contract.SharePayloadAs<BeaconPayload>();

        if (payload->m_version >= 3 && !IsV14Enabled(ctx.m_pindex->nHeight)) {
            DoS = 25;
            LogPrint(LogFlags::CONTRACT, "%s: v3 beacon payload before v14 activation", __func__);
            return false;
        }
    }

    // A block carries beacon payloads of version 4 from v15, and of the lower versions below it.
    if (!PayloadVersionFitsHeight(ctx.m_contract, ctx.m_pindex->nHeight)) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT,
            "%s: rejected beacon payload of a version that a block at height %d does not carry",
            __func__,
            ctx.m_pindex->nHeight);
        return false;
    }

    // From v15, removing a beacon takes the key of the CPID's current beacon.
    if (IsV15Enabled(ctx.m_pindex->nHeight) && !RemoveCarriesCurrentKey(ctx.m_contract)) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT,
            "%s: rejected beacon removal without the current beacon's key at height %d",
            __func__,
            ctx.m_pindex->nHeight);
        return false;
    }

    // From v15 a beacon contract is judged at the time of its block, and below it at the time of its transaction.
    const bool v15 = IsV15Enabled(ctx.m_pindex->nHeight);
    const int64_t time = v15 ? ctx.m_pindex->nTime : ctx.m_tx.nTime;

    if (!ValidateAt(ctx.m_contract, ctx.m_tx, time, DoS)) {
        return false;
    }

    // From v15, an advertisement may not take a key that another CPID holds. The pass over the beacons comes after
    // the advertisement's signature is verified.
    if (v15 && !AdvertisedKeyIsFree(ctx.m_contract, time)) {
        DoS = 25;
        LogPrint(LogFlags::CONTRACT,
            "%s: rejected beacon advertisement of a key that another CPID holds at height %d",
            __func__,
            ctx.m_pindex->nHeight);
        return false;
    }

    return true;
}

bool BeaconRegistry::KeyHeldByAnotherCpid(
    const Cpid& cpid,
    const CPubKey& key,
    const std::optional<int64_t>& unexpired_at) const
{
    if (const auto pending = m_pending.find(key.GetID());
            pending != m_pending.end() && pending->second->m_cpid != cpid) {
        return true;
    }

    for (const auto& [beacon_cpid, beacon] : m_beacons) {
        if (beacon_cpid != cpid
            && beacon->m_public_key == key
            && (!unexpired_at || !beacon->Expired(*unexpired_at))) {
            return true;
        }
    }

    return false;
}

bool BeaconRegistry::AdvertisedKeyIsFree(const Contract& contract, const int64_t time) const
{
    if (contract.m_type != ContractType::BEACON || contract.m_action != ContractAction::ADD || contract.m_version < 2) {
        return true;
    }

    const auto payload = contract.SharePayloadAs<BeaconPayload>();

    return !KeyHeldByAnotherCpid(payload->m_cpid, payload->m_beacon.m_public_key, time);
}

uint256 BeaconRegistry::CurrentRecordHash(const Cpid& cpid) const
{
    if (const auto beacon = m_beacons.find(cpid); beacon != m_beacons.end()) {
        return beacon->second->m_hash;
    }

    // The removals of a CPID are kept in chain order, by the hash of each removal's record.
    if (const auto removals = m_deleted_by_cpid.find(cpid);
            removals != m_deleted_by_cpid.end() && !removals->second.empty()) {
        return removals->second.back();
    }

    return uint256();
}

bool BeaconRegistry::PayloadVersionFitsHeight(const Contract& contract, const int height)
{
    if (contract.m_type != ContractType::BEACON || contract.m_version < 2) {
        return true;
    }

    return (contract.SharePayloadAs<BeaconPayload>()->m_version >= 4) == IsV15Enabled(height);
}

bool BeaconRegistry::SignatureVerifies(const Contract& contract, const BeaconPayload& payload) const
{
    // The signature of a version 4 payload covers the contract's action and the record the contract acts on, so
    // it is checked against the CPID's record as the registry holds it.
    return payload.VerifySignature(contract.m_action.Value(), CurrentRecordHash(payload.m_cpid));
}

bool BeaconRegistry::IsStrandedAtHeight(const Contract& contract, const int height) const
{
    if (!IsV15Enabled(height) || contract.m_type != ContractType::BEACON || contract.m_version < 2) {
        return false;
    }

    return !PayloadVersionFitsHeight(contract, height)
        || !SignatureVerifies(contract, *contract.SharePayloadAs<BeaconPayload>());
}

bool BeaconRegistry::RemoveCarriesCurrentKey(const Contract& contract) const
{
    if (contract.m_action != ContractAction::REMOVE || contract.m_version < 2) {
        return true;
    }

    const auto payload = contract.SharePayloadAs<BeaconPayload>();
    const BeaconOption current_beacon = Try(payload->m_cpid);

    // A CPID with no beacon has nothing to remove.
    return current_beacon && current_beacon->m_public_key == payload->m_beacon.m_public_key;
}

void BeaconRegistry::ActivatePending(
    const std::vector<uint160>& beacon_ids,
    const int64_t superblock_time, const uint256& block_hash, const int& height)
{
    LogPrint(LogFlags::BEACON, "INFO: %s: Called for superblock at height %i.", __func__, height);

    m_replaced_by_last_superblock.clear();

    // It is possible that more than one pending beacon with the same CPID can be attempted to be
    // activated in the same superblock. The behavior here to agree with the original implementation
    // is the last one. Here we are going to use a map keyed by the CPID with the array style insert
    // to ensure that the LAST pending beacon verified is the one activated.
    BeaconMap verified_beacons;

    for (const auto& id : beacon_ids) {
        auto iter_pair = m_pending.find(id);

        if (iter_pair != m_pending.end()) {
            bool already_found = (verified_beacons.find(iter_pair->second->m_cpid) != verified_beacons.end());

            if (already_found) {
                LogPrint(LogFlags::BEACON, "INFO: %s: More than one pending beacon verified for the same CPID %s. Overriding previous"
                                           "verified beacon.",
                         __func__,
                         iter_pair->second->m_cpid.ToString());
            }

            verified_beacons[iter_pair->second->m_cpid] = iter_pair->second;
        }
    }

    // Activate the pending beacons that are not expired with respect to pending age as of the time of verification (the
    // committing of the superblock).
    for (const auto& iter_pair : verified_beacons) {

        Beacon_ptr last_pending_beacon = iter_pair.second;

        // Create a new beacon to activate from the found pending beacon.
        Beacon activated_beacon(*iter_pair.second);

        // Update the new beacon's prev hash to be the hash of the pending beacon that is being activated.
        activated_beacon.m_previous_hash = last_pending_beacon->m_hash;

        // We are going to have to use a composite hash for these because activation is not done as
        // individual transactions. Rather groups are done in each superblock under one hash. The
        // hash of the block hash, and the pending beacon that is being activated's hash is sufficient.
        activated_beacon.m_status = BeaconStatusForStorage::ACTIVE;

        activated_beacon.m_hash = Hash(block_hash, last_pending_beacon->m_hash);

        LogPrint(LogFlags::BEACON, "INFO: %s: Activating beacon for cpid %s, address %s, hash %s.",
                 __func__,
                 activated_beacon.m_cpid.ToString(),
                 EncodeDestination(activated_beacon.GetAddress()),
                 activated_beacon.m_hash.GetHex());

        m_beacon_db.insert(activated_beacon.m_hash, height, activated_beacon);

        // Remember a beacon this activation replaces, so a disconnect from block version 15 can restore it.
        if (const auto replaced = m_beacons.find(activated_beacon.m_cpid); replaced != m_beacons.end()) {
            m_replaced_by_last_superblock[activated_beacon.m_hash] = replaced->second->m_hash;
        }

        // This is the subscript form of insert. Important here because an activated beacon should
        // overwrite any existing entry in the m_beacons map.
        m_beacons[activated_beacon.m_cpid] = m_beacon_db.find(activated_beacon.m_hash)->second;

        // Remove the pending beacon entry from the pending map. (Note this entry still exists in the historical
        // table and the db.
        m_pending.erase(iter_pair.second->GetId());
        m_pending_ownership_proofs.erase(iter_pair.second->GetId());
    }

    // Clear the expired pending beacon set. There is no need to retain expired beacons beyond one SB boundary (which is when
    // this method is called) as this gives ~960 blocks of reorganization depth before running into the slight possibility that
    // a different SB could verify a different pending beacon that should be resurrected to be verified.
    m_expired_pending.clear();

    // Mark remaining pending beacons that are expired with respect to pending age as expired and move to the expired map.
    for (auto iter = m_pending.begin(); iter != m_pending.end(); /* no-op */) {
        PendingBeacon pending_beacon(*iter->second);

        // If the pending beacon has expired with no action remove the pending beacon.
        if (pending_beacon.PendingExpired(superblock_time)) {
            // Set the expired pending beacon's previous beacon hash to the beacon entry's hash.
            pending_beacon.m_previous_hash = pending_beacon.m_hash;

            // Mark the status as EXPIRED_PENDING.
            pending_beacon.m_status = BeaconStatusForStorage::EXPIRED_PENDING;

            // Set the beacon entry's hash to a synthetic block hash similar to above.
            pending_beacon.m_hash = Hash(block_hash, pending_beacon.m_hash);
            LogPrint(LogFlags::BEACON, "INFO: %s: Marking pending beacon expired for cpid %s, address %s, hash %s.",
                     __func__,
                     pending_beacon.m_cpid.ToString(),
                     EncodeDestination(pending_beacon.GetAddress()),
                     pending_beacon.m_hash.GetHex());

            // Insert the expired pending beacon into the db.
            if (!m_beacon_db.insert(pending_beacon.m_hash, height, static_cast<Beacon>(pending_beacon))) {
                LogPrintf("WARN: %s: Attempt to insert an expired pending beacon entry for cpid %s in the beacon registry where "
                          "one with that hash key (%s) already exists.",
                          __func__,
                          pending_beacon.m_cpid.ToString(),
                          pending_beacon.m_hash.GetHex());
            }

            // Insert the expired pending beacon into the m_expired_pending set. We do the find here because the insert above
            // created a shared pointer to the beacon object we want to hold a reference to. To save memory we do not want to
            // use a copy.
            m_expired_pending.insert(m_beacon_db.find(pending_beacon.m_hash)->second);

            // Remove the pending beacon entry from the m_pending map.
            m_pending_ownership_proofs.erase(iter->first);
            iter = m_pending.erase(iter);
        } else {
            ++iter;
        }
    }

    // This superblock's expired-pending set and replaced-beacon map are now the current ones.
    m_last_superblock_hash = block_hash;
    StoreLastSuperblockHash(block_hash);
}

void BeaconRegistry::Deactivate(const uint256 superblock_hash, const int height)
{
    const bool v15_rules = IsV15Enabled(height);

    // Remember this function is a form of reversion, intended to be called during block disconnects as the inverse
    // of the ActivatePending, which is called when superblocks are committed.
    //
    // Find beacons that were activated by the superblock to be reverted and restore them to pending status. These come
    // from the beacon db.
    // Beacons this superblock replaced, put back after the loop: inserting into m_beacons while iterating it
    // could rehash and invalidate the iterator.
    std::vector<std::pair<Cpid, uint256>> replaced_to_restore;

    for (auto iter = m_beacons.begin(); iter != m_beacons.end();) {
        uint256 activation_hash = Hash(superblock_hash, iter->second->m_previous_hash);
        // If we have an active beacon whose hash matches the composite hash assigned by ActivatePending...
        if (iter->second->m_hash == activation_hash) {
            Cpid cpid = iter->second->m_cpid;

            // Find the pending beacon entry in the db before the activation. This is the previous state record. NOTE that this
            // find pulls the record from leveldb back into memory if the record had been passivated for memory savings before.
            auto pending_beacon_entry = m_beacon_db.find(iter->second->m_previous_hash);

            // If not found for some reason, move on.
            if (pending_beacon_entry == m_beacon_db.end())
            {
                error("%s: Superblock hash %s: No pending beacon for cpid %s found to restore in reversion of activated "
                      "beacon record.",
                      __func__,
                      superblock_hash.GetHex(),
                      cpid.ToString());
                ++iter;
                continue;
            }

            // Resurrect the pending record prior to the activation. This points to the pending record still in the db.
            m_pending[static_cast<PendingBeacon>(*pending_beacon_entry->second).GetId()] =
                    pending_beacon_entry->second;
            RestoreOwnershipProof(pending_beacon_entry->second);

            // From block version 15 a beacon this superblock replaced is active again.
            if (v15_rules) {
                const auto replaced = m_replaced_by_last_superblock.find(activation_hash);

                if (replaced != m_replaced_by_last_superblock.end()) {
                    replaced_to_restore.emplace_back(cpid, replaced->second);
                }
            }

            // Erase the entry from the active beacons map. This also increments the iterator.
            iter = m_beacons.erase(iter);

            // Erase the entry from the db. This removes the record from the underlying historical map and also LevelDB.
            //  We do not need to retain this record because it is a reversion. The hash to use is the activation_hash,
            // because that was matched above.
            m_beacon_db.erase(activation_hash);
        } else {
            ++iter;
        }
    }

    for (const auto& [cpid, replaced_hash] : replaced_to_restore) {
        const auto replaced_entry = m_beacon_db.find(replaced_hash);

        if (replaced_entry == m_beacon_db.end()) {
            error("%s: Superblock hash %s: No record %s found to restore for cpid %s, which the superblock's "
                  "activation replaced.",
                  __func__,
                  superblock_hash.GetHex(),
                  replaced_hash.GetHex(),
                  cpid.ToString());
            continue;
        }

        m_beacons[cpid] = replaced_entry->second;
    }

    // With the newer m_expired_pending set, the resurrection of expired pending beacons is relatively painless. We traverse
    // the m_expired_pending set and simply restore the pending beacon pointed to as the antecedent of each expired beacon in
    // the map. This is done by the m_beacon_db.find which will pull the beacon record from leveldb if it does not exist in
    // memory, which makes this passivation-proof up to a reorganization depth of the interval between two SB's (approximately
    // 960 blocks).
    for (const auto& iter : m_expired_pending) {
        // From block version 15 a disconnect undoes the expirations this superblock recorded, and erases their
        // records with it, since a revert removes every record its block created. ActivatePending gives each of
        // them the hash Hash(superblock block hash, pending beacon hash). Below block version 15 the behaviour is
        // unchanged.
        if (v15_rules && iter->m_hash != Hash(superblock_hash, iter->m_previous_hash)) {
            continue;
        }

        // Get the pending beacon entry that is the antecedent of the expired entry.
        auto pending_beacon_entry = m_beacon_db.find(iter->m_previous_hash);

        if (pending_beacon_entry == m_beacon_db.end()) {
            error("%s: Superblock hash %s: No pending beacon found to resurrect for expired pending beacon hash %s, "
                  "cpid %s.",
                  __func__,
                  superblock_hash.GetHex(),
                  iter->m_hash.GetHex(),
                  iter->m_cpid.ToString());
        } else if (!m_pending.insert(std::make_pair(pending_beacon_entry->second->GetId(),
                                                    pending_beacon_entry->second)).second) {
            LogPrintf("WARN: %s: Resurrected pending beacon entry, hash %s, from expired pending beacon for cpid %s during deactivation "
                      " of superblock hash %s already exists in the pending beacon map corresponding to beacon address %s.",
                      __func__,
                      pending_beacon_entry->second->m_hash.GetHex(),
                      pending_beacon_entry->second->m_cpid.ToString(),
                      superblock_hash.GetHex(),
                      EncodeDestination(pending_beacon_entry->second->GetAddress())
                      );
        } else {
            RestoreOwnershipProof(pending_beacon_entry->second);
        }

        if (v15_rules) {
            m_beacon_db.erase(iter->m_hash);
        }
    }

    // We clear the expired pending beacon map, as when the chain moves forward (perhaps on a different fork), the SB boundary will
    // (during the activation) repopulate the m_expired_pending map with a new set of expired_beacons. (This is very, very likely
    // to be the same set, BTW.)
    m_expired_pending.clear();
    m_replaced_by_last_superblock.clear();

    // The set and the map described this superblock, and no superblock is connected after it now.
    m_last_superblock_hash = uint256();
    StoreLastSuperblockHash(uint256());

    // Note that making this foolproof in a reorganization across more than one SB boundary means we would have to repopulate the
    // expired pending beacon map from the PREVIOUS set of expired pending beacons. This would require a traversal of the entire
    // leveldb beacon structure for beacons, as it is keyed by beacon hash, not CPID or CKeyID. The expense is not worth it. In
    // artificial reorgs for testing purposes on testnet, where the chain is reorganized back thousands of blocks and then reorganized
    // forward along the same effective branch, the same superblocks will be restored using the same beacon activations as before,
    // which means in effect none of the expired beacons are ever used. In a real fork scenario, not repopulating the expired_pending
    // map limits the 100% foolproof reorg to the interval between SB's, which is approximately 960 blocks. This depth of reorg
    // in an operational network scenario is almost inconceivable, and if it actually happens we have other problems much worse
    // than the SLIGHT possibility of a different pending beacon being activated with the committed SB.

    // The original algorithm, which traversed m_beacon_db using an iterator, was actually broken, because passivation removes
    // elements from the m_beacon_db in memory map if there is only one remaining reference, which is the m_historical map that holds
    // references to all historical (non-current) entries. In the original algorithm, expired_pending entries were created in the
    // m_beacon_db, and the pending beacon pointer references were removed from m_pending, but no in memory map other than
    // m_historical kept a reference to the expired entry. This qualified the expired entry for passivation, so would
    // not necessarily be present to find in an iterator traversal of m_beacon_db. The iterator style traversal of m_beacon_db, unlike
    // the find, does NOT have the augmentation to pull passivated items from leveldb not in memory, because this would be
    // exceedingly expensive.
 }

//!
//! \brief BeaconRegistry::BeaconDB::HandleCurrentHistoricalEntries. This is a specialization of the RegistryDB template
//! HandleCurrentHistoricalEntries specific to Beacons. It handles the pending/active/renewal/expired pending/deleted
//! states and their interaction with the active entries map (m_beacons) and the pending entries map (m_pending) when loading
//! the beacon history from the beacon leveldb backing store during registry initialization. It is not intended to be used
//! for other specializations/overrides.
//!
//! \param entries
//! \param pending_entries
//! \param entry
//! \param historical_entry_ptr
//! \param recnum
//! \param key_type
//!
 template<> void BeaconRegistry::BeaconDB::HandleCurrentHistoricalEntries(GRC::BeaconRegistry::BeaconMap& entries,
                                                               GRC::BeaconRegistry::PendingBeaconMap& pending_entries,
                                                               std::set<Beacon_ptr>& expired_entries,
                                                               GRC::BeaconRegistry::BeaconMap& first_entries,
                                                               const Beacon& entry,
                                                               entry_ptr& historical_entry_ptr,
                                                               const uint64_t& recnum,
                                                               const std::string& key_type,
                                                               const bool& populate_first_entries)
 {
    // Note that in this specialization, entry.m_cpid and entry.GetId() are used for the map keys. In the general template,
    // entry.Key() is used (which here is the same as entry.m_cpid). No generalized method to implement entry.PendingKey()
    // has been implemented up to this point, because the pending map is actually only used here in the beacon
    // specialization.

    // If there is another registry class that arises that actually needs to use the "pending" state then it would be
    // necessary to implement the PendingKey() call in the template.

    if (entry.m_status == BeaconStatusForStorage::PENDING)
    {
        LogPrint(LogFlags::CONTRACT, "INFO: %s: %ss: pending entry insert: cpid %s, address %s, timestamp %" PRId64 ", "
                 "hash %s, previous_hash %s, status %s, recnum %" PRId64 ".",
                 __func__,
                 key_type,
                 entry.KeyValueToString().first, // cpid
                 entry.KeyValueToString().second, // address
                 entry.m_timestamp, // timestamp
                 entry.m_hash.GetHex(), // transaction hash
                 entry.m_previous_hash.GetHex(), // prev beacon transaction hash
                 entry.StatusToString(), // status
                 recnum
                 );

        // Insert the pending beacon in the pending map.
        pending_entries[entry.GetId()] = historical_entry_ptr;
    }

    if (entry.m_status == BeaconStatusForStorage::ACTIVE || entry.m_status == BeaconStatusForStorage::RENEWAL)
    {
        LogPrint(LogFlags::CONTRACT, "INFO: %s: %s: entry insert: cpid %s, address %s, timestamp %" PRId64 ", "
                "hash %s, previous_hash %s, status %s, recnum %" PRId64 ".",
                 __func__,
                 key_type,
                 entry.KeyValueToString().first, // cpid
                 entry.KeyValueToString().second, // address
                 entry.m_timestamp, // timestamp
                 entry.m_hash.GetHex(), // transaction hash
                 entry.m_previous_hash.GetHex(), // prev beacon transaction hash
                 entry.StatusToString(), // status
                 recnum
                 );

        // Insert or replace the existing map entry for the cpid with the latest active or renewed for that CPID.
        entries[entry.m_cpid] = historical_entry_ptr;

        // Delete any entry in the pending map with THE SAME public key. Only an activation does: it takes the
        // pending beacon it activates. A renewal leaves the pending beacons alone, as TryRenewal does.
        auto pending_to_delete = pending_entries.find(entry.GetId());
        if (entry.m_status == BeaconStatusForStorage::ACTIVE && pending_to_delete != pending_entries.end())
        {
            LogPrint(LogFlags::CONTRACT, "INFO: %s: %s: pending entry delete after active insert: cpid %s, address %s, "
                     "timestamp %" PRId64 ", hash %s, previous_hash %s, beacon status %s, recnum %" PRId64 ".",
                      __func__,
                     key_type,
                     pending_to_delete->second->KeyValueToString().first, // cpid
                     pending_to_delete->second->KeyValueToString().second, // address
                     pending_to_delete->second->m_timestamp, // timestamp
                     pending_to_delete->second->m_hash.GetHex(), // transaction hash
                     pending_to_delete->second->m_previous_hash.GetHex(), // prev beacon transaction hash
                     pending_to_delete->second->StatusToString(), // status
                     recnum
                     );

            pending_entries.erase(pending_to_delete);
        }
    }

    if (entry.m_status == BeaconStatusForStorage::ACTIVE) {
        // Note that in the original activation, all the activations happen for a superblock, and then the expired_entry set is
        // cleared and then new expired entries recorded from the just committed SB. This method operates at the record level, but
        // clearing the expired_entries for each ACTIVE record posting will achieve the same effect, because the entries are ordered
        // the proper way. It is a little bit of undesired work, but it is not worth the complexity of feeding the boundaries
        // of the group of verified beacons to activate.
        expired_entries.clear();
    }

    if (entry.m_status == BeaconStatusForStorage::EXPIRED_PENDING)
    {
        LogPrint(LogFlags::CONTRACT, "INFO: %s: %s: expired pending entry delete: cpid %s, address %s, timestamp %" PRId64 ", "
                 "hash %s, previous_hash %s, beacon status %s, recnum %" PRId64 ".",
                  __func__,
                 key_type,
                 entry.KeyValueToString().first, // cpid
                 entry.KeyValueToString().second, // address
                 entry.m_timestamp, // timestamp
                 entry.m_hash.GetHex(), // transaction hash
                 entry.m_previous_hash.GetHex(), // prev beacon transaction hash
                 entry.StatusToString(), // status
                 recnum
                 );

        // Insert the expired pending entry into the expired entries set.
        expired_entries.insert(historical_entry_ptr);

        // Delete any entry in the pending map that is marked expired.
        pending_entries.erase(entry.GetId());
    }

    if (entry.m_status == BeaconStatusForStorage::DELETED) // Erase any entry in m_beacons and m_pending for the CPID.
    {
        LogPrint(LogFlags::CONTRACT, "INFO: %s: %s: entry delete: cpid %s, address %s, timestamp %" PRId64 ", hash %s, "
                  "previous_hash %s, beacon status %s, recnum %" PRId64 ".",
                  __func__,
                 key_type,
                 entry.KeyValueToString().first, // cpid
                 entry.KeyValueToString().second, // address
                 entry.m_timestamp, // timestamp
                 entry.m_hash.GetHex(), // transaction hash
                 entry.m_previous_hash.GetHex(), // prev beacon transaction hash
                 entry.StatusToString(), // status
                 recnum
                 );

        entries.erase(entry.m_cpid);
        pending_entries.erase(entry.m_public_key.GetID());
    }
}

int BeaconRegistry::Initialize()
{
    m_last_superblock_hash = LoadLastSuperblockHash();

    m_beacon_db.m_load_observer = [this](const Beacon& entry, const BeaconMap& entries,
                                         const PendingBeaconMap& pending_entries) EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        ObserveLoadedRecord(entry, entries, pending_entries);
    };

    int height = m_beacon_db.Initialize(m_beacons, m_pending, m_expired_pending, m_beacon_first_entries, false);

    m_beacon_db.m_load_observer = nullptr;

    // The load clears the beacon db, and the marker with it, when the db's version does not match this code.
    m_last_superblock_hash = LoadLastSuperblockHash();

    LogPrint(LogFlags::BEACON, "INFO: %s: m_beacon_db size after load: %u", __func__, m_beacon_db.size());
    LogPrint(LogFlags::BEACON, "INFO: %s: m_beacons size after load: %u", __func__, m_beacons.size());

    // The contract replay that follows skips the beacon contracts the db already covers, so it does not bring back
    // the ownership proofs of the pending beacons loaded here.
    unsigned int proofs_restored = 0;

    for (const auto& pending : m_pending) {
        if (RestoreOwnershipProof(pending.second)) ++proofs_restored;
    }

    LogPrint(LogFlags::BEACON, "INFO: %s: Restored ownership proofs for %u of %u pending beacons.",
             __func__, proofs_restored, m_pending.size());

    return height;
}

void BeaconRegistry::ObserveLoadedRecord(const Beacon& entry, const BeaconMap& entries,
                                         const PendingBeaconMap& pending_entries)
{
    // A beacon the most recently connected superblock replaced (see ActivatePending): that superblock's activation
    // record has the hash Hash(superblock block hash, pending beacon hash) and finds the CPID's earlier record
    // current.
    if (entry.m_status == BeaconStatusForStorage::ACTIVE
        && m_last_superblock_hash && !m_last_superblock_hash->IsNull()
        && entry.m_hash == Hash(*m_last_superblock_hash, entry.m_previous_hash)) {
        const auto replaced = entries.find(entry.m_cpid);

        if (replaced != entries.end()) {
            m_replaced_by_last_superblock[entry.m_hash] = replaced->second->m_hash;
        }
    }

    // A pending beacon this advertisement displaced from the same key (see Add).
    if (entry.m_status == BeaconStatusForStorage::PENDING) {
        const auto displaced = pending_entries.find(entry.GetId());

        if (displaced != pending_entries.end() && displaced->second->m_hash != entry.m_hash) {
            m_displaced_pending[entry.m_hash] = displaced->second->m_hash;
        }
    }

    // A deletion: the pending beacon it removed (see Delete), and the CPID's deletion index.
    if (entry.m_status == BeaconStatusForStorage::DELETED) {
        const auto removed = pending_entries.find(entry.m_public_key.GetID());

        if (removed != pending_entries.end()) {
            m_deletion_removed_pending[entry.m_hash] = removed->second->m_hash;
        }

        std::vector<uint256>& deletions = m_deleted_by_cpid[entry.m_cpid];

        if (std::find(deletions.begin(), deletions.end(), entry.m_hash) == deletions.end()) {
            deletions.push_back(entry.m_hash);
        }
    }
}

void BeaconRegistry::ResetInMemoryOnly()
{
    m_beacons.clear();
    m_pending.clear();
    m_pending_ownership_proofs.clear();
    m_expired_pending.clear();
    m_replaced_by_last_superblock.clear();
    m_displaced_pending.clear();
    m_deletion_removed_pending.clear();
    m_deleted_by_cpid.clear();
    m_last_superblock_hash.reset();
    m_beacon_db.clear_in_memory_only();
}

uint64_t BeaconRegistry::PassivateDB()
{
    return m_beacon_db.passivate_db();
}

BeaconRegistry::BeaconDB &BeaconRegistry::GetBeaconDB()
{
    return m_beacon_db;
}

template<> const std::string BeaconRegistry::BeaconDB::KeyType()
{
    return std::string("beacon");
}

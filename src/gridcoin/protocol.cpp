// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chain.h"
#include "chainparams.h"
#include "gridcoin/protocol.h"
#include "node/ui_interface.h"
#include "util/fraction.h"
#include "util/strencodings.h"

#include <cmath>
#include <limits>
#include <map>

using namespace GRC;
using LogFlags = BCLog::LogFlags;

namespace {
ProtocolRegistry g_protocol_entries;

//! The type of a scraper setting's value.
enum class ScraperSettingType
{
    UNSIGNED_INT,
    INT64,
    BOOL,
    DOUBLE,
    STRING,
};

//! A scraper setting's type, and the range of values its code runs with. A whole number (UNSIGNED_INT or INT64) must
//! be from min to max. A DOUBLE must be more than zero and at most max_double.
struct ScraperSettingRule
{
    ScraperSettingType type = ScraperSettingType::STRING;
    int64_t min = 0;
    int64_t max = 0;
    double max_double = 0.0;
};

ScraperSettingRule UnsignedInt(int64_t min, int64_t max)
{
    return {ScraperSettingType::UNSIGNED_INT, min, max, 0.0};
}

ScraperSettingRule Int64(int64_t min, int64_t max)
{
    return {ScraperSettingType::INT64, min, max, 0.0};
}

ScraperSettingRule PositiveDouble(double max)
{
    return {ScraperSettingType::DOUBLE, 0, 0, max};
}

ScraperSettingRule Bool()
{
    return {ScraperSettingType::BOOL, 0, 0, 0.0};
}

ScraperSettingRule NonEmptyString()
{
    return {ScraperSettingType::STRING, 0, 0, 0.0};
}

//! The type and range of each scraper setting's value, by the key of its protocol entry. scrapersleep (milliseconds)
//! and activebeforesb (seconds) take the ranges ScraperApplyStartupArgs() clamps their arguments to.
//! SCRAPER_MISBEHAVING_NODE_BANSCORE goes up to 100, the default -banscore, at which a peer is banned at once.
//! SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD takes the range of scrapersleep in seconds, so housekeeping can clear a
//! deauthorized scraper's manifests before a node that relays one is penalized. The floor of
//! SCRAPER_CONVERGENCE_MINIMUM is the network's, so the table is built on each call.
std::map<std::string, ScraperSettingRule> ScraperSettingRules()
{
    constexpr int64_t MAX_UINT32 = std::numeric_limits<uint32_t>::max();
    constexpr int64_t MAX_INT64 = std::numeric_limits<int64_t>::max();

    const Consensus::Params& params = Params().GetConsensus();

    return {
        {"scrapersleep", UnsignedInt(60'000, 600'000)},
        {"activebeforesb", UnsignedInt(300, 86'400)},
        {"SCRAPER_RETAIN_NONCURRENT_FILES", Bool()},
        {"SCRAPER_FILE_RETENTION_TIME", Int64(0, MAX_INT64)},
        {"EXPLORER_EXTENDED_FILE_RETENTION_TIME", Int64(0, MAX_INT64)},
        {"SCRAPER_CMANIFEST_RETAIN_NONCURRENT", Bool()},
        {"SCRAPER_CMANIFEST_RETENTION_TIME", Int64(0, MAX_INT64)},
        {"SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES", Bool()},
        {"MAG_ROUND", PositiveDouble(MAX_SCRAPER_SETTING_DOUBLE)},
        {"NETWORK_MAGNITUDE", PositiveDouble(MAX_SCRAPER_SETTING_DOUBLE)},
        {"CPID_MAG_LIMIT", PositiveDouble(MAX_SCRAPER_SETTING_DOUBLE)},
        {"SCRAPER_CONVERGENCE_MINIMUM", UnsignedInt(params.ScraperConvergenceMinimumFloor, MAX_UINT32)},
        {"SCRAPER_CONVERGENCE_RATIO", PositiveDouble(1.0)},
        {"CONVERGENCE_BY_PROJECT_RATIO", PositiveDouble(1.0)},
        {"ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD", Bool()},
        {"SCRAPER_MISBEHAVING_NODE_BANSCORE", UnsignedInt(0, 100)},
        {"REQUIRE_TEAM_WHITELIST_MEMBERSHIP", Bool()},
        {"TEAM_WHITELIST", NonEmptyString()},
        {"EXTERNAL_ADAPTER_PROJECTS", NonEmptyString()},
        {"SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD", Int64(60, 600)},
    };
}

//! Whether \p value parses as a scraper setting of type T.
template<typename T>
bool ParsesAs(const std::string& value)
{
    T out {};

    return ParseScraperSettingValue(value, out);
}

//! Whether \p value parses as a whole number of type T from rule.min to rule.max.
template<typename T>
bool ParsesInRange(const std::string& value, const ScraperSettingRule& rule)
{
    T out {};

    if (!ParseScraperSettingValue(value, out)) return false;

    const int64_t whole = static_cast<int64_t>(out);

    return whole >= rule.min && whole <= rule.max;
}
} // anonymous namespace

// -----------------------------------------------------------------------------
// Global Functions
// -----------------------------------------------------------------------------

ProtocolRegistry& GRC::GetProtocolRegistry()
{
    return g_protocol_entries;
}

bool GRC::IsMagnitudeProtocolKey(const std::string& key)
{
    return key == "magnitudeunit" || key == "magnitudeweightfactor";
}

bool GRC::CheckMagnitudeEntryValue(const std::string& value, std::string& error)
{
    Fraction fraction;

    // FromString throws std::out_of_range for a string that does not parse,
    // a zero denominator and INT64_MIN. It returns the fraction reduced.
    try {
        fraction = Fraction::FromString(value);
    } catch (const std::out_of_range&) {
        error = "not a fraction";
        return false;
    }

    if (!fraction.IsPositive()) {
        error = "not positive";
        return false;
    }

    if (fraction.GetNumerator() > MAX_MAGNITUDE_ENTRY_TERM || fraction.GetDenominator() > MAX_MAGNITUDE_ENTRY_TERM) {
        error = strprintf("reduced to %s, a term exceeds %d", fraction.ToString(), MAX_MAGNITUDE_ENTRY_TERM);
        return false;
    }

    return true;
}

bool GRC::ParseScraperSettingValue(const std::string& value, unsigned int& out)
{
    uint32_t parsed = 0;

    if (!ParseUInt32(value, &parsed)) return false;

    out = parsed;

    return true;
}

bool GRC::ParseScraperSettingValue(const std::string& value, int64_t& out)
{
    int64_t parsed = 0;

    if (!ParseInt64(value, &parsed)) return false;

    out = parsed;

    return true;
}

bool GRC::ParseScraperSettingValue(const std::string& value, double& out)
{
    if (value.find_first_not_of("0123456789+-.eE") != std::string::npos) return false;

    double parsed = 0.0;

    if (!ParseDouble(value, &parsed)) return false;

    // A zero must be written as zero. A value such as 1e-400 is not zero, and is far below the smallest value allowed.
    if (parsed == 0.0 && value.substr(0, value.find_first_of("eE")).find_first_of("123456789") != std::string::npos) {
        return false;
    }

    // Written so that a NaN fails as well.
    const double size = std::fabs(parsed);

    if (parsed != 0.0 && !(size >= MIN_SCRAPER_SETTING_DOUBLE && size <= MAX_SCRAPER_SETTING_DOUBLE)) return false;

    out = parsed;

    return true;
}

bool GRC::ParseScraperSettingValue(const std::string& value, bool& out)
{
    if (value == "true" || value == "1") {
        out = true;
        return true;
    }

    if (value == "false" || value == "0") {
        out = false;
        return true;
    }

    return false;
}

bool GRC::ParseScraperSettingValue(const std::string& value, std::string& out)
{
    if (value.empty()) return false;

    out = value;

    return true;
}

bool GRC::IsScraperProtocolKey(const std::string& key)
{
    return ScraperSettingRules().count(key) > 0;
}

bool GRC::CheckScraperEntryValue(const std::string& key, const std::string& value, std::string& error)
{
    const std::map<std::string, ScraperSettingRule> rules = ScraperSettingRules();
    const auto iter = rules.find(key);

    if (iter == rules.end()) {
        error = "not a scraper setting";
        return false;
    }

    const ScraperSettingRule& rule = iter->second;

    switch (rule.type) {
    case ScraperSettingType::UNSIGNED_INT:
        if (ParsesInRange<unsigned int>(value, rule)) return true;
        error = strprintf("not a whole number from %d to %d", rule.min, rule.max);
        return false;
    case ScraperSettingType::INT64:
        if (ParsesInRange<int64_t>(value, rule)) return true;
        error = strprintf("not a whole number from %d to %d", rule.min, rule.max);
        return false;
    case ScraperSettingType::BOOL:
        if (ParsesAs<bool>(value)) return true;
        error = "not true, false, 1 or 0";
        return false;
    case ScraperSettingType::DOUBLE:
    {
        double parsed = 0.0;

        // The parse refuses a value other than zero whose absolute value is below MIN_SCRAPER_SETTING_DOUBLE, so a
        // value more than zero is at least that.
        if (ParseScraperSettingValue(value, parsed) && parsed > 0.0 && parsed <= rule.max_double) return true;

        error = strprintf("not a number from %g to %g, written with digits, a sign, a point and an exponent only",
                          MIN_SCRAPER_SETTING_DOUBLE, rule.max_double);
        return false;
    }
    case ScraperSettingType::STRING:
        if (ParsesAs<std::string>(value)) return true;
        error = "empty";
        return false;
    }

    error = "not a scraper setting";
    return false;
}

// -----------------------------------------------------------------------------
// Class: ProtocolEntry
// -----------------------------------------------------------------------------

ProtocolEntry::ProtocolEntry()
    : m_key()
    , m_value()
    , m_timestamp(0)
    , m_hash()
    , m_previous_hash()
    , m_status(ProtocolEntryStatus::UNKNOWN)
{
}

ProtocolEntry::ProtocolEntry(std::string key, std::string value)
    : ProtocolEntry(key, value, ProtocolEntryStatus::ACTIVE)
{
}


ProtocolEntry::ProtocolEntry(std::string key, std::string value, Status status)
    : ProtocolEntry(std::move(key), std::move(value), std::move(status), 0, uint256 {})
{
}

ProtocolEntry::ProtocolEntry(std::string key, std::string value, Status status, int64_t tx_timestamp, uint256 hash)
    : m_key(key)
    , m_value(value)
    , m_timestamp(tx_timestamp)
    , m_hash(hash)
    , m_previous_hash()
    , m_status(status)
{
}

bool ProtocolEntry::WellFormed() const
{
    return (!m_key.empty()
            && !m_value.empty()
            && m_status != ProtocolEntryStatus::UNKNOWN
            && m_status != ProtocolEntryStatus::OUT_OF_BOUND);
}

std::string ProtocolEntry::Key() const
{
    return m_key;
}

std::pair<std::string, std::string> ProtocolEntry::KeyValueToString() const
{
    return std::make_pair(m_key, m_value);
}

std::string ProtocolEntry::StatusToString() const
{
    return StatusToString(m_status.Value());
}

std::string ProtocolEntry::StatusToString(const ProtocolEntryStatus& status, const bool& translated) const
{
    if (translated) {
        switch(status) {
        case ProtocolEntryStatus::UNKNOWN:         return _("Unknown");
        case ProtocolEntryStatus::DELETED:         return _("Deleted");
        case ProtocolEntryStatus::ACTIVE:          return _("Active");
        case ProtocolEntryStatus::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    } else {
        // The untranslated versions are really meant to serve as the string equivalent of the enum values.
        switch(status) {
        case ProtocolEntryStatus::UNKNOWN:         return "Unknown";
        case ProtocolEntryStatus::DELETED:         return "Deleted";
        case ProtocolEntryStatus::ACTIVE:          return "Active";
        case ProtocolEntryStatus::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    }

    // This will never be reached. Put it in anyway to prevent control reaches end of non-void function warning
    // from some compiler versions.
    return std::string{};
}

bool ProtocolEntry::operator==(ProtocolEntry b)
{
    bool result = true;

    result &= (m_key == b.m_key);
    result &= (m_value == m_value);
    result &= (m_timestamp == b.m_timestamp);
    result &= (m_hash == b.m_hash);
    result &= (m_previous_hash == b.m_previous_hash);
    result &= (m_status == b.m_status);

    return result;
}

bool ProtocolEntry::operator!=(ProtocolEntry b)
{
    return !(*this == b);
}

// -----------------------------------------------------------------------------
// Class: ProtocolEntryPayload
// -----------------------------------------------------------------------------

constexpr uint32_t ProtocolEntryPayload::CURRENT_VERSION; // For clang

ProtocolEntryPayload::ProtocolEntryPayload(uint32_t version)
    : LegacyPayload()
    , m_version(version)
{
}

ProtocolEntryPayload::ProtocolEntryPayload(const uint32_t version, std::string key, std::string value, ProtocolEntryStatus status)
    : LegacyPayload()
    , m_version(version)
    , m_entry(ProtocolEntry(key, value, status))
{
    // Invariant: the only caller, the addkey RPC, passes version 2. Guards
    // against a new caller that passes a lower version.
    assert(version > 1);
}

ProtocolEntryPayload::ProtocolEntryPayload(const uint32_t version, ProtocolEntry entry)
    : LegacyPayload()
    , m_version(version)
    , m_entry(std::move(entry))
{
}

ProtocolEntryPayload::ProtocolEntryPayload(ProtocolEntry entry)
    : ProtocolEntryPayload(CURRENT_VERSION, std::move(entry))
{
}

ProtocolEntryPayload::ProtocolEntryPayload(const std::string& key, const std::string& value)
    : LegacyPayload(key, value)
    , m_version(1)
    , m_entry(key, value)
{
}

ProtocolEntryPayload ProtocolEntryPayload::Parse(const std::string& key, const std::string& value)
{
    // This constructor assigns the entry with a status of active and also fills out the legacy payload.
    ProtocolEntryPayload payload(key, value);

     return payload;
}

// -----------------------------------------------------------------------------
// Class: ProtocolRegistry
// -----------------------------------------------------------------------------
ProtocolRegistry::ProtocolEntryMap ProtocolRegistry::ProtocolEntries() const
{
    LOCK(cs_lock);

    // Returns a by-value snapshot. The map is copied under the lock; its
    // ProtocolEntry_ptr (shared_ptr) elements are shared, not deep-copied.
    // Entries are immutable once published (mutations swap the pointer, never
    // mutate a live entry), so the snapshot is safe to use after the lock drops.
    return m_protocol_entries;
}

ProtocolEntryOption ProtocolRegistry::Try(const std::string& key) const
{
    LOCK(cs_lock);

    const auto iter = m_protocol_entries.find(key);

    if (iter == m_protocol_entries.end()) {
        return nullptr;
    }

    return iter->second;
}

ProtocolEntryOption ProtocolRegistry::TryActive(const std::string& key) const
{
    LOCK(cs_lock);

    if (const ProtocolEntryOption protocol_entry = Try(key)) {
        if (protocol_entry->m_status == ProtocolEntryStatus::ACTIVE) {
            return protocol_entry;
        }
    }

    return nullptr;
}

ProtocolEntryOption ProtocolRegistry::TryLastBeforeTimestamp(const std::string& key, const int64_t& timestamp)
{
    LOCK(cs_lock);

    // Find the latest protocol entry by key if it exists.
    const auto iter = m_protocol_entries.find(key);

    // If there is no current entry, return nullptr. If there is no current entry, then there is also no historical entry for the same
    // key.
    if (iter == m_protocol_entries.end()) {
        return nullptr;
    }

    // If the latest (current) protocol entry for the given key has a timestamp before or equal to the provided timestamp then
    // return the latest entry.
    if (iter->second->m_timestamp <= timestamp) {
        return iter->second;
    }

    // If the latest (current) active protocol entry does not satisfy the above conditions, and there is no preceding entry,
    // then return nullptr.
    if (iter->second->m_previous_hash.IsNull()) {
        return nullptr;
    }

    // Walk the revision history chain for the protocol entries with the provided key to find an active historical entry
    // with a timestamp that is equal to or less than the provided timestamp, if it exists.
    uint256 previous_hash = iter->second->m_previous_hash;
    HistoricalProtocolEntryMap::iterator hist_protocol_entry_iter = m_protocol_db.find(previous_hash);

    while (hist_protocol_entry_iter != m_protocol_db.end()
           && !hist_protocol_entry_iter->second->m_previous_hash.IsNull()
           && hist_protocol_entry_iter->second->m_timestamp > timestamp)
    {
        previous_hash = hist_protocol_entry_iter->second->m_previous_hash;
        hist_protocol_entry_iter = m_protocol_db.find(previous_hash);
    }

    // A previous hash with no entry in the historical map ends the chain. The
    // history should never be broken, so say so: callers take no entry to mean
    // the default value.
    if (hist_protocol_entry_iter == m_protocol_db.end()) {
        error("%s: The history of protocol key %s has no entry %s.", __func__, key, previous_hash.GetHex());
        return nullptr;
    }

    // Check whether the final hist_protocol_entry_iter timestamp is before or equal to the timestamp.
    if (hist_protocol_entry_iter->second->m_timestamp <= timestamp) {
        return hist_protocol_entry_iter->second;
    } else { // Last identified protocol entry in chainlet still has a timestamp greater than the input parameter so return nullptr
        return nullptr;
    }
}

ProtocolEntryOption ProtocolRegistry::TryLastUsableScraperEntry(const std::string& key)
{
    LOCK(cs_lock);

    const auto iter = m_protocol_entries.find(key);

    if (iter == m_protocol_entries.end()) {
        return nullptr;
    }

    ProtocolEntry_ptr entry = iter->second;
    std::string reason;

    // A deleted entry ends the walk, as does the start of the history.
    while (entry->m_status == ProtocolEntryStatus::ACTIVE) {
        if (CheckScraperEntryValue(key, entry->m_value, reason)) {
            return entry;
        }

        if (entry->m_previous_hash.IsNull()) {
            return nullptr;
        }

        const HistoricalProtocolEntryMap::iterator hist_iter = m_protocol_db.find(entry->m_previous_hash);

        // The history should never be broken, so say so. The caller takes no entry to mean the startup value.
        if (hist_iter == m_protocol_db.end()) {
            error("%s: The history of protocol key %s has no entry %s.", __func__, key, entry->m_previous_hash.GetHex());
            return nullptr;
        }

        entry = hist_iter->second;
    }

    return nullptr;
}

void ProtocolRegistry::Reset() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    LOCK(cs_lock);

    m_protocol_entries.clear();
    m_protocol_db.clear();
}

void ProtocolRegistry::AddDelete(const ContractContext& ctx)
{
    // Poor man's mock. This is to prevent the tests from polluting the LevelDB database
    int height = -1;

    if (ctx.m_pindex)
    {
        height = ctx.m_pindex->nHeight;
    }

    ProtocolEntryPayload payload = ctx->CopyPayloadAs<ProtocolEntryPayload>();

    // Fill this in from the transaction context because these are not done during payload
    // initialization.
    payload.m_entry.m_hash = ctx.m_tx.GetHash();
    payload.m_entry.m_timestamp = ctx.m_tx.nTime;

    // Ensure status is DELETED if the contract action was REMOVE, regardless of what was actually
    // specified.
    if (ctx->m_action == ContractAction::REMOVE) {
        payload.m_entry.m_status = ProtocolEntryStatus::DELETED;
    }

    LOCK(cs_lock);

    auto protocol_entry_pair_iter = m_protocol_entries.find(payload.m_entry.m_key);

    ProtocolEntry_ptr current_protocol_entry_ptr = nullptr;

    // Is there an existing protocol entry in the map?
    bool current_protocol_entry_present = (protocol_entry_pair_iter != m_protocol_entries.end());

    // If so, then get a smart pointer to it.
    if (current_protocol_entry_present) {
        current_protocol_entry_ptr = protocol_entry_pair_iter->second;

        // Set the payload m_entry's prev entry ctx hash = to the existing entry's hash.
        payload.m_entry.m_previous_hash = current_protocol_entry_ptr->m_hash;
    } else { // Original entry for this protocol entry key
        payload.m_entry.m_previous_hash = uint256 {};
    }

    LogPrint(LogFlags::CONTRACT, "INFO: %s: protocol entry add/delete: contract m_version = %u, payload "
                                "m_version = %u, key = %s, value = %s, m_timestamp = %" PRId64 ", "
                                "m_hash = %s, m_previous_hash = %s, m_status = %s",
             __func__,
             ctx->m_version,
             payload.m_version,
             payload.m_entry.m_key,
             payload.m_entry.m_value,
             payload.m_entry.m_timestamp,
             payload.m_entry.m_hash.ToString(),
             payload.m_entry.m_previous_hash.ToString(),
             payload.m_entry.StatusToString()
             );

    ProtocolEntry& historical = payload.m_entry;

    if (!m_protocol_db.insert(ctx.m_tx.GetHash(), height, historical))
    {
        LogPrint(LogFlags::CONTRACT, "INFO: %s: In recording of the protocol entry for key %s, value %s, hash %s, "
                                    "the protocol entry db record already exists. This can be expected on a restart "
                                    "of the wallet to ensure multiple contracts in the same block get stored/replayed.",
                 __func__,
                 historical.m_key,
                 historical.m_value,
                 historical.m_hash.GetHex());
    }

    // Finally, insert the new protocol entry (payload) smart pointer into the m_protocol_entries map.
    m_protocol_entries[payload.m_entry.m_key] = m_protocol_db.find(ctx.m_tx.GetHash())->second;

    return;
}

void ProtocolRegistry::Add(const ContractContext& ctx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    AddDelete(ctx);
}

void ProtocolRegistry::Delete(const ContractContext& ctx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    AddDelete(ctx);
}

void ProtocolRegistry::Revert(const ContractContext& ctx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto payload = ctx->SharePayloadAs<ProtocolEntryPayload>();

    // For protocol entries, both adds and removes will have records to revert in the m_protocol_entries map,
    // and also, if not the first entry for that protocol key, will have a historical record to
    // resurrect.
    LOCK(cs_lock);

    auto entry_to_revert = m_protocol_entries.find(payload->m_entry.m_key);

    if (entry_to_revert == m_protocol_entries.end()) {
        error("%s: The protocol entry for key %s to revert was not found in the protocol entry map.",
              __func__,
              payload->m_entry.m_key);

        // If there is no record in the current m_protocol_entries map, then there is nothing to do here. This
        // should not occur.
        return;
    }

    // If this is not a null hash, then there will be a prior entry to resurrect.
    std::string key = entry_to_revert->second->m_key;
    uint256 resurrect_hash = entry_to_revert->second->m_previous_hash;

    // Revert the ADD or REMOVE action. Unlike the beacons, this is symmetric.
    if (ctx->m_action == ContractAction::ADD || ctx->m_action == ContractAction::REMOVE) {
        // Erase the record from m_protocol_entries.
        if (m_protocol_entries.erase(payload->m_entry.m_key) == 0) {
            error("%s: The protocol entry to erase during a protocol entry revert for key %s was not found.",
                  __func__,
                  key);
            // If the record to revert is not found in the m_protocol_entries map, no point in continuing.
            return;
        }

        // Also erase the record from the db.
        if (!m_protocol_db.erase(ctx.m_tx.GetHash())) {
            error("%s: The db entry to erase during a protocol entry revert for key %s was not found.",
                  __func__,
                  key);

            // Unlike the above we will keep going even if this record is not found, because it is identical to the
            // m_protocol_entries record above. This should not happen, because during contract adds and removes,
            // entries are made simultaneously to the m_protocol_entries and m_protocol_db.
        }

        if (resurrect_hash.IsNull()) {
            return;
        }

        auto resurrect_entry = m_protocol_db.find(resurrect_hash);

        if (resurrect_entry == m_protocol_db.end()) {
            error("%s: The prior entry to resurrect during a protocol entry ADD revert for key %s was not found.",
                  __func__,
                  key);
            return;
        }

        // Resurrect the entry prior to the reverted one. It is safe to use the bracket form here, because of the protection
        // of the logic above. There cannot be any entry in m_protocol_entries with that key value left if we made it here.
        m_protocol_entries[resurrect_entry->second->m_key] = resurrect_entry->second;
    }
}

bool ProtocolRegistry::Validate(const Contract& contract, const CTransaction& tx, int &DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    return ValidateAtHeight(contract, nBestHeight + 1, DoS);
}

bool ProtocolRegistry::BlockValidate(const ContractContext& ctx, int& DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    return ValidateAtHeight(ctx.m_contract, ctx.m_pindex->nHeight, DoS);
}

bool ProtocolRegistry::ValidateAtHeight(const Contract& contract, const int height, int& DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (contract.m_version < 1) {
        return true;
    }

    const auto payload = contract.SharePayloadAs<ProtocolEntryPayload>();

    if (contract.m_version >= 3 && payload->m_version < 2) {
        DoS = 25;
        error("%s: Legacy protocol entry contract in contract v3", __func__);
        return false;
    }

    if (!payload->WellFormed(contract.m_action.Value())) {
        DoS = 25;
        error("%s: Malformed protocol entry contract", __func__);
        return false;
    }

    // Entries accepted before version 15 are not judged again: the rule applies from the height it activates.
    std::string reason;

    if (IsV15Enabled(height)
        && contract.m_action == ContractAction::ADD
        && IsMagnitudeProtocolKey(payload->m_entry.m_key)
        && !CheckMagnitudeEntryValue(payload->m_entry.m_value, reason)) {
        DoS = 25;
        error("%s: Protocol entry %s = %s refused: %s",
              __func__,
              payload->m_entry.m_key,
              payload->m_entry.m_value,
              reason);
        return false;
    }

    if (IsV15Enabled(height)
        && contract.m_action == ContractAction::ADD
        && IsScraperProtocolKey(payload->m_entry.m_key)
        && !CheckScraperEntryValue(payload->m_entry.m_key, payload->m_entry.m_value, reason)) {
        DoS = 25;
        error("%s: Protocol entry %s = %s refused: %s",
              __func__,
              payload->m_entry.m_key,
              payload->m_entry.m_value,
              reason);
        return false;
    }

    return true;
}

int ProtocolRegistry::Initialize()
{
    LOCK(cs_lock);

    int height = m_protocol_db.Initialize(m_protocol_entries,
                                          m_pending_protocol_entries,
                                          m_expired_protocol_entries,
                                          m_protocol_first_entries,
                                          false);

    LogPrint(LogFlags::CONTRACT, "INFO: %s: m_protocol_db size after load: %u", __func__, m_protocol_db.size());
    LogPrint(LogFlags::CONTRACT, "INFO: %s: m_protocol_entries size after load: %u", __func__, m_protocol_entries.size());

    return height;
}

void ProtocolRegistry::SetDBHeight(int& height)
{
    LOCK(cs_lock);

    m_protocol_db.StoreDBHeight(height);
}

int ProtocolRegistry::GetDBHeight()
{
    int height = 0;

    LOCK(cs_lock);

    m_protocol_db.LoadDBHeight(height);

    return height;
}

void ProtocolRegistry::ResetInMemoryOnly()
{
    LOCK(cs_lock);

    m_protocol_entries.clear();
    m_protocol_db.clear_in_memory_only();
}

uint64_t ProtocolRegistry::PassivateDB()
{
    LOCK(cs_lock);

    return m_protocol_db.passivate_db();
}

template<> const std::string ProtocolRegistry::ProtocolEntryDB::KeyType()
{
    return std::string("protocol");
}

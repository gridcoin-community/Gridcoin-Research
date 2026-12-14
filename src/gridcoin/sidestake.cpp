// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "sidestake.h"
#include "chain.h"
#include "node/ui_interface.h"
#include "univalue.h"

//!
//! \brief Model callback bound to the \c RwSettingsUpdated core signal.
//!
void RwSettingsUpdated(GRC::SideStakeRegistry* registry)
{
    LogPrint(BCLog::LogFlags::MISC, "INFO: %s: received RwSettingsUpdated() core signal", __func__);

    registry->LoadLocalSideStakesFromConfig();
}


using namespace GRC;
using LogFlags = BCLog::LogFlags;

namespace {
SideStakeRegistry g_sidestake_entries;
} // anonymous namespace

// -----------------------------------------------------------------------------
// Global Functions
// -----------------------------------------------------------------------------

SideStakeRegistry& GRC::GetSideStakeRegistry()
{
    return g_sidestake_entries;
}

// -----------------------------------------------------------------------------
// Class: Allocation
// -----------------------------------------------------------------------------
Allocation::Allocation()
    : Fraction()
{}

Allocation::Allocation(double allocation)
    : Fraction(static_cast<int64_t>(std::round(allocation * static_cast<double>(10000.0))), static_cast<int64_t>(10000), true)
{}

Allocation::Allocation(const Fraction& f)
    : Fraction(f)
{}

Allocation::Allocation(int64_t numerator, int64_t denominator)
    : Fraction(numerator, denominator)
{}

Allocation::Allocation(int64_t numerator, int64_t denominator, bool simplify)
    : Fraction(numerator, denominator, simplify)
{}

CAmount Allocation::ToCAmount() const
{
    return GetNumerator() / GetDenominator();
}

double Allocation::ToPercent() const
{
    return ToDouble() * 100.0;
}

Allocation Allocation::operator+(const Allocation& rhs) const
{
    return static_cast<Allocation>(Fraction::operator+(rhs));
}

Allocation Allocation::operator+(int64_t rhs) const
{
    return static_cast<Allocation>(Fraction::operator+(rhs));
}

Allocation Allocation::operator-(const Allocation& rhs) const
{
    return static_cast<Allocation>(Fraction::operator-(rhs));
}

Allocation Allocation::operator-(int64_t rhs) const
{
    return static_cast<Allocation>(Fraction::operator-(rhs));
}

Allocation Allocation::operator*(const Allocation& rhs) const
{
    return static_cast<Allocation>(Fraction::operator*(rhs));
}

Allocation Allocation::operator*(int64_t rhs) const
{
    return static_cast<Allocation>(Fraction::operator*(rhs));
}

Allocation Allocation::operator/(const Allocation& rhs) const
{
    return static_cast<Allocation>(Fraction::operator/(rhs));
}

Allocation Allocation::operator/(int64_t rhs) const
{
    return static_cast<Allocation>(Fraction::operator/(rhs));
}

Allocation& Allocation::operator+=(const Allocation& rhs)
{
    Fraction::operator+=(rhs);
    return *this;
}

Allocation& Allocation::operator+=(int64_t rhs)
{
    Fraction::operator+=(rhs);
    return *this;
}

Allocation& Allocation::operator-=(const Allocation& rhs)
{
    Fraction::operator-=(rhs);
    return *this;
}

Allocation& Allocation::operator-=(int64_t rhs)
{
    Fraction::operator-=(rhs);
    return *this;
}

Allocation& Allocation::operator*=(const Allocation& rhs)
{
    Fraction::operator*=(rhs);
    return *this;
}

Allocation& Allocation::operator*=(int64_t rhs)
{
    Fraction::operator*=(rhs);
    return *this;
}

Allocation& Allocation::operator/=(const Allocation& rhs)
{
    Fraction::operator/=(rhs);
    return *this;
}

Allocation& Allocation::operator/=(int64_t rhs)
{
    Fraction::operator/=(rhs);
    return *this;
}

bool Allocation::operator==(const Allocation& rhs) const
{
    return Fraction::operator==(rhs);
}

bool Allocation::operator!=(const Allocation& rhs) const
{
    return Fraction::operator!=(rhs);
}

bool Allocation::operator<=(const Allocation& rhs) const
{
    return Fraction::operator<=(rhs);
}

bool Allocation::operator>=(const Allocation& rhs) const
{
    return Fraction::operator>=(rhs);
}

bool Allocation::operator<(const Allocation& rhs) const
{
    return Fraction::operator<(rhs);
}

bool Allocation::operator>(const Allocation& rhs) const
{
    return Fraction::operator>(rhs);
}

bool Allocation::operator==(int64_t rhs) const
{
    return Fraction::operator==(rhs);
}

bool Allocation::operator!=(int64_t rhs) const
{
    return Fraction::operator!=(rhs);
}

bool Allocation::operator<=(int64_t rhs) const
{
    return Fraction::operator<=(rhs);
}

bool Allocation::operator>=(int64_t rhs) const
{
    return Fraction::operator>=(rhs);
}

bool Allocation::operator<(int64_t rhs) const
{
    return Fraction::operator<(rhs);
}

bool Allocation::operator>(int64_t rhs) const
{
    return Fraction::operator>(rhs);
}

// -----------------------------------------------------------------------------
// Class: LocalSideStake
// -----------------------------------------------------------------------------
LocalSideStake::LocalSideStake()
    : m_destination()
      , m_allocation()
      , m_description()
      , m_status(LocalSideStakeStatus::UNKNOWN)
      , m_start_time(0)
      , m_end_time(0)
      , m_is_remainder(false)
{}

LocalSideStake::LocalSideStake(CTxDestination destination, Allocation allocation, std::string description)
    : m_destination(destination)
      , m_allocation(allocation)
      , m_description(description)
      , m_status(LocalSideStakeStatus::UNKNOWN)
      , m_start_time(0)
      , m_end_time(0)
      , m_is_remainder(false)
{}

LocalSideStake::LocalSideStake(CTxDestination destination,
                               Allocation allocation,
                               std::string description,
                               LocalSideStakeStatus status)
    : m_destination(destination)
      , m_allocation(allocation)
      , m_description(description)
      , m_status(status)
      , m_start_time(0)
      , m_end_time(0)
      , m_is_remainder(false)
{}

LocalSideStake::LocalSideStake(CTxDestination destination,
                               Allocation allocation,
                               std::string description,
                               LocalSideStakeStatus status,
                               int64_t start_time,
                               int64_t end_time,
                               bool is_remainder)
    : m_destination(destination)
      , m_allocation(allocation)
      , m_description(description)
      , m_status(status)
      , m_start_time(start_time)
      , m_end_time(end_time)
      , m_is_remainder(is_remainder)
{}

bool LocalSideStake::ActiveAt(int64_t block_time) const
{
    if (m_start_time != 0 && block_time < m_start_time) {
        return false;
    }

    if (m_end_time != 0 && block_time > m_end_time) {
        return false;
    }

    return true;
}

bool LocalSideStake::UsesNewFeatures() const
{
    return m_is_remainder || m_start_time != 0 || m_end_time != 0;
}

bool LocalSideStake::WellFormed() const
{
    return IsValidDestination(m_destination) && m_allocation >= 0 && m_allocation <= 1;
}

std::string LocalSideStake::StatusToString() const
{
    return StatusToString(m_status.Value());
}

std::string LocalSideStake::StatusToString(const LocalSideStakeStatus& status, const bool& translated) const
{
    if (translated) {
        switch(status) {
        case LocalSideStakeStatus::UNKNOWN:         return _("Unknown");
        case LocalSideStakeStatus::ACTIVE:          return _("Active");
        case LocalSideStakeStatus::INACTIVE:        return _("Inactive");
        case LocalSideStakeStatus::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    } else {
        // The untranslated versions are really meant to serve as the string equivalent of the enum values.
        switch(status) {
        case LocalSideStakeStatus::UNKNOWN:         return "Unknown";
        case LocalSideStakeStatus::ACTIVE:          return "Active";
        case LocalSideStakeStatus::INACTIVE:        return "Inactive";
        case LocalSideStakeStatus::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    }

           // This will never be reached. Put it in anyway to prevent control reaches end of non-void function warning
           // from some compiler versions.
    return std::string{};
}

bool LocalSideStake::operator==(LocalSideStake b)
{
    bool result = true;

    result &= (m_destination == b.m_destination);
    result &= (m_allocation == b.m_allocation);
    result &= (m_description == b.m_description);
    result &= (m_status == b.m_status);
    result &= (m_start_time == b.m_start_time);
    result &= (m_end_time == b.m_end_time);
    result &= (m_is_remainder == b.m_is_remainder);

    return result;
}

bool LocalSideStake::operator!=(LocalSideStake b)
{
    return !(*this == b);
}

// -----------------------------------------------------------------------------
// Class: MandatorySideStake
// -----------------------------------------------------------------------------
MandatorySideStake::MandatorySideStake()
    : m_destination()
      , m_allocation()
      , m_description()
      , m_timestamp(0)
      , m_hash()
      , m_previous_hash()
      , m_status(MandatorySideStakeStatus::UNKNOWN)
{}

MandatorySideStake::MandatorySideStake(CTxDestination destination, Allocation allocation, std::string description)
    : m_destination(destination)
      , m_allocation(allocation)
      , m_description(description)
      , m_timestamp(0)
      , m_hash()
      , m_previous_hash()
      , m_status(MandatorySideStakeStatus::UNKNOWN)
{}

MandatorySideStake::MandatorySideStake(CTxDestination destination,
                                       Allocation allocation,
                                       std::string description,
                                       int64_t timestamp,
                                       uint256 hash,
                                       MandatorySideStakeStatus status)
    : m_destination(destination)
      , m_allocation(allocation)
      , m_description(description)
      , m_timestamp(timestamp)
      , m_hash(hash)
      , m_previous_hash()
      , m_status(status)
{}

bool MandatorySideStake::WellFormed() const
{
    return IsValidDestination(m_destination) && m_allocation >= 0 && m_allocation <= 1;
}

CTxDestination MandatorySideStake::Key() const
{
    return m_destination;
}

std::pair<std::string, std::string> MandatorySideStake::KeyValueToString() const
{
    return std::make_pair(EncodeDestination(m_destination), StatusToString());
}

std::string MandatorySideStake::StatusToString() const
{
    return StatusToString(m_status.Value());
}

std::string MandatorySideStake::StatusToString(const MandatorySideStakeStatus& status, const bool& translated) const
{
    if (translated) {
        switch(status) {
        case MandatorySideStakeStatus::UNKNOWN:         return _("Unknown");
        case MandatorySideStakeStatus::DELETED:         return _("Deleted");
        case MandatorySideStakeStatus::MANDATORY:       return _("Mandatory");
        case MandatorySideStakeStatus::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    } else {
        // The untranslated versions are really meant to serve as the string equivalent of the enum values.
        switch(status) {
        case MandatorySideStakeStatus::UNKNOWN:         return "Unknown";
        case MandatorySideStakeStatus::DELETED:         return "Deleted";
        case MandatorySideStakeStatus::MANDATORY:       return "Mandatory";
        case MandatorySideStakeStatus::OUT_OF_BOUND:    break;
        }

        assert(false); // Suppress warning
    }

           // This will never be reached. Put it in anyway to prevent control reaches end of non-void function warning
           // from some compiler versions.
    return std::string{};
}

bool MandatorySideStake::operator==(MandatorySideStake b)
{
    bool result = true;

    result &= (m_destination == b.m_destination);
    result &= (m_allocation == b.m_allocation);
    result &= (m_description == b.m_description);
    result &= (m_timestamp == b.m_timestamp);
    result &= (m_hash == b.m_hash);
    result &= (m_previous_hash == b.m_previous_hash);
    result &= (m_status == b.m_status);

    return result;
}

bool MandatorySideStake::operator!=(MandatorySideStake b)
{
    return !(*this == b);
}

// -----------------------------------------------------------------------------
// Class: SideStake
// -----------------------------------------------------------------------------
SideStake::SideStake()
    : m_local_sidestake_ptr(nullptr)
      , m_mandatory_sidestake_ptr(nullptr)
      , m_type(Type::UNKNOWN)
{}

SideStake::SideStake(LocalSideStake_ptr sidestake_ptr)
    : m_local_sidestake_ptr(sidestake_ptr)
      , m_mandatory_sidestake_ptr(nullptr)
      , m_type(Type::LOCAL)
{}

SideStake::SideStake(MandatorySideStake_ptr sidestake_ptr)
    : m_local_sidestake_ptr(nullptr)
      , m_mandatory_sidestake_ptr(sidestake_ptr)
      , m_type(Type::MANDATORY)
{}

bool SideStake::IsMandatory() const
{
    return (m_type == Type::MANDATORY) ? true : false;
}

CTxDestination SideStake::GetDestination() const
{
    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_destination;
    } else if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_destination;
    }

    return CNoDestination();
}

Allocation SideStake::GetAllocation() const
{
    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_allocation;
    } else if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_allocation;
    }

    return Allocation(Fraction());
}

std::string SideStake::GetDescription() const
{
    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_description;
    } else if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_description;
    }

    return std::string {};
}

int64_t SideStake::GetTimeStamp() const
{
    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_timestamp;
    }

    return int64_t {0};
}

int64_t SideStake::GetStartTime() const
{
    if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_start_time;
    }

    return int64_t {0};
}

int64_t SideStake::GetEndTime() const
{
    if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_end_time;
    }

    return int64_t {0};
}

bool SideStake::GetIsRemainder() const
{
    if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_is_remainder;
    }

    return false;
}

bool SideStake::ActiveAt(int64_t block_time) const
{
    if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->ActiveAt(block_time);
    }

    // Mandatory entries carry no window; the shared reward rules decide their fate.
    return true;
}

uint256 SideStake::GetHash() const
{
    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_hash;
    }

    return uint256 {};
}

uint256 SideStake::GetPreviousHash() const
{
    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_previous_hash;
    }

    return uint256 {};
}

SideStake::Status SideStake::GetStatus() const
{
    // For trivial initializer case
    if (m_mandatory_sidestake_ptr == nullptr && m_local_sidestake_ptr == nullptr) {
        return {};
    }

    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->m_status;
    } else if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr) {
        return m_local_sidestake_ptr->m_status;
    }

    return {};
}

std::string SideStake::StatusToString() const
{
    // For trivial initializer case
    if (m_mandatory_sidestake_ptr == nullptr && m_local_sidestake_ptr == nullptr) {
        return {};
    }

    if (m_type == Type::MANDATORY && m_mandatory_sidestake_ptr != nullptr) {
        return m_mandatory_sidestake_ptr->StatusToString();
    } else if (m_type == Type::LOCAL && m_local_sidestake_ptr != nullptr){
        return m_local_sidestake_ptr->StatusToString();
    }

    return std::string {};
}

// -----------------------------------------------------------------------------
// Class: SideStakePayload
// -----------------------------------------------------------------------------

constexpr uint32_t SideStakePayload::CURRENT_VERSION; // For clang

SideStakePayload::SideStakePayload(uint32_t version)
    : IContractPayload()
      , m_version(version)
{
}

SideStakePayload::SideStakePayload(const uint32_t version,
                                   CTxDestination destination,
                                   Allocation allocation,
                                   std::string description,
                                   MandatorySideStake::MandatorySideStakeStatus status)
    : IContractPayload()
      , m_version(version)
      , m_entry(MandatorySideStake(destination, allocation, description, 0, uint256{}, status))
{
}

SideStakePayload::SideStakePayload(const uint32_t version, MandatorySideStake entry)
    : IContractPayload()
      , m_version(version)
      , m_entry(std::move(entry))
{
}

SideStakePayload::SideStakePayload(MandatorySideStake entry)
    : SideStakePayload(CURRENT_VERSION, std::move(entry))
{
}

// -----------------------------------------------------------------------------
// Class: SideStakeRegistry
// -----------------------------------------------------------------------------
const std::vector<SideStake_ptr> SideStakeRegistry::SideStakeEntries() const
{
    std::vector<SideStake_ptr> sidestakes;

    LOCK(cs_lock);

    for (const auto& entry : m_mandatory_sidestake_entries) {
        sidestakes.push_back(std::make_shared<SideStake>(entry.second));
    }

    for (const auto& entry : m_local_sidestake_entries) {
        sidestakes.push_back(std::make_shared<SideStake>(entry.second));
    }

    return sidestakes;
}

const std::vector<SideStake_ptr> SideStakeRegistry::ActiveSideStakeEntries(const SideStake::FilterFlag& filter,
                                                                           const bool& include_zero_alloc) const
{
    std::vector<SideStake_ptr> sidestakes;
    Allocation allocation_sum;

    // Note that LoadLocalSideStakesFromConfig is called upon a receipt of the core signal RwSettingsUpdated, which
    // occurs immediately after the settings r-w file is updated.

    // The loops below prevent sidestakes from being added that cause a total allocation above 1.0 (100%).
    //
    // WHY THE CEILING IS APPLIED ON READ AS WELL AS ON WRITE.
    //
    // An over-100% total is a user MISTAKE, not a configuration anyone would want.
    // Nothing here treats it as normal; the point is that it must be handled
    // gracefully rather than trusted away, because local sidestakes have two entry
    // points and only one of them is ours to validate:
    //
    //   1. The GUI sidestake table (and the interface commands behind it), which
    //      rejects an edit at write time if it would push the total over 100%.
    //   2. -sidestakeaddresses / -sidestakeallocations in gridcoinresearch.conf,
    //      hand-edited, and still common among long-time users. The node does not
    //      own that file's sidestake content: local sidestake edits are written to
    //      the r-w settings file, never back into the .conf, so a hand-edited
    //      mistake there can only be complained about and coped with, never
    //      corrected in place. (The node does rewrite the .conf for unrelated
    //      maintenance -- GRC::CleanConfig, CreateNewConfigFile -- but never to
    //      normalise sidestake allocations.)
    //
    // Entry point 2 is handled where it is read: LoadLocalSideStakesFromConfig()
    // accumulates as it parses, and on crossing 100% it logs
    // "allocation percentage over 100 percent, ending sidestake allocations" and
    // stops, so the offending entries never reach the registry. That WARN is the
    // early alert -- deliberately at load rather than at the first kernel found.
    //
    // This loop is the same rule applied again at the point of USE, and it is not
    // redundant: entries can reach the registry without going through the config
    // parse (the UI path, and any future producer), so the check has to exist
    // where the entries are consumed too. Everything that matters comes through
    // here -- miner.cpp (staking) and consensus/block_rewards.cpp (validation) --
    // so what is APPLIED is bounded regardless of what is STORED.
    // SplitCoinStakeOutput repeats it once more at coinstake construction.
    //
    // Consequences worth stating plainly, because they can look like bugs:
    //
    //   * Suppression, not rejection: once the running total would exceed the
    //     limit, the remaining sidestakes are simply not applied. They stay in the
    //     registry and reappear if an earlier entry is reduced or removed.
    //   * A stored total above 100% should not arise from any current path, since
    //     both entry points stop at the ceiling. If one is ever observed, this
    //     clamp is what keeps it from being paid out -- treat it as a bug upstream
    //     of here, not as a reason to weaken this loop.
    //   * The GUI's <=100% check is therefore a user-facing guard -- it stops
    //     someone creating an entry that would be silently suppressed at staking
    //     time -- and not the thing that makes over-allocation safe.
    //
    // Which entries get suppressed is map order (destination-keyed), not priority
    // order.

    LOCK(cs_lock);

    if (filter & SideStake::FilterFlag::MANDATORY) {
        for (const auto& entry : m_mandatory_sidestake_entries)
        {
            if (entry.second->m_status == MandatorySideStake::MandatorySideStakeStatus::MANDATORY
                && allocation_sum + entry.second->m_allocation <= Params().GetConsensus().MaxMandatorySideStakeTotalAlloc) {
                if ((include_zero_alloc && entry.second->m_allocation == 0) || entry.second->m_allocation > 0) {
                    sidestakes.push_back(std::make_shared<SideStake>(entry.second));
                    allocation_sum += entry.second->m_allocation;
                }
            }
        }
    }

    if (filter & SideStake::FilterFlag::LOCAL) {
        // Followed by local active sidestakes if sidestaking is enabled. Note that mandatory sidestaking cannot be disabled.
        bool fEnableSideStaking = gArgs.GetBoolArg("-enablesidestaking");

        if (fEnableSideStaking) {
            LogPrint(BCLog::LogFlags::MINER, "INFO: %s: fEnableSideStaking = %u", __func__, fEnableSideStaking);

            for (const auto& entry : m_local_sidestake_entries)
            {
                if (entry.second->m_status == LocalSideStake::LocalSideStakeStatus::ACTIVE
                    && allocation_sum + entry.second->m_allocation <= 1) {
                    // A remainder rule stores allocation 0 by design (the value is
                    // computed per block at stake time), so it is admitted regardless
                    // of include_zero_alloc. Adding its 0 to allocation_sum is a no-op.
                    if (entry.second->m_is_remainder
                        || (include_zero_alloc && entry.second->m_allocation == 0)
                        || entry.second->m_allocation > 0) {
                        sidestakes.push_back(std::make_shared<SideStake>(entry.second));
                        allocation_sum += entry.second->m_allocation;
                    }
                }
            }
        }
    }

    return sidestakes;
}

std::vector<SideStake_ptr> SideStakeRegistry::Try(const CTxDestination& key, const SideStake::FilterFlag& filter) const
{
    LOCK(cs_lock);

    std::vector<SideStake_ptr> result;

    if (filter & SideStake::FilterFlag::MANDATORY) {
        const auto mandatory_entry = m_mandatory_sidestake_entries.find(key);

        if (mandatory_entry != m_mandatory_sidestake_entries.end()) {
            result.push_back(std::make_shared<SideStake>(mandatory_entry->second));
        }
    }

    if (filter & SideStake::FilterFlag::LOCAL) {
        const auto local_entry = m_local_sidestake_entries.find(key);

        if (local_entry != m_local_sidestake_entries.end()) {
            result.push_back(std::make_shared<SideStake>(local_entry->second));
        }
    }

    return result;
}

std::vector<SideStake_ptr> SideStakeRegistry::TryActive(const CTxDestination& key, const SideStake::FilterFlag& filter) const
{
    LOCK(cs_lock);

    std::vector<SideStake_ptr> result;

    for (const auto& iter : Try(key, filter)) {
        if (iter->IsMandatory()) {
            if (std::get<MandatorySideStake::Status>(iter->GetStatus()) == MandatorySideStake::MandatorySideStakeStatus::MANDATORY) {
                result.push_back(iter);
            }
        } else {
            if (std::get<LocalSideStake::Status>(iter->GetStatus()) == LocalSideStake::LocalSideStakeStatus::ACTIVE) {
                result.push_back(iter);
            }
        }
    }

    return result;
}

void SideStakeRegistry::Reset() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    LOCK(cs_lock);

    m_mandatory_sidestake_entries.clear();
    m_sidestake_db.clear();
}

void SideStakeRegistry::AddDelete(const ContractContext& ctx)
{
    // Poor man's mock. This is to prevent the tests from polluting the LevelDB database
    int height = -1;

    if (ctx.m_pindex)
    {
        height = ctx.m_pindex->nHeight;
    }

    SideStakePayload payload = ctx->CopyPayloadAs<SideStakePayload>();

    // Fill this in from the transaction context because these are not done during payload
    // initialization.
    payload.m_entry.m_hash = ctx.m_tx.GetHash();
    payload.m_entry.m_timestamp = ctx.m_tx.nTime;

    // Ensure status is DELETED if the contract action was REMOVE, regardless of what was actually
    // specified.
    if (ctx->m_action == ContractAction::REMOVE) {
        payload.m_entry.m_status = MandatorySideStake::MandatorySideStakeStatus::DELETED;
    }

    LOCK(cs_lock);

    auto sidestake_entry_pair_iter = m_mandatory_sidestake_entries.find(payload.m_entry.m_destination);

    MandatorySideStake_ptr current_sidestake_entry_ptr = nullptr;

    // Is there an existing SideStake entry in the map?
    bool current_sidestake_entry_present = (sidestake_entry_pair_iter != m_mandatory_sidestake_entries.end());

    // If so, then get a smart pointer to it.
    if (current_sidestake_entry_present) {
        current_sidestake_entry_ptr = sidestake_entry_pair_iter->second;

    // Set the payload m_entry's prev entry ctx hash = to the existing entry's hash.
        payload.m_entry.m_previous_hash = current_sidestake_entry_ptr->m_hash;
    } else { // Original entry for this SideStake entry key
        payload.m_entry.m_previous_hash = uint256 {};
    }

    LogPrint(LogFlags::CONTRACT, "INFO: %s: SideStake entry add/delete: contract m_version = %u, payload "
                                 "m_version = %u, address = %s, allocation = %f, m_timestamp = %" PRId64 ", "
                                 "m_hash = %s, m_previous_hash = %s, m_status = %s",
             __func__,
             ctx->m_version,
             payload.m_version,
             EncodeDestination(payload.m_entry.m_destination),
             payload.m_entry.m_allocation.ToPercent(),
             payload.m_entry.m_timestamp,
             payload.m_entry.m_hash.ToString(),
             payload.m_entry.m_previous_hash.ToString(),
             payload.m_entry.StatusToString()
             );

    MandatorySideStake& historical = payload.m_entry;

    if (!m_sidestake_db.insert(ctx.m_tx.GetHash(), height, historical))
    {
        LogPrint(LogFlags::CONTRACT, "INFO: %s: In recording of the SideStake entry for key %s, value %f, hash %s, "
                                     "the SideStake entry db record already exists. This can be expected on a restart "
                                     "of the wallet to ensure multiple contracts in the same block get stored/replayed.",
                 __func__,
                 EncodeDestination(historical.m_destination),
                 historical.m_allocation.ToPercent(),
                 historical.m_hash.GetHex());
    }

    // Finally, insert the new SideStake entry (payload) smart pointer into the m_sidestake_entries map.
    m_mandatory_sidestake_entries[payload.m_entry.m_destination] = m_sidestake_db.find(ctx.m_tx.GetHash())->second;

    // A mandatory (contract) sidestake entry changed; nudge the GUI table with a
    // payload-free refetch trigger. The only subscriber marshals to the GUI
    // thread, so emitting under cs_lock is safe (see ui_interface.h).
    uiInterface.MandatorySideStakeChanged();

    return;
}

void SideStakeRegistry::Add(const ContractContext& ctx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    AddDelete(ctx);
}

void SideStakeRegistry::Delete(const ContractContext& ctx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    AddDelete(ctx);
}

void SideStakeRegistry::NonContractAdd(const LocalSideStake& sidestake, const bool& save_to_file)
{
    LOCK(cs_lock);

    // Using this form of insert because we want the latest record with the same key to override any previous one.
    m_local_sidestake_entries[sidestake.m_destination] = std::make_shared<LocalSideStake>(sidestake);

    ++m_local_sidestake_revision;

    if (save_to_file) {
        SaveLocalSideStakesToConfig();
    }
}

bool SideStakeRegistry::NonContractSetAllocation(const CTxDestination& destination,
                                                 const Allocation& allocation,
                                                 const bool& save_to_file)
{
    LOCK(cs_lock);

    auto iter = m_local_sidestake_entries.find(destination);

    if (iter == m_local_sidestake_entries.end()) {
        return false;
    }

    // Read the fields we are NOT changing under the same lock as the write, so a
    // concurrent config reload cannot be undone by them. Replace the shared_ptr
    // rather than mutating in place, matching NonContractAdd: existing readers
    // holding a copy keep observing a consistent entry.
    const LocalSideStake& current = *iter->second;

    iter->second = std::make_shared<LocalSideStake>(destination,
                                                    allocation,
                                                    current.m_description,
                                                    current.m_status.Value(),
                                                    current.m_start_time,
                                                    current.m_end_time,
                                                    current.m_is_remainder);

    ++m_local_sidestake_revision;

    if (save_to_file) {
        SaveLocalSideStakesToConfig();
    }

    return true;
}

bool SideStakeRegistry::NonContractSetDescription(const CTxDestination& destination,
                                                  const std::string& description,
                                                  const bool& save_to_file)
{
    LOCK(cs_lock);

    auto iter = m_local_sidestake_entries.find(destination);

    if (iter == m_local_sidestake_entries.end()) {
        return false;
    }

    // See NonContractSetAllocation: allocation and status are read under the same
    // lock as the write, so editing a description cannot revert them.
    const LocalSideStake& current = *iter->second;

    iter->second = std::make_shared<LocalSideStake>(destination,
                                                    current.m_allocation,
                                                    description,
                                                    current.m_status.Value(),
                                                    current.m_start_time,
                                                    current.m_end_time,
                                                    current.m_is_remainder);


    ++m_local_sidestake_revision;

    if (save_to_file) {
        SaveLocalSideStakesToConfig();
    }

    return true;
}

bool SideStakeRegistry::NonContractSetWindow(const CTxDestination& destination,
                                             int64_t start_time,
                                             int64_t end_time,
                                             const bool& save_to_file)
{
    LOCK(cs_lock);

    auto iter = m_local_sidestake_entries.find(destination);

    if (iter == m_local_sidestake_entries.end()) {
        return false;
    }

    // See NonContractSetAllocation: the surviving fields are read under the same
    // lock as the write, so editing the window cannot revert them.
    const LocalSideStake& current = *iter->second;

    iter->second = std::make_shared<LocalSideStake>(destination,
                                                    current.m_allocation,
                                                    current.m_description,
                                                    current.m_status.Value(),
                                                    start_time,
                                                    end_time,
                                                    current.m_is_remainder);

    ++m_local_sidestake_revision;

    if (save_to_file) {
        SaveLocalSideStakesToConfig();
    }

    return true;
}

SideStakeRegistry::RemainderSetResult
SideStakeRegistry::NonContractSetRemainder(const CTxDestination& destination,
                                           bool is_remainder,
                                           const bool& save_to_file)
{
    LOCK(cs_lock);

    auto iter = m_local_sidestake_entries.find(destination);

    if (iter == m_local_sidestake_entries.end()) {
        return RemainderSetResult::NOT_FOUND;
    }

    // The uniqueness check lives in this critical section rather than in each
    // caller: two edit transactions that checked first and wrote after would both
    // see no remainder and commit two catch-all rules — a state the settings file
    // cannot round-trip, because the loader keeps one of them. cs_lock is
    // recursive, so re-entering HasRemainderRule() from here is safe.
    if (is_remainder && HasRemainderRule(&destination)) {
        return RemainderSetResult::DUPLICATE;
    }

    // See NonContractSetAllocation: the surviving fields are read under the same
    // lock as the write, so toggling the remainder flag cannot revert them. A
    // remainder carries no percentage by definition: setting the flag stores 0.
    const LocalSideStake& current = *iter->second;

    iter->second = std::make_shared<LocalSideStake>(destination,
                                                    is_remainder ? Allocation(0.0)
                                                                 : current.m_allocation,
                                                    current.m_description,
                                                    current.m_status.Value(),
                                                    current.m_start_time,
                                                    current.m_end_time,
                                                    is_remainder);

    ++m_local_sidestake_revision;

    if (save_to_file) {
        SaveLocalSideStakesToConfig();
    }

    return RemainderSetResult::OK;
}

bool SideStakeRegistry::HasRemainderRule(const CTxDestination* exclude) const
{
    LOCK(cs_lock);

    for (const auto& entry : m_local_sidestake_entries) {
        if (exclude != nullptr && entry.first == *exclude) {
            continue;
        }

        if (entry.second->m_is_remainder
            && entry.second->m_status == LocalSideStake::LocalSideStakeStatus::ACTIVE) {
            return true;
        }
    }

    return false;
}

void SideStakeRegistry::NonContractDelete(const CTxDestination& destination, const bool& save_to_file)
{
    LOCK(cs_lock);

    auto sidestake_entry_pair_iter = m_local_sidestake_entries.find(destination);

    if (sidestake_entry_pair_iter != m_local_sidestake_entries.end()) {
        m_local_sidestake_entries.erase(sidestake_entry_pair_iter);

        ++m_local_sidestake_revision;
    }

    if (save_to_file) {
        SaveLocalSideStakesToConfig();
    }
}

void SideStakeRegistry::Revert(const ContractContext& ctx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto payload = ctx->SharePayloadAs<SideStakePayload>();

    // For SideStake entries, both adds and removes will have records to revert in the m_sidestake_entries map,
    // and also, if not the first entry for that SideStake key, will have a historical record to
    // resurrect.
    LOCK(cs_lock);

    auto entry_to_revert = m_mandatory_sidestake_entries.find(payload->m_entry.m_destination);

    if (entry_to_revert == m_mandatory_sidestake_entries.end()) {
        error("%s: The SideStake entry for key %s to revert was not found in the SideStake entry map.",
              __func__,
              EncodeDestination(payload->m_entry.m_destination));

        // If there is no record in the current m_sidestake_entries map, then there is nothing to do here. This
        // should not occur.
        return;
    }

           // If this is not a null hash, then there will be a prior entry to resurrect.
    CTxDestination key = entry_to_revert->second->m_destination;
    uint256 resurrect_hash = entry_to_revert->second->m_previous_hash;

           // Revert the ADD or REMOVE action. Unlike the beacons, this is symmetric.
    if (ctx->m_action == ContractAction::ADD || ctx->m_action == ContractAction::REMOVE) {
        // Erase the record from m_sidestake_entries.
        if (m_mandatory_sidestake_entries.erase(payload->m_entry.m_destination) == 0) {
            error("%s: The SideStake entry to erase during a SideStake entry revert for key %s was not found.",
                  __func__,
                  EncodeDestination(key));
            // If the record to revert is not found in the m_sidestake_entries map, no point in continuing.
            return;
        }

        // A mandatory sidestake entry was reverted (reorg); nudge the GUI table.
        // The queued refetch runs after this Revert completes, so it observes the
        // final state (including any resurrected prior entry below).
        uiInterface.MandatorySideStakeChanged();

               // Also erase the record from the db.
        if (!m_sidestake_db.erase(ctx.m_tx.GetHash())) {
            error("%s: The db entry to erase during a SideStake entry revert for key %s was not found.",
                  __func__,
                  EncodeDestination(key));

            // Unlike the above we will keep going even if this record is not found, because it is identical to the
            // m_sidestake_entries record above. This should not happen, because during contract adds and removes,
            // entries are made simultaneously to the m_sidestake_entries and m_sidestake_db.
        }

        if (resurrect_hash.IsNull()) {
            return;
        }

        auto resurrect_entry = m_sidestake_db.find(resurrect_hash);

        if (resurrect_entry == m_sidestake_db.end()) {
            error("%s: The prior entry to resurrect during a SideStake entry ADD revert for key %s was not found.",
                  __func__,
                  EncodeDestination(key));
            return;
        }

        // Resurrect the entry prior to the reverted one. It is safe to use the bracket form here, because of the protection
        // of the logic above. There cannot be any entry in m_sidestake_entries with that key value left if we made it here.
        m_mandatory_sidestake_entries[resurrect_entry->second->m_destination] = resurrect_entry->second;
    }
}

bool SideStakeRegistry::Validate(const Contract& contract, const CTransaction& tx, int &DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    return ValidateAtHeight(contract, nBestHeight + 1, DoS);
}

bool SideStakeRegistry::ValidateAtHeight(const Contract& contract, const int height, int& DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto payload = contract.SharePayloadAs<SideStakePayload>();

    if (contract.m_version < 3) {
        DoS = 25;
        error("%s: Sidestake entries only valid in contract v3 and above", __func__);
        return false;
    }

    if (!payload->WellFormed(contract.m_action.Value())) {
        DoS = 25;
        error("%s: Malformed SideStake entry contract", __func__);
        return false;
    }

    Allocation allocation = payload->m_entry.m_allocation;

    // From version 15 a new mandatory allocation must be positive and in basis points: its reduced denominator
    // divides 10000, which is what Allocation(double) builds and what the addition fast paths are tuned for. The reduction
    // is computed from the pair, because the simplified flag is carried as the wire delivered it. Entries accepted
    // before version 15 are not judged again.
    if (IsV15Enabled(height) && contract.m_action == ContractAction::ADD) {
        const Fraction reduced(allocation.GetNumerator(), allocation.GetDenominator(), true);

        if (!reduced.IsPositive() || 10000 % reduced.GetDenominator() != 0) {
            DoS = 25;
            error("%s: Mandatory sidestake allocation %s refused: it must be positive and in basis points",
                  __func__,
                  reduced.ToString());
            return false;
        }
    }

    // Contracts that would result in a total active mandatory sidestake allocation greater than the maximum allowed by consensus
    // protocol must be rejected. Note that this is not a perfect validation, because there could be more than one sidestake
    // contract transaction in the memory pool, and this is using already committed sidestake contracts (i.e. in blocks already
    // accepted) as a basis.
    //
    // Before version 15 the contract's allocation is added to the active total whatever the action or destination, so an
    // ADD that changes a destination's allocation counted the old one too, and a REMOVE that carried its allocation counted
    // it twice. From version 15 an ADD is judged on the total it would leave, with its destination's current allocation
    // replaced, and a REMOVE, which cannot raise the total, is not judged on it.
    const Allocation max_total = Params().GetConsensus().MaxMandatorySideStakeTotalAlloc;

    if (!IsV15Enabled(height)) {
        if (GetMandatoryAllocationsTotal() + allocation > max_total) {
            DoS = 25;
            return false;
        }
    } else if (contract.m_action == ContractAction::ADD
               && GetMandatoryAllocationsTotalExcept(payload->m_entry.m_destination) + allocation > max_total) {
        DoS = 25;
        error("%s: Mandatory sidestake allocation %s would raise the total above %s",
              __func__,
              allocation.ToString(),
              max_total.ToString());
        return false;
    }

    return true;
}

bool SideStakeRegistry::BlockValidate(const ContractContext& ctx, int& DoS) const EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const int height = ctx.m_pindex->nHeight;

    return (IsV13Enabled(height) && ValidateAtHeight(ctx.m_contract, height, DoS));
}

int SideStakeRegistry::Initialize()
{
    LOCK(cs_lock);

    int height = m_sidestake_db.Initialize(m_mandatory_sidestake_entries,
                                           m_pending_sidestake_entries,
                                           m_expired_sidestake_entries,
                                           m_sidestake_first_entries,
                                           false);

    SubscribeToCoreSignals();

    LogPrint(LogFlags::CONTRACT, "INFO: %s: m_sidestake_db size after load: %u", __func__, m_sidestake_db.size());
    LogPrint(LogFlags::CONTRACT, "INFO: %s: m_sidestake_entries size after load: %u", __func__, m_mandatory_sidestake_entries.size());

    // Add the local sidestakes specified in the config file(s) to the local sidestakes map.
    LoadLocalSideStakesFromConfig();

    LogLocalSideStakes();

    m_local_entry_already_saved_to_config.store(false, std::memory_order_relaxed);

    return height;
}

void SideStakeRegistry::SetDBHeight(int& height)
{
    LOCK(cs_lock);

    m_sidestake_db.StoreDBHeight(height);
}

int SideStakeRegistry::GetDBHeight()
{
    int height = 0;

    LOCK(cs_lock);

    m_sidestake_db.LoadDBHeight(height);

    return height;
}

void SideStakeRegistry::ResetInMemoryOnly()
{
    LOCK(cs_lock);

    m_local_sidestake_entries.clear();
    m_mandatory_sidestake_entries.clear();
    m_sidestake_db.clear_in_memory_only();

    ++m_local_sidestake_revision;
}

uint64_t SideStakeRegistry::PassivateDB()
{
    LOCK(cs_lock);

    return m_sidestake_db.passivate_db();
}

uint64_t SideStakeRegistry::GetLocalSideStakeRevision() const
{
    // Lock-free read of the monotonic revision. Each LOCAL mutation bumps it
    // while holding cs_lock, so a reader here observes a value that is at least
    // as new as any mutation ordered before this load (design §4.4). Callers that
    // need a revision consistent with a snapshot read the revision BEFORE the
    // snapshot, so an interleaving mutation only makes the revision
    // conservatively low (an extra refetch), never stale.
    return m_local_sidestake_revision.load();
}

namespace {
//!
//! \brief One locally configured sidestake rule as read from the settings channels,
//! before validation and construction. Feature-free rules come from the parallel
//! list keys (window fields 0, remainder false); new-feature rules come from the
//! compound sidestakenewrules key.
//!
struct RawLocalSideStakeEntry
{
    std::string address;
    std::string allocation;    //!< Decimal percentage or the token "remaining".
    std::string description;
    int64_t start_time = 0;    //!< UTC epoch seconds; 0 = active from creation.
    int64_t end_time = 0;      //!< UTC epoch seconds (inclusive); 0 = in perpetuity.
    bool is_remainder = false;
};
} // anonymous namespace

void SideStakeRegistry::LoadLocalSideStakesFromConfig()
{
    // If the m_local_entry_already_saved_to_config is set, then SaveLocalSideStakeToConfig was just called,
    // and we want to then ignore the update signal from the r-w file change that calls this function for
    // that action (only) and then reset the flag to be responsive to any changes on the core r-w file side
    // through changesettings, for example.
    if (m_local_entry_already_saved_to_config.load(std::memory_order_relaxed)) {
        m_local_entry_already_saved_to_config.store(false, std::memory_order_relaxed);

        return;
    }

    std::vector<LocalSideStake> vLocalSideStakes;
    std::vector<RawLocalSideStakeEntry> raw_vSideStakeAlloc;
    Allocation sum_allocation;

    // Parse destinations and allocations. We don't need to worry about any that are rejected other than a warning
    // message, because any unallocated rewards will go back into the coinstake output(s).

    // If -sidestakeaddresses and -sidestakeallocations is set in either the config file or the r-w settings file
    // and the settings are not empty and they are the same size, this will take precedence over the multiple entry
    // -sidestake format. Note that -descriptions is optional; however, if descriptions is used, the size must
    // match the other two if present.
    std::vector<std::string> addresses;
    std::vector<std::string> allocations;
    std::vector<std::string> descriptions;

    ParseString(gArgs.GetArg("-sidestakeaddresses", ""), ',', addresses);
    ParseString(gArgs.GetArg("-sidestakeallocations", ""), ',', allocations);
    ParseString(gArgs.GetArg("-sidestakedescriptions", ""), ',', descriptions);

    bool new_format_valid = false;

    if (!addresses.empty()) {
        if (addresses.size() != allocations.size() || (!descriptions.empty() && addresses.size() != descriptions.size())) {
            LogPrintf("WARN: %s: Malformed new style sidestaking configuration entries. "
                      "Reverting to original format in read only gridcoinresearch.conf file.",
                      __func__);
        } else {
            new_format_valid = true;

            for (unsigned int i = 0; i < addresses.size(); ++i)
            {
                RawLocalSideStakeEntry raw;
                raw.address = addresses[i];
                raw.allocation = allocations[i];
                raw.description = descriptions.empty() ? std::string() : descriptions[i];

                raw_vSideStakeAlloc.push_back(std::move(raw));
            }
        }
    }

    if (new_format_valid == false && gArgs.GetArgs("-sidestake").size())
    {
        for (auto const& sSubParam : gArgs.GetArgs("-sidestake"))
        {
            std::vector<std::string> vSubParam;

            ParseString(sSubParam, ',', vSubParam);
            if (vSubParam.size() < 2)
            {
                LogPrintf("WARN: %s: Incomplete SideStake Allocation specified. Skipping SideStake entry.", __func__);
                continue;
            }

            // Deal with optional description.
            RawLocalSideStakeEntry raw;
            raw.address = vSubParam[0];
            raw.allocation = vSubParam[1];
            raw.description = vSubParam.size() == 3 ? vSubParam[2] : std::string();

            raw_vSideStakeAlloc.push_back(std::move(raw));
        }
    }

    // New-feature rules (date window and/or remainder flag) live under their own key so that
    // an older wallet, which does not know the key, never reads them as ordinary permanent
    // rules after a downgrade (fail-closed). Compound entry grammar, rules comma-separated:
    //
    //   address:allocation[:start[:end[:description]]]
    //
    // allocation is a decimal percentage or the token "remaining"; start and end are UTC
    // epoch seconds (end inclusive); an empty field means unset. The description is the
    // remainder of the entry and may contain colons. A rule whose fields cannot be read is
    // dropped here — its share stays with the staker — and is never applied as permanent.
    //
    // Note the destination is the registry map key, so an address present in both the main
    // lists and this key resolves to this key's entry: this key is parsed last and overwrites.
    std::vector<std::string> new_rule_entries;

    ParseString(gArgs.GetArg("-sidestakenewrules", ""), ',', new_rule_entries);

    for (const auto& rule : new_rule_entries)
    {
        if (rule.empty()) {
            continue;
        }

        std::vector<std::string> fields(5);
        std::string rest = rule;
        bool complete = true;

        for (int i = 0; i < 4; ++i) {
            size_t pos = rest.find(':');

            if (pos == std::string::npos) {
                complete = false;
                break;
            }

            fields[i] = rest.substr(0, pos);
            rest = rest.substr(pos + 1);
        }

        if (!complete) {
            LogPrintf("WARN: %s: Malformed new-feature sidestake rule (fewer than four field separators). "
                      "Dropping rule; its share stays with the staker.",
                      __func__);
            continue;
        }

        fields[4] = std::move(rest);

        RawLocalSideStakeEntry raw;
        raw.address     = std::move(fields[0]);
        raw.allocation  = std::move(fields[1]);
        raw.description = std::move(fields[4]);

        // The remainder token is grammar of this channel only. The legacy parallel
        // lists cannot express it: "remaining" there fails the numeric parse below
        // and drops the rule, as it does on any older wallet.
        raw.is_remainder = (raw.allocation == "remaining");

        if (!fields[2].empty() && (!ParseInt64(fields[2], &raw.start_time) || raw.start_time < 0)) {
            LogPrintf("WARN: %s: Unreadable sidestake window start %s for %s. Dropping rule; "
                      "its share stays with the staker.",
                      __func__, fields[2], raw.address);
            continue;
        }

        if (!fields[3].empty() && (!ParseInt64(fields[3], &raw.end_time) || raw.end_time < 0)) {
            LogPrintf("WARN: %s: Unreadable sidestake window end %s for %s. Dropping rule; "
                      "its share stays with the staker.",
                      __func__, fields[3], raw.address);
            continue;
        }

        raw_vSideStakeAlloc.push_back(std::move(raw));
    }

    // First, add the allocation already taken by mandatory sidestakes, because they must be allocated first.
    sum_allocation += GetMandatoryAllocationsTotal();

    LOCK(cs_lock);

    bool fRemainderSeen = false;

    for (const auto& entry : raw_vSideStakeAlloc)
    {
        const std::string& sAddress = entry.address;
        const std::string& sAllocation = entry.allocation;
        const std::string& sDescription = entry.description;

        // Recorded at parse time: true only for the sidestakenewrules channel, so a
        // hand-written "remaining" in the legacy lists can never create a
        // remainder rule through the channel the design keeps remainder-free.
        const bool is_remainder = entry.is_remainder;

        CTxDestination address = DecodeDestination(sAddress);
        if (!IsValidDestination(address))
        {
            LogPrintf("WARN: %s: ignoring sidestake invalid address %s.", __func__, sAddress);
            continue;
        }

        // A remainder rule carries no stored percentage: it receives what survives the
        // mandatory contracts and the explicit rules, computed per block at stake time.
        // Its stored allocation is 0, which also keeps it out of the running total below.
        Allocation allocation(0.0);

        if (!is_remainder)
        {
            double read_allocation = 0.0;
            if (!ParseDouble(sAllocation, &read_allocation))
            {
                LogPrintf("WARN: %s: Invalid allocation %s provided. Skipping allocation.", __func__, sAllocation);
                continue;
            }

            LogPrintf("INFO: %s: allocation = %f", __func__, read_allocation);

            allocation = Allocation(read_allocation / 100.0);

            if (allocation < 0)
            {
                LogPrintf("WARN: %s: Negative allocation provided. Skipping allocation.", __func__);
                continue;
            }
        }

        // A window that cannot be read or makes no sense drops the rule (fail-closed);
        // it never degrades to permanent.
        if (entry.start_time != 0 && entry.end_time != 0 && entry.start_time > entry.end_time)
        {
            LogPrintf("WARN: %s: Sidestake window for %s ends before it starts "
                      "(start=%" PRId64 ", end=%" PRId64 "). Dropping rule; its share stays with the staker.",
                      __func__,
                      sAddress,
                      entry.start_time,
                      entry.end_time);
            continue;
        }

        if (is_remainder)
        {
            if (fRemainderSeen)
            {
                LogPrintf("WARN: %s: A second remainder sidestake (%s) is not allowed. Dropping it.",
                          __func__, sAddress);
                continue;
            }

            fRemainderSeen = true;
        }

        // The below will stop allocations if someone has made a mistake and the total adds up to more than 100%.
        // Note this same check is also done in SplitCoinStakeOutput, but it needs to be done here for two reasons:
        // 1. Early alertment in the debug log, rather than when the first kernel is found, and 2. When the UI is
        // hooked up, the SideStakeAlloc vector will be filled in by other than reading the config file and will
        // skip the above code.
        sum_allocation += allocation;
        if (sum_allocation > 1)
        {
            LogPrintf("WARN: %s: allocation percentage over 100 percent, ending sidestake allocations.", __func__);
            break;
        }

        LocalSideStake sidestake(address,
                                 allocation,
                                 sDescription,
                                 LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                 entry.start_time,
                                 entry.end_time,
                                 is_remainder);

        // This will add or update (replace) a non-contract entry in the registry for the local sidestake.
        NonContractAdd(sidestake, false);

        // This is needed because we need to detect entries in the registry map that are no longer in the config file to mark
        // them deleted.
        vLocalSideStakes.push_back(sidestake);

        LogPrint(BCLog::LogFlags::MINER, "INFO: %s: SideStakeAlloc Address %s, Allocation %f",
                 __func__, sAddress, allocation.ToPercent());
    }

    for (auto& entry : m_local_sidestake_entries)
    {
        // Only look at active entries. The others are NA for this alignment.
        if (entry.second->m_status == LocalSideStake::LocalSideStakeStatus::ACTIVE) {
            auto iter = std::find(vLocalSideStakes.begin(), vLocalSideStakes.end(), *entry.second);

            if (iter == vLocalSideStakes.end()) {
                // Entry in map is no longer found in config files, so mark map entry inactive.
                //
                // Copy-on-write: reseat the slot to a new INACTIVE entry rather than mutating the
                // published object in place. A by-value snapshot (SideStakeEntries/Try/etc.) shares
                // the LocalSideStake_ptr, so mutating in place would race a lock-free snapshot reader;
                // reseating leaves the captured object untouched. Done under cs_lock (safe). The
                // reader may then observe slightly stale data (the "safe != correct" boundary), which
                // is acceptable here — local sidestakes are non-consensus and self-correct next
                // iteration. See doc/contract_registry_locking_design.md.
                auto inactive_entry = std::make_shared<LocalSideStake>(*entry.second);
                inactive_entry->m_status = LocalSideStake::LocalSideStakeStatus::INACTIVE;

                // The remainder flag designates the wallet's live catch-all
                // destination. A rule demoted out of the config's reach must not
                // keep it: the save loop writes every status and the loader
                // re-admits saved entries as ACTIVE, so a ghost token would let a
                // suppressed rule re-claim the destination on a later reload and
                // outrank a newer remainder by map order alone.
                //
                // Corollary to note: the loader stops parsing the rule list once
                // the summed allocation exceeds 100%, so a still-listed remainder
                // token beyond that cap lands here too and loses its identity on
                // the next save. Fail-closed by design (the share stays home);
                // a user fixing the over-allocation re-enables the catch-all in
                // the GUI.
                inactive_entry->m_is_remainder = false;

                entry.second = inactive_entry;
            }
        }
    }

    // If we get here and dSumAllocation is zero then the enablesidestaking flag was set, but no VALID distribution
    // was provided in the config file, so warn in the debug log.
    if (gArgs.GetBoolArg("-enablesidestaking") && !sum_allocation)
        LogPrintf("WARN: %s: enablesidestaking was set in config but nothing has been allocated for"
                  " distribution!", __func__);

    // A config-driven reload mutated the local map. Per-entry NonContractAdd
    // already bumps the revision, but a removal that only reseats a map entry to
    // INACTIVE (above) does not, so bump once here to guarantee any reload
    // advances the revision (over-counting coalesces on the consumer side).
    ++m_local_sidestake_revision;
}

void SideStakeRegistry::LogLocalSideStakes() const
{
    std::vector<LocalSideStake_ptr> active;

    {
        LOCK(cs_lock);

        for (const auto& entry : m_local_sidestake_entries) {
            if (entry.second->m_status == LocalSideStake::LocalSideStakeStatus::ACTIVE) {
                active.push_back(entry.second);
            }
        }
    }

    LogPrintf("Local side stakes at start (side staking %s): %u",
              gArgs.GetBoolArg("-enablesidestaking") ? "enabled" : "disabled",
              active.size());

    for (const auto& entry : active) {
        LogPrintf("Local side stake: %s %.4f%% \"%s\"",
                  EncodeDestination(entry->m_destination),
                  entry->m_allocation.ToPercent(),
                  SanitizeString(entry->m_description));
    }
}

bool SideStakeRegistry::SaveLocalSideStakesToConfig()
{
    // Rules without the new features are written exactly as before, under the three
    // parallel-list keys. Rules that use a date window or the remainder flag are
    // written under their own sidestakenewrules key (compound grammar, see
    // LoadLocalSideStakesFromConfig) so an older wallet never reads them (fail-closed
    // on downgrade) and preserves the key verbatim on its own saves. A wallet that
    // never uses the new features therefore never gains the new key at all.
    std::string addresses;
    std::string allocations;
    std::string descriptions;

    std::string new_rules;

    std::string separator;
    std::string new_separator;

    std::vector<std::pair<std::string, util::SettingsValue>> settings;

    LOCK(cs_lock);

    for (const auto& iter : m_local_sidestake_entries) {
        const LocalSideStake& entry = *iter.second;

        if (!entry.UsesNewFeatures()) {
            if (!addresses.empty()) {
                separator = ",";
            }

            addresses += separator + EncodeDestination(entry.m_destination);
            allocations += separator + ToString(entry.m_allocation.ToPercent());
            descriptions += separator + entry.m_description;
        } else {
            if (!new_rules.empty()) {
                new_separator = ",";
            }

            // The token rides only on a rule that participates in staking: an
            // INACTIVE entry would re-enter the registry as ACTIVE on the next
            // reload, so persisting the token for it could flip the wallet's
            // catch-all destination back to a suppressed rule.
            new_rules += new_separator
                       + EncodeDestination(entry.m_destination) + ":"
                       + (entry.m_is_remainder
                          && entry.m_status == LocalSideStake::LocalSideStakeStatus::ACTIVE
                          ? std::string("remaining")
                          : ToString(entry.m_allocation.ToPercent()))
                       + ":"
                       + (entry.m_start_time != 0 ? ToString(entry.m_start_time) : std::string())
                       + ":"
                       + (entry.m_end_time != 0 ? ToString(entry.m_end_time) : std::string())
                       + ":"
                       + entry.m_description;
        }
    }

    settings.push_back(std::make_pair("sidestakeaddresses", addresses));
    settings.push_back(std::make_pair("sidestakeallocations", allocations));
    settings.push_back(std::make_pair("sidestakedescriptions", descriptions));

    // Write the new key only when there is something to write, or when it exists in the
    // settings (then a now-empty value clears it — the last new-feature rule was deleted).
    // Writing it unconditionally would hand even feature-free wallets a key older versions
    // carry but never see, breaking the byte-identical-upgrade requirement.
    if (!new_rules.empty() || gArgs.IsArgSet("sidestakenewrules")) {
        settings.push_back(std::make_pair("sidestakenewrules", new_rules));
    }

    // Arm the flag before the write. updateRwSettings() emits RwSettingsUpdated
    // once, synchronously, after the write and any restore, so
    // LoadLocalSideStakesFromConfig() sees this save's own signal inside the
    // call below and skips it, whether or not the file write succeeds. Armed
    // after the call, the flag would outlive the save and swallow the next
    // RwSettingsUpdated from any source, such as a changesettings of the
    // sidestake keys. One flag covers one connected slot's reload.
    m_local_entry_already_saved_to_config.store(true, std::memory_order_relaxed);

    // A failed save leaves the read-write settings as they were (updateRwSettings
    // restores them), but the registry already holds the edit, and this save's own
    // RwSettingsUpdated emission was skipped by the flag armed above. So reload
    // here from the restored settings. Clearing the flag first also covers a run
    // with no reload slot connected, where nothing consumed it. cs_lock is
    // recursive, and the reload takes cs_lock then cs_args, the order this save
    // already uses.
    bool ok = false;
    try {
        ok = updateRwSettings(settings);
    } catch (...) {
        m_local_entry_already_saved_to_config.store(false, std::memory_order_relaxed);
        LoadLocalSideStakesFromConfig();
        throw;
    }
    if (!ok) {
        m_local_entry_already_saved_to_config.store(false, std::memory_order_relaxed);
        LoadLocalSideStakesFromConfig();
    }
    return ok;
}

Allocation SideStakeRegistry::GetMandatoryAllocationsTotal() const
{
    std::vector<SideStake_ptr> sidestakes = ActiveSideStakeEntries(SideStake::FilterFlag::MANDATORY, false);
    Allocation allocation_total;

    for (const auto& entry : sidestakes) {
        allocation_total += entry->GetAllocation();
    }

    return allocation_total;
}

Allocation SideStakeRegistry::GetMandatoryAllocationsTotalExcept(const CTxDestination& destination) const
{
    std::vector<SideStake_ptr> sidestakes = ActiveSideStakeEntries(SideStake::FilterFlag::MANDATORY, false);
    Allocation allocation_total;

    for (const auto& entry : sidestakes) {
        if (entry->GetDestination() != destination) {
            allocation_total += entry->GetAllocation();
        }
    }

    return allocation_total;
}

void SideStakeRegistry::SubscribeToCoreSignals()
{
    uiInterface.RwSettingsUpdated_connect(std::bind(RwSettingsUpdated, this));
}

void SideStakeRegistry::UnsubscribeFromCoreSignals()
{
  // Disconnect signals from client (no-op currently)
}

template<> const std::string SideStakeRegistry::SideStakeDB::KeyType()
{
    return std::string("SideStake");
}


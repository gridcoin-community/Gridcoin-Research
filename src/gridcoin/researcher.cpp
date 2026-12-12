// Copyright (c) 2014-2023 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "init.h"
#include "gridcoin/backup.h"
#include "gridcoin/beacon.h"
#include "gridcoin/boinc.h"
#include "gridcoin/contract/message.h"
#include "gridcoin/magnitude.h"
#include <gridcoin/md5.h>
#include "gridcoin/pool.h"
#include "gridcoin/project.h"
#include "gridcoin/protocol.h"
#include "gridcoin/quorum.h"
#include "gridcoin/researcher.h"
#include "gridcoin/support/xml.h"
#include "gridcoin/tally.h"
#include "span.h"
#include "node/ui_interface.h"
#include "util.h"
#include "util/rwsettings.h"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <algorithm>
#include <atomic>
#include <optional>
#include <util/string.h>
#include <set>
#include <univalue.h>
#include "net_processing.h"
#include "txmempool.h"

using namespace GRC;

extern CCriticalSection cs_main;
extern std::atomic<unsigned int> nActiveBeforeSB;

// Mining status variables (moved from main.cpp, issue #3125 C9; declared in
// researcher.h).
CCriticalSection cs_msMiningErrors;
std::string msMiningErrors GUARDED_BY(cs_msMiningErrors);

std::vector<MiningPool> MiningPools::GetMiningPools()
{
    return m_mining_pools;
}

MiningPools g_mining_pools;

namespace {
//!
//! \brief Global BOINC researcher mining context.
//!
ResearcherPtr g_researcher = std::make_shared<Researcher>();

//!
//! \brief Indicates whether the researcher context needs a refresh.
//!
std::atomic<bool> g_researcher_dirty(true);

//!
//! \brief Store a researcher mode in the read-write JSON settings file and
//! apply it to the running args, in one step.
//!
//! \param mode  The mode to store. Every mode sets investor, email and
//! noncruncher, except that NONCRUNCHER erases email.
//! \param email The email address to store for SOLO mode; the settings file
//! does not take it for the other modes. It is the forced -email value for
//! every mode.
//!
//! The read-write values, the forced values and the settings file write happen
//! under one hold of the settings lock (updateRwSettingsAndForcedArgs()). A
//! changesettings of one of these keys therefore lands wholly before or wholly
//! after the mode change, and the mode change never undoes part of it. On a
//! failed write every read-write and forced value is restored.
//!
//! \return \c false if an error occurs during the update.
//!
bool UpdateRWSettingsForMode(const ResearcherMode mode, const std::string& email)
{
    using Forced = RwSettingUpdate::Forced;

    // Store the legacy investor key as "0" rather than erasing it. Email()
    // and ConfiguredForNoncruncherMode() still read -investor, and the
    // read-write settings outrank the config file, so a "0" here keeps a
    // legacy investor=1 in the config file from overriding the mode chosen
    // here, in this session and after a restart. Erased, the config-file value
    // would apply again. A value given on the command line still outranks it.
    // Every mode change now leaves this key in the settings file, so the
    // deprecated -investor registration cannot be removed until this line
    // erases the key again.
    //
    // Its forced value is cleared. A changesettings investor=1 forced its value
    // into the running args, where it outranks the read-write settings, and left
    // in place it would keep Email() and ConfiguredForNoncruncherMode() in
    // non-cruncher mode for the rest of the session, whatever mode was chosen.
    // Cleared rather than forced to "0", the running args read what a restart
    // would read, so a command-line -investor still outranks the settings file.
    const RwSettingUpdate investor{"investor", "0", Forced::CLEAR, {}};

    // The email and noncruncher values in the settings file are what a restart
    // reads, and their forced values are what this session reads straight away:
    // the chosen email and the mode's noncruncher flag. NONCRUNCHER erases the
    // email from the file. POOL stores it empty, with noncruncher=0, so a restart
    // reads the same mode: unwritten, the email or noncruncher=1 of an earlier
    // mode applied again at the next restart. The pool email is stored empty
    // rather than erased for the same reason as investor above: erased, a
    // config-file email would apply.
    util::SettingsValue stored_email;
    if (mode == ResearcherMode::SOLO) {
        stored_email = email;
    } else if (mode == ResearcherMode::POOL) {
        stored_email = "";
    }
    const std::string noncruncher = mode == ResearcherMode::NONCRUNCHER ? "1" : "0";

    return ::updateRwSettingsAndForcedArgs({
        investor,
        {"email", stored_email, Forced::SET, email},
        {"noncruncher", noncruncher, Forced::SET, noncruncher},
    });
}

//!
//! \brief Convert a project name to lowercase change any underscores to spaces.
//!
//! NOTICE: Because the application merges the loaded BOINC project details into
//! the output of the "projects" RPC method, project whitelist contracts created
//! by the master key holder must embed the project names into the contract just
//! as output by this function or the method will omit projects with mismatching
//! names from the result.
//!
//! \return A "normalized" project name.
//!
std::string LowerUnderscore(std::string data)
{
    data = ToLower(data);
    ReplaceAll(data, "_", " ");

    return data;
}

//!
//! \brief Extract the authority component (hostname:port) from a URL.
//!
//! \param URL to extract the authority component from.
//!
//! \return A view of the URL string for the authority component.
//!
Span<const char> ParseUrlHostname(const std::string& url)
{
    const auto url_end = url.end();

    auto domain_begin = url.begin();
    auto scheme_end = std::find(domain_begin, url_end, ':');

    if (std::distance(scheme_end, url_end) >= 3) {
        if (*++scheme_end == '/' && *++scheme_end == '/') {
            domain_begin = ++scheme_end;
        }
    }

    auto domain_end = std::find(domain_begin, url_end, '/');

    if (domain_end == url_end) {
        domain_end = std::find(domain_begin, url_end, '?');
    }

    return Span<const char>(&*domain_begin, &*domain_end);
}

//!
//! \brief Determine whether two URLs contain the same authority component
//! (hostname and port number).
//!
//! \param url_1 First BOINC project website URL to compare.
//! \param url_2 Second BOINC project website URL to compare.
//!
//! \return \c true if both URLs contain the same authority component.
//!
bool CompareProjectHostname(const std::string& url_1, const std::string& url_2)
{
    return ParseUrlHostname(url_1) == ParseUrlHostname(url_2);
}

//!
//! \brief Attempt to match the local project loaded from BOINC with a project
//! on the Gridcoin whitelist.
//!
//! \param project   Project loaded from BOINC to compare.
//! \param whitelist A snapshot of the current projects on the whitelist.
//!
//! \return A pointer to the whitelist project if it matches.
//!
const ProjectEntry* ResolveWhitelistProject(
    const MiningProject& project,
    const WhitelistSnapshot& whitelist)
{
    for (const auto& whitelist_project : whitelist) {
        if (project.m_name == whitelist_project.m_name) {
            return &whitelist_project;
        }

        // Sometimes project whitelist contracts contain a name different from
        // the project name specified in client_state.xml. The URLs will often
        // match in this case. We just check the authority component:
        //
        if (CompareProjectHostname(project.m_url, whitelist_project.m_url)) {
            return &whitelist_project;
        }
    }

    return nullptr;
}

//!
//! \brief Determine whether the provided CPID belongs to a Gridcoin pool.
//!
//! \param cpid An external CPID for a project loaded from BOINC.
//!
//! \return \c true if the CPID matches a known Gridcoin pool's CPID.
//!
//! Issue #1783: the on-chain PoolRegistry is now the source of truth for pool
//! detection in the local wallet's BOINC-mode display AND for the voting
//! active-vote-weight calculation (voting/result.cpp and voting/registry.cpp
//! were migrated to GetPoolRegistry().ActivePoolsAtHeight in this PR).
//!
//! The hardcoded g_mining_pools list is intentionally retained as the
//! shadow-test oracle for pool_tests.cpp::builtin_pools_match_g_mining_pools_pre_v15,
//! which asserts the grandfathered builtin seeds match the legacy list
//! bit-for-bit. It is the ONLY guard against the two builtin lists silently
//! diverging (a typo in a seed's CPID would change which CPIDs this function
//! and the displayed active vote weight of balance-and-magnitude polls treat
//! as pools and, once V15 is active, which CPIDs POOL_REGISTER validation
//! treats as builtin; a typo in a seed's name would change which BOINC
//! usernames IsPoolUsername treats as pools), so do NOT delete it as dead
//! code. The V15 rule is consensus-relevant from a network's V15 height on and
//! inert on a network that has none.
//!
bool IsPoolCpid(const Cpid cpid)
{
    if (GetPoolRegistry().IsActivePool(cpid)) {
        return true;
    }

    return false;
}

//!
//! \brief Determine whether the provided username belongs to a Gridcoin pool.
//!
//! \param username The BOINC account username for a project loaded from BOINC.
//!
//! \return \c true if the username matches a known Gridcoin pool's username.
//!
//! See IsPoolCpid() above for why pool detection reads the on-chain registry;
//! only the local wallet's project check asks by username.
//!
bool IsPoolUsername(const std::string& username)
{
    if (GetPoolRegistry().IsActivePoolName(username)) {
        return true;
    }

    return false;
}

//!
//! \brief Fetch the contents of BOINC's client_state.xml file from disk.
//!
//! \return The entire client_state.xml file as a string if readable.
//!
std::optional<std::string> ReadClientStateXml()
{
    const fs::path path = GetBoincDataDir();
    std::string contents;

    bool access_error = false;

    try {
        contents = GetFileContents(path / "client_state.xml");
    } catch (boost::filesystem::filesystem_error& e) {
        error("%s: %s", __func__, e.what());
        access_error = true;
    }

    if (!access_error && contents != "-1") {
        return std::make_optional(std::move(contents));
    }

    LogPrintf("WARNING: Unable to obtain BOINC CPIDs.");

    if (!path.empty()) {
        uiInterface.ThreadSafeMessageBox(strprintf("Could not access BOINC data directory \"%s\". "
                                                   "Please check that the directory exists and check the directory "
                                                   "and client_state.xml file permissions.",
                                                   path.string()),
                                         "Error", CClientUIInterface::ICON_ERROR
                                         | CClientUIInterface::BTN_OK
                                         | CClientUIInterface::MODAL);
    }

    return std::nullopt;
}

//!
//! \brief Load a set of project XML sections from BOINC's client_state.xml
//! file to gather CPIDs from.
//!
//! \return Items containing the XML between each \c <project>...</project>
//! section present in the client_state.xml file or an empty container when
//! the file is not accessible or contains no project elements.
//!
std::vector<std::string> FetchProjectsXml()
{
    const std::optional<std::string> client_state_xml = ReadClientStateXml();

    if (!client_state_xml) {
        return { };
    }

    std::vector<std::string> projects = split(*client_state_xml, "<project>");

    if (projects.size() < 2) {
        LogPrintf("BOINC is not attached to any projects. No CPIDs loaded.");
        return { };
    }

    // Drop the first element which never contains a project:
    //
    std::swap(projects.front(), projects.back());
    projects.pop_back();

    return projects;
}

//!
//! \brief Determine whether BOINC projects should be checked for membership in
//! a whitelisted team before enabling the associated CPID.
//!
//! \return \c true only when the REQUIRE_TEAM_WHITELIST_MEMBERSHIP entry that
//! the scraper uses from block version 15 is true or 1. That is the newest
//! entry whose value parses (ProtocolRegistry::TryLastUsableScraperEntry()),
//! parsed as the scraper parses it (ParseScraperSettingValue()). An entry with
//! a value that does not parse, which from block version 15 a contract cannot
//! add, is passed over, and a deletion or the start of the history ends the
//! search. With no such entry, or with false or 0, the requirement is off.
//!
bool ShouldEnforceTeamMembership()
{
    const ProtocolEntryOption entry =
        GetProtocolRegistry().TryLastUsableScraperEntry("REQUIRE_TEAM_WHITELIST_MEMBERSHIP");
    bool required = false;

    return entry && ParseScraperSettingValue(entry->m_value, required) && required;
}

//!
//! \brief Fetch the current set of whitelisted teams.
//!
//! \return The set of whitelisted teams configured in the protocol or a set
//! with only team "gridcoin" when no protocol directive exists. Supplies an
//! empty set when the team requirement is not active.
//!
std::set<std::string> GetTeamWhitelist()
{
    if (!ShouldEnforceTeamMembership()) {
        return { };
    }

    const ProtocolEntryOption entry = GetProtocolRegistry().TryActive("TEAM_WHITELIST");

    if (!entry || entry->m_value.empty()) {
        return { "gridcoin" };
    }

    const std::string& value = entry->m_value;
    std::set<std::string> teams;
    std::string delimiter = "<>";

    // Handle the transition of the team whitelist delimiter from "|" to "<>":
    if (value.find(delimiter) == std::string::npos) {
        delimiter = "|";
    }

    for (auto&& team_name : split(value, delimiter)) {
        if (team_name.empty()) {
            continue;
        }

        team_name = ToLower(team_name);

        teams.emplace(std::move(team_name));
    }

    if (teams.empty()) {
        return { "gridcoin" };
    }

    return teams;
}

//!
//! \brief Select the provided project's CPID if the project passes the rules
//! for eligibility.
//!
//! \param mining_id Updated with the project CPID if eligible.
//! \param project   Project with the CPID to determine eligibility for.
//!
void TryProjectCpid(MiningId& mining_id, const MiningProject& project)
{
    switch (project.m_error) {
        case MiningProject::Error::NONE:
            break; // Suppress warning.
        case MiningProject::Error::MALFORMED_CPID:
            LogPrintf("Invalid external CPID for project %s.", project.m_name);
            return;
        case MiningProject::Error::MISMATCHED_CPID:
            LogPrintf("CPID mismatch. Check email for %s.", project.m_name);
            return;
        case MiningProject::Error::INVALID_TEAM:
            LogPrintf("Project %s's team is not whitelisted.", project.m_name);
            return;
        case MiningProject::Error::POOL:
            LogPrintf("Project %s is attached to a pool.", project.m_name);
            return;
    }

    mining_id = project.m_cpid;

    LogPrintf(
        "Found eligible project %s with CPID %s.",
        project.m_name,
        project.m_cpid.ToString());
}

//!
//! \brief Compute an external CPID from the supplied internal CPID and the
//! configured email address.
//!
//! A bug in BOINC sometimes results in an empty external CPID element in the
//! client_state.xml file. For these cases, we'll recompute the external CPID
//! of the project from the user's internal CPID and email address. This call
//! validates that the user's email address hash extracted from a project
//! XML node matches the email set in the Gridcoin configuration file so that
//! the wallet doesn't inadvertently generate an unowned CPID.
//!
//! \param email_hash    MD5 digest of the email address to compare with
//! the configured email.
//! \param internal_cpid As extracted from client_state.xml. An input to the
//! hash that generates the external CPID.
//!
//! \return The computed external CPID if the hash of the configured email
//! address matches the supplied email address hash.
//!
std::optional<Cpid> FallbackToCpidByEmail(
    const std::string& email_hash,
    const std::string& internal_cpid)
{
    if (email_hash.empty() || internal_cpid.empty()) {
        return std::nullopt;
    }

    const std::string email = Researcher::Email();
    std::vector<unsigned char> email_hash_bytes(16);

    GRC__MD5(reinterpret_cast<const unsigned char*>(email.data()),
             email.size(),
             email_hash_bytes.data());

    if (HexStr(email_hash_bytes) != email_hash) {
        return std::nullopt;
    }

    return Cpid::Hash(internal_cpid, email);
}

//!
//! \brief Try to detect a split CPID and log a warning message.
//!
//! In the future, we can extend this to display a warning in the UI.
//!
//! \param projects Map of local projects loaded from BOINC's client_state.xml
//! file.
//!
bool DetectSplitCpid(const MiningProjectMap& projects)
{
    std::unordered_map<Cpid, std::string> eligible_cpids;
    bool mismatched_email = false;

    for (const auto& project_pair : projects) {
        if (project_pair.second.Eligible()) {
            eligible_cpids.emplace(
                project_pair.second.m_cpid,
                project_pair.second.m_name);
        }

        if (project_pair.second.m_error == MiningProject::Error::MISMATCHED_CPID) {
            mismatched_email = true;
        }
    }

    if (mismatched_email || eligible_cpids.size() > 1) {
        std::string warning  = "WARNING: Detected potential CPID split. ";
        warning += "Eligible CPIDs: \n";

        for (const auto& cpid_pair : eligible_cpids) {
            warning += "    " + cpid_pair.first.ToString();
            warning += " (" + cpid_pair.second + ")\n";
        }

        LogPrintf("%s", warning);

        return true;
    }

    return false;
}

//!
//! \brief Set the global BOINC researcher context.
//!
//! \param context Contains the CPID and local projects loaded from BOINC.
//!
void StoreResearcher(Researcher context)
{
    // Work out the text first; the lock guards only the string.
    // TODO: this belongs in presentation layer code:
    std::optional<std::string> status_text;

    switch (context.Status()) {
        case ResearcherStatus::ACTIVE:
            status_text = _("Eligible for Research Rewards");
            break;
        case ResearcherStatus::POOL:
            status_text = _("Staking Only - Pool Detected");
            break;
        case ResearcherStatus::NO_PROJECTS:
            status_text = _("Staking Only - No Eligible Research Projects");
            break;
        case ResearcherStatus::NO_BEACON:
            status_text = _("Staking Only - No active beacon");
            break;
        case ResearcherStatus::NONCRUNCHER:
            status_text = _("Staking Only - Non-cruncher Mode");
            break;
    }

    if (status_text) {
        LOCK(cs_msMiningErrors);
        msMiningErrors = std::move(*status_text);
    }

    std::atomic_store(
        &g_researcher,
        std::make_shared<Researcher>(std::move(context)));

    g_researcher_dirty = false;

    uiInterface.ResearcherChanged();
}

//!
//! \brief Get this wallet's pending beacon for a CPID: one in the beacon
//! registry, so on chain, whose private key the wallet holds.
//!
//! An advertisement is pending from the block that confirms it until a
//! superblock activates it or, once its pending age has passed, sweeps it out
//! as expired. Until that superblock it can still activate, so it counts even
//! past its pending age. One still in the mempool is not pending yet:
//! CheckBeaconTransactionViable refuses a second advertisement while it is
//! there.
//!
//! Only this wallet's keys count: a pending beacon from another wallet does not
//! stop this one from advertising.
//!
//! \param cpid CPID to find the pending beacon for.
//!
//! \return The newest such beacon, if any.
//!
std::optional<PendingBeacon> TryOwnPendingBeacon(const Cpid& cpid) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (!pwalletMain) {
        return std::nullopt;
    }

    std::optional<PendingBeacon> newest;

    for (const Beacon_ptr& beacon : GetBeaconRegistry().FindPending(cpid)) {
        PendingBeacon pending(*beacon);

        if (!pwalletMain->HaveKey(pending.m_public_key.GetID())) {
            continue;
        }

        if (!newest || pending.m_timestamp > newest->m_timestamp) {
            newest = std::move(pending);
        }
    }

    return newest;
}

//!
//! \brief Determine whether the wallet contains a valid private key that
//! matches the supplied beacon public key.
//!
//! \param wallet     The wallet to look in.
//! \param public_key Identifies the corresponding private key.
//! \param access     A staking path's access, with which the key is reached
//! while the wallet is unlocked for staking only. nullptr for any other caller,
//! which then needs a full unlock of an encrypted wallet.
//!
//! \return \c true if the wallet contains a matching private key.
//!
bool CheckBeaconPrivateKey(
    const CWallet* const wallet,
    const CPubKey& public_key,
    const StakingKeyAccess* access)
{
    CKey out_key;

    const CKeyID key_id = public_key.GetID();
    const bool found = access ? wallet->GetKeyForStaking(key_id, out_key, *access)
                              : wallet->GetKey(key_id, out_key);

    if (!found) {
        return error("%s: Key not found", __func__);
    }

    if (!out_key.IsValid()) {
        return error("%s: Invalid stored key", __func__);
    }

    if (out_key.GetPubKey() != public_key) {
        return error("%s: Public key mismatch", __func__);
    }

    return true;
}

//!
//! \brief Label a beacon key in the address book.
//!
//! We label this key in the GUI to indicate to the user that it is a beacon key.
//! The block number is also included because there are situations where there
//! could be multiple beacon keys in the wallet due to expiration or forced re-
//! advertisement.
//!
void LabelBeaconKey(const Cpid& cpid, const CPubKey& public_key) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const std::string address_label = strprintf(
        "Beacon Address for CPID %s (at %" PRIu64 ")",
        cpid.ToString(),
        static_cast<uint64_t>(nBestHeight));

    if (!pwalletMain->SetAddressBookName(public_key.GetID(), address_label)) {
        LogPrintf("WARNING: %s: Failed to change beacon key label", __func__);
    }
}

//!
//! \brief Determine whether the beacon registry knows a key under another CPID, in any state: pending, or the key
//! of a beacon, expired or not.
//!
//! A wallet does not advertise a key for a CPID when the beacon registry knows the key under another CPID.
//!
//! \param cpid The CPID the key would be advertised for.
//! \param key  The key.
//!
bool KeyKnownForAnotherCpid(const Cpid& cpid, const CPubKey& key) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (!GetBeaconRegistry().KeyHeldByAnotherCpid(cpid, key, std::nullopt)) {
        return false;
    }

    LogPrintf("WARNING: %s: The beacon registry knows the key with address %s under another CPID than %s. It is not "
              "used for a new beacon.",
              __func__,
              EncodeDestination(CTxDestination(key.GetID())),
              cpid.ToString());

    return true;
}

} // anonymous namespace

AdvertiseBeaconResult GRC::GenerateBeaconKey(const Cpid& cpid) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    LogPrintf("%s: Generating new keys for %s...", __func__, cpid.ToString());

    CPubKey public_key;

    // The pool is topped up first only where keys may be created, as drawing
    // from it used to; under staking only this makes nothing.
    pwalletMain->TopUpKeyPool();

    // A key that the beacon registry knows under another CPID is passed over,
    // which takes it out of the pool, and the next is drawn (KeyKnownForAnotherCpid()).
    for (;;) {
        // Returns the key to the pool when it goes out of scope, unless it is kept.
        CReserveKey reservation(pwalletMain);

        if (!reservation.GetReservedKeyWithoutTopUp(public_key)) {
            LogPrintf("ERROR: %s: Failed to get new key from wallet", __func__);
            return BeaconError::MISSING_KEY;
        }

        if (!CheckBeaconPrivateKey(pwalletMain, public_key, nullptr)) {
            LogPrintf("ERROR: %s: Failed to verify new beacon key", __func__);
            return BeaconError::MISSING_KEY;
        }

        reservation.KeepKey();

        if (!KeyKnownForAnotherCpid(cpid, public_key)) {
            break;
        }
    }

    LabelBeaconKey(cpid, public_key);

    if (!BackupWallet(*pwalletMain, GetBackupFilename("wallet.dat"))) {
        LogPrintf("WARNING: %s: Failed to backup wallet file", __func__);
    }

    return public_key;
}

namespace {

//!
//! \brief Get the version of the payload of a beacon contract that the wallet sends now: the version the next
//! block carries.
//!
//! \param with_proof Whether the payload carries an ownership proof.
//!
//! \return 4 if the next block is of block version 15. Below it, 3 with an ownership proof and 2 with none.
//!
uint32_t BeaconPayloadVersionToSend(const bool with_proof) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (IsV15Enabled(nBestHeight + 1)) {
        return 4;
    }

    return with_proof ? 3 : 2;
}

//!
//! \brief Sign a new beacon payload with the beacon's private key.
//!
//! The signature of a version 4 payload covers the contract's action and the record the contract acts on, which
//! is the CPID's record as the beacon registry holds it now.
//!
//! \param payload The beacon payload to sign.
//! \param action  The action of the contract that will carry the payload.
//! \param access  A staking path's access, with which the key is reached while
//! the wallet is unlocked for staking only. nullptr for any other caller, which
//! then needs a full unlock of an encrypted wallet.
//!
//! \return \c false if the key doesn't exist or fails to sign the payload.
//!
bool SignBeaconPayload(BeaconPayload& payload, const ContractAction action, const StakingKeyAccess* access)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CKey out_key;

    const CKeyID key_id = payload.m_beacon.m_public_key.GetID();
    const bool found = access ? pwalletMain->GetKeyForStaking(key_id, out_key, *access)
                              : pwalletMain->GetKey(key_id, out_key);

    if (!found) {
        return error("%s: Key not found", __func__);
    }

    if (!payload.Sign(out_key, action, GetBeaconRegistry().CurrentRecordHash(payload.m_cpid))) {
        return error("%s: Failed to sign payload", __func__);
    }

    return true;
}

//!
//! \brief Determine whether a wallet can send a beacon transaction.
//!
//! \param wallet         The wallet that will hold the key and pay for the beacon.
//! \param cpid           The CPID the beacon is for.
//! \param renewal_access The automated renewal's access, or nullptr.
//!
//! \return An error that describes why the wallet cannot send a beacon if
//! a transaction will not succeed.
//!
BeaconError CheckBeaconTransactionViable(CWallet* wallet, const Cpid& cpid, const StakingKeyAccess* renewal_access)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, wallet->cs_wallet)
{
    // Every beacon send passes through here. The RPCs and the renewal job also
    // check on entry, but the GUI wizard only hides its send button, from a sync
    // flag the model last refreshed.
    if (OutOfSyncByAge()) {
        LogPrintf("WARNING: %s: Not in sync.", __func__);
        return BeaconError::OUT_OF_SYNC;
    }

    if (wallet->IsLocked()) {
        LogPrintf("WARNING: %s: Wallet locked.", __func__);
        return BeaconError::WALLET_LOCKED;
    }

    // A wallet unlocked for staking only sends a beacon only as the automated
    // renewal, or under a capability scope open on this thread. Refused before
    // anything else is done: a new beacon would draw a key from the pool next,
    // and a stale advertisement would be retired.
    if (!wallet->CanUseKeys() && !renewal_access) {
        LogPrintf("WARNING: %s: Wallet unlocked for staking only.", __func__);
        return BeaconError::WALLET_LOCKED;
    }

    // Before the balance check, which would otherwise count the stale
    // advertisement's change instead of the coins it holds, and keep refusing a
    // wallet that has no more than one advertisement's worth. After the checks
    // that refuse any send: retiring is only worth it on the way to a
    // replacement. This wallet's own stale advertisement would otherwise keep the
    // mempool check below refusing for good.
    RetireStaleBeaconAdvertisements(*wallet, cpid);

    // An O(log n) lookup against the m_beacon_by_cpid index (replaced a full
    // mempool scan) prevents a second pending beacon advertisement for this CPID.
    // A beacon still found here is another wallet's, a recent one of this
    // wallet's, a removal, or one a reorganization put back.
    //
    // Before the balance check. A wallet whose own advertisement is waiting to
    // confirm can be under the balance floor until it does, and this error is
    // not kept as the researcher's beacon error, where the balance error would
    // stay on show until the next successful send, long after the beacon had
    // activated.
    if (mempool.HasBeaconForCpid(cpid)) {
        return BeaconError::ALEADY_IN_MEMPOOL;
    }

    // Ensure that the wallet contains enough coins to send a transaction for
    // the contract.
    //
    // TODO: refactor wallet so we can determine this dynamically. For now, we
    // require 1 GRC:
    //
    if (wallet->GetBalance() < COIN) {
        LogPrintf("WARNING: %s: Insufficient funds.", __func__);
        return BeaconError::INSUFFICIENT_FUNDS;
    }

    return BeaconError::NONE;
}

//!
//! \brief Send a transaction that contains a beacon contract.
//!
//! \param cpid           CPID to send a beacon for.
//! \param beacon         Contains the CPID's beacon public key.
//! \param action         Determines whether to add or remove a beacon.
//! \param renewal_access The automated renewal's access, or nullptr. With it
//! the payload is signed and the transaction built and signed through the
//! staking accessor, in the renewal's fixed shape at the minimum fee.
//!
//! \return A variant that contains the new public key if successful or a
//! description of the error that occurred.
//!
//! Both trailing arguments are deliberately NOT defaulted. An earlier revision
//! defaulted the renewal's flag and two callers then silently took the default,
//! so it never reached the builder and the renewal it exists for stayed
//! broken -- and it compiled. Requiring every caller to state its intent turns
//! that class of mistake into a build error.
AdvertiseBeaconResult SendBeaconContract(
    const Cpid& cpid,
    Beacon beacon,
    ContractAction action,
    const StakingKeyAccess* renewal_access) EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    const BeaconError error = CheckBeaconTransactionViable(pwalletMain, cpid, renewal_access);

    if (error != BeaconError::NONE) {
        return error;
    }

    BeaconPayload payload(cpid, beacon);
    payload.m_version = BeaconPayloadVersionToSend(/* with_proof */ false);

    if (!SignBeaconPayload(payload, action, renewal_access)) {
        return BeaconError::MISSING_KEY;
    }

    uint32_t contract_version = IsV13Enabled(nBestHeight) ? 3 : 2;

    const auto result_pair = SendContract(
        MakeContract<BeaconPayload>(contract_version, action, std::move(payload)),
        renewal_access);

    if (!result_pair.second.empty()) {
        return BeaconError::TX_FAILED;
    }

    return AdvertiseBeaconResult(std::move(beacon.m_public_key));
}

} // anonymous namespace

unsigned int GRC::RetireStaleBeaconAdvertisements(CWallet& wallet, const Cpid& cpid)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, wallet.cs_wallet)
{
    // Without blocks arriving, an advertisement that has not confirmed here may
    // already be in a block the node has not seen.
    if (OutOfSyncByAge()) {
        return 0;
    }

    // The index CheckBeaconTransactionViable refuses on.
    if (!mempool.HasBeaconForCpid(cpid)) {
        return 0;
    }

    // The pool's beacon transactions for this CPID, copied out under the pool
    // lock alone: the wallet checks below are made after it is released, and the
    // removals cannot run while iterating mapTx anyway.
    std::vector<CTransaction> candidates;

    {
        LOCK(mempool.cs);

        for (const auto& [hash, entry] : mempool.mapTx) {
            if (entry.HasBeacon() && entry.GetBeaconCpid() == cpid) {
                candidates.push_back(entry.GetTx());
            }
        }
    }

    const int64_t now = GetAdjustedTime();
    unsigned int retired = 0;

    for (const CTransaction& tx : candidates) {
        const uint256 hash = tx.GetHash();

        const auto wallet_iter = wallet.mapWallet.find(hash);

        // Another wallet's advertisement is not this wallet's to withdraw. The
        // debit counts spendable coins only: abandoning releases what it spent.
        if (wallet_iter == wallet.mapWallet.end()
            || wallet.GetDebit(wallet_iter->second, ISMINE_SPENDABLE) <= 0) {
            continue;
        }

        // nTimeReceived is stored with the wallet transaction, so a restart, which
        // re-pools the transaction with a fresh pool entry time, does not reset it.
        const int64_t age = now - static_cast<int64_t>(wallet_iter->second.nTimeReceived);

        if (age < STALE_BEACON_ADVERTISEMENT_AGE) {
            continue;
        }

        const bool advertisement = std::any_of(
            tx.GetContracts().begin(),
            tx.GetContracts().end(),
            [&](const Contract& contract) {
                return contract.m_type == ContractType::BEACON
                    && contract.m_action == ContractAction::ADD
                    && contract.CopyPayloadAs<BeaconPayload>().m_cpid == cpid;
            });

        // A beacon removal is not an advertisement.
        if (!advertisement) {
            continue;
        }

        // Gone already as a descendant of one retired earlier in this loop.
        if (!mempool.exists(hash)) {
            continue;
        }

        // Put back by a reorganization: it was in a block, so peers have it and
        // can mine it again, and the pool is announcing it. The age measures the
        // first send, not this.
        if (mempool.GetUnbroadcastReason(hash) == std::optional{UnbroadcastReason::Reannounce}) {
            continue;
        }

        // Recursive: a pooled descendant spends its outputs, so it can no more
        // confirm without it than the advertisement itself has.
        std::vector<CTransaction> removed;
        mempool.remove(tx, /*fRecursive=*/true, MemPoolRemovalReason::UNKNOWN, &removed);

        // Relay memory answers getdata before the pool does, for 15 minutes after
        // each announcement, so purge it or peers can still be handed the
        // transactions just withdrawn.
        //
        // ResendUnbroadcastTransactions() runs without cs_main and can undo this:
        // it looks a transaction up in the pool and stores it in relay memory a
        // few microseconds later, so a removal and purge that both fall between
        // the two leave it stored. That window is left open as too small to
        // matter. It comes once every 12 minutes, so about one retirement in 10^8
        // meets it, and no more than one in 70,000 even if the thread were
        // preempted inside it for 10 ms. The resend sends this transaction again
        // only if no peer has fetched it, and the renewal job shares the
        // scheduler thread with it, so only a send from the RPCs or the wizard
        // can meet it at all. One that does can still confirm, as an
        // advertisement a peer holds can. cancelunbroadcasttransaction has the
        // same window.
        for (const CTransaction& removed_tx : removed) {
            RemoveFromRelayMemory(removed_tx.GetHash());
        }

        // Releases the inputs for the next advertisement and abandons the wallet
        // descendants. It refuses a transaction the pool still holds, so the
        // removal above has to come first.
        unsigned int inputs_released = 0;
        const bool abandoned = wallet.AbandonTransaction(hash, &inputs_released);

        LogPrintf("%s: Retired beacon advertisement %s for CPID %s, unconfirmed for %" PRId64 " s: "
                  "%u transaction(s) removed from the mempool, wallet_abandoned=%d, inputs_released=%u",
                  __func__,
                  hash.ToString(),
                  cpid.ToString(),
                  age,
                  removed.size(),
                  abandoned,
                  inputs_released);

        ++retired;
    }

    return retired;
}

std::optional<Beacon> GRC::TryRecentBeaconAdvertisement(const CWallet& wallet, const Cpid& cpid)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (!mempool.HasBeaconForCpid(cpid)) {
        return std::nullopt;
    }

    const int64_t now = GetAdjustedTime();

    // Gathered under the pool lock and checked against the key store after it,
    // which takes its own lock.
    std::vector<Beacon> recent;

    {
        LOCK(mempool.cs);

        for (const auto& [hash, entry] : mempool.mapTx) {
            if (!entry.HasBeacon() || entry.GetBeaconCpid() != cpid) {
                continue;
            }

            const CTransaction& tx = entry.GetTx();

            if (now - static_cast<int64_t>(tx.nTime) >= STALE_BEACON_ADVERTISEMENT_AGE) {
                continue;
            }

            for (const auto& contract : tx.GetContracts()) {
                if (contract.m_type == ContractType::BEACON && contract.m_action == ContractAction::ADD) {
                    const BeaconPayload payload = contract.CopyPayloadAs<BeaconPayload>();

                    if (payload.m_cpid == cpid) {
                        recent.emplace_back(payload.m_beacon.m_public_key, tx.nTime, hash);
                    }
                }
            }
        }
    }

    std::optional<Beacon> newest;

    for (Beacon& beacon : recent) {
        if (wallet.HaveKey(beacon.m_public_key.GetID())
            && (!newest || beacon.m_timestamp > newest->m_timestamp))
        {
            newest = std::move(beacon);
        }
    }

    return newest;
}

AdvertiseBeaconResult GRC::SendBeaconContractV3(
    const Cpid& cpid,
    Beacon beacon,
    OwnershipProof proof,
    const bool force) EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    if (!IsV14Enabled(nBestHeight)) {
        LogPrintf("WARNING: %s: v3 beacons not yet active (requires v14).", __func__);
        return BeaconError::V14_NOT_ENABLED;
    }

    if (!force) {
        if (TryOwnPendingBeacon(cpid)) {
            LogPrintf("%s: Beacon awaiting confirmation already", __func__);
            return BeaconError::PENDING;
        }

        const BeaconOption current_beacon = GetBeaconRegistry().TryActive(cpid, GetAdjustedTime());

        if (current_beacon) {
            LogPrintf("%s: Active beacon already exists for CPID", __func__);
            return BeaconError::NOT_NEEDED;
        }
    }

    const BeaconError error = CheckBeaconTransactionViable(pwalletMain, cpid, /*renewal_access=*/nullptr);

    if (error != BeaconError::NONE) {
        return error;
    }

    // The key is the one the project signed in the proof, so no other can be taken in its place.
    if (KeyKnownForAnotherCpid(cpid, beacon.m_public_key)) {
        return BeaconError::KEY_HELD_BY_ANOTHER_CPID;
    }

    BeaconPayload payload(cpid, beacon, std::move(proof));
    payload.m_version = BeaconPayloadVersionToSend(/* with_proof */ true);

    if (!SignBeaconPayload(payload, ContractAction::ADD, nullptr)) {
        return BeaconError::MISSING_KEY;
    }

    // v3 beacon payloads require contract version >= 3.
    uint32_t contract_version = IsV13Enabled(nBestHeight) ? 3 : 2;

    const auto result_pair = SendContract(
        MakeContract<BeaconPayload>(contract_version, ContractAction::ADD, std::move(payload)));

    if (!result_pair.second.empty()) {
        return BeaconError::TX_FAILED;
    }

    return AdvertiseBeaconResult(std::move(beacon.m_public_key));
}

namespace {

//!
//! \brief Send a new beacon contract for the automated renewal, with a key from
//! the key pool.
//!
//! The key is reserved from the pool as the pool stands, so none is created,
//! and kept only once the advertisement is sent. A send that fails puts it
//! back in the pool, unlabelled. An empty pool is refused before anything is
//! changed.
//!
//! \param cpid           The CPID to create the beacon for.
//! \param renewal_access The automated renewal's access.
//!
//! \return A variant that contains the new public key if successful or a
//! description of the error that occurred.
//!
AdvertiseBeaconResult SendNewBeaconFromKeyPool(const Cpid& cpid, const StakingKeyAccess& renewal_access)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    // Before the check below, which retires a stale advertisement.
    if (pwalletMain->GetKeyPoolSize() == 0) {
        LogPrintf("WARNING: %s: No key in the key pool for a new beacon. A full unlock refills it.", __func__);
        return BeaconError::MISSING_KEY;
    }

    const BeaconError error = CheckBeaconTransactionViable(pwalletMain, cpid, &renewal_access);

    if (error != BeaconError::NONE) {
        return error;
    }

    LogPrintf("%s: Reserving a key from the key pool for %s...", __func__, cpid.ToString());

    // A key that the beacon registry knows under another CPID is passed over,
    // which takes it out of the pool, and the next is reserved (KeyKnownForAnotherCpid()).
    for (;;) {
        // Returns the key to the pool when it goes out of scope, unless it is kept.
        CReserveKey reservation(pwalletMain);
        CPubKey public_key;

        if (!reservation.GetReservedKeyWithoutTopUp(public_key)) {
            LogPrintf("ERROR: %s: No key in the key pool for a new beacon", __func__);
            return BeaconError::MISSING_KEY;
        }

        if (!CheckBeaconPrivateKey(pwalletMain, public_key, &renewal_access)) {
            LogPrintf("ERROR: %s: Failed to verify new beacon key", __func__);
            return BeaconError::MISSING_KEY;
        }

        if (KeyKnownForAnotherCpid(cpid, public_key)) {
            reservation.KeepKey();
            continue;
        }

        AdvertiseBeaconResult result = SendBeaconContract(cpid, public_key, ContractAction::ADD, &renewal_access);

        if (!result.TryPublicKey()) {
            return result;
        }

        reservation.KeepKey();
        LabelBeaconKey(cpid, public_key);

        if (!BackupWallet(*pwalletMain, GetBackupFilename("wallet.dat"))) {
            LogPrintf("WARNING: %s: Failed to backup wallet file", __func__);
        }

        return result;
    }
}

//!
//! \brief Generate keys for and send a new beacon contract.
//!
//! \param cpid           The CPID to create the beacon for.
//! \param renewal_access The automated renewal's access, or nullptr. With it
//! the key comes from the key pool as the pool stands, and none is created;
//! see SendNewBeaconFromKeyPool().
//!
//! \return A variant that contains the new public key if successful or a
//! description of the error that occurred.
//!
AdvertiseBeaconResult SendNewBeacon(const Cpid& cpid, const StakingKeyAccess* renewal_access)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    if (renewal_access) {
        return SendNewBeaconFromKeyPool(cpid, *renewal_access);
    }

    // First, determine whether we can successfully send a beacon contract. The
    // wallet must be unlocked and hold a balance great enough to send a beacon
    // transaction. Otherwise, we may create a bogus beacon key that lingers in
    // the wallet:
    //
    const BeaconError error = CheckBeaconTransactionViable(pwalletMain, cpid, /*renewal_access=*/nullptr);

    if (error != BeaconError::NONE) {
        return error;
    }

    AdvertiseBeaconResult result = GenerateBeaconKey(cpid);

    if (auto key_option = result.TryPublicKey()) {
        result = SendBeaconContract(cpid, std::move(*key_option), ContractAction::ADD, /*renewal_access=*/nullptr);
    }

    return result;
}

//!
//! \brief Send a contract that renews an existing beacon.
//!
//! \param cpid           The CPID to create the beacon for.
//! \param beacon         Contains the public key to renew.
//! \param renewal_access The automated renewal's access, or nullptr.
//!
//! \return A variant that contains the public key if successful or a
//! description of the error that occurred.
//!
AdvertiseBeaconResult RenewBeacon(const Cpid& cpid, const Beacon& beacon, const StakingKeyAccess* renewal_access)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main, pwalletMain->cs_wallet)
{
    if (!beacon.Renewable(GetAdjustedTime())) {
        LogPrintf("%s: Beacon renewal not needed", __func__);
        return BeaconError::NOT_NEEDED;
    }

    LogPrintf("%s: Renewing beacon for %s", __func__, cpid.ToString());

    const BeaconError error = CheckBeaconTransactionViable(pwalletMain, cpid, renewal_access);

    if (error != BeaconError::NONE) {
        return error;
    }

    // A participant may run the wallet on two computers, but only one computer
    // holds the beacon private key. If BOINC also exists on both computers for
    // the same CPID, both nodes will attempt to renew the beacon. Only allow a
    // node with the private key to send the contract:
    //
    if (!CheckBeaconPrivateKey(pwalletMain, beacon.m_public_key, renewal_access)) {
        LogPrintf("WARNING: %s: Missing or invalid private key", __func__);
        return BeaconError::MISSING_KEY;
    }

    return SendBeaconContract(cpid, beacon, ContractAction::ADD, renewal_access);
}
} // anonymous namespace

// -----------------------------------------------------------------------------
// Class: MiningProject
// -----------------------------------------------------------------------------

MiningProject::MiningProject(std::string name,
    Cpid cpid,
    std::string team,
    std::string url,
    double rac)
    : m_name(LowerUnderscore(std::move(name)))
    , m_cpid(std::move(cpid))
    , m_team(std::move(team))
    , m_url(std::move(url))
    , m_rac(std::move(rac))
    , m_error(Error::NONE)
{
    m_team = ToLower(m_team);
}

MiningProject MiningProject::Parse(const std::string& xml)
{
    double rac = 0.0;

    if (!ParseDouble(ExtractXML(xml, "<user_expavg_credit>", "</user_expavg_credit>"), &rac)) {
        LogPrintf("WARN: %s: Unable to parse user RAC from legacy XML data.", __func__);
    }

    MiningProject project(
        ExtractXML(xml, "<project_name>", "</project_name>"),
        Cpid::Parse(ExtractXML(xml, "<external_cpid>", "</external_cpid>")),
        ExtractXML(xml, "<team_name>", "</team_name>"),
        ExtractXML(xml, "<master_url>", "</master_url>"),
        rac);

    if (IsPoolCpid(project.m_cpid) && !gArgs.GetBoolArg("-pooloperator", false)) {
        project.m_error = MiningProject::Error::POOL;
        return project;
    }

    if (project.m_cpid.IsZero()) {
        const std::string external_cpid
            = ExtractXML(xml, "<external_cpid>", "</external_cpid>");

        // Old BOINC server versions may not provide an external CPID element
        // in client_state.xml. For these cases, we'll recompute the external
        // CPID of the project from the internal CPID and email address:
        //
        if (external_cpid.empty()) {
            if (const std::optional<Cpid> cpid = FallbackToCpidByEmail(
                ExtractXML(xml, "<email_hash>", "</email_hash>"),
                ExtractXML(xml, "<cross_project_id>", "</cross_project_id>")))
            {
                project.m_cpid = *cpid;
                return project;
            }
        }

        // Since we cannot match the project using a solo cruncher's email
        // address above, the project may be attached to a pool. We cannot
        // compare the pool's external CPID so we check the username. This
        // is not as accurate, but it prevents the GUI from displaying the
        // "malformed CPID" notice to pool users for BOINC servers that do
        // not reply with an external CPID:
        //
        if (IsPoolUsername(ExtractXML(xml, "<user_name>", "</user_name>"))
            && !gArgs.GetBoolArg("-pooloperator", false))
        {
            project.m_error = MiningProject::Error::POOL;
            return project;
        }

        // For the extremely rare case that a BOINC project assigned a user a
        // CPID that contains only zeroes, double check that a CPID parsed to
        // zero is actually invalid:
        //
        if (MiningId::Parse(external_cpid).Which() != MiningId::Kind::CPID) {
            project.m_error = MiningProject::Error::MALFORMED_CPID;
            return project;
        }
    }

    // We compare the digest of the internal CPID and email address to the
    // external CPID as a smoke test to avoid running with corrupted CPIDs.
    //
    if (!project.m_cpid.Matches(
        ExtractXML(xml, "<cross_project_id>", "</cross_project_id>"),
        Researcher::Email()))
    {
        project.m_error = MiningProject::Error::MISMATCHED_CPID;
    }

    return project;
}

bool MiningProject::Eligible() const
{
    return m_error == Error::NONE;
}

const ProjectEntry* MiningProject::TryWhitelist(const WhitelistSnapshot& whitelist) const
{
    return ResolveWhitelistProject(*this, whitelist);
}

bool MiningProject::Whitelisted(const WhitelistSnapshot& whitelist) const
{
    return TryWhitelist(whitelist) != nullptr;
}

std::string MiningProject::ErrorMessage() const
{
    switch (m_error) {
        case Error::NONE:            return "";
        case Error::INVALID_TEAM:    return _("Invalid team");
        case Error::MALFORMED_CPID:  return _("Malformed CPID");
        case Error::MISMATCHED_CPID: return _("Project email mismatch");
        case Error::POOL:            return _("Pool");
    }

    return _("Unknown error");
}

// -----------------------------------------------------------------------------
// Class: MiningProjectMap
// -----------------------------------------------------------------------------

MiningProjectMap::MiningProjectMap() : m_has_pool_project(false)
{
}

MiningProjectMap MiningProjectMap::Parse(const std::vector<std::string>& xml)
{
    MiningProjectMap projects;

    for (const auto& project_xml : xml) {
        MiningProject project = MiningProject::Parse(project_xml);

        if (project.m_name.empty()) {
            LogPrintf("Skipping invalid BOINC project with empty name.");
            continue;
        }

        projects.Set(std::move(project));
    }

    return projects;
}

MiningProjectMap::const_iterator MiningProjectMap::begin() const
{
    return m_projects.begin();
}

MiningProjectMap::const_iterator MiningProjectMap::end() const
{
    return m_projects.end();
}

MiningProjectMap::size_type MiningProjectMap::size() const
{
    return m_projects.size();
}

bool MiningProjectMap::empty() const
{
    return m_projects.empty();
}

bool MiningProjectMap::ContainsPool() const
{
    return m_has_pool_project;
}

ProjectOption MiningProjectMap::Try(const std::string& name) const
{
    const auto iter = m_projects.find(name);

    if (iter == m_projects.end()) {
        return nullptr;
    }

    return &iter->second;
}

void MiningProjectMap::Set(MiningProject project)
{
    m_has_pool_project |= project.m_error == MiningProject::Error::POOL;
    m_projects.emplace(project.m_name, std::move(project));
}

void MiningProjectMap::ApplyTeamWhitelist(const std::set<std::string>& teams)
{
    for (auto& project_pair : m_projects) {
        MiningProject& project = project_pair.second;

        switch (project.m_error) {
            case MiningProject::Error::NONE:
                if (!teams.empty() && !teams.count(project.m_team)) {
                    project.m_error = MiningProject::Error::INVALID_TEAM;
                }
                break;
            case MiningProject::Error::INVALID_TEAM:
                if (teams.empty() || teams.count(project.m_team)) {
                    project.m_error = MiningProject::Error::NONE;
                }
                break;
            default:
                continue;
        }
    }
}

// -----------------------------------------------------------------------------
// Class: AdvertiseBeaconResult
// -----------------------------------------------------------------------------

AdvertiseBeaconResult::AdvertiseBeaconResult(CPubKey public_key)
    : m_result(std::move(public_key))
{
}

AdvertiseBeaconResult::AdvertiseBeaconResult(const BeaconError error)
    : m_result(error)
{
}

CPubKey* AdvertiseBeaconResult::TryPublicKey()
{
    if (m_result.index() == 0) {
        return &std::get<CPubKey>(m_result);
    }

    return nullptr;
}

const CPubKey* AdvertiseBeaconResult::TryPublicKey() const
{
    if (m_result.index() == 0) {
        return &std::get<CPubKey>(m_result);
    }

    return nullptr;
}

BeaconError AdvertiseBeaconResult::Error() const
{
    if (m_result.index() > 0) {
        return std::get<BeaconError>(m_result);
    }

    return BeaconError::NONE;
}

// -----------------------------------------------------------------------------
// Class: Researcher
// -----------------------------------------------------------------------------

Researcher::Researcher()
    : m_mining_id(MiningId::ForNoncruncher())
    , m_beacon_error(GRC::BeaconError::NONE)
{
}

Researcher::Researcher(
    MiningId mining_id,
    MiningProjectMap projects,
    const GRC::BeaconError beacon_error,
    const bool has_split_cpid
    )
    : m_mining_id(std::move(mining_id))
    , m_projects(std::move(projects))
    , m_beacon_error(beacon_error)
    , m_has_split_cpid(has_split_cpid)
{
}

void Researcher::Initialize()
{
    if (NoncruncherSwitchesOffAnEmail()) {
        LogPrintf(
            "WARNING: noncruncher is set and switches off the email that is "
            "also set, so this node does not claim research rewards. Earlier "
            "releases, from 5.3.2.0, did not read a noncruncher line in "
            "gridcoinresearch.conf. Remove the noncruncher setting to claim "
            "research rewards, or remove the email setting to decline them "
            "without this warning.");
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);
    Reload();
}

//! \brief The automated beacon renewal's token for the staking accessor.
//!
//! Defined and used only in this file, and called only by RunRenewBeaconJob();
//! test/lint/lint-staking-key-access.py fails if it appears anywhere else. With
//! it the hourly renewal signs the beacon payload and the transaction's inputs
//! while the wallet is unlocked for staking only, and the transaction is built
//! in the renewal's fixed shape at the minimum fee.
StakingKeyAccess RenewalStakingKeyAccess()
{
    return StakingKeyAccess();
}

void Researcher::RunRenewBeaconJob()
{
    if (OutOfSyncByAge()) {
        return;
    }

    const ResearcherPtr researcher = Get();

    if (!researcher->Eligible()) {
        return;
    }

    LogPrintf("INFO: %s: Running renew beacon job for %s", __func__, researcher->Id().ToString());

    TRY_LOCK(cs_main, locked_main);

    if (!locked_main) {
        return;
    }

    // Do not perform an automated renewal for participants with existing
    // beacons before a superblock is due. This avoids overwriting beacon
    // timestamps in the beacon registry in a way that causes the renewed
    // beacon to appear ahead of the scraper beacon consensus window. The
    // window begins nActiveBeforeSB seconds before the next superblock.
    // This is four hours by default unless overridden by protocol entry.
    //
    if (!Quorum::SuperblockNeeded(pindexBest->nTime + nActiveBeforeSB.load())) {
        TRY_LOCK(pwalletMain->cs_wallet, locked_wallet);

        if (!locked_wallet) {
            return;
        }

        // The one caller permitted to build while the wallet is unlocked for
        // staking only. It runs hourly on those wallets, and a refusal would
        // let the beacon expire at six months. With the access it renews a
        // beacon, or advertises a new one with a key from the key pool when
        // there is none to renew, in a fixed shape at the minimum fee.
        const StakingKeyAccess renewal_access = RenewalStakingKeyAccess();

        researcher->AdvertiseBeacon(/*force=*/false, &renewal_access);
    } else {
        LogPrint(BCLog::LogFlags::BEACON,
                 "INFO: %s: Skipping beacon renewal while within scraper beacon consensus window.",
                 __func__);
    }
}

std::string Researcher::Email()
{
    std::string email;

    // If the non-cruncher mode flag is set, it should override the email setting. This is especially important now
    // that the read-write settings file is populated, which overrides the settings in the config file. The legacy
    // -investor argument is also supported for backward compatibility.
    if (gArgs.GetBoolArg("-noncruncher", false) || gArgs.GetBoolArg("-investor", false)) return email;

    email = gArgs.GetArg("-email", "");
    email = ToLower(email);

    return email;
}

bool Researcher::ConfiguredForNoncruncherMode(bool log)
{
    if (gArgs.GetBoolArg("-noncruncher", false) || Researcher::Email() == "noncruncher"
        || gArgs.GetBoolArg("-investor", false) || Researcher::Email() == "investor") {
        if (log) LogPrintf("Non-cruncher mode configured. Skipping CPID import.");
        return true;
    }

    return false;
}

bool Researcher::NoncruncherSwitchesOffAnEmail()
{
    if (!gArgs.GetBoolArg("-noncruncher", false)) return false;

    // The settings file was read by its key all along, and so was the legacy
    // investor flag. Neither is new to a node that sets it.
    if (!getRwSetting("noncruncher").isNull()) return false;
    if (gArgs.GetBoolArg("-investor", false)) return false;

    // Email() is empty in non-cruncher mode, so this reads the setting itself.
    const std::string email = ToLower(gArgs.GetArg("-email", ""));

    return !email.empty() && email != "noncruncher" && email != "investor";
}

ResearcherPtr Researcher::Get()
{
    return std::atomic_load(&g_researcher);
}

void Researcher::MarkDirty()
{
    g_researcher_dirty = true;
}

void Researcher::Reload()
{
    // Every user action that can change where (or whether) BOINC lives funnels
    // through here: startup, the researcher wizard (switchMode -> ChangeMode ->
    // Reload), resetcpids, and the interface reload(). Discard the memoized path so
    // this reload re-probes -- a user who installs BOINC after the wallet, then uses
    // the wizard once the chain is synced, must not be served a stale negative.
    ResetBoincDataDirCache();

    if (ConfiguredForNoncruncherMode(true)) {
        StoreResearcher(Researcher()); // Non-cruncher
        return;
    }

    // Don't force an empty email to non-cruncher mode for pool detection:
    if (Researcher::Email().empty()) {
        LogPrintf(
            "WARNING: Please set 'email=<your BOINC account email>' in "
            "gridcoinresearch.conf or 'noncruncher=1' to decline research "
            "rewards");
    }

    LogPrintf("Loading BOINC CPIDs...");

    if (!gArgs.GetArg("-boinckey", "").empty()) {
        // TODO: implement a safer way to export researcher context that does
        // not risk accidental exposure of an internal CPID and email address.
        LogPrintf("WARNING: boinckey is no longer supported.");
    }

    Reload(MiningProjectMap::Parse(FetchProjectsXml()));
}

void Researcher::Reload(MiningProjectMap projects, GRC::BeaconError beacon_error)
{
    // Honor non-cruncher mode on every reload path -- crucially the per-block
    // auto-refresh (Refresh() -> this 2-arg overload), not just the no-arg
    // Reload() used at startup / by resetcpids / switchMode. Without this, a
    // non-cruncher wallet that still has cached BOINC projects (m_projects) has
    // its CPID re-detected on the next block, reasserting a CPID the user opted
    // out of. On a long-lived -multiprocess daemon that stale CPID then persists
    // indefinitely (a fresh monolith process would re-run Initialize()->Reload()
    // and self-heal); it was the root cause of a spurious "approaching the accrual
    // limit" warning on a magnitude-0 non-cruncher. Pass log=false: this runs on
    // every block.
    if (ConfiguredForNoncruncherMode(false)) {
        StoreResearcher(Researcher()); // Non-cruncher
        return;
    }

    const std::set<std::string> team_whitelist = GetTeamWhitelist();

    if (team_whitelist.empty()) {
        LogPrintf("BOINC team requirement inactive at last known block.");
    } else {
        LogPrintf(
            "BOINC team requirement active at last known block. Whitelist: %s",
            boost::algorithm::join(team_whitelist, ", "));
    }

    projects.ApplyTeamWhitelist(team_whitelist);

    MiningId mining_id = MiningId::ForNoncruncher();

    // Enable a user to override CPIDs detected from BOINC's client_state.xml
    // file. This provides some flexibility for a user that needs to manage a
    // split CPID situation or for people that run a wallet on computers that
    // do not have BOINC installed:
    //
    if (gArgs.IsArgSet("-forcecpid")) {
        mining_id = MiningId::Parse(gArgs.GetArg("-forcecpid", ""));

        if (mining_id.Which() == MiningId::Kind::CPID) {
            LogPrintf("Configuration forces CPID: %s", mining_id.ToString());
        } else {
            LogPrintf("ERROR: invalid CPID in -forcecpid");
            mining_id = MiningId::ForNoncruncher();
        }
    }

    if (mining_id.Which() != MiningId::Kind::CPID) {
        for (const auto& project_pair : projects) {
            // Stop searching if the current mining_id already has an active beacon
            const CpidOption cpid = mining_id.TryCpid();
            if (cpid && GetBeaconRegistry().ContainsActive(*cpid)) {
                break;
            }

            TryProjectCpid(mining_id, project_pair.second);
        }
    }

    bool has_split_cpid = false;

    // SplitCpid currently can occur if EITHER project have the right email but thed CPID is not converged, OR
    // the email is mismatched between them or this client, or BOTH. Right now it is too hard to tease all of that
    // out without significant replumbing. So instead if projects not empty run the DetectSplitCpid regardless
    // of whether the mining_id has actually been populated.
    if (!projects.empty()) {
        has_split_cpid = DetectSplitCpid(projects);
    }

    if (const CpidOption cpid = mining_id.TryCpid()) {
        LogPrintf("Selected primary CPID: %s", cpid->ToString());
    } else if (!projects.empty()) {
        LogPrintf("WARNING: no projects eligible for research rewards.");
    }

    StoreResearcher(
        Researcher(std::move(mining_id), std::move(projects), beacon_error, has_split_cpid));
}

void Researcher::Refresh()
{
    if (!g_researcher_dirty) {
        return;
    }

    const ResearcherPtr researcher = Get();

    Reload(researcher->m_projects, researcher->m_beacon_error);
}

const MiningId& Researcher::Id() const
{
    return m_mining_id;
}

const MiningProjectMap& Researcher::Projects() const
{
    return m_projects;
}

ProjectOption Researcher::Project(const std::string& name) const
{
    return m_projects.Try(name);
}

bool Researcher::Eligible() const
{
    if (const CpidOption cpid = m_mining_id.TryCpid()) {
        LOCK(cs_main);
        return GetBeaconRegistry().ContainsActive(*cpid);
    }

    return false;
}

bool Researcher::IsNoncruncher() const
{
    return m_mining_id.Which() == MiningId::Kind::NONCRUNCHER;
}

GRC::Magnitude Researcher::Magnitude() const
{
    if (const auto cpid_option = m_mining_id.TryCpid()) {
        LOCK(cs_main);
        return Quorum::GetMagnitude(*cpid_option);
    }

    return GRC::Magnitude::Zero();
}

bool Researcher::HasRAC() const
{
    for (const auto& iter : m_projects)
    {
        // Only one whitelisted project with positive RAC
        // is required to return true.
        if (iter.second.Eligible() && iter.second.m_rac > 0.0)
        {
            return true;
        }
    }

    return false;
}

CAmount Researcher::Accrual() const
{
    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) {
        return 0;
    }

    LOCK(cs_main);

    if (!pindexBest) {
        return 0;
    }

    const int64_t now = OutOfSyncByAge() ? pindexBest->nTime : GetAdjustedTime();

    return Tally::GetAccrual(*cpid, now, pindexBest);
}

std::optional<CAmount> Researcher::AccrualNearLimit() const
{
    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) {
        return std::nullopt;
    }

    LOCK(cs_main);

    if (!pindexBest) {
        return std::nullopt;
    }

    const int64_t now = OutOfSyncByAge() ? pindexBest->nTime : GetAdjustedTime();

    // A magnitude-0 CPID (e.g. a non-cruncher that still holds a beacon) has
    // MaxReward() == 0, so NearRewardLimit() computes to 0. A 0 threshold is not a
    // real "approaching the accrual cap" signal -- an account with no accrual rate
    // can never approach a cap -- so report no limit (nullopt) rather than a
    // degenerate 0 that a consumer's (accrual >= threshold) test would read as
    // "at the limit" when the accrual is also 0. See ResearcherModel::formatAccrual.
    const CAmount threshold = Tally::AccrualNearLimit(*cpid, now, pindexBest);
    return threshold > 0 ? std::optional<CAmount>(threshold) : std::nullopt;
}

ResearcherStatus Researcher::Status() const
{
    if (Eligible()) {
        return ResearcherStatus::ACTIVE;
    }

    if (m_mining_id.Which() == MiningId::Kind::CPID) {
        return ResearcherStatus::NO_BEACON;
    }

    if (!m_projects.empty()) {
        if (m_projects.ContainsPool()) {
            return ResearcherStatus::POOL;
        }

        return ResearcherStatus::NO_PROJECTS;
    }

    return ResearcherStatus::NONCRUNCHER;
}

std::optional<Beacon> Researcher::TryBeacon() const
{
    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) {
        return std::nullopt;
    }

    LOCK(cs_main);

    const BeaconOption beacon = GetBeaconRegistry().Try(*cpid);

    if (!beacon) {
        return std::nullopt;
    }

    return *beacon;
}

std::optional<Beacon> Researcher::TryPendingBeacon() const
{
    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) {
        return std::nullopt;
    }

    LOCK(cs_main);

    if (std::optional<PendingBeacon> pending_beacon = TryOwnPendingBeacon(*cpid)) {
        return *pending_beacon;
    }

    return std::nullopt;
}

GRC::BeaconError Researcher::BeaconError() const
{
    return m_beacon_error;
}

bool Researcher::hasSplitCpid() const
{
    return m_has_split_cpid;
}

bool Researcher::ChangeMode(const ResearcherMode mode, std::string email)
{
    email = ToLower(email);

    if (mode == ResearcherMode::NONCRUNCHER && ConfiguredForNoncruncherMode()) {
        return true;
    } else if (mode == ResearcherMode::SOLO && email == Email()) {
        return true;
    }

    // Stores the mode and applies it to the running args in one step.
    if (!UpdateRWSettingsForMode(mode, email)) {
        return false;
    }

    {
        LOCK(cs_main);
        Reload();
    }

    return true;
}

AdvertiseBeaconResult Researcher::AdvertiseBeacon(const bool force, const StakingKeyAccess* renewal_access)
{
    const CpidOption cpid = m_mining_id.TryCpid();

    if (!cpid) {
        return GRC::BeaconError::NO_CPID;
    }

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const BeaconRegistry& beacons = GetBeaconRegistry();
    const BeaconOption current_beacon = beacons.TryActive(*cpid, GetAdjustedTime());

    AdvertiseBeaconResult result(GRC::BeaconError::NONE);

    // The renewal's access goes to a renewal, and to a new beacon when there is
    // none to renew. A forced advertisement is a user's, and does not use it.
    if (force) {
        result = SendNewBeacon(*cpid, /*renewal_access=*/nullptr);
    } else if (TryOwnPendingBeacon(*cpid)) {
        LogPrintf("%s: Beacon awaiting confirmation already", __func__);
        return GRC::BeaconError::PENDING;
    } else if (!current_beacon) {
        result = SendNewBeacon(*cpid, renewal_access);
    } else {
        result = RenewBeacon(*cpid, *current_beacon, renewal_access);
    }

    // Errors that describe the moment are not kept. The snapshot maps the stored
    // error to the beacon status, which would otherwise read "Waiting for
    // sync..." after the node caught up, or report the advertisement as in the
    // mempool after it confirmed. The snapshot finds an advertisement in the
    // mempool itself.
    switch (result.Error()) {
        case GRC::BeaconError::NOT_NEEDED:
        case GRC::BeaconError::OUT_OF_SYNC:
        case GRC::BeaconError::ALEADY_IN_MEMPOOL:
            break;
        default:
            m_beacon_error = result.Error();
    }

    uiInterface.BeaconChanged();

    return result;
}

AdvertiseBeaconResult Researcher::RevokeBeacon(const Cpid cpid)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);

    const BeaconOption beacon = GetBeaconRegistry().Try(cpid);

    if (!beacon) {
        LogPrintf("ERROR: %s: No active beacon for %s", __func__, cpid.ToString());
        return GRC::BeaconError::NO_CPID;
    }

    return SendBeaconContract(cpid, *beacon, ContractAction::REMOVE, /*renewal_access=*/nullptr);
}

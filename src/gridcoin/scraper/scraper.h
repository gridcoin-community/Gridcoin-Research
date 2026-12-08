// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.
#ifndef GRIDCOIN_SCRAPER_SCRAPER_H
#define GRIDCOIN_SCRAPER_SCRAPER_H

#include <atomic>
#include <inttypes.h>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>
#include <map>

#include "sync.h"
#include "wallet/wallet.h"

#include <memory>
#include "net.h"
#include "rpc/protocol.h"

// See fwd.h for certain forward declarations that need to be included in other areas.
#include "gridcoin/scraper/fwd.h"
#include "gridcoin/superblock.h"

// Thread safety. See scraper.cpp for documentation.
extern CCriticalSection cs_Scraper;
extern CCriticalSection cs_ScraperGlobals;
extern CCriticalSection cs_StructScraperFileManifest;
extern CCriticalSection cs_ConvergedStats;
extern CCriticalSection cs_ConvergedScraperStatsCache;
extern CCriticalSection cs_TeamIDMap;
extern CCriticalSection cs_VerifiedBeacons;

/********************************************
* Global Defaults (externs for header file) *
*********************************************/

// The definitions in scraper.cpp carry GUARDED_BY(cs_ScraperGlobals);
// mirror the annotation onto the extern decls so cross-TU readers see
// the requirement. A setting that is read on its own is an atomic and
// unguarded. Settings that are read together, such as the convergence
// minimum with the convergence ratio, stay under cs_ScraperGlobals so a
// reader sees all of them before or all of them after a protocol entry
// is applied.
extern unsigned int nScraperSleep GUARDED_BY(cs_ScraperGlobals);
extern std::atomic<unsigned int> nActiveBeforeSB;

extern std::atomic<bool> fExplorer;

extern std::atomic<bool> SCRAPER_RETAIN_NONCURRENT_FILES;
extern std::atomic<int64_t> SCRAPER_FILE_RETENTION_TIME;
extern std::atomic<int64_t> EXPLORER_EXTENDED_FILE_RETENTION_TIME;
extern std::atomic<bool> SCRAPER_CMANIFEST_RETAIN_NONCURRENT;
extern int64_t SCRAPER_CMANIFEST_RETENTION_TIME GUARDED_BY(cs_ScraperGlobals);
extern std::atomic<bool> SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES;
extern std::atomic<double> MAG_ROUND;
extern std::atomic<double> NETWORK_MAGNITUDE;
extern std::atomic<double> CPID_MAG_LIMIT;
extern unsigned int SCRAPER_CONVERGENCE_MINIMUM GUARDED_BY(cs_ScraperGlobals);
extern double SCRAPER_CONVERGENCE_RATIO GUARDED_BY(cs_ScraperGlobals);
extern std::atomic<double> CONVERGENCE_BY_PROJECT_RATIO;
extern std::atomic<bool> ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD;
extern unsigned int SCRAPER_MISBEHAVING_NODE_BANSCORE GUARDED_BY(cs_ScraperGlobals);
extern std::atomic<bool> REQUIRE_TEAM_WHITELIST_MEMBERSHIP;
extern std::string TEAM_WHITELIST GUARDED_BY(cs_ScraperGlobals);
extern std::string EXTERNAL_ADAPTER_PROJECTS GUARDED_BY(cs_ScraperGlobals);
extern int64_t SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD GUARDED_BY(cs_ScraperGlobals);

/**
 * @brief Sets scrapersleep and activebeforesb from the -scrapersleep and -activebeforesb arguments, clamped, and keeps
 * these values as the two settings' startup values. The other settings start at their built-in defaults. From block
 * version 15 a setting with no usable protocol entry takes its startup value.
 */
void ScraperApplyStartupArgs();

/** Enum for scraper log attributes */
enum class logattribute
{
    // Can't use ERROR here because it is defined already in windows.h.
    ERR,
    INFO,
    WARNING,
    CRITICAL
};

/** Defines scraper file manifest entry. These are the entries for individual project stats file downloads. */
struct ScraperFileManifestEntry
{
    std::string filename; // Filename
    std::string project;
    uint256 hash; // hash of file
    int64_t timestamp = 0;
    bool current = true;
    bool excludefromcsmanifest = true;
    std::string filetype;
    double all_cpid_total_credit = 0;
    bool no_records = true;
};

/**
 * @brief Defines the scaper file manifest map.
 * --------- filename ---ScraperFileManifestEntry
 * std::map<std::string, ScraperFileManifestEntry> ScraperFileManifestMap
 */
typedef std::map<std::string, ScraperFileManifestEntry> ScraperFileManifestMap;

/** Defines a structure that combines the ScraperFileManifestMap along with a map hash, the block hash of the
 * consensus block, and the time that the above fields were updated.
 */
struct ScraperFileManifest
{
    ScraperFileManifestMap mScraperFileManifest;
    uint256 nFileManifestMapHash;
    uint256 nConsensusBlockHash;
    //! Height of nConsensusBlockHash. In-memory only (refreshed each cycle in StoreBeaconList alongside
    //! nConsensusBlockHash); not part of the persisted file-manifest CSV. Read under
    //! cs_StructScraperFileManifest at manifest emit time -- no cs_main reacquire needed -- to drive
    //! height-gated emit behavior.
    int nConsensusBlockHeight {0};
    int64_t timestamp = 0;
};

// Both TeamIDMap and ProjTeamETags are protected by cs_TeamIDMap.
/** Stores the team IDs for each team keyed by project. (Team ID's are different for the same team across different
 * projects.)
 * --------- project -------------team name -- teamID
 * std::map<std::string, std::map<std::string, int64_t>> mTeamIDs
 */
typedef std::map<std::string, std::map<std::string, int64_t>> mTeamIDs;

/*********************
* Functions          *
*********************/

/**
 * @brief Returns the hash of the provided input file path. If the file path cannot be resolved or an exception occurs
 * in processing the file, a null hash is returned.
 * @param inputfile
 * @return uint256 hash
 */
uint256 GetFileHash(const fs::path& inputfile);
/**
 * @brief Provides the computed scraper stats and verified beacons from the input converged manifest
 * @param StructConvergedManifest
 * @return ScraperStatsVerifiedBeaconsTotalCredits
 */
ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsByConvergedManifest(const GRC::WhitelistSnapshot& greylist,
                                                                           const ConvergedManifest& StructConvergedManifest,
                                                                           const bool checked_values);
/**
 * @brief Gets a copy of the extended scrapers cache global. This global is an extension of the appcache in that it
 * retains deleted entries with a deleted flag.
 * @return AppCacheSectionExt
 */
AppCacheSectionExt GetExtendedScrapersCache();
/**
 * @brief Returns whether this node is authorized to download statistics.
 * @return bool
 */
bool IsScraperAuthorized();
/**
 * @brief Returns whether the scraper stays quiet, culling the manifests it receives but neither downloading
 * statistics nor publishing manifests, because the superblock is not due within activebeforesb seconds.
 * @param superblock_age Age of the current superblock in seconds
 * @param active_before_sb Seconds before the superblock is due that the scraper starts work (activebeforesb)
 * @return bool
 */
bool ScraperQuiet(int64_t superblock_age, int64_t active_before_sb);
/**
 * @brief Returns whether this node is authorized to broadcast statistics manifests to the network as a scraper.
 * @param AddressOut
 * @param KeyOut
 * @param access The scraper thread's staking access, with which the key is reached while the wallet is unlocked for
 * staking only. nullptr for any other caller, which then needs a full unlock of an encrypted wallet.
 * @return bool
 *
 * The idea here is that there are two levels of authorization. The first level is whether any
 * node can operate as a "scraper", in other words, download the stats files themselves.
 * The second level, which is the IsScraperAuthorizedToBroadcastManifests() function,
 * is to authorize a particular node to actually be able to publish manifests.
 * The second function is intended to override the first, with the first being a network wide
 * policy. So to be clear, if the network wide policy has IsScraperAuthorized() set to false
 * then ONLY nodes that have IsScraperAuthorizedToBroadcastManifests() can download stats at all.
 * If IsScraperAuthorized() is set to true, then you have two levels of operation allowed.
 * Nodes can run -scraper and download stats for themselves. They will only be able to publish
 * manifests if for that node IsScraperAuthorizedToBroadcastManifests() evaluates to true.
 * This allows flexibility in network policy, and will allow us to convert from a scraper based
 * approach to convergence back to individual node stats download and convergence without a lot of
 * headaches.
 *
 * This function checks to see if the local node is authorized to publish manifests. Note that this code could be
 * modified to bypass this check, so messages sent will also be validated on receipt by the complement
 * to this function, IsManifestAuthorized(CKey& Key) in the CScraperManifest class.
 */
bool IsScraperAuthorizedToBroadcastManifests(CTxDestination& AddressOut, CKey& KeyOut, const StakingKeyAccess* access);
/**
 * @brief Returns whether the scraper with the input public key at the input time has exceeded the maximum allowable
 * manifest publishing rate. This is a DoS function and is used to issue misbehavior points, which could result in banning
 * the node that has exceeded the max publishing rate.
 * @param nTime
 * @param PubKey
 * @return bool
 *
 * This function computes the average time between manifests as a function of the last 10 received manifests
 * plus the nTime provided as the argument. This gives ten intervals for sampling between manifests. If the
 * average time between manifests is less than 50% of the nScraperSleep interval, or the most recent manifest
 * for a scraper is more than five minutes in the future (accounts for clock skew) then the publishing rate
 * of the scraper is deemed too high. This is actually used in CScraperManifest::IsManifestAuthorized to ban
 * a scraper that is abusing the network by sending too many manifests over a very short period of time.
 */
bool IsScraperMaximumManifestPublishingRateExceeded(int64_t& nTime, CPubKey& PubKey) EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest);
/**
 * @brief Generates a superblock (contract) from the current convergence. It will construct/update the convergence if needed.
 * @param bStoreConvergedStats
 * @param bContractDirectFromStatsUpdate
 * @param bFromHousekeeping
 * @return GRC::Superblock
 */
GRC::Superblock ScraperGetSuperblockContract(bool bStoreConvergedStats = false, bool bContractDirectFromStatsUpdate = false,
                                             bool bFromHousekeeping = false);
/**
 * @brief Gets the verified beacon ID's from the input converged manifest (overloaded)
 * @param StructConvergedManifest
 * @return std::vector<uint160> of beacon ID's
 */
std::vector<uint160> GetVerifiedBeaconIDs(const ConvergedManifest& StructConvergedManifest);
/**
 * @brief Gets the verified beacon ID's from the input VerifiedBeaconMap (overloaded)
 * @param VerifiedBeaconMap
 * @return std::vector<uint160> of beacon ID's
 */
std::vector<uint160> GetVerifiedBeaconIDs(const ScraperPendingBeaconMap& VerifiedBeaconMap);
/**
 * @brief Returns the scraper stats and verified beacons in one structure from the input ConvergedScraperStats
 * @param stats
 * @return ScraperStatsVerifiedBeaconsTotalCredits
 */
ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsVerifiedBeaconsTotalCredits(const ConvergedScraperStats &stats);
/**
 * @brief Returns a map of pending beacons
 * @return ScraperPendingBeaconMap of pending beacons
 */
ScraperPendingBeaconMap GetPendingBeaconsForReport();
/**
 * @brief Returns a map of verified beacons
 * @param from_global
 * @return ScraperPendingBeaconMap of verified beacons
 */
ScraperPendingBeaconMap GetVerifiedBeaconsForReport(bool from_global = false);

/** Vector of strings that correspond with the statsobjecttype ENUM class */
static std::vector<std::string> vstatsobjecttypestrings = { "NetWorkWide", "byCPID", "byProject", "byCPIDbyProject" };

/** Vector of strings that correspond with the scraperSBvalidationtype ENUM class */
static std::vector<std::string> scraperSBvalidationtypestrings = {
    "Invalid",
    "Unknown",
    "CurrentCachedConvergence",
    "CachedPastConvergence",
    "ManifestLevelConvergence",
    "ProjectLevelConvergence"
};

/**
 * @brief Returns text that corresponds to the input statsobjecttype
 * @param StatsObjType
 * @return std::string
 */
const std::string GetTextForstatsobjecttype(statsobjecttype StatsObjType);

/**
 * @brief Returns text that corresponds to the input scraperSBvalidationtype
 * @param ScraperSBValidationType
 * @return std::string
 */
const std::string GetTextForscraperSBvalidationtype(scraperSBvalidationtype ScraperSBValidationType);

/**
 * @brief Rounds the double floating point magnitude according to the global parameter MAG_ROUND.
 * @param dMag
 * @return double
 */
double MagRound(double dMag);

/**
 * @brief Computes statistics from a provided project object
 * @param project
 * @param ProjectData
 * @param projectmag
 * @param mScraperStats
 * @return bool true if successful. On false, mScraperStats is empty.
 */
bool LoadProjectObjectToStatsByCPID(const std::string& project, const SerializeData& ProjectData, const double& projectmag,
                                    ScraperStats& mScraperStats, const bool checked_values);

/**
 * @brief Returns the number of scrapers required for a supermajority when determining a convergence. This is a CONSENSUS
 * critical function
 * @param nScraperCount
 * @return unsigned int
 */
unsigned int NumScrapersForSupermajority(unsigned int nScraperCount);

/**
 * @brief Gives the manifests that a supermajority of the scrapers agree on. This is a CONSENSUS critical function. From
 * v15 the construction of a convergence takes the first agreement it gives, and the validation of a superblock by
 * manifest takes the agreements that have the hint of the superblock.
 *
 * Manifests agree when they have the same part hashes in the same order, the same consensus block and the same project
 * names in the same order. A manifest whose content hash is not the hash of its part hashes and its consensus block is
 * in no agreement. An agreement is of a supermajority of the scrapers in manifests_by_scraper: that many scrapers each
 * hold a manifest in it.
 * @param manifests_by_scraper The manifests binned by scraper, as ScraperCullAndBinCScraperManifests() gives them.
 * @return The agreements, ordered by the time of the latest manifest of each, latest first.
 */
std::vector<ManifestAgreement> ManifestsAgreedBySupermajority(const mmCSManifestsBinnedByScraper& manifests_by_scraper);

/** Gets a vector of projects that require an external adapter for the scrapers to pull statistics. */
std::vector<std::string> GetProjectsExternalAdapterRequired();

/** Returns the set of project master URLs for which ownership proof public keys are available. */
std::set<std::string> GetProjectsWithOwnershipProofSupport();

/**
 * @brief Removes duplicate project ownership proof public keys.
 *
 * Each project is expected to have its own key, so a key found under more than one project is treated as a
 * misconfiguration and removed for all of them. Keys are compared by their DER encoding, so the same key in
 * different PEM text is still a duplicate. A key that does not parse is left alone.
 *
 * @param project_public_keys Project RSA public keys (PEM) by normalized master URL.
 * @return The master URLs whose keys were removed.
 */
std::vector<std::string> RemoveDuplicateProjectPublicKeys(std::map<std::string, std::string>& project_public_keys);

/**
 * @brief Finds the pending beacon that a project stats user record verifies through a v3 ownership proof.
 *
 * A candidate verifies when its proof names the project whose stats are being processed, its account ID is the
 * user record's account ID, and that project's RSA public key verifies the signature over
 * "{account_id} {beacon_public_key_hex}".
 *
 * @param candidates Pending beacon map entries with ownership proofs for the user record's CPID.
 * @param project_master_url Normalized master URL of the project whose stats are being processed.
 * @param user_account_id Account ID from the user record.
 * @param project_public_keys Project RSA public keys (PEM) by normalized master URL.
 * @param signature_failures Incremented for each candidate for this project and account whose signature did not
 *                           verify.
 * @return The candidate that verified, or nullptr if none did.
 */
const ScraperPendingBeaconMap::value_type* FindOwnershipProofVerifiedBeacon(
    const std::vector<const ScraperPendingBeaconMap::value_type*>& candidates,
    const std::string& project_master_url,
    uint32_t user_account_id,
    const std::map<std::string, std::string>& project_public_keys,
    unsigned int& signature_failures);

/**
 * @brief Gives a string as it is used for part of a file name.
 *
 * savescraperfilemanifest builds the name of each file it writes from a project name and its ETag, and writes
 * each file under a plain name in the dump directory.
 *
 * @param str A project name or an ETag.
 * @return The string without the characters / \ : * ? " < > | and without control characters. Other characters,
 * spaces included, are kept.
 */
std::string ToPlainFileNamePart(const std::string& str);

#endif // GRIDCOIN_SCRAPER_SCRAPER_H

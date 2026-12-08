// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "node/ui_interface.h"
#include "node/shutdown.h"
#include "random.h"
#include "rpc/server.h"
#include "rpc/util.h"

#include "gridcoin/appcache.h"
#include "gridcoin/beacon.h"
#include "gridcoin/crypto/rsaverify.h"
#include "gridcoin/project.h"
#include "gridcoin/protocol.h"
#include "gridcoin/quorum.h"
#include "gridcoin/scraper/http.h"
#include "gridcoin/scraper/scraper.h"
#include "gridcoin/scraper/scraper_net.h"
#include "gridcoin/scraper/scraper_registry.h"
#include "gridcoin/superblock.h"
#include "gridcoin/support/block_finder.h"
#include "gridcoin/support/xml.h"
#include "consensus/consensus.h"
#include "util/fsmodes.h"

#include <zlib.h>
#include <cmath>
#include <limits>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/iostreams/copy.hpp>
#include <boost/iostreams/filter/gzip.hpp>
#include <boost/iostreams/filtering_stream.hpp>
#include <boost/date_time/posix_time/posix_time.hpp>
#include <boost/exception/exception.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/iostreams/stream.hpp>
#include <boost/iostreams/device/array.hpp>
#include <boost/date_time.hpp>
#include <boost/date_time/gregorian/gregorian.hpp>
#include <boost/date_time/gregorian/greg_date.hpp>
#include <util/strencodings.h>
#include <optional>
#include <random>
#include <stdexcept>
#include <type_traits>
#include <util/string.h>

using namespace GRC;
namespace boostio = boost::iostreams;

// These are initialized empty. GetDataDir() cannot be called here. It is too early.
fs::path pathDataDir = {};
fs::path pathScraper = {};

// Externals
extern CWallet* pwalletMain;

// Thread safety
/**
 * @brief Protects the scraper at large in portions of the scraper processing that need to be single threaded. The holding
 * of this lock in general should be minimized.
 */
CCriticalSection cs_Scraper;
/**
 * @brief Protects the scraper globals
 */
CCriticalSection cs_ScraperGlobals;
/**
 * @brief Protects the main scraper file manifest structure. This is the primary global state machine for the scraper on the
 * file side.
 */
CCriticalSection cs_StructScraperFileManifest;
/**
 * @brief Protects access to the ConvergedStats.csv.gz compressed statistics map output file.
 */
CCriticalSection cs_ConvergedStats;
/**
 * @brief Protects the global converged scraper stats cache, which is populated by periodic runs of the scraper and/or
 * subscriber loop, and is used to validate superblocks.
 */
CCriticalSection cs_ConvergedScraperStatsCache;
/**
 * @brief Protects the team ID map
 */
CCriticalSection cs_TeamIDMap;
/**
 * @brief Protects the global map for verified beacons, g_verified_beacons
 */
CCriticalSection cs_VerifiedBeacons;
/**
 * @brief Protects the global map for project public keys, g_project_public_keys
 */
CCriticalSection cs_ProjectPublicKeys;

/**
 * @brief Flag that indicates whether the scraper is supposed to be active.
 *
 * Written exclusively from GRC::Initialize() (gridcoin.cpp) at startup
 * before any scraper thread runs; read on the scraper thread inside the
 * main loop. atomic<bool> covers the cross-thread visibility.
 */
std::atomic<bool> fScraperActive {false};
/**
 * @brief Vector of usernames and passwords for access to project sites which require logins to meet GDPR requirements
 *
 * Protected by cs_Scraper. All access paths — UserpassPopulated, the userpass
 * utility class, and the DownloadProject* helpers — are reached only from the
 * download section of Scraper() (the LOCK(cs_Scraper) at the start of the
 * "section to download statistics" block). This covers both the main scraper
 * thread loop and the reentrant ScraperSingleShot path (called by
 * ScraperGetSuperblockContract from the staking miner thread, RPC threads,
 * and ScraperHousekeeping); the singleshot path enters the same critical
 * section.
 */
std::vector<std::pair<std::string, std::string>> vuserpass GUARDED_BY(cs_Scraper);
/**
 * @brief Vector of team IDs for whitelisted teams across the different whitelisted projects. When the team requirement is
 * imposed this is important to correlate teams, since each project uses an independent ID for team names. I.e. Gridcoin
 * in one project will have, in general, a different ID, than another project.
 *
 * Currently unused; retained for future per-project team-id correlation work.
 */
std::vector<std::pair<std::string, int64_t>> vprojectteamids;
/// Cumulative download/upload byte counts. Written by ProcessProjectRacFileByCPID
/// and read from the "download size so far..." log line in Scraper(). Both call
/// sites are inside the LOCK(cs_Scraper) covering the download section, so the
/// data is effectively cs_Scraper-protected (the singleshot reentrant path also
/// enters that critical section).
int64_t ndownloadsize GUARDED_BY(cs_Scraper) = 0;
int64_t nuploadsize GUARDED_BY(cs_Scraper) = 0;

//!
//! \brief Normalize a project master URL for consistent map key comparison.
//!
//! Ensures a trailing slash so that URLs from the whitelist (via BaseUrl())
//! and from user-provided ownership proofs match reliably.
//!
static std::string NormalizeProjectUrl(std::string url)
{
    url = TrimString(url);

    if (!url.empty() && url.back() != '/') {
        url += '/';
    }

    return url;
}

/*********************
* Global Defaults    *
*********************/

namespace {
// The built-in default of each scraper setting that a protocol entry can set. Every setting starts at its default,
// except that scrapersleep and activebeforesb take their arguments when given (ScraperApplyStartupArgs()). From block
// version 15 a setting with no usable protocol entry goes back to the value it started with.
constexpr unsigned int DEFAULT_SCRAPER_SLEEP = 300000;
constexpr unsigned int DEFAULT_ACTIVE_BEFORE_SB = 14400;
constexpr bool DEFAULT_SCRAPER_RETAIN_NONCURRENT_FILES = true;
constexpr int64_t DEFAULT_SCRAPER_FILE_RETENTION_TIME = 48 * 3600;
constexpr int64_t DEFAULT_EXPLORER_EXTENDED_FILE_RETENTION_TIME = 168 * 3600;
constexpr bool DEFAULT_SCRAPER_CMANIFEST_RETAIN_NONCURRENT = true;
constexpr int64_t DEFAULT_SCRAPER_CMANIFEST_RETENTION_TIME = 48 * 3600;
constexpr bool DEFAULT_SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES = false;
constexpr double DEFAULT_MAG_ROUND = 0.01;
constexpr double DEFAULT_NETWORK_MAGNITUDE = 115000;
constexpr double DEFAULT_CPID_MAG_LIMIT = GRC::Magnitude::MAX;
constexpr unsigned int DEFAULT_SCRAPER_CONVERGENCE_MINIMUM = 2;
constexpr double DEFAULT_SCRAPER_CONVERGENCE_RATIO = 0.6;
constexpr double DEFAULT_CONVERGENCE_BY_PROJECT_RATIO = 0.75;
constexpr bool DEFAULT_ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD = false;
constexpr unsigned int DEFAULT_SCRAPER_MISBEHAVING_NODE_BANSCORE = 0;
constexpr bool DEFAULT_REQUIRE_TEAM_WHITELIST_MEMBERSHIP = false;
const std::string DEFAULT_TEAM_WHITELIST = "Gridcoin";
const std::string DEFAULT_EXTERNAL_ADAPTER_PROJECTS {};
constexpr int64_t DEFAULT_SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD = 300;
} // anonymous namespace

// scrapersleep and activebeforesb can be set from the config file or the command line (ScraperApplyStartupArgs()), and
// every setting by a protocol entry (ScraperApplyAppCacheEntries()), which takes precedence.

/** The amount of time to wait between scraper loop runs. This is in
 * milliseconds.
 */
unsigned int nScraperSleep GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_SLEEP;
/** The amount of time before SB is due to start scraping. This is in
 * seconds.
 */
std::atomic<unsigned int> nActiveBeforeSB {DEFAULT_ACTIVE_BEFORE_SB};
/** The values scrapersleep and activebeforesb started with: the defaults, or the arguments when given. */
unsigned int nScraperSleepAtStartup GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_SLEEP;
std::atomic<unsigned int> nActiveBeforeSBAtStartup {DEFAULT_ACTIVE_BEFORE_SB};

/** Explorer mode flag. Only effective if scraper is active. */
std::atomic<bool> fExplorer {false};

// These can be overridden by ScraperApplyAppCacheEntries() and are likely consensus affecting parameters.

/** The flag to control whether non-current statistics files are retained. */
std::atomic<bool> SCRAPER_RETAIN_NONCURRENT_FILES {DEFAULT_SCRAPER_RETAIN_NONCURRENT_FILES};
/** Define 48 hour retention time for stats files, current or not. */
std::atomic<int64_t> SCRAPER_FILE_RETENTION_TIME {DEFAULT_SCRAPER_FILE_RETENTION_TIME};
/** Define extended file retention time for explorer mode. */
std::atomic<int64_t> EXPLORER_EXTENDED_FILE_RETENTION_TIME {DEFAULT_EXPLORER_EXTENDED_FILE_RETENTION_TIME};
/** Define whether prior CScraperManifests are kept. */
std::atomic<bool> SCRAPER_CMANIFEST_RETAIN_NONCURRENT {DEFAULT_SCRAPER_CMANIFEST_RETAIN_NONCURRENT};
/** Define CManifest scraper object retention time. */
int64_t SCRAPER_CMANIFEST_RETENTION_TIME GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_CMANIFEST_RETENTION_TIME;
/** Define whether non-current proj files are included published manifests. */
std::atomic<bool> SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES {DEFAULT_SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES};

// These are atomics so no explicit locking required.
/** Define significance level for magnitude rounding in the scraper. */
std::atomic<double> MAG_ROUND = DEFAULT_MAG_ROUND;
/** Define network-wide total magnitude */
std::atomic<double> NETWORK_MAGNITUDE = DEFAULT_NETWORK_MAGNITUDE;
/** Define magnitude limit for CPID magnitude entry. */
std::atomic<double> CPID_MAG_LIMIT = DEFAULT_CPID_MAG_LIMIT;

// The settings below are consensus critical.
/**
 * This sets the minimum number of scrapers that must be available to form a convergence.
 * Above this minimum, the ratio is followed. For example, if there are 4 scrapers, a ratio
 * of 0.6 would require CEILING(0.6 * 4) = 3. See NumScrapersForSupermajority below.
 * If there is only 1 scraper available, and the minimum is 2, then a convergence
 * will not happen. Setting this below 2 will allow convergence to happen without
 * cross checking, and is undesirable, because the scrapers are not supposed to be
 * trusted entities.
 */
unsigned int SCRAPER_CONVERGENCE_MINIMUM GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_CONVERGENCE_MINIMUM;
/** 0.6 seems like a reasonable standard for agreement. It will require...
 * 2 out of 3, 3 out of 4, 3 out of 5, 4 out of 6, 5 out of 7, 5 out of 8, etc.
 */
double SCRAPER_CONVERGENCE_RATIO GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_CONVERGENCE_RATIO;
/** By Project Fallback convergence rule as a ratio of projects converged vs whitelist.
 * For 20 whitelisted projects this means up to five can be excluded and a contract formed.
 */
std::atomic<double> CONVERGENCE_BY_PROJECT_RATIO {DEFAULT_CONVERGENCE_BY_PROJECT_RATIO};
/** Allow non-scraper nodes to download stats */
std::atomic<bool> ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD {DEFAULT_ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD};
/** Misbehaving scraper node banscore */
unsigned int SCRAPER_MISBEHAVING_NODE_BANSCORE GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_MISBEHAVING_NODE_BANSCORE;
/** Require team membership in team whitelist */
std::atomic<bool> REQUIRE_TEAM_WHITELIST_MEMBERSHIP {DEFAULT_REQUIRE_TEAM_WHITELIST_MEMBERSHIP};
/** Default team whitelist. Remember this will be overridden by appcache entries. */
std::string TEAM_WHITELIST GUARDED_BY(cs_ScraperGlobals) = DEFAULT_TEAM_WHITELIST;
/** This is a short term place to hold projects that require an external adapter for the scrapers. This will be retired after
  the block v13/superblock v3/project v4 mandatory */
std::string EXTERNAL_ADAPTER_PROJECTS GUARDED_BY(cs_ScraperGlobals) = DEFAULT_EXTERNAL_ADAPTER_PROJECTS;
/** This is the period after the deauthorizing of a scraper in seconds before the nodes will start
 * to assign banscore to nodes sending unauthorized manifests.
 */
int64_t SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD GUARDED_BY(cs_ScraperGlobals) = DEFAULT_SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD;

mTeamIDs TeamIDMap GUARDED_BY(cs_TeamIDMap);

/** ProjTeamETags is not persisted to disk. There would be little to be gained by doing so. The scrapers are restarted very
 * rarely, and on restart, this would only save downloading team files for those projects that have one or TeamIDs missing
 * AND an ETag had NOT changed since the last pull, IF REQUIRE_TEAM_WHITELIST_MEMBERSHIP is true. Not worth the complexity.
 * ----------- project ---- eTag
 * std::map<std::string, std::string> mProjectTeamETags
 */
typedef std::map<std::string, std::string> mProjectTeamETags;
/** Global map that holds the team etag entries for each project. */
mProjectTeamETags ProjTeamETags GUARDED_BY(cs_TeamIDMap);


/** Gets a vector of teams that are whitelisted. This is only used when REQUIRE_TEAM_WHITELIST_MEMBERSHIP is true. */
std::vector<std::string> GetTeamWhiteList();

/** Global that stores file manifest state for the scraper */
ScraperFileManifest StructScraperFileManifest GUARDED_BY(cs_StructScraperFileManifest) = {};

// Although scraper_net.h declares these maps, we define them here instead of
// in scraper_net.cpp to ensure that the executable destroys these objects in
// order. They need to be destroyed after ConvergedScraperStatsCache:
/** Protects CSplitBlob::mapParts */
CCriticalSection CSplitBlob::cs_mapParts;
/** Protects CScraperManifest::mapManifest and CScraperManifest::mapPendingDeletedManifest */
CCriticalSection CScraperManifest::cs_mapManifest;
/** Protects CSplitBlob::mapParts */
std::map<uint256, CSplitBlob::CPart> CSplitBlob::mapParts;
/** Global that stores published/received manifests via smart shared pointers indexed by manifest hash */
std::map<uint256, std::shared_ptr<CScraperManifest>> CScraperManifest::mapManifest;
/** Counts the changes to the manifests held with all of their parts. See the declaration. */
std::atomic<uint64_t> CScraperManifest::nManifestGeneration{0};

/** Global cache for converged scraper stats. */
ConvergedScraperStats ConvergedScraperStatsCache GUARDED_BY(cs_ConvergedScraperStatsCache) = {};

/**
 * @brief Scraper logger function
 * @param eType
 * @param sCall
 * @param sMessage
 */
void _log(logattribute eType, const std::string& sCall, const std::string& sMessage);

template<typename T>
/**
 * @brief Applies app cache entries from the protocol appcache section to the scraper global variables
 * @param key
 * @param result
 */
void ApplyCache(const std::string& key, T& result);


const std::string GetTextForstatsobjecttype(statsobjecttype StatsObjType)
{
    return vstatsobjecttypestrings[static_cast<int>(StatsObjType)];
}

const std::string GetTextForscraperSBvalidationtype(scraperSBvalidationtype ScraperSBValidationType)
{
    return scraperSBvalidationtypestrings[static_cast<int>(ScraperSBValidationType)];
}

double MagRound(double dMag)
{
    const double mag_round = MAG_ROUND.load();

    return round(dMag / mag_round) * mag_round;
}

//! \brief Whether a statistics value is one that the rules beginning with
//! block version 15 accept: a finite number that is not negative.
static bool IsUsableStatsValue(const double value)
{
    return std::isfinite(value) && value >= 0.0;
}

//! \brief Applies the rule for project total credits that begins with block
//! version 15: a total that is not finite or is negative is taken as zero.
static void ZeroUnusableTotalCredits(std::map<std::string, double>& total_credit_map)
{
    for (auto& entry : total_credit_map) {
        if (!IsUsableStatsValue(entry.second)) {
            entry.second = 0.0;
        }
    }
}

unsigned int NumScrapersForSupermajority(unsigned int nScraperCount)
{
    LOCK(cs_ScraperGlobals);

    unsigned int nRequired = std::max(SCRAPER_CONVERGENCE_MINIMUM,
                                      (unsigned int)std::ceil(SCRAPER_CONVERGENCE_RATIO * nScraperCount));

    return nRequired;
}

// Internal functions for scraper/subscriber operation.
/**
 * @brief Gets scrapers AppCacheSection
 * @return AppCacheSection
 */
AppCacheSection GetScrapersCache();
/**
 * @brief Applies the protocol entries to the scraper settings
 * @param from_v15 Whether the chain tip is at or past block version 15 (ScraperTipAtV15()). Below it, a setting takes
 * the value of its active entry when the value parses, and otherwise keeps the value it has. From it, a setting takes
 * its newest usable entry (CheckScraperEntryValue()), or the value it started with when there is none.
 */
void ScraperApplyAppCacheEntries(bool from_v15);
/**
 * @brief Whether the chain tip is at or past block version 15, which decides how the protocol entries set the scraper
 * settings. It takes cs_main briefly, so call it before taking cs_Scraper, cs_ScraperGlobals or
 * CScraperManifest::cs_mapManifest. The staking miner holds cs_main when it runs the scraper, so cs_main must never be
 * taken under those.
 */
bool ScraperTipAtV15() LOCKS_EXCLUDED(cs_Scraper, cs_ScraperGlobals, CScraperManifest::cs_mapManifest);
/**
 * @brief The scraper "main". This function is the main loop for scraper operation.
 * @param bSingleShot. Set true for a singleshot pass at statistics collection, false (default) for normal, while loop
 * operation.
 */
void Scraper(bool bSingleShot = false);
/**
 * @brief Function to invoke the scraper statistics download from project sites in single shot mode.
 */
void ScraperSingleShot();
/**
 * @brief Function that is responsible for various housekeeping functions of the scraper/subscriber. This currently
 * includes generating periodic convergences/superblocks, cleaning up DeletePendingDeletedManifests, and running the
 * testnewsb function (if the scraper log category is enabled).
 * @return Currently returns true. The boolean is reserved for future overall status of housekeeping.
 */
bool ScraperHousekeeping() EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
/**
 * @brief Checks if vuserpass is populated and if empty, populates it
 * @return bool true if populated
 */
bool UserpassPopulated() EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
/**
 * @brief Checks the scraper directory structure and files against the manifest and aligns/corrects as appropriate. Also
 * loads the TeamIDMap from file if REQUIRE_TEAM_WHITELIST_MEMBERSHIP is enabled and TeamIDs were saved to disk and loads
 * the VerifiedBeacons from disk.
 * @return
 */
bool ScraperDirectoryAndConfigSanity(bool from_v15) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
/**
 * @brief Stores the current beacon map to the provided file path
 * @param file
 * @return bool true if successful
 */
bool StoreBeaconList(const fs::path& file);
/**
 * @brief Stores the current TeamID map to the provided file path
 * @param file
 * @return bool true if successful
 */
bool StoreTeamIDList(const fs::path& file);
/**
 * @brief Loads the beacons from the provided file path to the provided mBeaconMap out parameter
 * @param file
 * @param mBeaconMap
 * @return bool true if successful
 */
bool LoadBeaconList(const fs::path& file, ScraperBeaconMap& mBeaconMap);
/**
 * @brief Loads the beacons from the provided ConvergedManifest to the provided mBeaconMap out parameter
 * @param StructConvergedManifest
 * @param mBeaconMap
 * @return bool true if successful
 */
bool LoadBeaconListFromConvergedManifest(const ConvergedManifest& StructConvergedManifest, ScraperBeaconMap& mBeaconMap);
/**
 * @brief Loads the team ID's from the provided file to the TeamIDMap global
 * @param file
 * @return bool true if successful
 */
bool LoadTeamIDList(const fs::path& file);
/**
 * @brief Gets the hash of the mScraperFileManifest map in the StructScraperFileManifest. This hash is a fingerprint of
 * the state of the file entries in the manifest and a change in the hash determines when it is time to publish a new
 * manifest to the network if the scraper is active.
 * @return bool true if successful
 */
uint256 GetmScraperFileManifestHash() EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest);
/**
 * @brief Stores the mScraperFileManifest map to disk
 * @param file
 * @return bool true if successful
 */
bool StoreScraperFileManifest(const fs::path& file);
/**
 * @brief Loads the mScraperFileManifest map in the StructScraperFileManifest from disk. This is done on scraper startup
 * to restore last state from disk.
 * @param file
 * @return bool true if successful
 */
bool LoadScraperFileManifest(const fs::path& file);
/**
 * @brief Inserts a file manifest entry from a newly downloaded statistics file into the mScraperFileManifest map and
 * also recomputes the mScraperFileManifest map hash and stores the hash in StructScraperFileManifest.nFileManifestMapHash.
 * @param entry
 * @return bool true if successful
 */
bool InsertScraperFileManifestEntry(ScraperFileManifestEntry& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest);
/**
 * @brief Deletes an entry from the mScraperFileManifest map and also deletes the corresponding file from disk, if it exists.
 * Also updates the mScraperFileManifest map hash and stores the hash in StructScraperFileManifest.nFileManifestMapHash.
 * @param entry
 * @return unsigned int of the number of elements erased
 */
unsigned int DeleteScraperFileManifestEntry(ScraperFileManifestEntry& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest);
/**
 * @brief Marks a file manifest entry non-current in the mScraperFileManifest map and updates the
 * StructScraperFileManifest.nFileManifestMapHash.
 * @param entry
 * @return
 */
bool MarkScraperFileManifestEntryNonCurrent(ScraperFileManifestEntry& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest);
/**
 * @brief Aligns the file manifest entries in the mScraperFileManifest map to the files present on disk. Deletes either/both
 * files and/or entries that are not present and have matching hashes in both.
 * @param file
 * @param filetype
 * @param sProject
 * @param excludefromcsmanifest
 * @param all_cpid_total_credit
 */
void AlignScraperFileManifestEntries(const fs::path& file, const std::string& filetype, const std::string& sProject,
                                     const bool& excludefromcsmanifest, const double& all_cpid_total_credit, const bool& no_records);
/**
 * @brief Constructs the scraper statistics from the current state of the scraper, which is all of the in scope files at the
 * time the function is called
 * @return ScraperStatsVerifiedBeaconsTotalCredits
 */
ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsByCurrentFileManifestState(const GRC::WhitelistSnapshot& greylist);
/**
 * @brief Diagnostic-export variant of GetScraperStatsByCurrentFileManifestState (Stats.csv.gz).
 * Split from the consensus-path function so a future divergence between the export and the
 * superblock-construction path is an explicit decision rather than a silent coupling.
 * @param greylist read-only view of the current project greylist
 * @return ScraperStatsVerifiedBeaconsTotalCredits
 */
ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsForExport(const GRC::WhitelistSnapshot& greylist);
/**
 * @brief Computes the scraper statistics from a single CScraperManifest. This function should only be used as part of the
 * superblock validation in bv11+.
 * @param manifest
 * @return ScraperStatsVerifiedBeaconsTotalCredits
 */
ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsFromSingleManifest(const GRC::WhitelistSnapshot& greylist,
                                                                          CScraperManifest_shared_ptr& manifest,
                                                                          const bool checked_values);
/**
 * @brief Loads a project manifest file from disk and computes statistics for that project
 * @param project
 * @param file
 * @param projectmag
 * @param mScraperStats
 * @return bool true if successful
 */
bool LoadProjectFileToStatsByCPID(const std::string& project, const fs::path& file, const double& projectmag,
                                  ScraperStats& mScraperStats, const bool checked_values);
/**
 * @brief Computes statistics from a provided project data stream. This is used by LoadProjectFileToStatsByCPID.
 * @param project
 * @param sUncompressedIn
 * @param projectmag
 * @param mScraperStats
 * @param checked_values Whether the rules for statistics values that begin with block version 15 apply. Under them a
 * record with a value that is not finite or is negative is passed over, and a project whose RAC total is not above
 * zero gives no magnitude.
 * @return bool true if successful
 */
bool ProcessProjectStatsFromStreamByCPID(const std::string& project, boostio::filtering_istream& sUncompressedIn,
                                         const double& projectmag, ScraperStats& mScraperStats,
                                         const bool checked_values);
/**
 * @brief Once the project statistics have been computed for all of the whitelisted projects, this function is called
 * to compute network-wide statistics, and also compute the magnitudes, which cannot be computed until all projects are
 * processed.
 * @param mScraperStats
 * @return bool true if successful
 */
bool ProcessNetworkWideFromProjectStats(ScraperStats& mScraperStats);
/**
 * @brief Stores the provided mScraperStats statistics map to file.
 * @param file
 * @param mScraperStats
 * @return bool true if successful
 */
bool StoreStats(const fs::path& file, const ScraperStats& mScraperStats);
/**
 * @brief Saves a CScraperManifest contents to a subdirectory of the scraper data directory which is the left 7 digits
 * of the manifest hash
 * @param nManifestHash
 * @return bool true if successful
 */
bool ScraperSaveCScraperManifestToFiles(uint256 nManifestHash);
/**
 * @brief Publish a CScraperManifest to the network
 * @param Address
 * @param Key
 * @return bool true if successful
 */
bool ScraperSendFileManifestContents(CTxDestination& Address, CKey& Key) EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest, CScraperManifest::cs_mapManifest);
/**
 * @brief Sorts the inventory of CScraperManifests by scraper and orders by manifest time, which is important for
 * convergence determination
 * @return mmCSManifestsBinnedByScraper
 */
mmCSManifestsBinnedByScraper BinCScraperManifestsByScraper() EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest);
/**
 * @brief Sorts the inventory of CScraperManifests by scraper and orders by manifest time, which is important for
 * convergence determination. Also culls old manifest that do not meet retention rules.
 * @return mmCSManifestsBinnedByScraper
 */
mmCSManifestsBinnedByScraper ScraperCullAndBinCScraperManifests();
/**
 * @brief As ScraperCullAndBinCScraperManifests(), and also gives the count of changes to the manifests held complete
 * that the binned manifests go with.
 * @param manifest_generation (out parameter) the value of CScraperManifest::nManifestGeneration read after the cull
 * and before the manifests were binned, under the hold of cs_mapManifest in which they are binned
 * @return mmCSManifestsBinnedByScraper
 */
mmCSManifestsBinnedByScraper ScraperCullAndBinCScraperManifests(uint64_t& manifest_generation);
/**
 * @brief A DoS prevention function that deletes manifests received that are not authorized.
 * @return unsigned int of the number of unauthorized manifests deleted
 *
 * This function is necessary because some CScraperManifest messages are likely to be received before the wallet is in sync.
 * Therefore, they cannot be checked at that time by the deserialize check. Instead, while the wallet is not in sync, the
 * local CScraperManifest flag bCheckedAuthorized will be set to false on any manifests received during that time. Once the
 * wallet is in sync, this function will be called and will walk the mapManifest and check all Manifests to ensure the
 * PubKey in the manifest is in the authorized scraper list in the AppCache. If it passes the flag will be set to true. If
 * it fails, the manifest will be deleted. All manifests must be checked, because we have to deal with another condition
 * where a scraper is deauthorized by network policy. This means manifests may not be authorized even if the
 * bCheckedAuthorized is true from a prior check.
 */
unsigned int ScraperDeleteUnauthorizedCScraperManifests();
/**
 * @brief Attempts to construct a converged manifest from the inventory of CScraperManifests on the node
 * @param StructConvergedManifest (out parameter)
 * @param manifest_generation (out parameter) the count of changes to the manifests held complete that the manifests
 * binned for this attempt go with. See ScraperCullAndBinCScraperManifests(uint64_t&).
 * @param height the height of the block that a superblock made from the convergence would be staked in. From v15 the
 * convergence at the manifest level is built from the first agreement of ManifestsAgreedBySupermajority().
 * @return bool true if successful
 */
bool ScraperConstructConvergedManifest(const GRC::WhitelistSnapshot& projectWhitelist,
                                       ConvergedManifest& StructConvergedManifest,
                                       uint64_t& manifest_generation,
                                       const int height);
/**
 * @brief Whether a cache of converged statistics holds the convergence for the manifests held now: it was marked
 * clean, and no manifest was completed or deleted since the manifests were binned for it.
 * @param stats the cache, with its lock held by the caller if it is ConvergedScraperStatsCache
 * @return bool true if the cache can be used as it is
 */
bool IsConvergedScraperStatsCacheClean(const ConvergedScraperStats& stats);
/**
 * @brief Attempts to construct a converged manifest at the project level from the projects which are contained in the
 * inventory of CScraperManifests on the node. Note that this function is called by ScraperConstructConvergedManifest if the
 * manifest level convergence is unsuccessful
 * @param projectWhitelist
 * @param mMapCSManifestsBinnedByScraper
 * @param StructConvergedManifest (out parameter)
 * @return bool true if successful
 */
bool ScraperConstructConvergedManifestByProject(const WhitelistSnapshot& projectWhitelist,
                                                mmCSManifestsBinnedByScraper& mMapCSManifestsBinnedByScraper,
                                                ConvergedManifest& StructConvergedManifest);
/**
 * @brief Downloads the project host statistics files and stores in the scraper data directory. This is used in explorer
 * mode.
 * @param projectWhitelist
 * @return bool true if successful
 */
bool DownloadProjectHostFiles(const WhitelistSnapshot& projectWhitelist) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
/**
 * @brief Download the project team files and stores in the scraper data directory. This is used when
 * REQUIRE_TEAM_WHITELIST_MEMBERSHIP is true OR explorer mode is enabled.
 * @param projectWhitelist
 * @return bool true if successful
 */
bool DownloadProjectTeamFiles(const WhitelistSnapshot& projectWhitelist) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
/**
 * @brief Process project team file and populate TeamIDMap global
 * @param project
 * @param file
 * @param etag
 * @return bool true if successful
 */
bool ProcessProjectTeamFile(const std::string& project, const fs::path& file, const std::string& etag) EXCLUSIVE_LOCKS_REQUIRED(cs_TeamIDMap);
/**
 * @brief Download project RAC (user) files (which have CPID level statistics) for each project on the provided whitelist.
 * @param projectWhitelist
 * @return bool true if successful
 */
bool DownloadProjectRacFilesByCPID(const WhitelistSnapshot& projectWhitelist) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
/**
 * @brief Download project public keys for account ownership proof verification from whitelisted projects.
 * Fetches get_project_config.php for each project and extracts the account_ownership_public_key element.
 * @param projectWhitelist
 */
void DownloadProjectPublicKeys(const WhitelistSnapshot& projectWhitelist);
/**
 * @brief Process a project RAC (user) file (which has CPID level statistics) into a filtered statistcs file
 * @param project
 * @param file
 * @param etag
 * @param Consensus
 * @param GlobalVerifiedBeaconsCopy
 * @param IncomingVerifiedBeacons
 * @param all_cpid_total_credit
 * @return bool true if successful
 */
//! Longest a single statistics field may be when a part is WRITTEN.
//!
//! total_credit, expavg_time and expavg_credit come straight out of the
//! project's XML, so nothing upstream bounds them. All three are numbers; 64
//! bytes is far past any real value and far under MAX_PART_LINE_BYTES, leaving
//! room for the rest of the record.
constexpr size_t MAX_RAC_FIELD_BYTES = 64;

bool ProcessProjectRacFileByCPID(const std::string& project, const std::string& project_master_url,
                                 const fs::path& file, const std::string& etag,
                                 BeaconConsensus& Consensus, ScraperVerifiedBeacons& GlobalVerifiedBeaconsCopy,
                                 ScraperVerifiedBeacons& IncomingVerifiedBeacons, double& all_cpid_total_credit)
                                 EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper);
// Need to access from rpcblockchain.cpp
extern UniValue SuperblockToJson(const Superblock& superblock);

namespace {
//!
//! \brief Get the block index for the height to consider beacons eligible for
//! rewards. A lock must be held on cs_main before calling this function.
//!
//! \return Block index for the height of a block about 1 hour below the chain
//! tip.
//!
const CBlockIndex* GetBeaconConsensusHeight() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Use 4 times the BLOCK_GRANULARITY which moves the consensus block every hour.
    // TODO: Make the mod a function of SCRAPER_CMANIFEST_RETENTION_TIME in scraper.h.
    return BlockFinder::FindByHeight(
        (nBestHeight - CONSENSUS_LOOKBACK)
            - (nBestHeight - CONSENSUS_LOOKBACK) % (BLOCK_GRANULARITY * 4));
}

//!
//! \brief Get beacon list with consensus.
//!
//! Assembles a list of only active beacons with a consensus lookback from
//! 6 months ago the current tip minus ~1 hour.
//!
//! \return A list of active beacons.
//!
BeaconConsensus GetConsensusBeaconList()
{
    BeaconConsensus consensus;
    std::vector<std::pair<Cpid, Beacon_ptr>> beacon_ptrs;
    std::vector<std::pair<CKeyID, Beacon_ptr>> pending_beacons;
    std::map<CKeyID, OwnershipProof> ownership_proofs;
    int64_t max_time;

    {
        LOCK(cs_main);

        const CBlockIndex* pMaxConsensusLadder = GetBeaconConsensusHeight();

        consensus.nBlockHash = pMaxConsensusLadder->GetBlockHash();
        consensus.nBlockHeight = pMaxConsensusLadder->nHeight;
        max_time = pMaxConsensusLadder->nTime;

        const auto& beacon_registry = GetBeaconRegistry();
        const auto& beacon_map = beacon_registry.Beacons();
        const auto& pending_beacon_map = beacon_registry.PendingBeacons();

        // Copy the set of beacons out of the registry so we can release the
        // lock on cs_main before stringifying them:
        //
        beacon_ptrs.reserve(beacon_map.size());
        beacon_ptrs.assign(beacon_map.begin(), beacon_map.end());
        pending_beacons.reserve(pending_beacon_map.size());
        pending_beacons.assign(pending_beacon_map.begin(), pending_beacon_map.end());

        // Copy ownership proofs for v3 pending beacons.
        ownership_proofs = beacon_registry.PendingOwnershipProofs();
    }

    for (const auto& beacon_pair : beacon_ptrs)
    {
        const Cpid& cpid = beacon_pair.first;
        const Beacon& beacon = *beacon_pair.second;

        if (beacon.Expired(max_time) || beacon.m_timestamp >= max_time)
        {
            continue;
        }

        ScraperBeaconEntry beaconentry;

        beaconentry.timestamp = beacon.m_timestamp;
        beaconentry.value = beacon.ToString();

        consensus.mBeaconMap.emplace(cpid.ToString(), std::move(beaconentry));
    }

    for (const auto& pending_beacon_pair : pending_beacons)
    {
        const CKeyID& key_id = pending_beacon_pair.first;

        // Note that the type here is Beacon because the underlying shared pointer is to type Beacon. It is ok
        // because for this purpose Beacon and PendingBeacon are equivalent.
        const Beacon pending_beacon = *pending_beacon_pair.second;

        if (pending_beacon.m_timestamp >= max_time)
        {
            continue;
        }

        ScraperPendingBeaconEntry beaconentry;

        beaconentry.timestamp = pending_beacon.m_timestamp;
        beaconentry.cpid = pending_beacon.m_cpid.ToString();
        beaconentry.key_id = key_id;

        // Populate v3 ownership proof fields from the side map if present.
        auto proof_iter = ownership_proofs.find(key_id);
        if (proof_iter != ownership_proofs.end()) {
            beaconentry.has_ownership_proof = true;
            beaconentry.ownership_master_url = NormalizeProjectUrl(proof_iter->second.m_master_url);
            beaconentry.ownership_account_id = proof_iter->second.m_account_id;
            beaconentry.ownership_rsa_signature = proof_iter->second.m_rsa_signature;
            beaconentry.beacon_public_key_hex = HexStr(pending_beacon.m_public_key);
        }

        consensus.mPendingMap.emplace(pending_beacon.GetVerificationCode(), std::move(beaconentry));
    }

    return consensus;
}

/** A global map for verified beacons. This map is updated by ProcessProjectRacFileByCPID.
 * As ProcessProjectRacFileByCPID is called in the loop for each whitelisted projects,
 * a single match across any project will inject a record into this map. If multiple
 * projects match, the key will match and the [] method is used, so the latest entry will be
 * the only one to survive, which is fine. We only need one.
 *
 * This map has to be global because the scraper function is reentrant.
 */
ScraperVerifiedBeacons g_verified_beacons GUARDED_BY(cs_VerifiedBeacons);

/**
 * @brief Global map of project public keys for account ownership proof verification.
 * Key: project master_url, Value: PEM-encoded RSA public key.
 * Populated by DownloadProjectPublicKeys() each scraper cycle.
 */
std::map<std::string, std::string> g_project_public_keys GUARDED_BY(cs_ProjectPublicKeys);
int64_t g_project_public_keys_timestamp GUARDED_BY(cs_ProjectPublicKeys) = 0;

ScraperVerifiedBeacons& GetVerifiedBeacons() EXCLUSIVE_LOCKS_REQUIRED(cs_VerifiedBeacons)
{
    // Return global
    return g_verified_beacons;
}

/** Stores the verified beacons map to disk */
bool StoreGlobalVerifiedBeacons() EXCLUSIVE_LOCKS_REQUIRED(cs_VerifiedBeacons)
{
    fs::path file = pathScraper / "VerifiedBeacons.dat";

    CAutoFile verified_beacons_file(fsbridge::fopen(file, "wb"), SER_DISK, CLIENT_VERSION);

    ScraperVerifiedBeacons& verified_beacons = GetVerifiedBeacons();

    try
    {
        verified_beacons_file << verified_beacons;
    }
    catch (const std::ios_base::failure& e)
    {
        _log(logattribute::ERR, "StoreGlobalVerifiedBeacons", "Failed to store verified beacons to disk.");
        return false;
    }

    return true;
}

/** Loads the verified beacons from disk into the global map */
bool LoadGlobalVerifiedBeacons() EXCLUSIVE_LOCKS_REQUIRED(cs_VerifiedBeacons)
{
    fs::path file = pathScraper / "VerifiedBeacons.dat";

    CAutoFile verified_beacons_file(fsbridge::fopen(file, "rb"), SER_DISK, CLIENT_VERSION);

    ScraperVerifiedBeacons& verified_beacons = GetVerifiedBeacons();

    try
    {
        verified_beacons_file >> verified_beacons;
    }
    catch (const std::ios_base::failure& e)
    {
        _log(logattribute::WARNING, "LoadGlobalVerifiedBeacons", "Failed to load verified beacons from disk.");
        return false;
    }

    verified_beacons.LoadedFromDisk = true;

    return true;
}

/** Check to see if any Verified Beacons have been removed from the pending beacon list.
 * Removal from the pending beacon list can only happen by the pending entry expiring without
 * verification, or alternatively, being marked as active when the SB is staked, which then
 * removes the beacon from the pending list. If the scraper is shut down for a while and
 * restarted after a significant amount of time, the verified beacons loaded from disk
 * may contain stale entries. These will be immediately taken care of by comparing to the
 * pending beacon list. This function also stores the state of the verified beacons on disk
 * so that call does not have to be done separately.
 */
void UpdateVerifiedBeaconsFromConsensus(BeaconConsensus& Consensus)
{
    unsigned int stale = 0;

    LOCK(cs_VerifiedBeacons);

    ScraperVerifiedBeacons& ScraperVerifiedBeacons = GetVerifiedBeacons();

    for (auto entry = ScraperVerifiedBeacons.mVerifiedMap.begin(); entry != ScraperVerifiedBeacons.mVerifiedMap.end(); )
    {
        if (Consensus.mPendingMap.find(entry->first) == Consensus.mPendingMap.end())
        {
            entry = ScraperVerifiedBeacons.mVerifiedMap.erase(entry);

            ScraperVerifiedBeacons.timestamp = GetAdjustedTime();

            ++stale;
        }
        else
        {
            ++entry;
        }
    }

    // Note: "stale" here refers to two possibilities. 1. The scraper could have been down
    // and the verified beacons global loaded from disk with a stale state, and 2. A new SB
    // staked which commits verified beacons to active status, which then removes them from
    // the pending map. As soon as the beacons are committed active, their presence in the
    // verified beacons map is "stale" in the sense that the verification process is complete,
    // therefore they can be removed from the verified beacons global.
    if (stale)
    {
        _log(logattribute::INFO, "UpdateVerifiedBeaconsFromConsensus", ToString(stale)
             + " stale verified beacons removed from scraper global verified beacon map.");
    }

    // Store updated verified beacons to disk.
    if (!StoreGlobalVerifiedBeacons())
    {
        _log(logattribute::ERR, "UpdateVerifiedBeaconsFromConsensus", "Verified beacons save to disk failed.");
    }
}
} // anonymous namespace


/**
 * Scraper logger class
 */
class ScraperLogger
{
private:
    static CCriticalSection cs_log;

    static boost::gregorian::date PrevArchiveCheckDate;

    fsbridge::ofstream logfile;

public:
    ScraperLogger()
    {
        LOCK(cs_log);

        fs::path plogfile = pathDataDir / "scraper.log";
        logfile.open(plogfile, std::ios_base::out | std::ios_base::app);

        if (!logfile.is_open())
            LogPrintf("ERROR: Scraper: Logger: Failed to open logging file\n");
    }

    ~ScraperLogger()
    {
        LOCK(cs_log);

        if (logfile.is_open())
        {
            logfile.flush();
            logfile.close();
        }
    }

    void output(const std::string& tofile)
    {
        LOCK(cs_log);

        if (logfile.is_open())
            logfile << tofile << std::endl;

        return;
    }

    void closelogfile()
    {
        LOCK(cs_log);

        if (logfile.is_open())
        {
            logfile.flush();
            logfile.close();
        }
    }

    bool archive(bool fImmediate, fs::path pfile_out)
    {
        bool fArchiveDaily = gArgs.GetBoolArg("-logarchivedaily", true);

        int64_t nTime = GetAdjustedTime();
        boost::gregorian::date ArchiveCheckDate = boost::posix_time::from_time_t(nTime).date();
        fs::path plogfile;
        fs::path pfile_temp;

        std::stringstream ssArchiveCheckDate, ssPrevArchiveCheckDate;

        ssArchiveCheckDate << ArchiveCheckDate;
        ssPrevArchiveCheckDate << PrevArchiveCheckDate;

        // Goes in main log only and not subject to category.
        LogPrint(BCLog::LogFlags::VERBOSE, "INFO: ScraperLogger: ArchiveCheckDate %s, PrevArchiveCheckDate %s",
                 ssArchiveCheckDate.str(), ssPrevArchiveCheckDate.str());

        fs::path LogArchiveDir = pathDataDir / "logarchive";

        // Check to see if the log archive directory exists and is a directory. If not create it.
        if (fs::exists(LogArchiveDir))
        {
            // If it is a normal file, this is not right. Remove the file and replace with the log archive directory.
            if (fs::is_regular_file(LogArchiveDir))
            {
                fs::remove(LogArchiveDir);
                fs::create_directory(LogArchiveDir);
            }
        }
        else
        {
            fs::create_directory(LogArchiveDir);
        }

        if (fImmediate || (fArchiveDaily && ArchiveCheckDate > PrevArchiveCheckDate))
        {
            {
                LOCK(cs_log);

                if (logfile.is_open())
                {
                    logfile.flush();
                    logfile.close();
                }

                plogfile = pathDataDir / "scraper.log";
                pfile_temp = pathDataDir / ("scraper-" + DateTimeStrFormat("%Y%m%d%H%M%S", nTime) + ".log");
                pfile_out = LogArchiveDir / ("scraper-" + DateTimeStrFormat("%Y%m%d%H%M%S", nTime) + ".log.gz");

                try
                {
                    fs::rename(plogfile, pfile_temp);
                }
                catch(...)
                {
                    LogPrintf("ERROR: ScraperLogger: Failed to rename logging file\n");
                    return false;
                }

                // Re-open log file.
                fs::path plogfile = pathDataDir / "scraper.log";
                logfile.open(plogfile, std::ios_base::out | std::ios_base::app);

                if (!logfile.is_open())
                {
                    LogPrintf("ERROR: ScraperLogger: Failed to open logging file\n");
                }
                else
                {
                    // The log recreated at its name has the permissions the rotated log had.
                    const fsmodes::KeepResult kept = fsmodes::KeepPermissions(pfile_temp, plogfile);
                    if (kept.kind == fsmodes::KeepResult::Kind::NotKept)
                    {
                        LogPrintf("WARNING: ScraperLogger: the permissions of %s could not be kept on the new log (%s)",
                                  pfile_temp.string(), kept.error);
                    }
                }

                PrevArchiveCheckDate = ArchiveCheckDate;
            }

            fsbridge::ifstream infile(pfile_temp, std::ios_base::in | std::ios_base::binary);

            if (!infile)
            {
                LogPrintf("ERROR: ScraperLogger: Failed to open archive log file for compression %s.", pfile_temp.string());
                return false;
            }

            fsbridge::ofstream outgzfile(pfile_out, std::ios_base::out | std::ios_base::binary);

            if (!outgzfile)
            {
                LogPrintf("ERROR: Scraperogger: Failed to open archive gzip file %s.", pfile_out.string());
                return false;
            }

            boostio::filtering_ostream out;
            out.push(boostio::gzip_compressor());
            out.push(outgzfile);

            boost::iostreams::copy(infile, out);

            infile.close();
            outgzfile.flush();
            outgzfile.close();

            fs::remove(pfile_temp);

            bool fDeleteOldLogArchives = gArgs.GetBoolArg("-deleteoldlogarchives", true);

            if (fDeleteOldLogArchives)
            {
                unsigned int nRetention = (unsigned int)gArgs.GetArg("-logarchiveretainnumfiles", 30);
                LogPrintf ("INFO: ScraperLogger: nRetention %i.", nRetention);

                std::set<fs::directory_entry, std::greater <fs::directory_entry>> SortedDirEntries;

                // Iterate through the log archive directory and delete the oldest files beyond the retention rule
                // The names are in format scraper-YYYYMMDDHHMMSS for the scraper logs, so filter by containing scraper
                // The greater than sort in the set should then return descending order by datetime.
                for (fs::directory_entry& DirEntry : fs::directory_iterator(LogArchiveDir))
                {
                    std::string sFilename = DirEntry.path().filename().string();
                    size_t FoundPos = sFilename.find("scraper");

                    if (FoundPos != std::string::npos) SortedDirEntries.insert(DirEntry);
                }

                // Now iterate through set of filtered filenames. Delete all files greater than retention count.
                unsigned int i = 0;
                for (auto const& iter : SortedDirEntries)
                {
                    if (i >= nRetention)
                    {
                        fs::remove(iter.path());

                        LogPrintf("INFO: ScraperLogger: Removed old archive gzip file %s.", iter.path().filename().string());
                    }

                    ++i;
                }
            }

            return true;
        }
        else
        {
            return false;
        }
    }
};

/**
 * @brief Global singleton instance of the scraper logger
 * @return
 */
ScraperLogger& ScraperLogInstance()
{
    // This is similar to Bitcoin's newer approach.
    static ScraperLogger* scraperlogger{new ScraperLogger()};
    return *scraperlogger;
}

/** Protects the scraper logger singleton */
CCriticalSection ScraperLogger::cs_log;
boost::gregorian::date ScraperLogger::PrevArchiveCheckDate = boost::posix_time::from_time_t(GetAdjustedTime()).date();

/** Accessor function to make scraper log entries using the scraper logger. Also shunts a subset of entries to the
 * debug log as appropriate.
 */
void _log(logattribute eType, const std::string& sCall, const std::string& sMessage)
{
    std::string sType;
    std::string sOut;

    try
    {
        switch (eType)
        {
        case logattribute::INFO:        sType = "INFO";        break;
        case logattribute::WARNING:     sType = "WARNING";     break;
        case logattribute::ERR:         sType = "ERROR";       break;
        case logattribute::CRITICAL:    sType = "CRITICAL";    break;
        }
    }

    catch (std::exception& ex)
    {
        tfm::format(std::cerr, "Logger : exception occurred in _log function (%s)\n", ex.what());

        return;
    }

    sOut = tfm::strformat("%s [%s] <%s> : %s", DateTimeStrFormat("%x %H:%M:%S", GetAdjustedTime()), sType, sCall, sMessage);

    // This snoops the SCRAPER category setting from the main logger, and uses it as a conditional for the scraper log output.
    // Logs will be posted to the scraper log when the category is set OR it is not an INFO level... (i.e. critical, warning,
    // or error). This has the effect of "turning on" the informational messages to the scraper log when the category is set,
    // and is the equivalent of the old "fDebug3" use for the scraper. Note that no lock is required to call the
    // WillLogCategory, because the underlying type is atomic.
    if (LogInstance().WillLogCategory(BCLog::LogFlags::SCRAPER) || eType != logattribute::INFO)
    {
        ScraperLogger& log = ScraperLogInstance();

        log.output(sOut);

        // Send to UI for log window.
        uiInterface.NotifyScraperEvent(scrapereventtypes::Log, CT_NEW, sOut);
    }


    // Critical, warning, and errors get sent to main debug log regardless of whether category is turned on. Info does not.
    if (eType != logattribute::INFO) LogPrintf(std::string(sType + ": Scraper: <" + sCall + ">: %s").c_str(), sMessage);

    return;
}


/** A small utility class for building strings */
class stringbuilder
{
protected:
    std::stringstream builtstring;

public:
    void append(const std::string &value)
    {
        builtstring << value;
    }

    void append(double value)
    {
        builtstring << value;
    }

    void append(int64_t value)
    {
        builtstring << value;
    }

    void fixeddoubleappend(double value, unsigned int precision)
    {
        builtstring << std::fixed << std::setprecision(precision) << value;
    }

    void nlappend(const std::string& value)
    {
        builtstring << value << "\n";
    }

    std::string value()
    {
        // Prevent a memory leak
        const std::string& out = builtstring.str();

        return out;
    }

    size_t size()
    {
        const std::string& out = builtstring.str();
        return out.size();
    }

    void clear()
    {
        builtstring.clear();
        builtstring.str(std::string());
    }
};


/**
 * @brief Returns the age of the current superblock
 * @return int64_t representing the age in seconds of the current superblock
 */
int64_t SuperblockAge()
{
    LOCK(cs_main);

    return Quorum::CurrentSuperblock().Age(GetAdjustedTime());
}

bool ScraperQuiet(int64_t superblock_age, int64_t active_before_sb)
{
    return superblock_age >= 0 && superblock_age <= 86400 - active_before_sb;
}

/**
 * @brief Gets a vector of whitelisted teams from the scraper global TEAM_WHITELIST.
 * @return std::vector<std::string> of whitelisted teams
 */
std::vector<std::string> GetTeamWhiteList()
{
    std::string delimiter;

    LOCK(cs_ScraperGlobals);

    // Due to a delimiter changeout from "|" to "<>" we must check to see if "<>" is in use
    // in the protocol string.
    if (TEAM_WHITELIST.find("<>") != std::string::npos)
    {
        delimiter = "<>";
    }
    else
    {
        delimiter = "|";
    }

    return split(TEAM_WHITELIST, delimiter);
}

std::vector<std::string> GetProjectsExternalAdapterRequired()
{
    LOCK(cs_ScraperGlobals);

    return split(EXTERNAL_ADAPTER_PROJECTS, "|");
}

std::set<std::string> GetProjectsWithOwnershipProofSupport()
{
    LOCK(cs_ProjectPublicKeys);

    std::set<std::string> urls;

    for (const auto& entry : g_project_public_keys) {
        urls.insert(entry.first);
    }

    return urls;
}


/** Username and password data utility class for accessing project stats that have implemented usernam and password
 * protection for stats downloads to satisfy GDPR requirements
 */
class userpass
{
private:

    fsbridge::ifstream userpassfile;

public:
    userpass() EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
    {
        vuserpass.clear();

        fs::path plistfile = GetDataDir() / "userpass.dat";

        userpassfile.open(plistfile, std::ios_base::in);

        if (!userpassfile.is_open())
            _log(logattribute::CRITICAL, "userpass_data", "Failed to open userpass file");
    }

    ~userpass()
    {
        if (userpassfile.is_open())
            userpassfile.close();
    }

    bool import() EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
    {
        vuserpass.clear();
        std::string inputdata;

        try
        {
            while (std::getline(userpassfile, inputdata))
            {
                std::vector<std::string>vlist = split(inputdata, ";");

                vuserpass.push_back(std::make_pair(vlist[0], vlist[1]));
            }

            _log(logattribute::INFO, "userpass_data_import", "Userpass contains " + ToString(vuserpass.size()) + " projects");

            return true;
        }

        catch (std::exception& ex)
        {
            _log(logattribute::CRITICAL, "userpass_data_import", "Failed to userpass import due to exception (" + std::string(ex.what()) + ")");

            return false;
        }
    }
};

/** Authentication ETag data utility class */
class authdata
{
private:

    fsbridge::ofstream oauthdata;
    stringbuilder outdata;

public:
    authdata(const std::string& project)
    {
        std::string outfile = project + "_auth.dat";
        fs::path poutfile = GetDataDir() / outfile;

        oauthdata.open(poutfile, std::ios_base::out | std::ios_base::trunc);

        if (!oauthdata.is_open())
            _log(logattribute::CRITICAL, "auth_data", "Failed to open auth data file");
    }

    ~authdata()
    {
        if (oauthdata.is_open())
            oauthdata.close();
    }

    void setoutputdata(const std::string& type, const std::string& name, const std::string& etag)
    {
        outdata.clear();
        outdata.append("<auth><etag>");
        outdata.append(etag);
        outdata.append("</etag>");
        outdata.append("<type>");
        outdata.append(type);
        outdata.nlappend("</type></auth>");
    }

    bool xport()
    {
        try
        {
            if (outdata.size() == 0)
            {
                _log(logattribute::CRITICAL, "user_data_export", "No authentication etags to be exported!");

                return false;
            }

            oauthdata.write(outdata.value().c_str(), outdata.size());

            _log(logattribute::INFO, "auth_data_export", "Exported");

            return true;
        }

        catch (std::exception& ex)
        {
            _log(logattribute::CRITICAL, "auth_data_export", "Failed to export auth data due to exception ("
                 + std::string(ex.what()) + ")");

            return false;
        }
    }
};


//! Reads the active protocol entry for a scraper setting and parses its value as a T. Returns nothing when there is no
//! active entry, when its value is empty, or when the value does not parse. A value that does not parse is logged.
template<typename T>
std::optional<T> ReadProtocolSetting(const std::string& key)
{
    const ProtocolEntryOption entry = GetProtocolRegistry().TryActive(key);

    if (!entry || entry->m_value.empty()) return std::nullopt;

    const std::string& value = entry->m_value;
    std::optional<T> result;

    if constexpr (std::is_same_v<T, double>) {
        double out = 0.0;
        if (ParseDouble(value, &out)) result = out;
    } else if constexpr (std::is_same_v<T, int64_t>) {
        int64_t out = 0;
        if (ParseInt64(value, &out)) result = out;
    } else if constexpr (std::is_same_v<T, unsigned int>) {
        unsigned int out = 0;
        if (ParseUInt32(value, &out)) result = out;
    } else if constexpr (std::is_same_v<T, bool>) {
        if (value == "false" || value == "0") {
            result = false;
        } else if (value == "true" || value == "1") {
            result = true;
        }
    } else {
        static_assert(std::is_same_v<T, std::string>, "ReadProtocolSetting has no parse for this type");
        result = value;
    }

    if (!result) {
        _log(logattribute::ERR, "ScraperApplyAppCacheEntries", tfm::strformat("Ignoring bad AppCache entry for %s.", key));
    }

    return result;
}

//! Reads the newest usable protocol entry for a scraper setting (ProtocolRegistry::TryLastUsableScraperEntry()) and
//! parses its value as a T. Returns nothing when the setting has no usable entry. A current entry that is not usable
//! is logged with the reason.
template<typename T>
std::optional<T> ReadUsableProtocolSetting(const std::string& key)
{
    ProtocolRegistry& registry = GetProtocolRegistry();

    if (const ProtocolEntryOption current = registry.TryActive(key)) {
        std::string reason;

        if (!CheckScraperEntryValue(key, current->m_value, reason)) {
            _log(logattribute::ERR, "ScraperApplyAppCacheEntries",
                 tfm::strformat("Ignoring bad AppCache entry for %s: %s.", key, reason));
        }
    }

    const ProtocolEntryOption entry = registry.TryLastUsableScraperEntry(key);
    T value {};

    if (!entry || !ParseScraperSettingValue(entry->m_value, value)) return std::nullopt;

    return value;
}

//! Applies the protocol entries for key to a scraper setting. Below v15 the active entry is applied when its value
//! parses, and a missing or bad entry leaves the setting as it was. From v15 the setting takes its newest usable entry,
//! or its startup value when there is none, so a deleted entry no longer leaves its value behind.
template<typename T>
void ApplyCache(const std::string& key, T& setting, const T& startup, const bool from_v15)
{
    if (from_v15) {
        setting = ReadUsableProtocolSetting<T>(key).value_or(startup);
    } else if (const std::optional<T> value = ReadProtocolSetting<T>(key)) {
        setting = *value;
    }
}

//! The same for a scraper setting that is an atomic, in one store.
template<typename T>
void ApplyCache(const std::string& key, std::atomic<T>& setting, const T& startup, const bool from_v15)
{
    if (from_v15) {
        setting.store(ReadUsableProtocolSetting<T>(key).value_or(startup));
    } else if (const std::optional<T> value = ReadProtocolSetting<T>(key)) {
        setting.store(*value);
    }
}

void ScraperApplyStartupArgs()
{
    // Default to 300 sec (5 min), clamp to 60 minimum, 600 maximum - converted to milliseconds.
    const unsigned int scraper_sleep = std::clamp<int64_t>(gArgs.GetArg("-scrapersleep", 300), 60, 600) * 1000;

    // Default to 14400 sec (4 hrs), clamp to 300 minimum, 86400 maximum (meaning active all of the time).
    const unsigned int active_before_sb = std::clamp<int64_t>(gArgs.GetArg("-activebeforesb", 14400), 300, 86400);

    {
        LOCK(cs_ScraperGlobals);

        nScraperSleep = scraper_sleep;
        nScraperSleepAtStartup = scraper_sleep;
    }

    nActiveBeforeSB.store(active_before_sb);
    nActiveBeforeSBAtStartup.store(active_before_sb);
}

bool ScraperTipAtV15()
{
    return WITH_LOCK(cs_main, return IsV15Enabled(nBestHeight));
}

void ScraperApplyAppCacheEntries(const bool from_v15)
{
    {
        LOCK(cs_ScraperGlobals);

        // If there are AppCache entries for the defaults in scraper.h override them. For the first two, this will also
        // override any GetArgs supplied from the command line, which is appropriate as network policy should take precedence.

        ApplyCache("scrapersleep", nScraperSleep, nScraperSleepAtStartup, from_v15);
        ApplyCache("activebeforesb", nActiveBeforeSB, nActiveBeforeSBAtStartup.load(), from_v15);

        ApplyCache("SCRAPER_RETAIN_NONCURRENT_FILES", SCRAPER_RETAIN_NONCURRENT_FILES,
                   DEFAULT_SCRAPER_RETAIN_NONCURRENT_FILES, from_v15);
        ApplyCache("SCRAPER_FILE_RETENTION_TIME", SCRAPER_FILE_RETENTION_TIME,
                   DEFAULT_SCRAPER_FILE_RETENTION_TIME, from_v15);
        ApplyCache("EXPLORER_EXTENDED_FILE_RETENTION_TIME", EXPLORER_EXTENDED_FILE_RETENTION_TIME,
                   DEFAULT_EXPLORER_EXTENDED_FILE_RETENTION_TIME, from_v15);
        ApplyCache("SCRAPER_CMANIFEST_RETAIN_NONCURRENT", SCRAPER_CMANIFEST_RETAIN_NONCURRENT,
                   DEFAULT_SCRAPER_CMANIFEST_RETAIN_NONCURRENT, from_v15);
        ApplyCache("SCRAPER_CMANIFEST_RETENTION_TIME", SCRAPER_CMANIFEST_RETENTION_TIME,
                   DEFAULT_SCRAPER_CMANIFEST_RETENTION_TIME, from_v15);
        ApplyCache("SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES", SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES,
                   DEFAULT_SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES, from_v15);

        // These three are atomics because the functions that use them are called many, many times in the scraper, and
        // want to avoid the heavyweight LOCKs for these.
        if (from_v15) {
            // CheckScraperEntryValue() finds an entry of zero or less for these three not usable.
            ApplyCache("MAG_ROUND", MAG_ROUND, DEFAULT_MAG_ROUND, from_v15);
            ApplyCache("NETWORK_MAGNITUDE", NETWORK_MAGNITUDE, DEFAULT_NETWORK_MAGNITUDE, from_v15);
            ApplyCache("CPID_MAG_LIMIT", CPID_MAG_LIMIT, DEFAULT_CPID_MAG_LIMIT, from_v15);
        } else {
            // An entry of zero or less leaves these three as they are.
            if (const auto mag_round = ReadProtocolSetting<double>("MAG_ROUND"); mag_round && *mag_round > 0.0) {
                MAG_ROUND.store(*mag_round);
            }

            if (const auto network_magnitude = ReadProtocolSetting<double>("NETWORK_MAGNITUDE");
                    network_magnitude && *network_magnitude > 0.0) {
                NETWORK_MAGNITUDE.store(*network_magnitude);
            }

            if (const auto cpid_mag_limit = ReadProtocolSetting<double>("CPID_MAG_LIMIT");
                    cpid_mag_limit && *cpid_mag_limit > 0.0) {
                CPID_MAG_LIMIT.store(*cpid_mag_limit);
            }
        }

        ApplyCache("SCRAPER_CONVERGENCE_MINIMUM", SCRAPER_CONVERGENCE_MINIMUM,
                   DEFAULT_SCRAPER_CONVERGENCE_MINIMUM, from_v15);
        ApplyCache("SCRAPER_CONVERGENCE_RATIO", SCRAPER_CONVERGENCE_RATIO,
                   DEFAULT_SCRAPER_CONVERGENCE_RATIO, from_v15);
        ApplyCache("CONVERGENCE_BY_PROJECT_RATIO", CONVERGENCE_BY_PROJECT_RATIO,
                   DEFAULT_CONVERGENCE_BY_PROJECT_RATIO, from_v15);
        ApplyCache("ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD", ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD,
                   DEFAULT_ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD, from_v15);
        ApplyCache("SCRAPER_MISBEHAVING_NODE_BANSCORE", SCRAPER_MISBEHAVING_NODE_BANSCORE,
                   DEFAULT_SCRAPER_MISBEHAVING_NODE_BANSCORE, from_v15);
        ApplyCache("REQUIRE_TEAM_WHITELIST_MEMBERSHIP", REQUIRE_TEAM_WHITELIST_MEMBERSHIP,
                   DEFAULT_REQUIRE_TEAM_WHITELIST_MEMBERSHIP, from_v15);
        ApplyCache("TEAM_WHITELIST", TEAM_WHITELIST, DEFAULT_TEAM_WHITELIST, from_v15);
        ApplyCache("EXTERNAL_ADAPTER_PROJECTS", EXTERNAL_ADAPTER_PROJECTS, DEFAULT_EXTERNAL_ADAPTER_PROJECTS, from_v15);
        ApplyCache("SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD", SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD,
                   DEFAULT_SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD, from_v15);

        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "scrapersleep = " + ToString(nScraperSleep));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "activebeforesb = " + ToString(nActiveBeforeSB.load()));

        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_RETAIN_NONCURRENT_FILES = " + ToString(SCRAPER_RETAIN_NONCURRENT_FILES.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_FILE_RETENTION_TIME = " + ToString(SCRAPER_FILE_RETENTION_TIME.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "EXPLORER_EXTENDED_FILE_RETENTION_TIME = " + ToString(EXPLORER_EXTENDED_FILE_RETENTION_TIME.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_CMANIFEST_RETAIN_NONCURRENT = " + ToString(SCRAPER_CMANIFEST_RETAIN_NONCURRENT.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_CMANIFEST_RETENTION_TIME = " + ToString(SCRAPER_CMANIFEST_RETENTION_TIME));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES = " + ToString(SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "MAG_ROUND = " + ToString(MAG_ROUND.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "NETWORK_MAGNITUDE = " + ToString(NETWORK_MAGNITUDE.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "CPID_MAG_LIMIT = " + ToString(CPID_MAG_LIMIT.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_CONVERGENCE_MINIMUM = " + ToString(SCRAPER_CONVERGENCE_MINIMUM));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_CONVERGENCE_RATIO = " + ToString(SCRAPER_CONVERGENCE_RATIO));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "CONVERGENCE_BY_PROJECT_RATIO = " + ToString(CONVERGENCE_BY_PROJECT_RATIO.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD = " + ToString(ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_MISBEHAVING_NODE_BANSCORE = " + ToString(SCRAPER_MISBEHAVING_NODE_BANSCORE));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "REQUIRE_TEAM_WHITELIST_MEMBERSHIP = " + ToString(REQUIRE_TEAM_WHITELIST_MEMBERSHIP.load()));
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "TEAM_WHITELIST = " + TEAM_WHITELIST);
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "EXTERNAL_ADAPTER_PROJECTS = " + EXTERNAL_ADAPTER_PROJECTS);
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD = " + ToString(SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD));
    }

    AppCacheSection mScrapers = GetScrapersCache();

    _log(logattribute::INFO, "ScraperApplyAppCacheEntries", "For information - authorized scraper address list");
    for (auto const& entry : mScrapers)
    {
        _log(logattribute::INFO, "ScraperApplyAppCacheEntries",
             "Scraper entry: " + entry.first + ", " + entry.second.value + ", "
             + DateTimeStrFormat("%x %H:%M:%S", entry.second.timestamp));
    }
}

AppCacheSection GetScrapersCache()
{
    // Includes authorized scraper entries only.
    return GRC::GetScraperRegistry().GetScrapersLegacy();
}

AppCacheSectionExt GetExtendedScrapersCache()
{
    // For the IsManifestAuthorized() function...

    // The below is the old comment that provides original motivation behind AppCacheSection vs. AppCacheSectionExt.
    // Note that the GetScrapersLegacy() and GetScrapersLegacyExt() mimic the old behavior. These will be changed
    // out for native wiring as part of a scraper update.

    /* We cannot use the AppCacheSection mScrapers in the raw, because there are two ways to deauthorize scrapers.
     * The first way is to change the value of an existing entry to false. This works fine with mScrapers. The second way
     * is to issue an addkey delete key. This will remove the key entirely, therefore deauthorizing the scraper. We need to
     * preserve the key entry of the deleted record and when it was deleted to calculate a grace period. Why? To ensure that
     * we do not generate islanding in the network in the case of a scraper deauthorization, we must apply a grace period
     * after the timestamp of the marking of false/deletion, or from the time when the wallet came in sync, whichever is
     * greater, before we start assigning a banscore to nodes that send/forward unauthorized manifests. This is because not
     * all nodes may receive and accept the block that contains the transaction that modifies or deletes the scraper appcache
     * entry at the same time, so there is a chance a node could send/forward an unauthorized manifest between when the
     * scraper is deauthorized and the block containing that deauthorization is received by the sending node.
     */

    // Includes deleted scraper entries.
    return GRC::GetScraperRegistry().GetScrapersLegacyExt(false);
}

//! \brief The scraper's token for the staking accessor.
//!
//! Defined and used only in this file; test/lint/lint-staking-key-access.py
//! fails if it appears anywhere else. With it Scraper() reaches the key that
//! signs the manifests it publishes while the wallet is unlocked for staking
//! only.
StakingKeyAccess ScraperStakingKeyAccess()
{
    return StakingKeyAccess();
}

// This is the "main" scraper function.
// It will be instantiated as a separate thread if -scraper is specified as a startup argument,
// and operate in a continuous while loop.
// It can also be called in "single shot" mode.
void Scraper(bool bSingleShot)
{
    // Initialize these while still single-threaded. They cannot be initialized during declaration because GetDataDir()
    // gives the wrong value that early. If they are already initialized then leave them alone (because this function
    // can be called in singleshot mode.
    if (pathDataDir.empty())
    {
        pathDataDir = GetDataDir();
        pathScraper = pathDataDir  / "Scraper";
    }

    _log(logattribute::INFO, "Scraper", "Using data directory " + pathScraper.string());

    if (!bSingleShot)
        _log(logattribute::INFO, "Scraper", "Starting Scraper thread.");
    else
        _log(logattribute::INFO, "Scraper", "Running in single shot mode.");

    uint256 nmScraperFileManifestHash;

    // The key that authorizes this node to publish manifests, and signs them, is
    // reached through the staking accessor, so a scraper whose wallet is unlocked
    // for staking only can publish.
    const StakingKeyAccess scraper_access = ScraperStakingKeyAccess();

    // The scraper thread loop...
    while (!ShutdownInProgress())
    {
        // Only proceed if wallet is in sync. Check every 8 seconds since no callback is available.
        // We do NOT want to filter statistics with an out-of-date beacon list or project whitelist.
        // If called in singleshot mode, wallet will most likely be in sync, because the calling functions check
        // beforehand.
        while (OutOfSyncByAge())
        {
            // Signal stats event to UI.
            uiInterface.NotifyScraperEvent(scrapereventtypes::OutOfSync, CT_UPDATING, {});

            _log(logattribute::INFO, "Scraper", "Wallet not in sync. Sleeping for 8 seconds.");
            if (!MilliSleep(8000)) return;
        }

        // Now that we are in sync, refresh from the AppCache and check for proper directory/file structure.
        // Also delete any unauthorized CScraperManifests received before the wallet was in sync.
        {
            const bool from_v15 = ScraperTipAtV15();

            LOCK(cs_Scraper);

            ScraperDirectoryAndConfigSanity(from_v15);

            // UnauthorizedCScraperManifests should only be seen on the first invocation after getting in sync
            // See the comment on the function.

            ScraperDeleteUnauthorizedCScraperManifests();
        }

        int64_t sbage = SuperblockAge();
        CTxDestination AddressOut;
        CKey KeyOut;

        // This is to ensure thread-safety of this global and keep the locking scope to a minimum. It will go away when the
        // scraper is restructured into a class.
        auto scraper_sleep = []() { LOCK(cs_ScraperGlobals); return nScraperSleep; };

        // Give nActiveBeforeSB seconds before superblock needed before we sync
        // Note there is a small while loop here to cull incoming manifests from
        // other scrapers while this one is quiescent. An unlikely but possible
        // situation because the nActiveBeforeSB may be set differently on other
        // scrapers.
        // If Scraper is called in singleshot mode, then skip the wait.
        // The superblock age and nActiveBeforeSB are read again on each pass, so a protocol entry that changes
        // activebeforesb takes effect without a restart.
        if (!bSingleShot && ScraperQuiet(sbage, nActiveBeforeSB.load()))
        {
            while (ScraperQuiet(sbage, nActiveBeforeSB.load()))
            {
                // Signal stats event to UI.
                uiInterface.NotifyScraperEvent(scrapereventtypes::Sleep, CT_NEW, {});

                // Take a lock on the whole scraper for this...
                {
                    const bool from_v15 = ScraperTipAtV15();

                    LOCK(cs_Scraper);

                    // The only things we do here while quiescent
                    ScraperDirectoryAndConfigSanity(from_v15);
                    ScraperCullAndBinCScraperManifests();
                }

                // Need the log archive check here, because we don't run housekeeping in this while loop.
                ScraperLogger& log = ScraperLogInstance();

                fs::path plogfile_out;

                if (log.archive(false, plogfile_out))
                {
                    _log(logattribute::INFO, "Scraper", "Archived scraper.log to " + plogfile_out.filename().string());
                }

                int64_t loop_sleep = scraper_sleep();

                _log(logattribute::INFO, "Scraper", "Superblock not needed. age=" + ToString(sbage));
                _log(logattribute::INFO, "Scraper", "Sleeping for " + ToString(scraper_sleep() / 1000) +" seconds");

                if (!MilliSleep(loop_sleep)) return;

                sbage = SuperblockAge();
            }

            // The quiet period is over, so start the next pass now. It checks sync and the superblock age again
            // before it downloads, rather than running housekeeping and sleeping another scrapersleep first.
            continue;
        }

        else if (sbage <= -1)
            _log(logattribute::ERR, "Scraper", "RPC error occurred, check logs");

        // This is the section to download statistics. Only do if authorized.
        else if (IsScraperAuthorized() || IsScraperAuthorizedToBroadcastManifests(AddressOut, KeyOut, &scraper_access))
        {
            // Take a lock on cs_Scraper for the main activity portion of the loop.
            LOCK(cs_Scraper);

            // Signal stats event to UI.
            uiInterface.NotifyScraperEvent(scrapereventtypes::Stats, CT_UPDATING, {});

            // Get a read-only view of the current project whitelist. GreylistState::NONE, and
            // the full ALL_BUT_DELETED filter, are REQUIRED here, not incidental: the scraper
            // must collect project-level statistics for greylisted projects, because their
            // total credit is precisely the input that decides whether they stay greylisted.
            // If greylist status ever gated collection, greylisting would become a one-way
            // door: excluded -> no TC -> NA -> ZCD accrues -> stays excluded, permanently.
            const WhitelistSnapshot projectWhitelist = GetWhitelist().Snapshot(GreylistState::NONE,
                GRC::ProjectEntry::ProjectFilterFlag::ALL_BUT_DELETED);

            // Delete manifest entries not on whitelist. Take a lock on cs_StructScraperFileManifest for this.
            {
                LOCK(cs_StructScraperFileManifest);


                ScraperFileManifestMap::iterator entry;

                for (entry = StructScraperFileManifest.mScraperFileManifest.begin();
                     entry != StructScraperFileManifest.mScraperFileManifest.end(); )
                {
                    ScraperFileManifestMap::iterator entry_copy = entry++;

                    if (!projectWhitelist.Contains(entry_copy->second.project))
                    {
                        _log(logattribute::INFO, "Scraper", "Removing manifest entry for non-whitelisted project: "
                             + entry_copy->first);
                        DeleteScraperFileManifestEntry(entry_copy->second);
                    }
                }
            }

            // Note a lock on cs_StructScraperFileManifest is taken in StoreBeaconList,
            // and the block hash for the consensus block height is updated in the struct.
            if (!StoreBeaconList(pathScraper / "BeaconList.csv.gz"))
                _log(logattribute::ERR, "Scraper", "StoreBeaconList error occurred");
            else
                _log(logattribute::INFO, "Scraper", "Stored Beacon List");

            // If team filtering is set by policy then pull down and retrieve team IDs as needed. This loads the TeamIDMap
            // global. Note that the call(s) to ScraperDirectoryAndConfigSanity() above will preload the team ID map from
            // the persisted file if it exists, so this will minimize the work that DownloadProjectTeamFiles() has to do,
            // unless explorer mode (fExplorer) is true.
            if (REQUIRE_TEAM_WHITELIST_MEMBERSHIP.load() || fExplorer.load()) DownloadProjectTeamFiles(projectWhitelist);

            // Download project public keys for account ownership proof verification. This fetches
            // get_project_config.php for each whitelisted project and extracts the RSA public key
            // if the project supports the BOINC account ownership extension.
            DownloadProjectPublicKeys(projectWhitelist);

            DownloadProjectRacFilesByCPID(projectWhitelist);

            // If explorer mode is set (fExplorer is true), then download host files. These are currently not use for any
            // other processing, so there is no corresponding Process function for the host files.
            if (fExplorer.load()) DownloadProjectHostFiles(projectWhitelist);

            _log(logattribute::INFO, "Scraper", "download size so far: " + ToString(ndownloadsize) + " upload size so far: "
                 + ToString(nuploadsize));

            ScraperStats mScraperStats = GetScraperStatsForExport(
                GetWhitelist().Snapshot(GreylistState::PENDING,
                                        GRC::ProjectEntry::ProjectFilterFlag::GREYLISTED)).mScraperStats;

            _log(logattribute::INFO, "Scraper", "mScraperStats has the following number of elements: "
                 + ToString(mScraperStats.size()));

            if (!StoreStats(pathScraper / "Stats.csv.gz", mScraperStats))
                _log(logattribute::ERR, "Scraper", "StoreStats error occurred");
            else
                _log(logattribute::INFO, "Scraper", "Stored stats.");

            // Signal stats event to UI.
            uiInterface.NotifyScraperEvent(scrapereventtypes::Stats, CT_NEW, {});
        }

        // This is the section to send out manifests. Only do if authorized.
        if (IsScraperAuthorizedToBroadcastManifests(AddressOut, KeyOut, &scraper_access))
        {
            // This will push out a new CScraperManifest if the hash has changed of mScraperFileManifestHash.
            // The idea here is to run the scraper loop a number of times over a period of time approaching
            // the due time for the superblock. A number of stats files only update once per day, but a few update
            // as often as once per hour. If one of these file changes during the run up to the superblock, a
            // new manifest should be published, but the older ones retained up to the SCRAPER_CMANIFEST_RETENTION_TIME limit
            // to provide additional matching options.

            // Publish and/or local delete CScraperManifests.
            {
                LOCK2(cs_StructScraperFileManifest, CScraperManifest::cs_mapManifest);

                // If the hash is valid and doesn't match (a new one is available), or there are none, then publish a new
                // one.
                if (!StructScraperFileManifest.nFileManifestMapHash.IsNull()
                        && (nmScraperFileManifestHash != StructScraperFileManifest.nFileManifestMapHash
                            || !CScraperManifest::mapManifest.size()))
                {
                    _log(logattribute::INFO, "Scraper", "Publishing new CScraperManifest.");

                    // scraper key used for signing is the key returned by IsScraperAuthorizedToBroadcastManifests(KeyOut).
                    if (ScraperSendFileManifestContents(AddressOut, KeyOut))
                        uiInterface.NotifyScraperEvent(scrapereventtypes::Manifest, CT_NEW, {});
                }

                nmScraperFileManifestHash = StructScraperFileManifest.nFileManifestMapHash;
            }
        }

        // Don't do this if called with singleshot, because ScraperGetSuperblockContract will be done afterwards by
        // the function that called the singleshot.
        if (!bSingleShot)
        {
            LOCK(cs_Scraper);

            ScraperHousekeeping();

            _log(logattribute::INFO, "Scraper", "Sleeping for " + ToString(scraper_sleep() / 1000) +" seconds");
            if (!MilliSleep(scraper_sleep())) return;
        }
        else
            // This will break from the outer while loop if in singleshot mode and end execution after one pass.
            // otherwise in a continuous while loop with nScraperSleep between iterations.
            break;
    }
}


void ScraperSingleShot()
{
    // Going through Scraper function in single shot mode.

    _log(logattribute::INFO, "ScraperSingleShot", "Calling Scraper function in single shot mode.");

    Scraper(true);
}


// This is the thread that and processes scraper information.
void ScraperSubscriber()
{
    // Initialize these while still single-threaded. They cannot be initialized during declaration because GetDataDir()
    // gives the wrong value that early. Don't initialize here if the scraper thread is running, or if already initialized.
    if (!fScraperActive.load() && pathDataDir.empty())
    {
        pathDataDir = GetDataDir();
        pathScraper = pathDataDir  / "Scraper";
    }

    _log(logattribute::INFO, "Scraper", "Using data directory " + pathScraper.string());

    _log(logattribute::INFO, "ScraperSubscriber", "Starting scraper subscriber housekeeping thread. \n"
                                                  "Note that this does NOT mean the subscriber is active. This simply does "
                                                  "housekeeping functions.");

    auto scraper_sleep = []() { LOCK(cs_ScraperGlobals); return nScraperSleep; };

    while(!ShutdownInProgress())
    {
        // Only proceed if wallet is in sync. Check every 8 seconds since no callback is available.
        // We do NOT want to filter statistics with an out-of-date beacon list or project whitelist.
        while (OutOfSyncByAge())
        {
            // Signal stats event to UI.
            uiInterface.NotifyScraperEvent(scrapereventtypes::OutOfSync, CT_NEW, {});

            _log(logattribute::INFO, "ScraperSubscriber", "Wallet not in sync. Sleeping for 8 seconds.");
            if (!MilliSleep(8000)) return;
        }

        // ScraperHousekeeping items are only run in this thread if not handled by the Scraper() thread.
        if (!fScraperActive.load())
        {
            const bool from_v15 = ScraperTipAtV15();

            LOCK(cs_Scraper);

            ScraperDirectoryAndConfigSanity(from_v15);
            // UnauthorizedCScraperManifests should only be seen on the first invocation after getting in sync
            // See the comment on the function.

            ScraperDeleteUnauthorizedCScraperManifests();

            ScraperHousekeeping();
        }

        // Use the same sleep interval configured for the scraper.
        _log(logattribute::INFO, "ScraperSubscriber", "Sleeping for " + ToString(scraper_sleep() / 1000) +" seconds");

        if (!MilliSleep(scraper_sleep())) return;
    }
}

UniValue testnewsb(const UniValue& params);

bool ScraperHousekeeping() EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    // Periodically generate converged manifests and generate SB contract and store in cache.

    Superblock superblock;

    superblock = ScraperGetSuperblockContract(true, false, true);

    if (!superblock.WellFormed())
    {
        _log(logattribute::WARNING, "ScraperHousekeeping", "Superblock is not well formed. m_version = "
             + ToString(superblock.m_version) + ", m_cpids.size() = " + ToString(superblock.m_cpids.size())
             + ", m_projects.size() = " + ToString(superblock.m_projects.size()));
    }

    {
        LOCK(CScraperManifest::cs_mapManifest);

        unsigned int nPendingDeleted = 0;

        _log(logattribute::INFO, "ScraperHousekeeping", "Size of mapPendingDeletedManifest before delete = "
             + ToString(CScraperManifest::mapPendingDeletedManifest.size()));

        // Make sure deleted manifests pending permanent deletion are culled.
        nPendingDeleted = CScraperManifest::DeletePendingDeletedManifests();
        _log(logattribute::INFO, "ScraperHousekeeping", "Permanently deleted " + ToString(nPendingDeleted)
             + " manifest(s) pending permanent deletion.");
        _log(logattribute::INFO, "ScraperHousekeeping", "Size of mapPendingDeletedManifest after delete = "
             + ToString(CScraperManifest::mapPendingDeletedManifest.size()));
    }

    if (LogInstance().WillLogCategory(BCLog::LogFlags::SCRAPER) && superblock.WellFormed())
    {
        UniValue input_params(UniValue::VARR);

        // Set hint bits to 5 to force collisions for testing.
        int nReducedCacheBits = 5;

        input_params.push_back(nReducedCacheBits);
        testnewsb(input_params);
    }

    // Show this node's contract hash in the log.
    _log(logattribute::INFO, "ScraperHousekeeping", "superblock contract hash = " + superblock.GetHash().ToString());

    ScraperLogger& log = ScraperLogInstance();

    fs::path plogfile_out;

    if (log.archive(false, plogfile_out))
        _log(logattribute::INFO, "ScraperHousekeeping", "Archived scraper.log to " + plogfile_out.filename().string());

    return true;
}

bool ScraperDirectoryAndConfigSanity(const bool from_v15) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    ScraperApplyAppCacheEntries(from_v15);

    // Check to see if the Scraper directory exists and is a directory. If not create it.
    if (fs::exists(pathScraper))
    {
        // If it is a normal file, this is not right. Remove the file and replace with the Scraper directory.
        if (fs::is_regular_file(pathScraper))
        {
            fs::remove(pathScraper);
            fs::create_directory(pathScraper);
        }
        // Only do the file manifest to directory alignments if the scraper is active.
        else if (fScraperActive.load())
        {
            // Load the manifest file from the Scraper directory into mScraperFileManifest, if mScraperFileManifest is empty.
            // Lock the manifest while it is being manipulated.
            {
                LOCK(cs_StructScraperFileManifest);

                if (StructScraperFileManifest.mScraperFileManifest.empty())
                {
                    _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity", "Loading Manifest");
                    if (!LoadScraperFileManifest(pathScraper / "Manifest.csv.gz"))
                        _log(logattribute::ERR, "ScraperDirectoryAndConfigSanity", "Error occurred loading manifest");
                    else
                        _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity", "Loaded Manifest file into map.");
                }

                // Align the Scraper directory with the Manifest file.
                // First remove orphan files with no Manifest entry.
                // Check to see if the file exists in the manifest and if the hash matches. If it doesn't
                // remove it.
                ScraperFileManifestMap::iterator entry;

                for (fs::directory_entry& dir : fs::directory_iterator(pathScraper))
                {
                    std::string filename = dir.path().filename().string();

                    if (dir.path().filename() != "Manifest.csv.gz"
                            && dir.path().filename() != "BeaconList.csv.gz"
                            && dir.path().filename() != "Stats.csv.gz"
                            && dir.path().filename() != "ConvergedStats.csv.gz"
                            && dir.path().filename() != "TeamIDs.csv.gz"
                            && dir.path().filename() != "VerifiedBeacons.dat"
                            && fs::is_regular_file(dir))
                    {
                        entry = StructScraperFileManifest.mScraperFileManifest.find(dir.path().filename().string());

                        if (LogInstance().WillLogCategory(BCLog::LogFlags::NOISY))
                        {
                            _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity",
                                 "Iterating through directory - checking file " + filename);
                        }

                        if (entry == StructScraperFileManifest.mScraperFileManifest.end())
                        {
                            fs::remove(dir.path());
                            _log(logattribute::WARNING, "ScraperDirectoryAndConfigSanity",
                                 "Removing orphan file not in Manifest: " + filename);
                            continue;
                        }

                        // Only do the expensive hash checking on files that are included in published manifests.
                        if (!entry->second.excludefromcsmanifest)
                        {
                            if (entry->second.hash != GetFileHash(dir))
                            {
                                _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity",
                                     "File failed hash check. Removing file.");
                                fs::remove(dir.path());
                            }
                        }
                    }
                }

                // Now iterate through the Manifest map and remove entries with no file, or entries and files older than
                // nRetentionTime, whether they are current or not, and remove non-current files regardless of time
                //if fScraperRetainNonCurrentFiles is false.
                for (entry = StructScraperFileManifest.mScraperFileManifest.begin();
                     entry != StructScraperFileManifest.mScraperFileManifest.end(); )
                {
                    ScraperFileManifestMap::iterator entry_copy = entry++;

                    int64_t nFileRetentionTime = fExplorer.load() ?
                                EXPLORER_EXTENDED_FILE_RETENTION_TIME.load() : SCRAPER_FILE_RETENTION_TIME.load();

                    if (LogInstance().WillLogCategory(BCLog::LogFlags::NOISY))
                    {
                        _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity",
                             "Iterating through map - checking map entry " + entry_copy->first);
                    }

                    if (!fs::exists(pathScraper / entry_copy->first)
                            || ((GetAdjustedTime() - entry_copy->second.timestamp) > nFileRetentionTime)
                            || (!SCRAPER_RETAIN_NONCURRENT_FILES.load() && entry_copy->second.current == false))
                    {
                        _log(logattribute::WARNING, "ScraperDirectoryAndConfigSanity",
                             "Removing stale or orphan manifest entry: " + entry_copy->first);
                        DeleteScraperFileManifestEntry(entry_copy->second);
                    }
                }
            }

            // If network policy is set to filter on whitelisted teams, then load team ID map from file. This will prevent
            // the heavyweight team file downloads for projects whose team IDs have already been found and stored, unless
            // explorer mode (fExplorer) is true.
            if (REQUIRE_TEAM_WHITELIST_MEMBERSHIP.load())
            {
                LOCK(cs_TeamIDMap);

                if (TeamIDMap.empty())
                {
                    _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity", "Loading team IDs");
                    if (!LoadTeamIDList(pathScraper / "TeamIDs.csv.gz"))
                        _log(logattribute::WARNING, "ScraperDirectoryAndConfigSanity",
                             "Unable to load team IDs. This is normal for first time startup.");
                    else
                    {
                        _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity", "Loaded team IDs file into map.");
                        if (LogInstance().WillLogCategory(BCLog::LogFlags::NOISY))
                        {
                            _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity", "TeamIDMap contents:");
                            for (const auto& iter : TeamIDMap)
                            {
                                _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity", "Project = " + iter.first);
                                for (const auto& iter2 : iter.second)
                                {
                                    _log(logattribute::INFO, "ScraperDirectoryAndConfigSanity",
                                         "Team = " + iter2.first + ", TeamID = " + ToString(iter2.second));
                                }
                            }
                        }
                    }
                }
            }

            // If the verified beacons global has not been loaded from disk, then load it.
            // Log a warning if unsuccessful.
            {
                LOCK(cs_VerifiedBeacons);

                if (!GetVerifiedBeacons().LoadedFromDisk && !LoadGlobalVerifiedBeacons())
                {
                    _log(logattribute::WARNING, "ScraperDirectoryAndConfigSanity",
                         "Initial verified beacon load from file failed. This is not necessarily a problem.");
                }
            }
        } // if fScraperActive
    }
    else
    {
        fs::create_directory(pathScraper);
    }

    return true;
}


bool UserpassPopulated() EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    if (vuserpass.empty())
    {
        _log(logattribute::INFO, "UserpassPopulated", "Userpass vector currently empty; populating");

        userpass up;

        if (up.import())
            _log(logattribute::INFO, "UserPassPopulated", "Successfully populated userpass vector");

        else
        {
            _log(logattribute::CRITICAL, "UserPassPopulated", "Failed to populate userpass vector");

            return false;
        }
    }

    _log(logattribute::INFO, "UserPassPopulated", "Userpass is populated; Contains "
         + ToString(vuserpass.size()) + " projects");

    return true;
}

bool DownloadProjectHostFiles(const WhitelistSnapshot& projectWhitelist) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    // If fExplorer is false then skip processing. (This should not be called anyway, but return immediately just in case.
    if (!fExplorer.load())
    {
        _log(logattribute::INFO, "DownloadProjectHostFiles",
             "Not in explorer mode. Skipping host file download and processing.");
        return false;
    }

    if (!projectWhitelist.Populated())
    {
        _log(logattribute::CRITICAL, "DownloadProjectHostFiles", "Whitelist is not populated");

        return false;
    }

    _log(logattribute::INFO, "DownloadProjectHostFiles", "Whitelist is populated; Contains "
         + ToString(projectWhitelist.size()) + " projects");

    if (!UserpassPopulated())
    {
        _log(logattribute::CRITICAL, "DownloadProjectHostFiles", "Userpass is not populated");

        return false;
    }

    for (const auto& prjs : projectWhitelist)
    {
        _log(logattribute::INFO, "DownloadProjectHostFiles", "Downloading project host file for " + prjs.m_name);

        // Grab ETag of host file
        Http http;
        std::string sHostETag;

        bool buserpass = false;
        std::string userpass;

        for (const auto& up : vuserpass)
        {
            if (up.first == prjs.m_name)
            {
                buserpass = true;

                userpass = up.second;

                break;
            }
        }

        try
        {
            sHostETag = http.GetEtag(prjs.StatsUrl("host"), userpass);
        }
        catch (const std::runtime_error& e)
        {
            _log(logattribute::ERR, "DownloadProjectHostFiles", "Failed to pull host header file for "
                 + prjs.m_name + ": " + e.what());
            continue;
        }

        if (sHostETag.empty())
        {
            _log(logattribute::ERR, "DownloadProjectHostFiles", "ETag for project is empty" + prjs.m_name);

            continue;
        }
        else
            _log(logattribute::INFO, "DownloadProjectHostFiles", "Successfully pulled host header file for " + prjs.m_name);

        if (buserpass)
        {
            authdata ad(ToLower(prjs.m_name));

            ad.setoutputdata("host", prjs.m_name, sHostETag);

            if (!ad.xport())
                _log(logattribute::CRITICAL, "DownloadProjectHostFiles", "Failed to export etag for "
                     + prjs.m_name + " to authentication file");
        }

        std::string host_file_name;
        fs::path host_file;

        // Use eTag versioning.
        host_file_name = prjs.m_name + "-" + sHostETag + "-host.gz";
        host_file = pathScraper / host_file_name;

        // If the file with the same eTag already exists, don't download it again.
        if (fs::exists(host_file))
        {
            _log(logattribute::INFO, "DownloadProjectHostFiles", "Etag file for " + prjs.m_name + " already exists");
            continue;
        }

        try
        {
            http.Download(prjs.StatsUrl("host"), host_file, userpass);
        }
        catch(const std::runtime_error& e)
        {
            _log(logattribute::ERR, "DownloadProjectHostFiles", "Failed to download project host file for "
                 + prjs.m_name + ": " + e.what());
            continue;
        }

        // Save host xml files to file manifest map with exclude from CSManifest flag set to true.
        AlignScraperFileManifestEntries(host_file, "host", prjs.m_name, true, 0, false);
    }

    return true;
}

bool DownloadProjectTeamFiles(const WhitelistSnapshot& projectWhitelist) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    if (!projectWhitelist.Populated())
    {
        _log(logattribute::CRITICAL, "DownloadProjectTeamFiles", "Whitelist is not populated");

        return false;
    }

    _log(logattribute::INFO, "DownloadProjectTeamFiles", "Whitelist is populated; Contains "
         + ToString(projectWhitelist.size()) + " projects");

    if (!UserpassPopulated())
    {
        _log(logattribute::CRITICAL, "DownloadProjectTeamFiles", "Userpass is not populated");

        return false;
    }

    for (const auto& prjs : projectWhitelist)
    {
        LOCK(cs_TeamIDMap);

        const auto iter = TeamIDMap.find(prjs.m_name);
        bool fProjTeamIDsMissing = false;

        if (iter == TeamIDMap.end() || iter->second.size() != GetTeamWhiteList().size()) fProjTeamIDsMissing = true;

        // If fExplorer is false, which means we do not need to retain team files, and there are no TeamID entries missing,
        // then skip processing altogether.
        if (!fExplorer.load() && !fProjTeamIDsMissing)
        {
            _log(logattribute::INFO, "DownloadProjectTeamFiles",
                 "Correct team whitelist entries already in the team ID map for "
                 + prjs.m_name + " project. Skipping team file download and processing.");
            continue;
        }

        _log(logattribute::INFO, "DownloadProjectTeamFiles", "Downloading project file for " + prjs.m_name);

        // Grab ETag of team file
        Http http;
        std::string sTeamETag;

        bool buserpass = false;
        std::string userpass;

        for (const auto& up : vuserpass)
        {
            if (up.first == prjs.m_name)
            {
                buserpass = true;

                userpass = up.second;

                break;
            }
        }

        try
        {
            sTeamETag = http.GetEtag(prjs.StatsUrl("team"), userpass);
        }
        catch (const std::runtime_error& e)
        {
            _log(logattribute::ERR, "DownloadProjectTeamFiles", "Failed to pull team header file for "
                 + prjs.m_name + ": " + e.what());
            continue;
        }

        if (sTeamETag.empty())
        {
            _log(logattribute::ERR, "DownloadProjectTeamFiles", "ETag for project is empty" + prjs.m_name);

            continue;
        }
        else
            _log(logattribute::INFO, "DownloadProjectTeamFiles", "Successfully pulled team header file for " + prjs.m_name);

        if (buserpass)
        {
            authdata ad(ToLower(prjs.m_name));

            ad.setoutputdata("team", prjs.m_name, sTeamETag);

            if (!ad.xport())
                _log(logattribute::CRITICAL, "DownloadProjectTeamFiles", "Failed to export etag for "
                     + prjs.m_name + " to authentication file");
        }

        std::string team_file_name;
        fs::path team_file;
        bool bDownloadFlag = false;
        bool bETagChanged = false;

        // Detect change in ETag from in memory versioning.
        // ProjTeamETags is not persisted to disk. There would be little to be gained by doing so. The scrapers are
        // restarted very rarely, and on restart, this would only save downloading team files for those projects that have
        // one or TeamIDs missing AND an ETag had NOT changed since the last pull. Not worth the complexity.
        auto const& iPrevETag = ProjTeamETags.find(prjs.m_name);

        if (iPrevETag == ProjTeamETags.end() || iPrevETag->second != sTeamETag)
        {
            bETagChanged  = true;

            _log(logattribute::INFO, "DownloadProjectTeamFiles", "Team header file ETag has changed for " + prjs.m_name);
        }

        if (fExplorer.load())
        {
            // Use eTag versioning ON THE DISK with eTag versioned team files per project.
            team_file_name = prjs.m_name + "-" + sTeamETag + "-team.gz";
            team_file = pathScraper / team_file_name;

            // If the file with the same eTag already exists, don't download it again. Leave bDownloadFlag false.
            if (fs::exists(team_file))
            {
                _log(logattribute::INFO, "DownloadProjectTeamFiles", "Etag file for " + prjs.m_name + " already exists");
                 // continue;
            }
            else
            {
                bDownloadFlag = true;
            }
        }
        else
        {
            // Not in explorer mode...
            // No versioning ON THE DISK for the individual team files for a given project. However, if the eTag pulled from
            // the header does not match the entry in ProjTeamETags, then download the file and process. Note that this
            // combined with the size check above means that the size of the inner map for the mTeamIDs for this project
            // already doesn't match, which means either there were teams that cannot be associated (-1 entries in the file),
            // or there was an addition to or deletion from the team whitelist. Either way if the ETag has changed under this
            // condition, the -1 entries may be subject to change so the team file must be downloaded and processed to see if
            // it has and update. If the ETag matches what was in the map, then the state has not changed since the team file
            // was last processed, and no need to download and process again.
            team_file_name = prjs.m_name + "-team.gz";
            team_file = pathScraper / team_file_name;

            if (bETagChanged)
            {
                if (fs::exists(team_file)) fs::remove(team_file);

                bDownloadFlag = true;
            }
        }

        // If a new team file at the project site is detected, then download new file. (I.e. bDownload flag is true).
        if (bDownloadFlag)
        {
            try
            {
                http.Download(prjs.StatsUrl("team"), team_file, userpass);
            }
            catch(const std::runtime_error& e)
            {
                _log(logattribute::ERR, "DownloadProjectTeamFiles",
                     "Failed to download project team file for " + prjs.m_name + ": " + e.what());
                continue;
            }
        }

        // If in explorer mode and new file downloaded, save team xml files to file manifest map with exclude from CSManifest
        // flag set to true. If not in explorer mode, this is not necessary, because the team xml file is just temporary and
        // can be discarded after processing.
        if (fExplorer.load() && bDownloadFlag) AlignScraperFileManifestEntries(team_file, "team", prjs.m_name, true, 0, false);

        // If require team whitelist is set and bETagChanged is true, then process the file. This also populates/updated the
        // team whitelist TeamIDs in the TeamIDMap and the ETag entries in the ProjTeamETags map.
        if (REQUIRE_TEAM_WHITELIST_MEMBERSHIP.load() && bETagChanged) ProcessProjectTeamFile(prjs.m_name, team_file, sTeamETag);
    }

    return true;
}

bool ProcessProjectTeamFile(const std::string& project, const fs::path& file, const std::string& etag)
EXCLUSIVE_LOCKS_REQUIRED(cs_TeamIDMap)
{
    std::map<std::string, int64_t> mTeamIdsForProject;

    // If passed an empty file, immediately return false.
    if (file.string().empty())
        return false;

    fsbridge::ifstream ingzfile(file, std::ios_base::in | std::ios_base::binary);

    if (!ingzfile)
    {
        _log(logattribute::ERR, "ProcessProjectTeamFile",
             "Failed to open team gzip file (" + file.filename().string() + ")");

        return false;
    }

    _log(logattribute::INFO, "ProcessProjectTeamFile", "Opening team file (" + file.filename().string() + ")");

    boostio::filtering_istream in;

    in.push(boostio::gzip_decompressor());
    in.push(ingzfile);

    _log(logattribute::INFO, "ProcessProjectTeamFile", "Started processing " + file.filename().string());

    std::vector<std::string> vTeamWhiteList = GetTeamWhiteList();

    std::string line;
    stringbuilder builder;

    while (std::getline(in, line))
    {
        if (line == "<team>")
            builder.clear();
        else if (line == "</team>")
        {
            const std::string& data = builder.value();
            builder.clear();

            const std::string& sTeamID = ExtractXML(data, "<id>", "</id>");
            const std::string& sTeamName = ExtractXML(data, "<name>", "</name>");

            // See if the team name is in the team whitelist.
            auto iter = find(vTeamWhiteList.begin(), vTeamWhiteList.end(), sTeamName);
            // If it is not continue on to next team.
            if (iter == vTeamWhiteList.end())
                continue;

            int64_t nTeamID = 0;

            if (!ParseInt64(sTeamID, &nTeamID))
            {
                _log(logattribute::ERR, __func__, tfm::strformat("Ignoring bad team id for team %s.", sTeamName));
                continue;
            }

            mTeamIdsForProject[sTeamName] = nTeamID;
        }
        else
        {
            builder.append(line);
        }
    }

    if (mTeamIdsForProject.empty())
    {
        _log(logattribute::CRITICAL, "ProcessProjectTeamFile", "Error in data processing of " + file.string());

        ingzfile.close();

        if (fs::exists(file)) fs::remove(file);

        return false;
    }

    ingzfile.close();

    // Insert or update team IDs for the project into the team ID map. This must be done before the StoreTeamIDList.
    TeamIDMap[project] = mTeamIdsForProject;

    // Populate/update ProjTeamETags with the eTag to provide in memory versioning.
    ProjTeamETags[project] = etag;

    if (mTeamIdsForProject.size() < vTeamWhiteList.size())
        _log(logattribute::WARNING, "ProcessProjectTeamFile",
             "Unable to determine team IDs for one or more whitelisted teams. This is not necessarily an error.");

    // The below is not an ideal implementation, because the entire map is going to be written out to disk each time.
    // The TeamIDs file is actually very small though, and this primitive implementation will suffice.
    _log(logattribute::INFO, "ProcessProjectTeamFile", "Persisting Team ID entries to disk.");
    if (!StoreTeamIDList(pathScraper / "TeamIDs.csv.gz"))
        _log(logattribute::ERR, "ProcessProjectTeamFile", "StoreTeamIDList error occurred.");
    else
        _log(logattribute::INFO, "ProcessProjectTeamFile", "Stored Team ID entries.");

    // If not explorer mode, delete input file after processing.
    if (!fExplorer.load() && fs::exists(file)) fs::remove(file);

    _log(logattribute::INFO, "ProcessProjectTeamFile", "Finished processing " + file.filename().string());

    return true;
}

std::vector<std::string> RemoveDuplicateProjectPublicKeys(std::map<std::string, std::string>& project_public_keys)
{
    std::map<std::vector<uint8_t>, std::vector<std::string>> urls_by_key;

    for (const auto& [master_url, pem_key] : project_public_keys) {
        std::vector<uint8_t> der = GRC::GetPublicKeyDER(pem_key);

        if (der.empty()) continue;

        urls_by_key[std::move(der)].push_back(master_url);
    }

    std::vector<std::string> removed;

    for (const auto& [der, master_urls] : urls_by_key) {
        if (master_urls.size() < 2) continue;

        for (const auto& master_url : master_urls) {
            project_public_keys.erase(master_url);
            removed.push_back(master_url);
        }
    }

    return removed;
}

void DownloadProjectPublicKeys(const WhitelistSnapshot& projectWhitelist)
{
    _log(logattribute::INFO, __func__, "Downloading project public keys for ownership proof verification.");

    Http http;
    std::map<std::string, std::string> project_public_keys;

    for (const auto& prjs : projectWhitelist)
    {
        std::string url = prjs.BaseUrl() + "get_project_config.php";

        std::string xml_content;
        try
        {
            xml_content = http.DownloadToString(url);
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__,
                 "Failed to download get_project_config.php for " + prjs.m_name + ": " + e.what());
            continue;
        }

        std::string b64_pubkey = ExtractXML(xml_content,
                                            "<account_ownership_public_key>",
                                            "</account_ownership_public_key>");

        if (b64_pubkey.empty())
        {
            // Project does not support account ownership proof — this is expected for most projects.
            continue;
        }

        // The value from get_project_config.php is a base64-encoded PEM public key.
        // Trim whitespace that may be present from XML line-wrapping.
        b64_pubkey = TrimString(b64_pubkey);

        bool invalid = false;
        std::string pem_key = DecodeBase64(b64_pubkey, &invalid);

        if (invalid || pem_key.empty())
        {
            _log(logattribute::WARNING, __func__,
                 "Failed to base64-decode public key for " + prjs.m_name);
            continue;
        }

        std::string master_url = NormalizeProjectUrl(prjs.BaseUrl());

        _log(logattribute::INFO, __func__,
             "Found ownership proof public key for project " + prjs.m_name
             + " (master_url: " + master_url + ")");

        project_public_keys.insert(std::make_pair(std::move(master_url), std::move(pem_key)));
    }

    for (const auto& master_url : RemoveDuplicateProjectPublicKeys(project_public_keys))
    {
        _log(logattribute::WARNING, __func__,
             "Discarding the ownership proof public key of project " + master_url
             + ": it duplicates the key of another whitelisted project.");
    }

    // Update the global under lock.
    {
        LOCK(cs_ProjectPublicKeys);
        g_project_public_keys = std::move(project_public_keys);
        g_project_public_keys_timestamp = GetAdjustedTime();
    }

    {
        LOCK(cs_ProjectPublicKeys);
        _log(logattribute::INFO, __func__,
             "Completed. " + ToString(g_project_public_keys.size()) + " project(s) have ownership proof public keys.");
    }
}

bool DownloadProjectRacFilesByCPID(const WhitelistSnapshot& projectWhitelist) EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    if (!projectWhitelist.Populated())
    {
        _log(logattribute::CRITICAL, "DownloadProjectRacFiles", "Whitelist is not populated");

        return false;
    }

    _log(logattribute::INFO, "DownloadProjectRacFiles", "Whitelist is populated; Contains "
         + ToString(projectWhitelist.size()) + " projects");

    if (!UserpassPopulated())
    {
        _log(logattribute::CRITICAL, "DownloadProjectRacFiles", "Userpass is not populated");

        return false;
    }

    // Get a consensus map of Beacons.
    BeaconConsensus Consensus = GetConsensusBeaconList();
    _log(logattribute::INFO, "DownloadProjectRacFiles", "Getting consensus map of Beacons.");

    // Populate the project public keys from the global for ownership proof verification.
    {
        LOCK(cs_ProjectPublicKeys);
        Consensus.mProjectPublicKeys = g_project_public_keys;
    }

    // Check if any verified beacons are now active, and if so, remove from the ScraperVerifiedBeacons map.
    UpdateVerifiedBeaconsFromConsensus(Consensus);

    if (LogInstance().WillLogCategory(BCLog::LogFlags::SCRAPER))
    {
        for (const auto& entry : Consensus.mPendingMap)
        {
            _log(logattribute::INFO, "DownloadProjectRacFilesByCPID", "Pending beacon verification code "
                 + entry.first + ", CPID " + entry.second.cpid + ", "
                 + DateTimeStrFormat("%Y%m%d%H%M%S", entry.second.timestamp));
        }
    }

    ScraperVerifiedBeacons GlobalVerifiedBeaconsCopy;

    {
        LOCK(cs_VerifiedBeacons);

        // This is a copy on purpose. This map is in general
        // very small, and I want to minimize holding the
        // lock.
        GlobalVerifiedBeaconsCopy = GetVerifiedBeacons();
    }

    // This is a local map scoped to this function for use
    // in the for loop below to collect all verifications
    // in a run-through of all of the projects.
    ScraperVerifiedBeacons IncomingVerifiedBeacons;

    for (const auto& prjs : projectWhitelist)
    {
        _log(logattribute::INFO, "DownloadProjectRacFiles", "Downloading project file for " + prjs.m_name);

        // Grab ETag of rac file
        Http http;
        std::string sRacETag;

        bool buserpass = false;
        std::string userpass;

        for (const auto& up : vuserpass)
        {
            if (up.first == prjs.m_name)
            {
                buserpass = true;

                userpass = up.second;

                break;
            }
        }

        try
        {
            sRacETag = http.GetEtag(prjs.StatsUrl("user"), userpass);
        } catch (const std::runtime_error& e)
        {
            _log(logattribute::ERR, "DownloadProjectRacFiles", "Failed to pull rac header file for "
                 + prjs.m_name + ": " + e.what());
            continue;
        }

        if (sRacETag.empty())
        {
            _log(logattribute::ERR, "DownloadProjectRacFiles", "ETag for project is empty" + prjs.m_name);

            continue;
        }

        else
            _log(logattribute::INFO, "DownloadProjectRacFiles", "Successfully pulled rac header file for " + prjs.m_name);

        if (buserpass)
        {
            authdata ad(ToLower(prjs.m_name));

            ad.setoutputdata("user", prjs.m_name, sRacETag);

            if (!ad.xport())
                _log(logattribute::CRITICAL, "DownloadProjectRacFiles", "Failed to export etag for "
                     + prjs.m_name + " to authentication file");
        }

        std::string rac_file_name;
        fs::path rac_file;

        std::string processed_rac_file_name;
        fs::path processed_rac_file;

        processed_rac_file_name = prjs.m_name + "-" + sRacETag + ".csv" + ".gz";
        processed_rac_file = pathScraper / processed_rac_file_name;

        if (fExplorer.load())
        {
            // Use eTag versioning for source file.
            rac_file_name = prjs.m_name + "-" + sRacETag + "-user.gz";
            rac_file = pathScraper / rac_file_name;

            //  If the file was already processed, both should be here. If both here, skip processing.
            if (fs::exists(rac_file) && fs::exists(processed_rac_file))
            {
                _log(logattribute::INFO, "DownloadProjectRacFiles", "Etag file for " + prjs.m_name + " already exists");
                continue;
            }
        }
        else
        {
            // No versioning for source file. If file exists delete it and download anew, unless processed file already
            // present.
            rac_file_name = prjs.m_name + "-user.gz";
            rac_file = pathScraper / rac_file_name;

            if (fs::exists(rac_file)) fs::remove(rac_file);

            //  If the file was already processed, skip processing.
            if (fs::exists(processed_rac_file))
            {
                _log(logattribute::INFO, "DownloadProjectRacFiles", "Etag file for " + prjs.m_name + " already exists");
                continue;
            }
        }

        try
        {
            http.Download(prjs.StatsUrl("user"), rac_file, userpass);
        }
        catch(const std::runtime_error& e)
        {
            _log(logattribute::ERR, "DownloadProjectRacFiles", "Failed to download project rac file for "
                 + prjs.m_name + ": " + e.what());
            continue;
        }

        double all_cpid_total_credit = 0.0;

        // Now that the source file is handled, process the file.
        ProcessProjectRacFileByCPID(prjs.m_name, NormalizeProjectUrl(prjs.BaseUrl()), rac_file, sRacETag, Consensus,
                                    GlobalVerifiedBeaconsCopy, IncomingVerifiedBeacons, all_cpid_total_credit);

        // If in explorer mode, save user (rac) source xml files to file manifest map with exclude from CSManifest flag set
        // to true.
        if (fExplorer.load()) AlignScraperFileManifestEntries(rac_file, "user_source", prjs.m_name, true, all_cpid_total_credit, false);
    } // for prjs : projectWhitelist

    // Get the global verified beacons and copy the incoming verified beacons from the
    // ProcessProjectRacFileByCPID iterations into the global.
    {
        LOCK(cs_VerifiedBeacons);

        ScraperVerifiedBeacons& GlobalVerifiedBeacons = GetVerifiedBeacons();

        for (const auto& iter_pair : IncomingVerifiedBeacons.mVerifiedMap)
        {
            GlobalVerifiedBeacons.mVerifiedMap[iter_pair.first] = iter_pair.second;
        }

        GlobalVerifiedBeacons.timestamp = IncomingVerifiedBeacons.timestamp;

        if (LogInstance().WillLogCategory(BCLog::LogFlags::SCRAPER))
        {
            for (const auto& iter_pair : GlobalVerifiedBeacons.mVerifiedMap)
            {
                _log(logattribute::INFO, "DownloadProjectRacFiles", "Global mVerifiedMap entry "
                     + iter_pair.first + ", cpid " + iter_pair.second.cpid);

            }
        }
    }

    // After processing, update global structure with the timestamp of the latest file in the manifest.
    {
        LOCK(cs_StructScraperFileManifest);

        int64_t nMaxTime = 0;
        for (const auto& entry : StructScraperFileManifest.mScraperFileManifest)
        {
            // Only consider processed (user) files
            if (entry.second.filetype == "user") nMaxTime = std::max(nMaxTime, entry.second.timestamp);
        }

        StructScraperFileManifest.timestamp = nMaxTime;
    }

    return true;
}

const ScraperPendingBeaconMap::value_type* FindOwnershipProofVerifiedBeacon(
    const std::vector<const ScraperPendingBeaconMap::value_type*>& candidates,
    const std::string& project_master_url,
    uint32_t user_account_id,
    const std::map<std::string, std::string>& project_public_keys,
    unsigned int& signature_failures)
{
    // Look up the key of the project whose stats are being processed.
    const auto key_iter = project_public_keys.find(project_master_url);

    if (key_iter == project_public_keys.end()) return nullptr;

    for (const auto* candidate : candidates)
    {
        const ScraperPendingBeaconEntry& entry = candidate->second;

        if (entry.ownership_master_url != project_master_url || entry.ownership_account_id != user_account_id) continue;

        // Reconstruct the signed message: "{account_id} {beacon_public_key_hex}"
        const std::string signed_message = ToString(entry.ownership_account_id) + " " + entry.beacon_public_key_hex;

        const std::vector<uint8_t> message_bytes(signed_message.begin(), signed_message.end());

        if (GRC::VerifyRSASHA512(message_bytes, entry.ownership_rsa_signature, key_iter->second)) return candidate;

        ++signature_failures;
    }

    return nullptr;
}

// This version uses a consensus beacon map (and teamid, if team filtering is specified by policy) to filter statistics.
bool ProcessProjectRacFileByCPID(const std::string& project, const std::string& project_master_url,
                                 const fs::path& file, const std::string& etag,
                                 BeaconConsensus& Consensus, ScraperVerifiedBeacons& GlobalVerifiedBeaconsCopy,
                                 ScraperVerifiedBeacons& IncomingVerifiedBeacons, double& all_cpid_total_credit)
                                 EXCLUSIVE_LOCKS_REQUIRED(cs_Scraper)
{
    // Set no_records to true until made false by the completion of one successful injection of user stats into stream.
    bool no_records = true;

    // If passed an empty file, immediately return false.
    if (file.string().empty())
        return false;

    fsbridge::ifstream ingzfile(file, std::ios_base::in | std::ios_base::binary);

    if (!ingzfile)
    {
        _log(logattribute::ERR, "ProcessProjectRacFileByCPID", "Failed to open rac gzip file (" + file.string() + ")");

        return false;
    }

    _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "Opening rac file (" + file.string() + ")");

    boostio::filtering_istream in;

    in.push(boostio::gzip_decompressor());
    in.push(ingzfile);

    fs::path gzetagfile = pathScraper / (project + "-" + etag + ".csv" + ".gz");

    fsbridge::ofstream outgzfile(gzetagfile, std::ios_base::out | std::ios_base::binary);
    boostio::filtering_ostream out;
    out.push(boostio::gzip_compressor());
    out.push(outgzfile);

    _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "Started processing " + file.string());

    std::map<std::string, int64_t> mTeamIDsForProject = {};
    // Take a lock on cs_TeamIDMap to populate local whitelist TeamID vector for this project.
    if (REQUIRE_TEAM_WHITELIST_MEMBERSHIP.load())
    {
        LOCK(cs_TeamIDMap);

        mTeamIDsForProject = TeamIDMap.find(project)->second;
    }

    // Build a lookup map of v3 pending beacon entries (those with ownership proofs) by CPID
    // for efficient v3 verification path lookup during user record processing. Multiple
    // pending beacons may exist for the same CPID (e.g. from different wallets or projects),
    // so each CPID maps to a vector of candidates. FindOwnershipProofVerifiedBeacon() checks
    // each against the project being processed.
    std::unordered_map<std::string, std::vector<const ScraperPendingBeaconMap::value_type*>> v3_pending_by_cpid;
    for (const auto& entry : Consensus.mPendingMap)
    {
        if (entry.second.has_ownership_proof)
        {
            v3_pending_by_cpid[entry.second.cpid].push_back(&entry);
        }
    }

    std::string line;
    stringbuilder builder;

    out << "# total_credit,expavg_time,expavgcredit,cpid" << std::endl;
    while (std::getline(in, line))
    {
        if (line == "<user>")
            builder.clear();
        else if (line == "</user>")
        {
            const std::string& data = builder.value();
            builder.clear();

            const std::string& cpid = ExtractXML(data, "<cpid>", "</cpid>");

            // Attempt to verify pending beacons by matching the username to the
            // "verification code" from the pending beacon with the same CPID.
            // If this is matched then add to the incoming verified
            // map, but do not add CPID to the statistic (this go 'round).
            bool active = Consensus.mBeaconMap.count(cpid);

            bool already_verified = false;
            for (const auto& entry : GlobalVerifiedBeaconsCopy.mVerifiedMap)
            {
                if (entry.second.cpid == cpid)
                {
                    already_verified = true;

                    break;
                }
            }

            if (!already_verified)
            {
                // Attempt to verify. Try v3 (ownership proof) first, then fall through to v2 (username match).
                bool v3_verified = false;

                // v3 path: ownership proof verification via RSA-SHA512 signature from the BOINC project.
                // Multiple v3 pending beacons may exist for the same CPID, so all candidates are offered.
                auto v3_iter = v3_pending_by_cpid.find(cpid);
                if (v3_iter != v3_pending_by_cpid.end())
                {
                    // Extract the BOINC account ID from the user record once for all candidates.
                    const std::string s_user_id = ExtractXML(data, "<id>", "</id>");
                    uint32_t user_account_id = 0;

                    if (!s_user_id.empty() && ParseUInt32(s_user_id, &user_account_id))
                    {
                        unsigned int signature_failures = 0;

                        const ScraperPendingBeaconMap::value_type* verified_entry =
                            FindOwnershipProofVerifiedBeacon(v3_iter->second, project_master_url, user_account_id,
                                                             Consensus.mProjectPublicKeys, signature_failures);

                        if (signature_failures)
                        {
                            _log(logattribute::WARNING, __func__,
                                 "RSA signature verification failed for " + ToString(signature_failures)
                                 + " ownership proof(s) for cpid " + cpid
                                 + ", account_id " + ToString(user_account_id)
                                 + ", project " + project_master_url);
                        }

                        if (verified_entry)
                        {
                            IncomingVerifiedBeacons.mVerifiedMap[verified_entry->first] = verified_entry->second;

                            _log(logattribute::INFO, __func__,
                                 "Verified pending beacon via ownership proof for cpid " + cpid
                                 + ", account_id " + ToString(user_account_id)
                                 + ", project " + project_master_url);

                            IncomingVerifiedBeacons.timestamp = GetAdjustedTime();
                            v3_verified = true;
                        }
                    }
                }

                // v2 path: traditional username-based beacon verification.
                if (!v3_verified)
                {
                    const std::string username = ExtractXML(data, "<name>", "</name>");

                    // Base58-encoded beacon verification code sizes fall within:
                    if (username.size() >= 26 && username.size() <= 28)
                    {
                        // The username has to be temporarily changed to a "verification code" that is
                        // a base58 encoded version of the public key of the pending beacon, so that
                        // it will match the mPendingMap entry. This is the crux of the user validation.
                        const auto iter_pair = Consensus.mPendingMap.find(username);

                        if (iter_pair != Consensus.mPendingMap.end() && iter_pair->second.cpid == cpid)
                        {
                            // This copies the pending beacon entry into the local VerifiedBeacons map and updates
                            // the time entry.
                            IncomingVerifiedBeacons.mVerifiedMap[iter_pair->first] = iter_pair->second;

                            _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "Verified pending beacon for verification code "
                                 + iter_pair->first + ", cpid " + iter_pair->second.cpid);

                            IncomingVerifiedBeacons.timestamp = GetAdjustedTime();
                        }
                    }
                }
            }

            // We need to accumulate total credit across ALL project cpids, regardless of their beacon status, to get
            // an "all cpid" total credit sum to be used for automatic greylisting purposes.
            std::string s_cpid_total_credit = ExtractXML(data, "<total_credit>", "</total_credit>");
            double cpid_total_credit = 0;

            if (!ParseDouble(s_cpid_total_credit, &cpid_total_credit)) {
                _log(logattribute::ERR, __func__, "Bad cpid total credit in user stats file data.");
                continue;
            }

            all_cpid_total_credit += cpid_total_credit;

            // We do NOT want to add a just verified CPID to the statistics this iteration, if it was
            // not already active, because we may be halfway through processing the set of projects.
            // Instead, add to the incoming verification map (above), which will be handled in the
            // calling function once all of the projects are gone through. This will become a verified
            // beacon the next time around. This is potentially confusing... a truth table is in order...

            // active    already verified    no stats (continue)
            // false     false               true
            // false     true                false
            // true      false               false
            // true      true                false
            if (!active && !already_verified)
            {
                continue;
            }

            // Only do this if team membership filtering is specified by network policy.
            if (REQUIRE_TEAM_WHITELIST_MEMBERSHIP.load())
            {
                // Set initial flag for whether user is on team whitelist to false.
                bool bOnTeamWhitelist = false;

                const std::string& sTeamID = ExtractXML(data, "<teamid>", "</teamid>");
                int64_t nTeamID = 0;

                if (!ParseInt64(sTeamID, &nTeamID))
                {
                    _log(logattribute::ERR, __func__, "Bad team id in user stats file data.");
                    continue;
                }

                // Check to see if the user's team ID is in the whitelist team ID map for the project.
                for (auto const& iTeam : mTeamIDsForProject)
                {
                    if (iTeam.second == nTeamID)
                        bOnTeamWhitelist = true;
                }

                //If not continue the while loop and do not put the user's stats for that project in the outputstatistics file.
                if (!bOnTeamWhitelist) continue;
            }

            // User beacon verified. Append its statistics to the CSV output.
            const std::string s_expavg_time = ExtractXML(data, "<expavg_time>", "</expavg_time>");
            const std::string s_expavg_credit = ExtractXML(data, "<expavg_credit>", "</expavg_credit>");

            // These three are lifted verbatim from the project's XML and nothing
            // upstream bounds them. A single pathological value would produce a
            // record that read-back refuses -- and refusing one record refuses
            // the whole part, so one upstream oddity would drop this project out
            // of convergence on every node that received it. Skip the record.
            //
            // No statistics are lost that were not lost already: all three are
            // parsed as numbers on read-back, so a value this long has always
            // failed there and been skipped. This only moves the skip to a place
            // where it cannot take the part with it.
            if (s_cpid_total_credit.size() > MAX_RAC_FIELD_BYTES
                || s_expavg_time.size() > MAX_RAC_FIELD_BYTES
                || s_expavg_credit.size() > MAX_RAC_FIELD_BYTES)
            {
                _log(logattribute::WARNING, "ProcessProjectRacFileByCPID",
                     "Skipping CPID " + cpid + " in project " + project
                     + ": a statistics field exceeds " + ToString(MAX_RAC_FIELD_BYTES) + " bytes.");
                continue;
            }

            out << s_cpid_total_credit << ","
                << s_expavg_time << ","
                << s_expavg_credit << ","
                << cpid
                << std::endl;

            // If we get here at least once then there is at least one CPID being put in the file.
            // So set the no_records flag to false.
            no_records = false;
        }
        else
        {
            builder.append(line);
        }
    }

    _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "Finished processing " + file.string());

    ingzfile.close();
    out.flush();
    out.reset();
    outgzfile.close();

    // Hash the file.

    uint256 nFileHash = GetFileHash(gzetagfile);
    _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "FileHash by GetFileHash " + nFileHash.ToString());


    try
    {
        size_t filea = fs::file_size(file);
        fs::path temp = gzetagfile;
        size_t fileb = fs::file_size(temp);

        _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "Processed new rac file "
             + file.string() + "(" + ToString(filea) + " -> " + ToString(fileb) + ")");

        ndownloadsize += (int64_t)filea;
        nuploadsize += (int64_t)fileb;
    }
    catch (fs::filesystem_error& e)
    {
        _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "FS Error -> " + std::string(e.what()));
    }

    // If not in explorer mode, no need to retain source file.
    if (!fExplorer.load()) fs::remove(file);

    // Here, regardless of explorer mode, save processed rac files to file manifest map with exclude from CSManifest flag
    // set to false.
    AlignScraperFileManifestEntries(gzetagfile, "user", project, false, all_cpid_total_credit, no_records);

    _log(logattribute::INFO, "ProcessProjectRacFileByCPID", "Complete Process");

    return true;
}

uint256 GetFileHash(const fs::path& inputfile)
{
    // open input file, and associate with CAutoFile
    FILE *file = fsbridge::fopen(inputfile, "rb");
    CAutoFile filein(file, SER_DISK, CLIENT_VERSION);
    uint256 nHash;

    if (filein.IsNull())
        return nHash;

    // use file size to size memory buffer
    int dataSize = fs::file_size(inputfile);
    std::vector<unsigned char> vchData;
    vchData.resize(dataSize);

    // read data and checksum from file
    try
    {
        filein.read(MakeWritableByteSpan(vchData));
    }
    catch (std::exception &e)
    {
        return nHash;
    }

    filein.fclose();

    CDataStream ssFile(vchData, SER_DISK, CLIENT_VERSION);

    nHash = Hash(ssFile);

    return nHash;
}

uint256 GetmScraperFileManifestHash() EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest)
{
    uint256 nHash;
    CDataStream ss(SER_NETWORK, 1);

    for (auto const& entry : StructScraperFileManifest.mScraperFileManifest)
    {
        // The purpose of the hash on the mScraperFileManifest map is to be able
        // to decide when to publish a new manifest based on a change. If the CScraperManifest
        // is set to include noncurrent files, then all file entries should be included
        // in the map hash, because they will all be included in the published manifest.
        // If, however, only current files should be included, only the current files
        // in the map will be included in the hash, because otherwise if non-current files
        // are deleted by aging rules, the hash would change but the actual content of the
        // CScraperManifest would not, and so the publishing of the manifest would fail.
        // This was a minor error caught in corner-case testing, and fixed by the below filter.
        //if (SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES || entry.second.current)
        //{
            ss << entry.second.filename
               << entry.second.project
               << entry.second.hash
               << entry.second.timestamp
               << entry.second.current;
        //}
     }

    nHash = Hash(ss);

    return nHash;
}

bool LoadBeaconList(const fs::path& file, ScraperBeaconMap& mBeaconMap)
{
    fsbridge::ifstream ingzfile(file, std::ios_base::in | std::ios_base::binary);

    if (!ingzfile)
    {
        _log(logattribute::ERR, "LoadBeaconList", "Failed to open beacon gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream in;
    in.push(boostio::gzip_decompressor());
    in.push(ingzfile);

    std::string line;

    int64_t ntimestamp;

    // Header -- throw away.
    std::getline(in, line);

    while (std::getline(in, line))
    {
        ScraperBeaconEntry LoadEntry;
        std::string key;

        std::vector<std::string> vline = split(line, ",");

        key = vline[0];

        std::istringstream sstimestamp(vline[1]);
        sstimestamp >> ntimestamp;
        LoadEntry.timestamp = ntimestamp;

        LoadEntry.value = vline[2];

        mBeaconMap[key] = LoadEntry;
    }

    return true;
}

bool LoadTeamIDList(const fs::path& file)
{
    fsbridge::ifstream ingzfile(file, std::ios_base::in | std::ios_base::binary);

    if (!ingzfile)
    {
        _log(logattribute::ERR, "LoadTeamIDList", "Failed to open Team ID gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream in;
    in.push(boostio::gzip_decompressor());
    in.push(ingzfile);

    std::string line;
    std::string separator = "<>";

    // Header. This is used to construct the team names vector, since the team IDs were stored in the same order.
    std::getline(in, line);

    // This is to detect an existing TeamID.csv.gz file that contains the wrong separators. The load will be aborted,
    // This will cause an overwrite of the file with the correct separators when the team files are processed fresh.
    if (line.find(separator) == std::string::npos) return false;

    // This is in the form Project, Gridcoin, ...."
    std::vector<std::string> vTeamNames = split(line, separator);
    _log(logattribute::INFO, "LoadTeamIDList", "Size of vTeamNames = " + ToString(vTeamNames.size()));

    while (std::getline(in, line))
    {
        std::string sProject = {};
        std::map<std::string, int64_t> mTeamIDsForProject = {};

        std::vector<std::string> vline = split(line, separator);

        unsigned int iTeamName = 0;
        // Populate team IDs into map.
        for (const auto& iter : vline)
        {
            int64_t nTeamID;

            // Skip (probably stale or bad entry with more or less team IDs than the header.
            if (vline.size() != vTeamNames.size())
                continue;

            // The first element is the project
            if (!iTeamName)
                sProject = iter;
            else
            {
                if (!ParseInt64(iter, &nTeamID))
                {
                    _log(logattribute::ERR, __func__, "Ignoring invalid team id found in team id file.");
                    continue;
                }

                // Don't populate a map entry for a TeamID of -1, because that indicates the association does not exist.
                if (nTeamID != -1)
                {
                    std::string sTeamName = vTeamNames.at(iTeamName);

                    mTeamIDsForProject[sTeamName] = nTeamID;
                }
            }

            iTeamName++;
        }

        LOCK(cs_TeamIDMap);

        // Insert into whitelist team ID map.
        if (!sProject.empty())
            TeamIDMap[sProject] = mTeamIDsForProject;
    }

    return true;
}

bool StoreBeaconList(const fs::path& file)
{
    BeaconConsensus Consensus = GetConsensusBeaconList();

    _log(logattribute::INFO, "StoreBeaconList", "ReadCacheSection element count: "
         + ToString(WITH_LOCK(cs_main, return GetBeaconRegistry().Beacons().size())));
    _log(logattribute::INFO, "StoreBeaconList", "mBeaconMap element count: "
         + ToString(Consensus.mBeaconMap.size()));

    // Update block hash for block at consensus height to StructScraperFileManifest.
    // Requires a lock.
    {
        LOCK(cs_StructScraperFileManifest);

        StructScraperFileManifest.nConsensusBlockHash = Consensus.nBlockHash;
        StructScraperFileManifest.nConsensusBlockHeight = Consensus.nBlockHeight;
    }

    if (fs::exists(file))
        fs::remove(file);

    fsbridge::ofstream outgzfile(file, std::ios_base::out | std::ios_base::binary);

    if (!outgzfile)
    {
        _log(logattribute::ERR, "StoreBeaconList", "Failed to open beacon list gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream out;
    out.push(boostio::gzip_compressor());
    std::stringstream stream;

    _log(logattribute::INFO, "StoreBeaconList", "Started processing " + file.string());

    // Header
    stream << "CPID," << "Time," << "Beacon\n";

    for (auto const& entry : Consensus.mBeaconMap)
    {
        std::string sBeaconEntry = entry.first + "," + ToString(entry.second.timestamp) + "," + entry.second.value + "\n";
        stream << sBeaconEntry;
    }

    _log(logattribute::INFO, "StoreBeaconList", "Finished processing beacon data from map.");

    out.push(stream);
    boost::iostreams::copy(out, outgzfile);
    outgzfile.flush();
    outgzfile.close();

    _log(logattribute::INFO, "StoreBeaconList", "Process Complete.");

    return true;
}

bool StoreTeamIDList(const fs::path& file)
{
    LOCK(cs_TeamIDMap);

    if (fs::exists(file))
        fs::remove(file);

    fsbridge::ofstream outgzfile(file, std::ios_base::out | std::ios_base::binary);

    if (!outgzfile)
    {
        _log(logattribute::ERR, "StoreTeamIDList", "Failed to open team ID list gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream out;
    out.push(boostio::gzip_compressor());
    std::stringstream stream;

    _log(logattribute::INFO, "StoreTeamIDList", "Started processing " + file.string());

    // Header
    stream << "Project";

    std::vector<std::string> vTeamWhiteList = GetTeamWhiteList();
    std::set<std::string> setTeamWhiteList;

    // Ensure that the team names are in the correct order.
    for (auto const& iTeam: vTeamWhiteList)
        setTeamWhiteList.insert(iTeam);

    for (auto const& iTeam: setTeamWhiteList)
        stream << "<>" << iTeam;

    stream << std::endl;

    _log(logattribute::INFO, "StoreTeamIDList", "TeamIDMap size = " + ToString(TeamIDMap.size()));

    // Data
    for (auto const& iProject : TeamIDMap)
    {
        std::string sProjectEntry = {};

        stream << iProject.first;

        for (auto const& iTeam: setTeamWhiteList)
        {
            // iter will point to the key in the inner map for that team. The second value of the iter will then be
            // the TeamID. If it doesn't exist, store a -1 as a "NA" placeholder.
            auto const& iter = iProject.second.find(iTeam);

            if (iter != iProject.second.end())
            {
                sProjectEntry += "<>" + ToString(iter->second);
            }
            else
            {
                sProjectEntry += "<>-1";
            }
        }

        stream << sProjectEntry << std::endl;
    }

    _log(logattribute::INFO, "StoreTeamIDList", "Finished processing Team ID data from map.");

    out.push(stream);
    boost::iostreams::copy(out, outgzfile);
    outgzfile.flush();
    outgzfile.close();

    _log(logattribute::INFO, "StoreTeamIDList", "Process Complete.");

    return true;
}

bool InsertScraperFileManifestEntry(ScraperFileManifestEntry& entry) EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest)
{
    // This less readable form is so we know whether the element already existed or not.
    std::pair<ScraperFileManifestMap::iterator, bool> ret;
    {
        ret = StructScraperFileManifest.mScraperFileManifest.insert(std::make_pair(entry.filename, entry));
        // If successful insert, rehash map and record in struct for easy comparison later. If already
        // exists, hash is unchanged.
        if (ret.second)
        {
            StructScraperFileManifest.nFileManifestMapHash = GetmScraperFileManifestHash();

            _log(logattribute::INFO, "InsertScraperFileManifestEntry",
                 "Inserted File Manifest Entry and stored modified nFileManifestMapHash.");
        }
    }

    // True if insert was successful, false if entry with key (hash) already exists in map.
    return ret.second;
}

unsigned int DeleteScraperFileManifestEntry(ScraperFileManifestEntry& entry)
EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest)
{
    unsigned int ret;

    // Delete corresponding file if it exists.
    if (fs::exists(pathScraper / entry.filename))
        fs::remove(pathScraper / entry.filename);

    ret = StructScraperFileManifest.mScraperFileManifest.erase(entry.filename);

    // If an element was deleted then rehash the map and store hash in struct.
    if (ret)
    {
        StructScraperFileManifest.nFileManifestMapHash = GetmScraperFileManifestHash();

        _log(logattribute::INFO, "DeleteScraperFileManifestEntry",
             "Deleted File Manifest Entry and stored modified nFileManifestMapHash.");
    }

    // Returns number of elements erased, either 0 or 1.
    return ret;
}

bool MarkScraperFileManifestEntryNonCurrent(ScraperFileManifestEntry& entry)
EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest)
{
    entry.current = false;

    StructScraperFileManifest.nFileManifestMapHash = GetmScraperFileManifestHash();

    _log(logattribute::INFO, "DeleteScraperFileManifestEntry",
         "Marked File Manifest Entry non-current and stored modified nFileManifestMapHash.");

    return true;
}

void AlignScraperFileManifestEntries(const fs::path& file, const std::string& filetype,
                                     const std::string& sProject, const bool& excludefromcsmanifest,
                                     const double& all_cpid_total_credit, const bool& no_records)
{
    ScraperFileManifestEntry NewRecord;

    std::string file_name = file.filename().string();

    NewRecord.filename = file_name;
    NewRecord.project = sProject;
    NewRecord.hash = GetFileHash(file);
    NewRecord.timestamp = GetAdjustedTime();
    NewRecord.current = true;
    NewRecord.excludefromcsmanifest = excludefromcsmanifest;
    NewRecord.filetype = filetype;
    NewRecord.all_cpid_total_credit = all_cpid_total_credit;
    NewRecord.no_records = no_records;

    // Code block to lock StructScraperFileManifest during record insertion and delete because we want this atomic.
    {
        LOCK(cs_StructScraperFileManifest);

        // Iterate mScraperFileManifest to find any prior filetype records for the same project and change current flag
        // to false, or delete if older than SCRAPER_FILE_RETENTION_TIME or non-current and fScraperRetainNonCurrentFiles
        // is false.

        ScraperFileManifestMap::iterator entry;
        for (entry = StructScraperFileManifest.mScraperFileManifest.begin();
             entry != StructScraperFileManifest.mScraperFileManifest.end(); )
        {
            ScraperFileManifestMap::iterator entry_copy = entry++;

            if (entry_copy->second.project == sProject && entry_copy->second.current == true
                    && entry_copy->second.filetype == filetype)
            {
                _log(logattribute::INFO, "AlignScraperFileManifestEntries",
                     "Marking old project manifest "+ filetype + " entry as current = false.");
                MarkScraperFileManifestEntryNonCurrent(entry_copy->second);
            }

            // If filetype records are older than EXPLORER_EXTENDED_FILE_RETENTION_TIME delete record, or if
            // fScraperRetainNonCurrentFiles is false, delete all non-current records, including the one just marked
            // non-current. (EXPLORER_EXTENDED_FILE_RETENTION_TIME rather then SCRAPER_FILE_RETENTION_TIME is used, because
            // this section is only active if fExplorer is true.)
            if (entry_copy->second.filetype == filetype
                    && (((GetAdjustedTime() - entry_copy->second.timestamp) > EXPLORER_EXTENDED_FILE_RETENTION_TIME.load())
                        || (entry_copy->second.project == sProject && entry_copy->second.current == false
                            && !SCRAPER_RETAIN_NONCURRENT_FILES.load())))
            {
                DeleteScraperFileManifestEntry(entry_copy->second);
            }
        }

        if (!InsertScraperFileManifestEntry(NewRecord))
            _log(logattribute::WARNING, "AlignScraperFileManifestEntries", "Manifest entry already exists for "
                 + NewRecord.hash.ToString() + " " + file_name);
        else
            _log(logattribute::INFO, "AlignScraperFileManifestEntries", "Created manifest entry for "
                 + NewRecord.hash.ToString() + " " + file_name);

        // The below is not an ideal implementation, because the entire map is going to be written out to disk each time.
        // The manifest file is actually very small though, and this primitive implementation will suffice.
        _log(logattribute::INFO, "AlignScraperFileManifestEntries", "Persisting manifest entry to disk.");
        if (!StoreScraperFileManifest(pathScraper / "Manifest.csv.gz"))
            _log(logattribute::ERR, "AlignScraperFileManifestEntries", "StoreScraperFileManifest error occurred");
        else
            _log(logattribute::INFO, "AlignScraperFileManifestEntries", "Stored Manifest");
    }
}

bool LoadScraperFileManifest(const fs::path& file)
{
    fsbridge::ifstream ingzfile(file, std::ios_base::in | std::ios_base::binary);

    if (!ingzfile)
    {
        _log(logattribute::ERR, "LoadScraperFileManifest", "Failed to open manifest gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream in;
    in.push(boostio::gzip_decompressor());
    in.push(ingzfile);

    std::string line;

    ScraperFileManifestEntry LoadEntry;

    int64_t ntimestamp;

    // Header - throw away.
    std::getline(in, line);

    while (std::getline(in, line))
    {

        std::vector<std::string> vline = split(line, ",");

        uint256 nhash;
        nhash.SetHex(vline[0].c_str());
        LoadEntry.hash = nhash;

        // We will use the ParseUInt32 from strencodings to avoid the locale specific stoi.
        unsigned int parsed_current = 0;

        if (!ParseUInt32(vline[1], &parsed_current))
        {
            _log(logattribute::ERR, __func__, "The \"current\" field not parsed correctly for a manifest entry. Skipping.");
            continue;
        }

        LoadEntry.current = parsed_current;

        std::istringstream sstimestamp(vline[2]);
        sstimestamp >> ntimestamp;
        LoadEntry.timestamp = ntimestamp;

        LoadEntry.project = vline[3];

        LoadEntry.filename = vline[4];

        // This handles startup with legacy manifest file without excludefromcsmanifest column.
        if (vline.size() >= 6)
        {
            // Intended for explorer mode, where files not to be included in CScraperManifest
            // are to be maintained, such as team and host files.
            unsigned int parsed_exclude = 0;

            if (!ParseUInt32(vline[5], &parsed_exclude))
            {
                // This shouldn't happen given the conditional above, but to be thorough...
                _log(logattribute::ERR, __func__, "The \"excludefromcsmanifest\" field not parsed correctly for a manifest "
                                                  "entry. Skipping.");
                continue;
            }

            LoadEntry.excludefromcsmanifest = parsed_exclude;
        }
        else
        {
            // The default if the field is not there is false. (Because scraper ver 1 all files are to be
            // included.)
            LoadEntry.excludefromcsmanifest = false;
        }

        // This handles startup with legacy manifest file without filetype column.
        if (vline.size() >= 7)
        {
            // In scraper ver 2, we have to support explorer mode, which includes retention of other files besides
            // user statistics.
            LoadEntry.filetype = vline[6];
        }
        else
        {
            // The default if the field is not there is user. (Because scraper ver 1 all files in the manifest are
            // user.)
            LoadEntry.filetype = "user";
        }

        // This handles startup with legacy manifest file without the all_cpid_total_credit column.
        if (vline.size() >= 9) {
            // In scraper for superblock v3 and autogreylist, we have to record total credit across all cpids, regardless
            // of whether they are active beaconholders to support auto greylisting.

            double all_cpid_total_credit = 0.0;

            if (!ParseDouble(vline[7], &all_cpid_total_credit)) {
                // This shouldn't happen given the conditional above, but to be thorough...
                _log(logattribute::ERR, __func__, "The \"all_cpid_total_credit\" field not parsed correctly for a manifest "
                                                  "entry. Skipping.");
                continue;
            }

            LoadEntry.all_cpid_total_credit = all_cpid_total_credit;

            uint32_t uint32_no_records = 0;

            if (!ParseUInt32(vline[8], &uint32_no_records)) {
                // This shouldn't happen given the conditional above, but to be thorough...
                _log(logattribute::ERR, __func__, "The \"no_records\" field not parsed correctly for a manifest "
                                                  "entry. Skipping.");
                continue;
            }

            LoadEntry.no_records = (bool) uint32_no_records;

        } else {
            // This defaults to zero for earlier manifests, since this data was not collected.
            LoadEntry.all_cpid_total_credit = 0.0;
            // This defaults to false, since the older logic was to only retain files with records.
            LoadEntry.no_records = false;
        }

        // Lock cs_StructScraperFileManifest before updating
        // global structure.
        {
            LOCK(cs_StructScraperFileManifest);

            InsertScraperFileManifestEntry(LoadEntry);
        }
    }

    return true;
}

bool StoreScraperFileManifest(const fs::path& file)
{
    if (fs::exists(file))
        fs::remove(file);

    fsbridge::ofstream outgzfile(file, std::ios_base::out | std::ios_base::binary);

    if (!outgzfile)
    {
        _log(logattribute::ERR, "StoreScraperFileManifest", "Failed to open manifest gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream out;
    out.push(boostio::gzip_compressor());
    std::stringstream stream;

    _log(logattribute::INFO, "StoreScraperFileManifest", "Started processing " + file.string());

    // Lock StructScraperFileManifest during serialize to string.
    {
        LOCK(cs_StructScraperFileManifest);

        // Header.
        stream << "Hash,"
               << "Current,"
               << "Time,"
               << "Project,"
               << "Filename,"
               << "ExcludeFromCSManifest,"
               << "Filetype,"
               << "All_cpid_total_credit,"
               << "No_records"
               << "\n";

        for (auto const& entry : StructScraperFileManifest.mScraperFileManifest)
        {
            uint256 nEntryHash = entry.second.hash;

            std::string sScraperFileManifestEntry = nEntryHash.GetHex() + ","
                    + ToString(entry.second.current) + ","
                    + ToString(entry.second.timestamp) + ","
                    + entry.second.project + ","
                    + entry.first + ","
                    + ToString(entry.second.excludefromcsmanifest) + ","
                    + entry.second.filetype + ","
                    + FromDoubleToString(entry.second.all_cpid_total_credit, 12) + ","
                    + ToString((uint32_t) entry.second.no_records)
                    + "\n";
            stream << sScraperFileManifestEntry;
        }
    }

    _log(logattribute::INFO, "StoreScraperFileManifest", "Finished processing manifest from map.");

    out.push(stream);
    boost::iostreams::copy(out, outgzfile);
    outgzfile.flush();
    outgzfile.close();

    _log(logattribute::INFO, "StoreScraperFileManifest", "Process Complete.");

    return true;
}

bool StoreStats(const fs::path& file, const ScraperStats& mScraperStats)
{
    LOCK(cs_ConvergedStats);

    if (fs::exists(file))
        fs::remove(file);

    fsbridge::ofstream outgzfile(file, std::ios_base::out | std::ios_base::binary);

    if (!outgzfile)
    {
        _log(logattribute::ERR, "StoreStats", "Failed to open stats gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream out;
    out.push(boostio::gzip_compressor());
    std::stringstream stream;

    _log(logattribute::INFO, "StoreStats", "Started processing " + file.string());

    // Header.
    stream << "StatsType," << "Project," << "CPID," << "TC," << "RAT," << "RAC," << "AvgRAC," << "Mag\n";

    for (auto const& entry : mScraperStats)
    {
        // This nonsense is to align the key to the columns of the csv.
        std::string sobjectIDforcsv;

        switch(entry.first.objecttype)
        {
        case statsobjecttype::byCPIDbyProject:
        {
            sobjectIDforcsv = entry.first.objectID;
            break;
        }
        case statsobjecttype::byProject:
        {
            sobjectIDforcsv = entry.first.objectID + ",";
            break;
        }
        case statsobjecttype::byCPID:
        {
            sobjectIDforcsv = "," + entry.first.objectID;
            break;
        }
        case statsobjecttype::NetworkWide:
        {
            sobjectIDforcsv = ",";
            break;
        }
        }

        std::string sScraperStatsEntry = GetTextForstatsobjecttype(entry.first.objecttype) + ","
                + sobjectIDforcsv + ","
                + ToString(entry.second.statsvalue.dTC) + ","
                + ToString(entry.second.statsvalue.dRAT) + ","
                + ToString(entry.second.statsvalue.dRAC) + ","
                + ToString(entry.second.statsvalue.dAvgRAC) + ","
                + ToString(entry.second.statsvalue.dMag) + ","
                + "\n";
        stream << sScraperStatsEntry;
    }

    _log(logattribute::INFO, "StoreStats", "Finished processing stats from map.");

    out.push(stream);
    boost::iostreams::copy(out, outgzfile);
    outgzfile.flush();
    outgzfile.close();

    _log(logattribute::INFO, "StoreStats", "Process Complete.");

    return true;
}

bool LoadProjectFileToStatsByCPID(const std::string& project, const fs::path& file,
                                  const double& projectmag, ScraperStats& mScraperStats,
                                  const bool checked_values)
{
    fsbridge::ifstream ingzfile(file, std::ios_base::in | std::ios_base::binary);

    if (!ingzfile)
    {
        _log(logattribute::ERR, "LoadProjectFileToStatsByCPID",
             "Failed to open project user stats gzip file (" + file.string() + ")");

        return false;
    }

    boostio::filtering_istream in;
    in.push(boostio::gzip_decompressor());
    in.push(ingzfile);

    bool bResult = ProcessProjectStatsFromStreamByCPID(project, in, projectmag, mScraperStats, checked_values);

    return bResult;
}

bool LoadProjectObjectToStatsByCPID(const std::string& project, const SerializeData& ProjectData,
                                    const double& projectmag, ScraperStats& mScraperStats,
                                    const bool checked_values)
{
    boostio::basic_array_source<char> input_source((const char*)&ProjectData[0], ProjectData.size());
    boostio::stream<boostio::basic_array_source<char>> ingzss(input_source);

    boostio::filtering_istream in;
    in.push(boostio::gzip_decompressor());
    in.push(ingzss);

    bool bResult = ProcessProjectStatsFromStreamByCPID(project, in, projectmag, mScraperStats, checked_values);

    return bResult;
}

//! \brief Maximum number of CPID records a project part may contain.
//!
//! Back-solved from the superblock, which is what actually limits how many CPIDs
//! can carry a magnitude: a superblock is at most Superblock::MAX_SIZE and its
//! minimum serialized entry is sizeof(Cpid) + 1 byte of magnitude -- the same
//! bound superblock.h uses to size its own reserve. Assuming a single project
//! consumed an entire superblock gives the ceiling on records any one part could
//! legitimately carry.
//!
//! Note this is the ceiling ITSELF, not the ceiling plus a margin. A part
//! carrying the largest record count the superblock format admits sits exactly
//! at this limit rather than comfortably under it. That is deliberate -- the
//! figure means something precise, and padding it would make it mean nothing in
//! particular -- and it is tolerable because the live count is smaller by orders
//! of magnitude: the bound is on what the FORMAT permits, not on what the
//! network produces. Anything approaching it is already anomalous.
//!
//! The corollary matters when reading a rejection: tripping this is not "a
//! slightly oversized part", it is a part claiming more CPIDs than a whole
//! superblock could ever represent.
//!
//! Derived rather than hardcoded so it cannot silently disagree with
//! Superblock::MAX_SIZE. That is convenience, NOT a guarantee: if that basis
//! changes, re-derive rather than assume this still holds -- the per-record width
//! below and the compression assumptions behind the wire limit were measured
//! against today's format and do not follow automatically.
static constexpr size_t MAX_PART_RECORDS = GRC::Superblock::MAX_SIZE / (sizeof(GRC::Cpid) + 1);

//! \brief Maximum length of one record in a project part.
//!
//! A record is "TC,RAT,RAC,cpid": three doubles at six significant digits (widest
//! observed on live data is 11 characters, e.g. 1.01799e+07), three separators
//! and a 32-character CPID -- about 72 bytes. 512 is generous headroom while
//! still bounding what a single line can cost.
//!
//! Together with MAX_PART_RECORDS this is what stops a decompression bomb, and it
//! is why parsing stays STREAMING. A part arrives gzipped, so any wire limit
//! bounds the compressed bytes only and DEFLATE reaches roughly 1032:1: a part
//! well inside the wire limit can still expand to gigabytes. Bounding the line
//! keeps peak memory at one record no matter what the stream produces, and
//! bounding the record count stops the expansion continuing.
//!
//! std::getline cannot do this -- it grows its string until a delimiter or EOF,
//! so an expansion with no newlines is buffered whole before any check can run.
//! istream::getline(buf, n) bounds the length but sets failbit on a zero-length
//! extraction, which is exactly what a blank line produces, so it would silently
//! truncate parsing at the first empty line. Hence ReadLineBounded (util/string.h).
static constexpr size_t MAX_PART_LINE_BYTES = 512;


bool ProcessProjectStatsFromStreamByCPID(const std::string& project, boostio::filtering_istream& sUncompressedIn,
                                         const double& projectmag, ScraperStats& mScraperStats,
                                         const bool checked_values)
{
    std::vector<std::string> vXML;

    // Lets vector the user blocks
    std::string line;
    double dProjectRAC = 0.0;
    size_t records = 0;
    bool overlong = false;
    while (ReadLineBounded(sUncompressedIn, line, MAX_PART_LINE_BYTES, overlong))
    {
        // Counts EVERY line, including blanks and comments, and does so before
        // they are filtered below. That is deliberate: this is a bound on WORK,
        // not on the size of the stats map. Counting only records that parse
        // would let an expansion made entirely of blank lines run unbounded,
        // since none of them would ever increment the counter.
        if (++records > MAX_PART_RECORDS) {
            _log(logattribute::ERR, __func__, "Project " + project + " part exceeds the maximum of "
                 + ToString(MAX_PART_RECORDS) + " records; rejecting.");

            // Discard what was parsed so far. Every caller merges this map into
            // the overall stats and none of them looks at the return value, so
            // returning false alone did not reject anything -- it stopped
            // parsing and handed back a truncated PREFIX of the project's
            // statistics, which is worse than the unbounded parse it replaced.
            // Emptied here, the project contributes nothing, which is what
            // rejecting the part has to mean.
            mScraperStats.clear();

            return false;
        }

        if (line[0] == '#')
            continue;

        std::vector<std::string> fields;
        boost::split(fields, line, boost::is_any_of(","), boost::token_compress_on);

        if (fields.size() < 4)
            continue;

        ScraperObjectStats statsentry = {};

        const std::string& sTC = fields[0];
        const std::string& sRAT = fields[1];
        const std::string& sRAC = fields[2];
        const std::string& cpid = fields[3];

        // Replace blank strings with zeros. Continue to next record with a logged error if there is a parsing failure.
        if (sTC.empty())
        {
            statsentry.statsvalue.dTC = 0.0;
        }
        else
        {
            if (!ParseDouble(sTC, &statsentry.statsvalue.dTC))
            {
                _log(logattribute::ERR, __func__, "Cannot parse sTC " + sTC + " for cpid " + cpid);
                continue;
            }
        }

        if (sRAT.empty())
        {
            statsentry.statsvalue.dRAT = 0.0;
        }
        else
        {
            if (!ParseDouble(sRAT, &statsentry.statsvalue.dRAT))
            {
                _log(logattribute::ERR, __func__, "Cannot parse sRAT " + sRAT + " for cpid " + cpid);
                continue;
            }
        }

        if (sRAC.empty())
        {
            statsentry.statsvalue.dRAC = 0.0;
        }
        else
        {
            if (!ParseDouble(sRAC, &statsentry.statsvalue.dRAC))
            {
                _log(logattribute::ERR, __func__, "Cannot parse sRAC " + sRAC + " for cpid " + cpid);
                continue;
            }
        }

        // From block version 15 a record with a value that is not finite or is negative is passed over, as a
        // record that does not parse is.
        if (checked_values
            && !(IsUsableStatsValue(statsentry.statsvalue.dTC)
                 && IsUsableStatsValue(statsentry.statsvalue.dRAT)
                 && IsUsableStatsValue(statsentry.statsvalue.dRAC)))
        {
            _log(logattribute::ERR, __func__, "Value out of range in the record for cpid " + cpid);
            continue;
        }

        // At the individual (byCPIDbyProject) level the AvgRAC is the same as the RAC.
        statsentry.statsvalue.dAvgRAC = statsentry.statsvalue.dRAC;
        // Mag is dealt with on the second pass, so is set to 0.0 on the first pass.
        statsentry.statsvalue.dMag = 0.0;

        statsentry.statskey.objecttype = statsobjecttype::byCPIDbyProject;
        statsentry.statskey.objectID = project + "," + cpid;

        // Insert stats entry into map by the key.
        mScraperStats[statsentry.statskey] = statsentry;

        // Increment project
        dProjectRAC += statsentry.statsvalue.dRAC;
    }

    // A read that fails ends the loop as the end of the data does, with badbit
    // set on the stream. The part is refused rather than taken as far as it
    // was read.
    if (sUncompressedIn.bad()) {
        _log(logattribute::ERR, __func__, "Project " + project + " part could not be read to its end; rejecting.");

        // As for the record-count path above, the map is emptied for the
        // rejection to mean anything.
        mScraperStats.clear();

        return false;
    }

    // ReadLineBounded stops rather than buffering an over-long record, so this is
    // the decompression-bomb case: an expansion with no newlines, or a record far
    // wider than the format allows. Refuse the part rather than accept a
    // truncated view of it.
    if (overlong) {
        _log(logattribute::ERR, __func__, "Project " + project + " part contains a record longer than "
             + ToString(MAX_PART_LINE_BYTES) + " bytes; rejecting.");

        // Same reason as the record-count path above: callers merge this map
        // regardless of the return value, so it has to be emptied for the
        // rejection to mean anything.
        mScraperStats.clear();

        return false;
    }

    _log(logattribute::INFO, "LoadProjectObjectToStatsByCPID",
         "There are " + ToString(mScraperStats.size()) + " CPID entries for " + project);

    // The mScraperStats here is scoped to only this project so we do not need project filtering here.
    ScraperStats::iterator entry;

    // From block version 15 the share of a record is taken only of a project RAC total above zero. A project
    // without one gives no magnitude: its records keep the zero of the first pass. The records that make up the
    // total are finite and not negative by then, so the total is not negative and is a number; if it is too large
    // to be finite, every share of it is zero by the arithmetic.
    const bool project_total_usable = !checked_values || dProjectRAC > 0.0;

    // Statistics tracked for greylisted projects have zero project magnitude, so no need to go through
    // and update the CPID level mags. They are all zero if project magnitude is zero.
    if (projectmag > 0 && project_total_usable) {
        for (auto const& entry : mScraperStats)
        {
            ScraperObjectStats statsentry;

            statsentry.statskey = entry.first;
            statsentry.statsvalue.dTC = entry.second.statsvalue.dTC;
            statsentry.statsvalue.dRAT = entry.second.statsvalue.dRAT;
            statsentry.statsvalue.dRAC = entry.second.statsvalue.dRAC;
            // As per the above the individual (byCPIDbyProject) level the AvgRAC is the same as the RAC.
            statsentry.statsvalue.dAvgRAC = entry.second.statsvalue.dAvgRAC;
            statsentry.statsvalue.dMag = MagRound(entry.second.statsvalue.dRAC / dProjectRAC * projectmag);

            // Update map entry with the magnitude.
            mScraperStats[statsentry.statskey] = statsentry;
        }
    }

    // Due to rounding to MAG_ROUND, the actual total project magnitude will not be exactly projectmag,
    // but it should be very close. Roll up project statistics.
    ScraperObjectStats ProjectStatsEntry = {};

    ProjectStatsEntry.statskey.objecttype = statsobjecttype::byProject;
    ProjectStatsEntry.statskey.objectID = project;

    unsigned int nCPIDCount = 0;
    for (auto const& entry : mScraperStats)
    {
        ProjectStatsEntry.statsvalue.dTC += entry.second.statsvalue.dTC;
        ProjectStatsEntry.statsvalue.dRAT += entry.second.statsvalue.dRAT;
        ProjectStatsEntry.statsvalue.dRAC += entry.second.statsvalue.dRAC;
        ProjectStatsEntry.statsvalue.dMag += entry.second.statsvalue.dMag;

        nCPIDCount++;
    }

    //Compute AvgRAC for project across CPIDs and set.
    (nCPIDCount > 0) ? ProjectStatsEntry.statsvalue.dAvgRAC = ProjectStatsEntry.statsvalue.dRAC / nCPIDCount :
            ProjectStatsEntry.statsvalue.dAvgRAC = 0.0;

    // Insert project level map entry.
    mScraperStats[ProjectStatsEntry.statskey] = ProjectStatsEntry;

    return true;
}

bool ProcessNetworkWideFromProjectStats(ScraperStats& mScraperStats)
{
    // -------- CPID ----------------- stats entry ---- # of projects
    std::map<std::string, std::pair<ScraperObjectStats, unsigned int>> mByCPID;

    for (const auto& byCPIDbyProjectEntry : mScraperStats)
    {
        if (byCPIDbyProjectEntry.first.objecttype == statsobjecttype::byCPIDbyProject)
        {
            std::string CPID = split(byCPIDbyProjectEntry.first.objectID, ",")[1];

            auto mByCPID_entry = mByCPID.find(CPID);
            if (mByCPID_entry != mByCPID.end())
            {
                mByCPID_entry->second.first.statsvalue.dTC += byCPIDbyProjectEntry.second.statsvalue.dTC;
                mByCPID_entry->second.first.statsvalue.dRAT += byCPIDbyProjectEntry.second.statsvalue.dRAT;
                mByCPID_entry->second.first.statsvalue.dRAC += byCPIDbyProjectEntry.second.statsvalue.dRAC;
                mByCPID_entry->second.first.statsvalue.dMag += byCPIDbyProjectEntry.second.statsvalue.dMag;
                // Note the following is VERY inelegant. It CAPS the CPID magnitude to CPID_MAG_LIMIT.
                // No attempt to renormalize the magnitudes due to this cap is done at this time. This means
                // The total magnitude across projects will NOT match the total across all CPIDs and the network.
                mByCPID_entry->second.first.statsvalue.dMag =
                        std::min<double>(CPID_MAG_LIMIT.load(), mByCPID_entry->second.first.statsvalue.dMag);
                // Increment number of projects tallied
                ++mByCPID_entry->second.second;
            }
            else
            {
                // Since an entry did not already exist, start a new one.
                ScraperObjectStats CPIDStatsEntry;

                CPIDStatsEntry.statskey.objecttype = statsobjecttype::byCPID;
                CPIDStatsEntry.statskey.objectID = CPID;

                CPIDStatsEntry.statsvalue.dTC = byCPIDbyProjectEntry.second.statsvalue.dTC;
                CPIDStatsEntry.statsvalue.dRAT = byCPIDbyProjectEntry.second.statsvalue.dRAT;
                CPIDStatsEntry.statsvalue.dRAC = byCPIDbyProjectEntry.second.statsvalue.dRAC;
                // Note the following is VERY inelegant. It CAPS the CPID magnitude to CPID_MAG_LIMIT.
                // No attempt to renormalize the magnitudes due to this cap is done at this time. This means
                // The total magnitude across projects will NOT match the total across all CPIDs and the network.
                CPIDStatsEntry.statsvalue.dMag =
                        std::min<double>(CPID_MAG_LIMIT.load(), byCPIDbyProjectEntry.second.statsvalue.dMag);

                // This is the first project encountered, because otherwise there would already be an entry.
                mByCPID[CPID] = std::make_pair(CPIDStatsEntry, 1);
            }
        }
    }

    unsigned int nCPIDProjectCount = 0;

    //Also track the network wide rollup.
    ScraperObjectStats NetworkWideStatsEntry {};

    NetworkWideStatsEntry.statskey.objecttype = statsobjecttype::NetworkWide;
    // ObjectID is blank string for network-wide.
    NetworkWideStatsEntry.statskey.objectID = "";

    for (auto mByCPID_entry = mByCPID.begin(); mByCPID_entry != mByCPID.end(); ++mByCPID_entry)
    {
        unsigned int nProjectCount = mByCPID_entry->second.second;

        // Compute CPID AvgRAC across the projects for that CPID and set.
        if (nProjectCount)
        {
            mByCPID_entry->second.first.statsvalue.dAvgRAC = mByCPID_entry->second.first.statsvalue.dRAC / nProjectCount;
        }
        else
        {
            mByCPID_entry->second.first.statsvalue.dAvgRAC = 0.0;
        }

        // Update scraper map with complete entry including dAvgRAC
        mScraperStats[mByCPID_entry->second.first.statskey] = mByCPID_entry->second.first;

        // Increment the network wide stats.
        NetworkWideStatsEntry.statsvalue.dTC += mByCPID_entry->second.first.statsvalue.dTC;
        NetworkWideStatsEntry.statsvalue.dRAT += mByCPID_entry->second.first.statsvalue.dRAT;
        NetworkWideStatsEntry.statsvalue.dRAC += mByCPID_entry->second.first.statsvalue.dRAC;
        NetworkWideStatsEntry.statsvalue.dMag += mByCPID_entry->second.first.statsvalue.dMag;

        ++nCPIDProjectCount;
    }

    // Compute Network AvgRAC across all ByCPIDByProject elements and set.
    if (nCPIDProjectCount)
    {
        NetworkWideStatsEntry.statsvalue.dAvgRAC = NetworkWideStatsEntry.statsvalue.dRAC / nCPIDProjectCount;
    }
    else
    {
        NetworkWideStatsEntry.statsvalue.dAvgRAC = 0.0;
    }

    // Insert the (single) network-wide entry into the overall map.
    mScraperStats[NetworkWideStatsEntry.statskey] = NetworkWideStatsEntry;

    return true;
}

ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsByCurrentFileManifestState(const GRC::WhitelistSnapshot& greylist)
{
    _log(logattribute::INFO, "GetScraperStatsByCurrentFileManifestState", "Beginning stats processing.");

    // Enumerate the count of active projects from the file manifest. Since the manifest is
    // constructed starting with the whitelist, and then using only the current files, this
    // will always be less than or equal to the whitelist count from whitelist.
    unsigned int nActiveProjects = 0;
    {
        LOCK(cs_StructScraperFileManifest);

        for (const auto& entry : StructScraperFileManifest.mScraperFileManifest) {
            // Count as active if current, not marked as to be excluded, not greylisted, and file has records.
            if (entry.second.current
                    && !entry.second.excludefromcsmanifest
                    && !greylist.Contains(entry.second.project)
                    && !entry.second.no_records) {
                nActiveProjects++;
            }
        }
    }
    double dMagnitudePerProject = NETWORK_MAGNITUDE.load() / nActiveProjects;

    //Get the Consensus Beacon map and initialize mScraperStats.
    BeaconConsensus Consensus = GetConsensusBeaconList();

    // This function has no block to go by, so the rules for statistics values are those of the chain height this node
    // sees. GetConsensusBeaconList() above takes cs_main at the same point, so this adds no lock order.
    const bool checked_values = WITH_LOCK(cs_main, return IsV15Enabled(nBestHeight));

    ScraperStatsVerifiedBeaconsTotalCredits stats_verified_beacons_tc;
    stats_verified_beacons_tc.m_checked_values = checked_values;

    {
        LOCK(cs_StructScraperFileManifest);

        for (auto const& entry : StructScraperFileManifest.mScraperFileManifest)
        {
            if (entry.second.current) {
                if (!entry.second.excludefromcsmanifest && !entry.second.no_records) {
                    {
                        std::string project = entry.first;
                        fs::path file = pathScraper / entry.second.filename;
                        ScraperStats mProjectScraperStats;

                        _log(logattribute::INFO, "GetScraperStatsByCurrentFileManifestState",
                             "Processing stats for project: " + project);

                        if (!greylist.Contains(entry.second.project)) {
                            LoadProjectFileToStatsByCPID(project, file, dMagnitudePerProject, mProjectScraperStats,
                                                         checked_values);
                        } else {
                            // Project magnitude for a greylisted project is zero.
                            LoadProjectFileToStatsByCPID(project, file, 0.0, mProjectScraperStats, checked_values);
                        }

                        // Insert into overall map.
                        for (auto const& entry2 : mProjectScraperStats)
                        {
                            stats_verified_beacons_tc.mScraperStats[entry2.first] = entry2.second;
                        }
                    }
                }

                // Populate the project all cpid total credit stats for each project for auto greylisting support.
                stats_verified_beacons_tc.m_total_credit_map.insert(std::make_pair(entry.first, entry.second.all_cpid_total_credit));
            }
        }
    }

    if (checked_values) {
        ZeroUnusableTotalCredits(stats_verified_beacons_tc.m_total_credit_map);
    }

    // Since this function uses the current project files for statistics, it also makes sense to use the current verified
    // beacons map.

    {
        LOCK(cs_VerifiedBeacons);

        ScraperVerifiedBeacons& verified_beacons = GetVerifiedBeacons();

        stats_verified_beacons_tc.mVerifiedMap = verified_beacons.mVerifiedMap;
    }

    ProcessNetworkWideFromProjectStats(stats_verified_beacons_tc.mScraperStats);

    _log(logattribute::INFO, "GetScraperStatsByCurrentFileManifestState", "Completed stats processing");

    return stats_verified_beacons_tc;
}

ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsForExport(const GRC::WhitelistSnapshot& greylist)
{
    // Same computation as the consensus path today, by delegation. The named split exists so
    // that the Stats.csv.gz export and superblock construction are separate call surfaces: if
    // they ever need to diverge, the divergence is made here explicitly instead of silently
    // coupling a diagnostic to a consensus path.
    return GetScraperStatsByCurrentFileManifestState(greylist);
}

ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsByConvergedManifest(const GRC::WhitelistSnapshot& greylist,
                                                                           const ConvergedManifest& StructConvergedManifest,
                                                                           const bool checked_values)
{
    _log(logattribute::INFO, "GetScraperStatsByConvergedManifest", "Beginning stats processing.");

    ScraperStatsVerifiedBeaconsTotalCredits stats_verified_beacons_tc;
    stats_verified_beacons_tc.m_checked_values = checked_values;

    auto iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("VerifiedBeacons");
    if (iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> stats_verified_beacons_tc.mVerifiedMap;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize verified beacons part: " + std::string(e.what()));
        }
    }

    iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("ProjectsAllCpidTotalCredits");
    if (iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> stats_verified_beacons_tc.m_total_credit_map;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize ProjectsAllCpidTotalCredits part: " + std::string(e.what()));
        }
    }

    if (checked_values) {
        ZeroUnusableTotalCredits(stats_verified_beacons_tc.m_total_credit_map);
    }

    // Count the parts that are not projects, derived from the shared list rather
    // than named here.
    //
    // These two things have to agree: what the loaders SKIP, and what this
    // denominator EXCLUDES. Naming the pseudo-projects separately in each place
    // let them disagree -- a name added to the list would be skipped as a source
    // of statistics while still counting as an active project, which divides the
    // network magnitude across a project that contributed none of it and quietly
    // reduces every real project's share.
    //
    // The beacon list is the one that is not on the list, and is why this starts
    // at one rather than zero.
    int exclude_parts_from_count = 1;

    for (const auto& part : StructConvergedManifest.ConvergedManifestPartPtrsMap)
    {
        if (IsManifestPseudoProject(part.first))
        {
            ++exclude_parts_from_count;
        }
    }

    unsigned int nActiveProjects = StructConvergedManifest.ConvergedManifestPartPtrsMap.size() - exclude_parts_from_count;

    // If a project part is greylisted, do not count it as an active project, even though stats have been collected.
    for (const auto& project : StructConvergedManifest.ConvergedManifestPartPtrsMap) {
        if (greylist.Contains(project.first)) {
            --nActiveProjects;
        }
    }

    _log(logattribute::INFO, "GetScraperStatsByConvergedManifest",
         "Number of active projects in converged manifest = " + ToString(nActiveProjects));

    double dMagnitudePerProject = NETWORK_MAGNITUDE.load() / nActiveProjects;

    ScraperStats mScraperStats;


    for (auto entry = StructConvergedManifest.ConvergedManifestPartPtrsMap.begin();
         entry != StructConvergedManifest.ConvergedManifestPartPtrsMap.end(); ++entry)
    {
        std::string project = entry->first;
        ScraperStats mProjectScraperStats;

        // Do not process the BeaconList, VerifiedBeacons, ProjectsAllCpidTotalCredits, or ProjectPublicKeys
        // as a project stats file.
        if (project != "BeaconList" && !IsManifestPseudoProject(project))
        {
            _log(logattribute::INFO, "GetScraperStatsByConvergedManifest", "Processing stats for project: " + project);

            if (!greylist.Contains(project)) {
                LoadProjectObjectToStatsByCPID(project, entry->second->data, dMagnitudePerProject, mProjectScraperStats,
                                               checked_values);
            } else {
                // Project magnitude for a greylisted project is zero.
                LoadProjectObjectToStatsByCPID(project, entry->second->data, 0.0, mProjectScraperStats, checked_values);
            }

            // Insert into overall map.
            for (auto const& entry2 : mProjectScraperStats)
            {
                mScraperStats[entry2.first] = entry2.second;
            }
        }
    }

    ProcessNetworkWideFromProjectStats(mScraperStats);

    stats_verified_beacons_tc.mScraperStats = mScraperStats;

    _log(logattribute::INFO, "GetScraperStatsByConvergedManifest", "Completed stats processing");

    return stats_verified_beacons_tc;
}

ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsFromSingleManifest(const GRC::WhitelistSnapshot& greylist,
                                                                          CScraperManifest_shared_ptr& manifest,
                                                                          const bool checked_values)
{
    _log(logattribute::INFO, "GetScraperStatsFromSingleManifest", "Beginning stats processing.");

    // Create a dummy converged manifest and fill out the dummy ConvergedManifest structure from the provided
    // manifest.
    ConvergedManifest StructDummyConvergedManifest(manifest);

    ScraperStatsVerifiedBeaconsTotalCredits stats_verified_beacons_tc {};

    ScraperPendingBeaconMap VerifiedBeaconMap;

    auto iter = StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.find("VerifiedBeacons");
    if (iter != StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> VerifiedBeaconMap;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize verified beacons part: " + std::string(e.what()));
        }
    }

    stats_verified_beacons_tc.mVerifiedMap = VerifiedBeaconMap;

    std::map<std::string, double> projects_all_cpid_total_credits_map;

    iter = StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.find("ProjectsAllCpidTotalCredits");
    if (iter != StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> projects_all_cpid_total_credits_map;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize ProjectsAllCpidTotalCredits part: " + std::string(e.what()));
        }
    }

    stats_verified_beacons_tc.m_checked_values = checked_values;
    stats_verified_beacons_tc.m_total_credit_map = projects_all_cpid_total_credits_map;

    if (checked_values) {
        ZeroUnusableTotalCredits(stats_verified_beacons_tc.m_total_credit_map);
    }

    // Count the parts that are not projects, derived from the shared list rather
    // than named here.
    //
    // These two things have to agree: what the loaders SKIP, and what this
    // denominator EXCLUDES. Naming the pseudo-projects separately in each place
    // let them disagree -- a name added to the list would be skipped as a source
    // of statistics while still counting as an active project, which divides the
    // network magnitude across a project that contributed none of it and quietly
    // reduces every real project's share.
    //
    // The beacon list is the one that is not on the list, and is why this starts
    // at one rather than zero.
    int exclude_parts_from_count = 1;

    for (const auto& part : StructDummyConvergedManifest.ConvergedManifestPartPtrsMap)
    {
        if (IsManifestPseudoProject(part.first))
        {
            ++exclude_parts_from_count;
        }
    }

    unsigned int nActiveProjects = StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.size()
            - exclude_parts_from_count;

    // If a project part is greylisted, do not count it as an active project, even though stats have been collected.
    for (const auto& project : StructDummyConvergedManifest.ConvergedManifestPartPtrsMap) {
        if (greylist.Contains(project.first)) {
            --nActiveProjects;
        }
    }

    _log(logattribute::INFO, "GetScraperStatsFromSingleManifest",
         "Number of active projects in converged manifest = " + ToString(nActiveProjects));

    double dMagnitudePerProject = NETWORK_MAGNITUDE.load() / nActiveProjects;

    for (auto entry = StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.begin();
         entry != StructDummyConvergedManifest.ConvergedManifestPartPtrsMap.end(); ++entry)
    {
        std::string project = entry->first;
        ScraperStats mProjectScraperStats;

        // Do not process the BeaconList, VerifiedBeacons, ProjectsAllCpidTotalCredits, or ProjectPublicKeys
        // as a project stats file.
        if (project != "BeaconList" && !IsManifestPseudoProject(project))
        {
            _log(logattribute::INFO, "GetScraperStatsFromSingleManifest", "Processing stats for project: " + project);

            if (!greylist.Contains(project)) {
                LoadProjectObjectToStatsByCPID(project, entry->second->data, dMagnitudePerProject, mProjectScraperStats,
                                               checked_values);
            } else {
                // Project magnitude for a greylisted project is zero.
                LoadProjectObjectToStatsByCPID(project, entry->second->data, 0.0, mProjectScraperStats, checked_values);
            }

            // Insert into overall map.
            stats_verified_beacons_tc.mScraperStats.insert(mProjectScraperStats.begin(), mProjectScraperStats.end());
       }
    }

    ProcessNetworkWideFromProjectStats(stats_verified_beacons_tc.mScraperStats);

    _log(logattribute::INFO, "GetScraperStatsFromSingleManifest", "Completed stats processing");

    return stats_verified_beacons_tc;
}

/***********************
* Scraper networking   *
************************/

std::string ToPlainFileNamePart(const std::string& str)
{
    static const std::string not_in_a_file_name = "/\\:*?\"<>|";

    std::string result;
    result.reserve(str.size());

    for (const unsigned char c : str) {
        if (c < 0x20 || c == 0x7f) continue;
        if (not_in_a_file_name.find(static_cast<char>(c)) != std::string::npos) continue;

        result.push_back(static_cast<char>(c));
    }

    return result;
}

bool ScraperSaveCScraperManifestToFiles(uint256 nManifestHash)
{
    // Read before cs_mapManifest is taken. See ScraperTipAtV15().
    const bool from_v15 = ScraperTipAtV15();

    // Check to see if the hash exists in the manifest map, and if not, bail.
    LOCK(CScraperManifest::cs_mapManifest);

    // Select manifest based on provided hash.
    auto pair = CScraperManifest::mapManifest.find(nManifestHash);

    if (pair == CScraperManifest::mapManifest.end())
    {
        _log(logattribute::ERR, "ScraperSaveCScraperManifestToFiles",
             "Specified manifest hash does not exist. Save unsuccessful.");
        return false;
    }

    // Make sure the Scraper directory itself exists, because this function could be called from outside
    // the scraper thread loop, and therefore the directory may not have been set up yet.
    {
        LOCK(cs_Scraper);

        ScraperDirectoryAndConfigSanity(from_v15);
    }

    fs::path savepath = pathScraper / "manifest_dump";

    // Check to see if the Scraper manifest_dump directory exists and is a directory. If not create it.
    if (fs::exists(savepath))
    {
        // If it is a normal file, this is not right. Remove the file and replace with the directory.
        if (fs::is_regular_file(savepath))
        {
            fs::remove(savepath);
            fs::create_directory(savepath);
        }
    }
    else
        fs::create_directory(savepath);

    // Add on the hash subdirectory to the path. 7 digits of the hash is good enough.
    savepath = savepath / nManifestHash.GetHex().substr(0, 7);

    // Check to see if the Scraper manifest_dump/hash directory exists and is a directory. If not create it.
    if (fs::exists(savepath))
    {
        // If it is a normal file, this is not right. Remove the file and replace with the directory.
        if (fs::is_regular_file(savepath))
        {
            fs::remove(savepath);
            fs::create_directory(savepath);
        }
    }
    else
        fs::create_directory(savepath);

    // This is from the map find above.
    const CScraperManifest_shared_ptr manifest = pair->second;

    LOCK(manifest->cs_manifest);

    // Write out to files the parts. Note this assumes one-to-one part to file. Needs to
    // be fixed for more than one part per file.
    int iPartNum = 0;
    for (const auto& iter : manifest->vParts)
    {
        std::string outputfile;
        fs::path outputfilewpath;

        // The parts after the beacon list are named from the manifest's project
        // entries. A manifest with more parts than entries has none for this one.
        if (iPartNum > 0 && static_cast<size_t>(iPartNum - 1) >= manifest->projects.size())
        {
            _log(logattribute::ERR, "ScraperSaveCScraperManifestToFiles",
                 "The manifest has no project entry for part " + ToString(iPartNum) + ".");

            return false;
        }

        if (iPartNum == 0)
        {
            outputfile = "BeaconList.csv.gz";
        }
        else if (manifest->projects[iPartNum-1].project == "VerifiedBeacons")
        {
            outputfile = manifest->projects[iPartNum-1].project + ".dat";
        }
        else
        {
            // Each file is written under a plain name in savepath.
            outputfile = ToPlainFileNamePart(manifest->projects[iPartNum-1].project) + "-"
                    + ToPlainFileNamePart(manifest->projects[iPartNum-1].ETag) + ".csv.gz";
        }

        outputfilewpath = savepath / outputfile;

        fsbridge::ofstream outfile(outputfilewpath, std::ios_base::out | std::ios_base::binary);

        if (!outfile)
        {
            _log(logattribute::ERR, "ScraperSaveCScraperManifestToFiles", "Failed to open file (" + outputfile + ")");

            return false;
        }

        outfile.write((const char*)iter->data.data(), iter->data.size());

        outfile.flush();
        outfile.close();

        iPartNum++;
    }

    return true;
}

bool IsScraperAuthorized()
{
    return ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD.load();
}

bool IsScraperAuthorizedToBroadcastManifests(CTxDestination& AddressOut, CKey& KeyOut, const StakingKeyAccess* access)
{
    // The scraper thread passes its access and reaches the key while the wallet is
    // unlocked for staking only. Any other caller passes none and takes the general
    // route, which on an encrypted wallet needs a full unlock.
    const auto get_key = [access](const CKeyID& key_id, CKey& key_out) {
        return access ? pwalletMain->GetKeyForStaking(key_id, key_out, *access)
                      : pwalletMain->GetKey(key_id, key_out);
    };

    AppCacheSection mScrapers = GetScrapersCache();

    std::string sScraperAddressFromConfig = gArgs.GetArg("-scraperkey", "false");

    // Check against the -scraperkey config entry first and return quickly to avoid extra work.
    // If the config entry exists and is in the map (i.e. in the appcache)...
    auto entry = mScrapers.find(sScraperAddressFromConfig);

    // If the address (entry) exists in the config and appcache...
    if (sScraperAddressFromConfig != "false" && entry != mScrapers.end())
    {
        _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
             "Entry from config/command line found in AppCache.");

        // ... and is enabled...
        if (entry->second.value == "true" || entry->second.value == "1")
        {
            _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests", "Entry in appcache is enabled.");

            CTxDestination address = DecodeDestination(sScraperAddressFromConfig);
            //CPubKey ScraperPubKey(ParseHex(sScraperAddressFromConfig));

            CKeyID* KeyID = std::get_if<CKeyID>(&address);

            // ... and the address is valid...
            if (KeyID)
            {
                _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests", "The address is valid.");
                _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
                     "(Doublecheck) The address is " + EncodeDestination(address));

                // ... and it exists in the wallet...
                LOCK(pwalletMain->cs_wallet);

                if (get_key(*KeyID, KeyOut))
                {
                    // ... and the key returned from the wallet is valid and matches the provided public key...
                    // Invariant: GetKey() and GetKeyForStaking() succeed only with a valid
                    // key: the wallet checks keys when it loads or imports them, and the
                    // encrypted store returns false for a key that does not decrypt to a
                    // valid one. Guards against a change to either that returns an invalid
                    // key, with which this node would sign manifests.
                    assert(KeyOut.IsValid());

                    _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
                         "The wallet key for the address is valid.");

                    AddressOut = address;

                    // Note that KeyOut here will have the correct key to use by THIS node.

                    _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
                         "Found address " + sScraperAddressFromConfig + " in both the wallet and appcache. \n"
                         "This scraper is authorized to publish manifests.");

                    return true;
                }
                else
                {
                    _log(logattribute::WARNING, "IsScraperAuthorizedToBroadcastManifests",
                         "Key not found in the wallet for matching address, or the wallet is locked. The scraper "
                         "thread needs the wallet unlocked; unlocking for staking only is enough. "
                         "sendscraperfilemanifest needs the wallet passphrase.");
                }
            }
        }
    }
    // If a -scraperkey config entry has not been specified, we will walk through all of the addresses in the wallet
    // until we hit the first one that is in the list.
    else
    {
        LOCK(pwalletMain->cs_wallet);

        for (auto const& item : pwalletMain->mapAddressBook)
        {
            const CTxDestination& address = item.first;

            std::string sScraperAddress = EncodeDestination(address);
            _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests", "Checking address " + sScraperAddress);

            entry = mScrapers.find(sScraperAddress);

            // The address is found in the appcache...
            if (entry != mScrapers.end())
            {
                _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests", "Entry found in AppCache");

                // ... and is enabled...
                if (entry->second.value == "true" || entry->second.value == "1")
                {
                    _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests", "AppCache entry enabled");

                    const CKeyID* KeyID = std::get_if<CKeyID>(&address);

                    // ... and the address is valid...
                    if (KeyID)
                    {
                        _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests", "The address is valid.");
                        _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
                             "(Doublecheck) The address is " + EncodeDestination(address));

                        // ... and it exists in the wallet... (It SHOULD here... it came from the map...)
                        if (get_key(*KeyID, KeyOut))
                        {
                            // ... and the key returned from the wallet is valid ...
                            // Invariant: as above, either route succeeds only with a valid key.
                            assert(KeyOut.IsValid());

                            _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
                                 "The wallet key for the address is valid.");

                            AddressOut = address;

                            // Note that KeyOut here will have the correct key to use by THIS node.

                            _log(logattribute::INFO, "IsScraperAuthorizedToBroadcastManifests",
                                 "Found address " + sScraperAddress + " in both the wallet and appcache. \n"
                                 "This scraper is authorized to publish manifests.");

                            return true;
                        }
                        else
                        {
                            _log(logattribute::WARNING, "IsScraperAuthorizedToBroadcastManifests",
                                 "Key not found in the wallet for matching address, or the wallet is locked. The "
                                 "scraper thread needs the wallet unlocked; unlocking for staking only is enough. "
                                 "sendscraperfilemanifest needs the wallet passphrase.");
                        }
                    }
                }
            }
        }
    }

    // If we made it here, there is no match or valid key in the wallet

    _log(logattribute::WARNING, "IsScraperAuthorizedToBroadcastManifests",
         "No key found in wallet that matches authorized scrapers in appcache.");

    return false;
}

bool IsScraperMaximumManifestPublishingRateExceeded(int64_t& nTime, CPubKey& PubKey)
EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    mmCSManifestsBinnedByScraper mMapCSManifestBinnedByScraper;

    mMapCSManifestBinnedByScraper = BinCScraperManifestsByScraper();

    CKeyID ManifestKeyID = PubKey.GetID();

    CTxDestination ManifestAddress(ManifestKeyID);

    // This is the address corresponding to the manifest public key, and is the scraper ID key in the outer map.
    std::string sManifestAddress = EncodeDestination(ManifestAddress);

    const auto& iScraper = mMapCSManifestBinnedByScraper.find(sManifestAddress);

    if (iScraper == mMapCSManifestBinnedByScraper.end())
    {
        // There are no previous manifests on this node corresponding to the supplied public key.
        return false;
    }

    unsigned int nIntervals = 0;
    int64_t nCurrentTime = GetAdjustedTime();
    int64_t nBeginTime = 0;
    int64_t nEndTime = 0;
    int64_t nTotalTime = 0;
    int64_t nAvgTimeBetweenManifests = 0;

    std::multimap<int64_t, ScraperID, std::greater <int64_t>> mScraperManifests;

    auto scraper_sleep = []() { LOCK(cs_ScraperGlobals); return nScraperSleep; };

    // Insert manifest referenced by the argument first (the "incoming" manifest). Note that it may NOT have the most
    // recent time. This is followed by the rest so that we have a unified map with the incoming in the right order.
    mScraperManifests.insert(std::make_pair(nTime, sManifestAddress));

    // Insert the rest of the manifests for the scraper matching the public key.
    for (const auto& iManifest : iScraper->second)
    {
        mScraperManifests.insert(std::make_pair(iManifest.first, sManifestAddress));
    }

    // Remember the map is sorted in descending order of time, so the end comes before the beginning.
    for (const auto& iManifest : mScraperManifests)
    {
        ++nIntervals;

        if (nIntervals == 1)
        {
            // Set the end of the measurement interval to the most recent manifest for the scraper.
            nEndTime = iManifest.first;
        }

        // Set the beginning time of the interval to the time at this element
        nBeginTime = iManifest.first;

        // Go till 10 intervals (between samples) OR time interval reaches 5 expected scraper updates at 3 nScraperSleep
        // scraper cycles per update, whichever occurs first.
        if (nIntervals == 10 || (nCurrentTime - nBeginTime) >= scraper_sleep() * 3 * 5 / 1000) break;
    }

    // Do not allow the most recent manifest from a scraper to be more than five minutes into the future from
    // GetAdjustedTime. (This takes into account reasonable clock skew between the scraper and this node, but prevents
    // future dating manifests to try and fool the rate calculation. Note that this is regardless of the minimum sample
    // size below.
    if (nEndTime - nCurrentTime > 300)
    {
        _log(logattribute::CRITICAL, "IsScraperMaximumManifestPublishingRateExceeded", "Scraper " + sManifestAddress +
             " has published a manifest more than 5 minutes in the future. Banning the scraper.");

        return true;
    }

    // We are not going to allow less than 5 intervals in the sample. If it is less than 5 intervals, it has either
    // passed the break condition above (or even slower), or there really are very few published total, in which the sample
    // size is too small to judge the rate.
    if (nIntervals < 5) return false;

    // nTotalTime cannot be negative because of the sort order of mScraperManifests, and nIntervals is protected against
    // being zero by the above conditional.
    nTotalTime = nEndTime - nBeginTime;
    nAvgTimeBetweenManifests = nTotalTime / nIntervals;

    // nScraperSleep is in milliseconds. If the average interval is less than 25% of nScraperSleep in seconds, ban the
    // scraper. Note that this is a factor of 24 faster than the expected rate given usual project update velocity. The
    // chance of a false positive is very remote. If a scraper is publishing at a rate that trips this, it is doing something
    // wrong.
    if (nAvgTimeBetweenManifests < scraper_sleep() / 8000)
    {
        _log(logattribute::CRITICAL, "IsScraperMaximumManifestPublishingRateExceeded", "Scraper " + sManifestAddress +
             " has published too many manifests in too short a time:\n" +
             "Number of manifests sampled = " + ToString(nIntervals + 1) + "\n"
             "nEndTime = " + ToString(nEndTime) + " " + DateTimeStrFormat("%x %H:%M:%S", nEndTime) + "\n" +
             "nBeginTime = " + ToString(nBeginTime) + " " + DateTimeStrFormat("%x %H:%M:%S", nBeginTime) + "\n" +
             "nTotalTime = " + ToString(nTotalTime) + "\n" +
             "nAvgTimeBetweenManifests = " + ToString(nAvgTimeBetweenManifests) +"\n" +
             "Banning the scraper.\n");

        return true;
    }
    else
    {
        return false;
    }
}

unsigned int ScraperDeleteUnauthorizedCScraperManifests()
{
    unsigned int nDeleted = 0;

    LOCK(CScraperManifest::cs_mapManifest);

    for (auto iter = CScraperManifest::mapManifest.begin(); iter != CScraperManifest::mapManifest.end(); )
    {
        CScraperManifest_shared_ptr manifest = iter->second;

        // We have to copy out the nTime and pubkey from the selected manifest, because the IsManifestAuthorized call
        // chain traverses the map and locks the cs_manifests in turn, which creates a deadlock potential if the cs_manifest
        // lock is already held on one of the manifests.
        int64_t nTime = 0;
        CPubKey pubkey;
        {
            LOCK(manifest->cs_manifest);

            nTime = manifest->nTime;
            pubkey = manifest->pubkey;
        }

        // We are not going to do anything with the banscore here, but it is an out parameter of IsManifestAuthorized.
        unsigned int banscore_out = 0;

        if (CScraperManifest::IsManifestAuthorized(nTime, pubkey, banscore_out))
        {
            LOCK(manifest->cs_manifest);

            manifest->bCheckedAuthorized = true;
            ++iter;
        }
        else
        {
            // Nothing of the manifest is read here.
            _log(logattribute::WARNING, "ScraperDeleteUnauthorizedCScraperManifests",
                 "Deleting unauthorized manifest with hash " + iter->first.GetHex());
            // Delete from CScraperManifest map (also advances iter to the next valid element). Immediate flag is set,
            // because there should be no pending delete retention grace for this.
            iter = CScraperManifest::DeleteManifest(iter, true);
            nDeleted++;
        }
    }

    return nDeleted;
}

bool ScraperSendFileManifestContents(CTxDestination& Address, CKey& Key)
EXCLUSIVE_LOCKS_REQUIRED(cs_StructScraperFileManifest, CScraperManifest::cs_mapManifest)
{
    // This "broadcasts" the current ScraperFileManifest contents to the network.

    auto manifest = std::shared_ptr<CScraperManifest>(new CScraperManifest());

    std::string sCManifestName;
    int64_t nTime = 0;

    // This will have to be changed to support files bigger than 32 MB, where more than one
    // part per object will be required.
    int iPartNum = 0;

    {
        LOCK2(CSplitBlob::cs_mapParts, manifest->cs_manifest);

        // The manifest name is the authorized address of the scraper.
        manifest->sCManifestName = EncodeDestination(Address);

        // Also store local sCManifestName, because the manifest will be std::moved by addManifest.
        sCManifestName = EncodeDestination(Address);

        manifest->nTime = StructScraperFileManifest.timestamp;

        // Also store local nTime, because the manifest will be std::moved by addManifest.
        nTime = StructScraperFileManifest.timestamp;

        manifest->ConsensusBlock = StructScraperFileManifest.nConsensusBlockHash;

        // Read in BeaconList
        fs::path inputfile = "BeaconList.csv.gz";
        fs::path inputfilewpath = pathScraper / inputfile;

        // open input file, and associate with CAutoFile
        FILE *file = fsbridge::fopen(inputfilewpath, "rb");
        CAutoFile filein(file, SER_DISK, CLIENT_VERSION);

        if (filein.IsNull())
        {
            _log(logattribute::ERR, "ScraperSendFileManifestContents", "Failed to open file (" + inputfile.string() + ")");
            return false;
        }

        // use file size to size memory buffer
        int dataSize = fs::file_size(inputfilewpath);
        std::vector<unsigned char> vchData;
        vchData.resize(dataSize);

        // read data from file
        try
        {
            filein.read(MakeWritableByteSpan(vchData));
        }
        catch (std::exception &e)
        {
            _log(logattribute::ERR, "ScraperSendFileManifestContents", "Failed to read file (" + inputfile.string() + ")");
            return false;
        }

        filein.fclose();

        // The first part number will be the BeaconList.
        manifest->BeaconList = iPartNum;
        manifest->BeaconList_c = 0;

        CDataStream part(std::move(vchData), SER_NETWORK, 1);

        // The part index was reserved before the part existed, so a refused part
        // would leave the manifest referencing something never created -- a
        // manifest its own receipt check would then reject. Abandon the publish
        // instead, and say which part was empty.
        if (manifest->addPartData(std::move(part), true) < 0)
        {
            _log(logattribute::ERR, "ScraperSendFileManifestContents",
                 "Empty beacon list part (" + inputfile.string() + "); manifest not published.");

            return false;
        }

        iPartNum++;

        // Inject the VerifiedBeaconList as a "project" called VerifiedBeacons. This is inelegant, but
        // will maintain compatibility with older nodes. The older nodes will simply ignore this extra part
        // because it will never match any whitelisted project. Only include it if it is not empty.
        {
            LOCK(cs_VerifiedBeacons);

            ScraperVerifiedBeacons& ScraperVerifiedBeacons = GetVerifiedBeacons();

            if (!ScraperVerifiedBeacons.mVerifiedMap.empty())
            {
                CScraperManifest::dentry ProjectEntry;

                ProjectEntry.project = "VerifiedBeacons";
                ProjectEntry.LastModified = ScraperVerifiedBeacons.timestamp;
                ProjectEntry.current = true;

                // For now each object will only have one part.
                ProjectEntry.part1 = iPartNum;
                ProjectEntry.partc = 0;
                ProjectEntry.GridcoinTeamID = -1; //Not used anymore

                ProjectEntry.last = 1;

                manifest->projects.push_back(ProjectEntry);

                CDataStream part(SER_NETWORK, 1);

                part << ScraperVerifiedBeacons.mVerifiedMap;

                // See the beacon list part above: the index is already committed.
                if (manifest->addPartData(std::move(part), true) < 0)
                {
                    _log(logattribute::ERR, "ScraperSendFileManifestContents",
                         "Empty VerifiedBeacons part; manifest not published.");

                    return false;
                }

                iPartNum++;
            }
        }

        // This will be populated from the all cpid total credits of current entries, and used to inject into the
        // ProjectsAllCpidTotalCredits "project".
        std::map<std::string, double> total_credit_map;
        int64_t total_credit_map_timestamp = 0;

        // v15 gate (consensus-block-height anchored so all scrapers flip together): at/after the activation
        // height, exclude a project whose user-statistics export had no usable records this cycle (no_records)
        // from the ProjectsAllCpidTotalCredits map. Such a project's all_cpid_total_credit is a spurious zero
        // (the user-stats part itself is already excluded below at the no_records check), and emitting it as a
        // zero total-credit entry poisons the auto-greylist WAS baseline (a zero baseline bookmark is never
        // greater than any historical total credit, so all deltas are skipped and WAS collapses to 0). Omitting
        // it makes the superblock carry no entry for the project, so the auto-greylist records nullopt at the
        // baseline (benefit-of-doubt) and computes WAS from real history. Before the gate the legacy behavior
        // is preserved so historical superblocks remain bit-identical. NOTE: a legitimately scraped zero
        // (no_records == false) is still emitted — only the no-records case is suppressed.
        const bool exclude_no_records_tc =
                IsAutoGreylistTotalCreditFixEnabled(StructScraperFileManifest.nConsensusBlockHeight);

        for (auto const& entry : StructScraperFileManifest.mScraperFileManifest)
        {
            // Populate the all cpid total credit map from current entries only. Keep track of the timestamps and assign
            // the latest manifest file entry timestamp to the total_credit_map_timestamp. Past the v15 gate, a
            // no_records project is excluded here too (see exclude_no_records_tc above), matching the user-stats
            // file-part exclusion in the no_records check below.
            if (entry.second.current && !entry.second.excludefromcsmanifest
                    && !(exclude_no_records_tc && entry.second.no_records)) {
                total_credit_map.insert(std::make_pair(entry.second.project, entry.second.all_cpid_total_credit));

                total_credit_map_timestamp = std::max(entry.second.timestamp, total_credit_map_timestamp);
            }

            // If SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES is false, only include current files to send across the
            // network. Also continue (exclude) if it is a non-publishable entry (excludefromcsmanifest is true) or
            // if it has no records.
            if ((!SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES.load() && !entry.second.current)
                    || entry.second.excludefromcsmanifest || entry.second.no_records) {
                continue;
            }

            fs::path inputfile = entry.first;

            fs::path inputfilewpath = pathScraper / inputfile;

            // open input file, and associate with CAutoFile
            FILE *file = fsbridge::fopen(inputfilewpath, "rb");
            CAutoFile filein(file, SER_DISK, CLIENT_VERSION);

            if (filein.IsNull())
            {
                _log(logattribute::ERR, "ScraperSendFileManifestContents",
                     "Failed to open file (" + inputfile.string() + ")");
                return false;
            }

            // use file size to size memory buffer
            int dataSize = fs::file_size(inputfilewpath);
            std::vector<unsigned char> vchData;
            vchData.resize(dataSize);

            // read data from file
            try
            {
                filein.read(MakeWritableByteSpan(vchData));
            }
            catch (std::exception &e)
            {
                _log(logattribute::ERR, "ScraperSendFileManifestContents",
                     "Failed to read file (" + inputfile.string() + ")");
                return false;
            }

            filein.fclose();


            CScraperManifest::dentry ProjectEntry;

            ProjectEntry.project = entry.second.project;
            std::string sProject = entry.second.project + "-";

            std::string sinputfile = inputfile.string();
            std::string suffix = ".csv.gz";

            // Remove project-
            sinputfile.erase(sinputfile.find(sProject), sProject.length());
            // Remove suffix. What is left is the ETag.
            ProjectEntry.ETag = sinputfile.erase(sinputfile.find(suffix), suffix.length());

            ProjectEntry.LastModified = entry.second.timestamp;

            // For now each object will only have one part.
            ProjectEntry.part1 = iPartNum;
            ProjectEntry.partc = 0;
            ProjectEntry.GridcoinTeamID = -1; //Not used anymore

            ProjectEntry.current = entry.second.current;

            ProjectEntry.last = 1;

            manifest->projects.push_back(ProjectEntry);

            CDataStream part(vchData, SER_NETWORK, 1);

            // See the beacon list part above: the index is already committed.
            if (manifest->addPartData(std::move(part), true) < 0)
            {
                _log(logattribute::ERR, "ScraperSendFileManifestContents",
                     "Empty part for project " + ProjectEntry.project + "; manifest not published.");

                return false;
            }

            iPartNum++;
        }

        // Projects all cpid total credit map "project" part.
        if (!total_credit_map.empty())
        {
            CScraperManifest::dentry ProjectEntry;

            ProjectEntry.project = "ProjectsAllCpidTotalCredits";
            ProjectEntry.LastModified = total_credit_map_timestamp;
            ProjectEntry.current = true;

            // For now each object will only have one part.
            ProjectEntry.part1 = iPartNum;
            ProjectEntry.partc = 0;
            ProjectEntry.GridcoinTeamID = -1; //Not used anymore

            ProjectEntry.last = 1;

            manifest->projects.push_back(ProjectEntry);

            CDataStream part(SER_NETWORK, 1);

            part << total_credit_map;

            // See the beacon list part above: the index is already committed.
            if (manifest->addPartData(std::move(part), true) < 0)
            {
                _log(logattribute::ERR, "ScraperSendFileManifestContents",
                     "Empty ProjectsAllCpidTotalCredits part; manifest not published.");

                return false;
            }

            iPartNum++;
        }

        // Project public keys for account ownership proof verification "project" part.
        {
            LOCK(cs_ProjectPublicKeys);

            if (!g_project_public_keys.empty())
            {
                CScraperManifest::dentry ProjectEntry;

                ProjectEntry.project = "ProjectPublicKeys";
                ProjectEntry.LastModified = g_project_public_keys_timestamp;
                ProjectEntry.current = true;

                ProjectEntry.part1 = iPartNum;
                ProjectEntry.partc = 0;
                ProjectEntry.GridcoinTeamID = -1; //Not used anymore

                ProjectEntry.last = 1;

                manifest->projects.push_back(ProjectEntry);

                CDataStream part(SER_NETWORK, 1);

                part << g_project_public_keys;

                // See the beacon list part above: the index is already committed.
                if (manifest->addPartData(std::move(part), true) < 0)
                {
                    _log(logattribute::ERR, "ScraperSendFileManifestContents",
                         "Empty ProjectPublicKeys part; manifest not published.");

                    return false;
                }

                iPartNum++;
            }
        }
    }

    // "Sign" and "send".

    bool bAddManifestSuccessful = false;

    {
        LOCK(CSplitBlob::cs_mapParts);

        // addManifest will also call Complete() after signing to send the manifest over the network.
        bAddManifestSuccessful = CScraperManifest::addManifest(manifest, Key);
    }

    // Mark ConvergedScraperStatsCache dirty because a new manifest is present, so the convergence may change. This
    // is done after cs_mapParts is released, because cs_ConvergedScraperStatsCache is taken before cs_mapParts (see
    // CScraperManifest::addManifest), and while the caller still holds cs_mapManifest, so that no convergence can be
    // formed from the manifest map between the insertion and the mark.
    if (bAddManifestSuccessful)
    {
        LOCK(cs_ConvergedScraperStatsCache);

        ConvergedScraperStatsCache.bClean = false;
    }

    if (bAddManifestSuccessful)
        _log(logattribute::INFO, "ScraperSendFileManifestContents", "addManifest (send) from this scraper (address "
             + sCManifestName + ") successful, timestamp "
             + DateTimeStrFormat("%x %H:%M:%S", nTime) + " with " + ToString(iPartNum) + " parts.");
    else
        _log(logattribute::ERR, "ScraperSendFileManifestContents", "addManifest (send) from this scraper (address "
             + sCManifestName + ") FAILED, timestamp "
             + DateTimeStrFormat("%x %H:%M:%S", nTime));

    return bAddManifestSuccessful;
}

ConvergedManifest::ConvergedManifest() { /* Use all defaults */ }

ConvergedManifest::ConvergedManifest(CScraperManifest_shared_ptr& in)
{
    // Make Clang happy.
    LOCK(in->cs_manifest);

    ConsensusBlock = in->ConsensusBlock;
    timestamp = GetAdjustedTime();

    CScraperConvergedManifest_ptr = in;

    PopulateConvergedManifestPartPtrsMap();

    ComputeConvergedContentHash();

    nUnderlyingManifestContentHash = in->nContentHash;
}

bool ConvergedManifest::operator()(const CScraperManifest_shared_ptr& in)
{
    LOCK(in->cs_manifest);

    ConsensusBlock = in->ConsensusBlock;
    timestamp = GetAdjustedTime();

    CScraperConvergedManifest_ptr = in;

    bool bConvergedContentHashMatches = WITH_LOCK(CScraperConvergedManifest_ptr->cs_manifest,
                                                  return PopulateConvergedManifestPartPtrsMap());

    ComputeConvergedContentHash();

    nUnderlyingManifestContentHash = in->nContentHash;

    return bConvergedContentHashMatches;
}

bool ConvergedManifest::PopulateConvergedManifestPartPtrsMap()
EXCLUSIVE_LOCKS_REQUIRED(CScraperConvergedManifest_ptr->cs_manifest)
{
    if (CScraperConvergedManifest_ptr == nullptr) return false;

    int iPartNum = 0;
    CDataStream ss(SER_NETWORK,1);
    WriteCompactSize(ss, CScraperConvergedManifest_ptr->vParts.size());
    uint256 nContentHashCheck;

    for (const auto& iter : CScraperConvergedManifest_ptr->vParts)
    {
        std::string sProject;

        if (iPartNum == 0)
            sProject = "BeaconList";
        else
            sProject = CScraperConvergedManifest_ptr->projects[iPartNum-1].project;

        // Copy the pointer to the CPart into the map. This is ok, because the parts will be held
        // until the CScraperManifest in this object is destroyed and all of the manifest refs to the part
        // are gone.
        ConvergedManifestPartPtrsMap.insert(std::make_pair(sProject, iter));

        // Serialize the hash to doublecheck the content hash.
        ss << iter->hash;

        iPartNum++;
    }

    ss << CScraperConvergedManifest_ptr->ConsensusBlock;

    nContentHashCheck = Hash(ss);

    if (nContentHashCheck != CScraperConvergedManifest_ptr->nContentHash)
    {
        LogPrintf("ERROR: PopulateConvergedManifestPartPtrsMap(): Selected Manifest content hash check failed! "
                  "nContentHashCheck = %s and nContentHash = %s.",
                  nContentHashCheck.GetHex(), CScraperConvergedManifest_ptr->nContentHash.GetHex());
        return false;
    }

    return true;
}

void ConvergedManifest::ComputeConvergedContentHash()
{
    CDataStream ss(SER_NETWORK,1);

    for (const auto& iter : ConvergedManifestPartPtrsMap)
    {
        ss << iter.second->data;
    }

    nContentHash = Hash(ss);
}

bool IsConvergedScraperStatsCacheClean(const ConvergedScraperStats& stats)
{
    return stats.bClean && stats.nManifestGeneration == CScraperManifest::nManifestGeneration.load();
}

//!
//! \brief Get the hash of what a convergence is built from when it is built from one manifest.
//!
//! The build reads the manifest's parts in their order and gives each part after the first the name of the project in
//! that place. The content hash a manifest states is of its part hashes and its consensus block, so the hash here is of
//! those and of the project names in their order.
//!
//! \return The hash, or nothing when the content hash the manifest states is not the hash of its part hashes and its
//! consensus block.
//!
static std::optional<uint256> ConvergenceBuiltFrom(const CScraperManifest& manifest)
EXCLUSIVE_LOCKS_REQUIRED(manifest.cs_manifest, CSplitBlob::cs_mapParts)
{
    CDataStream ss(SER_NETWORK, 1);

    manifest.SerializeForManifestCompare(ss);

    if (Hash(ss) != manifest.nContentHash) {
        return std::nullopt;
    }

    WriteCompactSize(ss, manifest.projects.size());

    for (const CScraperManifest::dentry& project : manifest.projects) {
        ss << project.project;
    }

    return Hash(ss);
}

std::vector<ManifestAgreement> ManifestsAgreedBySupermajority(const mmCSManifestsBinnedByScraper& manifests_by_scraper)
{
    const unsigned int supermajority = NumScrapersForSupermajority(manifests_by_scraper.size());

    // The time of each manifest, in descending order, with what a convergence is built from when it is built from that
    // manifest.
    std::multimap<int64_t, uint256, std::greater<int64_t>> built_from_by_time;
    std::map<uint256, ManifestAgreement> agreements_by_built_from;

    {
        LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

        for (const auto& by_scraper : manifests_by_scraper) {
            const ScraperID& scraper_id = by_scraper.first;

            for (const auto& hashes_by_time : by_scraper.second) {
                const uint256& manifest_hash = hashes_by_time.second.first;
                const auto iter = CScraperManifest::mapManifest.find(manifest_hash);

                // The manifests were binned under an earlier hold of cs_mapManifest. Another thread can have deleted
                // this one since.
                if (iter == CScraperManifest::mapManifest.end()) {
                    continue;
                }

                const CScraperManifest& manifest = *iter->second;

                LOCK(manifest.cs_manifest);

                const std::optional<uint256> built_from = ConvergenceBuiltFrom(manifest);

                if (!built_from) {
                    _log(logattribute::WARNING, __func__,
                         "Manifest " + manifest_hash.GetHex() + " of scraper " + scraper_id
                         + " is in no agreement: content hash " + manifest.nContentHash.GetHex() + ".");

                    continue;
                }

                built_from_by_time.emplace(hashes_by_time.first, *built_from);

                ManifestAgreement& agreement = agreements_by_built_from[*built_from];

                agreement.m_content_hash = manifest.nContentHash;

                // An agreement holds one manifest of a scraper. The manifests of a scraper are binned in descending
                // order of time, so the one kept is the latest.
                agreement.m_manifests.emplace(scraper_id, manifest_hash);
            }
        }
    }

    std::vector<ManifestAgreement> agreements;

    // Walk the times, latest first. Each agreement is taken at the time of its latest manifest.
    for (const auto& by_time : built_from_by_time) {
        const auto iter = agreements_by_built_from.find(by_time.second);

        if (iter == agreements_by_built_from.end()) {
            continue;
        }

        if (iter->second.m_manifests.size() >= supermajority) {
            agreements.push_back(std::move(iter->second));
        }

        agreements_by_built_from.erase(iter);
    }

    return agreements;
}

// ------------------------------------ These are out parameters.
bool ScraperConstructConvergedManifest(const GRC::WhitelistSnapshot& projectWhitelist,
                                       ConvergedManifest& StructConvergedManifest,
                                       uint64_t& manifest_generation,
                                       const int height)
{
    bool bConvergenceSuccessful = false;

    // Call ScraperDeleteCScraperManifests() to ensure we have culled old manifests. This will
    // return a map of manifests binned by Scraper after the culling.
    mmCSManifestsBinnedByScraper mMapCSManifestsBinnedByScraper
            = ScraperCullAndBinCScraperManifests(manifest_generation);

    // The denominator for the supermajority is the LOCALLY OBSERVED scraper
    // count -- how many scrapers this node actually holds manifests from -- and
    // that is correct by design, not an approximation to be tightened.
    //
    // Using the on-chain authorized scraper count instead would stall superblock
    // production network wide whenever an authorized scraper is merely offline,
    // which is routine: deauthorization is a manual governance action, so an
    // idle or failed scraper stays authorized indefinitely. Measuring who is
    // actually publishing is what keeps convergence possible in that state.
    //
    // This is also why manifest ingest must not be gated on sync state (see the
    // ScraperOutOfSync branch in CScraperManifest::UnserializeCheck): a partial
    // manifest set reaching housekeeping would shrink this denominator and let a
    // minority view self-converge.
    unsigned int nScraperCount = mMapCSManifestsBinnedByScraper.size();

    _log(logattribute::INFO, "ScraperConstructConvergedManifest",
         "Number of Scrapers with manifests = " + ToString(nScraperCount));

    // The manifest that the convergence is built from.
    uint256 nConvergedManifestHash;

    if (IsV15Enabled(height))
    {
        const std::vector<ManifestAgreement> agreements = ManifestsAgreedBySupermajority(mMapCSManifestsBinnedByScraper);

        // The convergence is built from the latest agreement. Each manifest of an agreement gives the same
        // convergence, and the one taken is that of the first scraper.
        if (!agreements.empty())
        {
            const ManifestAgreement& agreement = agreements.front();

            nConvergedManifestHash = agreement.m_manifests.begin()->second;

            _log(logattribute::INFO, "ScraperConstructConvergedManifest",
                 "Found convergence on manifest " + nConvergedManifestHash.GetHex()
                 + " with " + ToString(agreement.m_manifests.size()) + " scrapers out of " + ToString(nScraperCount)
                 + " agreeing.");

            _log(logattribute::INFO, "ScraperConstructConvergedManifest",
                 "Content hash " + agreement.m_content_hash.GetHex());

            // Record included scrapers in convergence.
            StructConvergedManifest.mIncludedScraperManifests = agreement.m_manifests;

            bConvergenceSuccessful = true;
        }
    }
    else
    {
        // Do a map for unique manifest times ordered by descending time then content hash.
        std::multimap<int64_t, uint256, std::greater<int64_t>> mManifestsBinnedByTime;
        // and also by content hash, then scraperID and manifest (not content) hash.
        std::multimap<uint256, std::pair<ScraperID, uint256>> mManifestsBinnedbyContent;
        std::multimap<uint256, std::pair<ScraperID, uint256>>::iterator convergence;

        for (const auto& iter : mMapCSManifestsBinnedByScraper)
        {
            // iter.second is the mCSManifest
            for (const auto& iter_inner : iter.second)
            {
                // Insert into mManifestsBinnedByTime multimap. Iter_inner.first is the manifest time,
                // iter_inner.second.second is the manifest CONTENT hash.
                mManifestsBinnedByTime.insert(std::make_pair(iter_inner.first, iter_inner.second.second));

                // Even though this is a multimap on purpose because we are going to count occurrences of the same key,
                // We need to prevent the insertion of a second entry with the same content from the same scraper. This
                // could otherwise happen if a scraper is shutdown and restarted, and it publishes a new manifest
                // before it receives manifests from the other nodes (including its own prior manifests).
                // ------------------------------------------------  manifest CONTENT hash
                auto range = mManifestsBinnedbyContent.equal_range(iter_inner.second.second);
                bool bAlreadyExists = false;
                for (auto iter3 = range.first; iter3 != range.second; ++iter3)
                {
                    // ---- ScraperID ------ Candidate scraperID to insert
                    if (iter3->second.first == iter.first)
                        bAlreadyExists = true;
                }

                if (!bAlreadyExists)
                {
                    // Insert into mManifestsBinnedbyContent ------------- content hash --------------------- ScraperID ------ manifest hash.
                    mManifestsBinnedbyContent.insert(std::make_pair(iter_inner.second.second, std::make_pair(iter.first, iter_inner.second.first)));
                    _log(logattribute::INFO, "ScraperConstructConvergedManifest", "mManifestsBinnedbyContent insert, timestamp "
                                      + DateTimeStrFormat("%x %H:%M:%S", iter_inner.first)
                                      + ", content hash "+ iter_inner.second.second.GetHex()
                                      + ", scraper ID " + iter.first
                                      + ", manifest hash " + iter_inner.second.first.GetHex());
                }
            }
        }

        // Walk the time map (backwards in time because the sort order is descending), and select the first
        // manifest content hash that meets the convergence rule.
        for (const auto& iter : mManifestsBinnedByTime)
        {
            // Notice the below is NOT using the time. We switch to the content only. The time is only used to make sure
            // we test the convergence of the manifests in time order, but once a content hash is selected based on the time,
            // only the content hash is used to count occurrences in the multimap, because the times for the same
            // content hash manifest will be different across different scrapers.
            unsigned int nIdenticalContentManifestCount = mManifestsBinnedbyContent.count(iter.second);
            if (nIdenticalContentManifestCount >= NumScrapersForSupermajority(nScraperCount))
            {
                // Find the first one of equivalent content manifests.
                convergence = mManifestsBinnedbyContent.find(iter.second);

                _log(logattribute::INFO, "ScraperConstructConvergedManifest",
                     "Found convergence on manifest " + convergence->second.second.GetHex()
                     + " at " + DateTimeStrFormat("%x %H:%M:%S",  iter.first)
                     + " with " + ToString(nIdenticalContentManifestCount) + " scrapers out of " + ToString(nScraperCount)
                     + " agreeing.");

                _log(logattribute::INFO, "ScraperConstructConvergedManifest", "Content hash " + iter.second.GetHex());

                auto ConvergenceRange = mManifestsBinnedbyContent.equal_range(iter.second);

                // Record included scrapers in convergence.
                for (auto iter2 = ConvergenceRange.first; iter2 != ConvergenceRange.second; ++iter2)
                {
                    // -------------------------------------------------  ScraperID ------------ manifest hash
                    StructConvergedManifest.mIncludedScraperManifests[iter2->second.first] = iter2->second.second;
                }

                nConvergedManifestHash = convergence->second.second;

                bConvergenceSuccessful = true;

                // Note this break is VERY important, it prevents considering essentially the same manifest that meets
                // convergence multiple times.
                break;
            }
        }
    }

    if (bConvergenceSuccessful)
    {
        // Record scrapers that are not part of the convergence by iterating through the top level of the double map
        // (which is keyed by ScraperID)
        for (const auto& iScraper : mMapCSManifestsBinnedByScraper)
        {
            // If the scraper is not found in the mIncludedScraperManifests, then it was not part of the convergence.
            if (StructConvergedManifest.mIncludedScraperManifests.find(iScraper.first) ==
                    StructConvergedManifest.mIncludedScraperManifests.end())
            {
                StructConvergedManifest.vExcludedScrapers.push_back(iScraper.first);
                _log(logattribute::INFO, "ScraperConstructConvergedManifest", "Scraper "
                     + iScraper.first + " not in convergence.");
            }
            else
            {
                StructConvergedManifest.vIncludedScrapers.push_back(iScraper.first);
                // Scraper was in the convergence.
                _log(logattribute::INFO, "ScraperConstructConvergedManifest", "Scraper "
                     + iScraper.first + " in convergence.");
            }
        }

        AppCacheSection mScrapers = GetScrapersCache();

        for (const auto& iScraper : mScrapers)
        {
            // Only include scrapers enabled in protocol.

            if (iScraper.second.value == "true" || iScraper.second.value == "1")
            {
                if (std::find(std::begin(StructConvergedManifest.vExcludedScrapers),
                              std::end(StructConvergedManifest.vExcludedScrapers),
                              iScraper.first) == std::end(StructConvergedManifest.vExcludedScrapers)
                    && std::find(std::begin(StructConvergedManifest.vIncludedScrapers),
                                 std::end(StructConvergedManifest.vIncludedScrapers),
                                 iScraper.first) == std::end(StructConvergedManifest.vIncludedScrapers))
                {
                     StructConvergedManifest.vScrapersNotPublishing.push_back(iScraper.first);
                     _log(logattribute::INFO, "ScraperConstructConvergedManifest",
                          "Scraper " + iScraper.first + " authorized but not publishing.");
                }
            }
        }
    }

    if (bConvergenceSuccessful)
    {
        LOCK(CScraperManifest::cs_mapManifest);

        // Select agreed upon (converged) CScraper manifest based on converged hash.
        auto pair = CScraperManifest::mapManifest.find(nConvergedManifestHash);

        if (pair == CScraperManifest::mapManifest.end())
        {
            // The manifests were binned under an earlier hold of cs_mapManifest. Another thread (a cull, the
            // unauthorized-manifest sweep, or the deletecscrapermanifest RPC) can have deleted this one since.
            bConvergenceSuccessful = false;
            _log(logattribute::WARNING, "ScraperConstructConvergedManifest",
                 "Selected converged manifest " + nConvergedManifestHash.GetHex()
                 + " is no longer in the manifest map.");
        }
        // Fill out the ConvergedManifest structure. Note this assumes one-to-one part to project statistics BLOB. Needs to
        // be fixed for more than one part per BLOB. This is easy in this case, because it is all from/referring to one
        // manifest.
        else if (!StructConvergedManifest(pair->second))
        {
            bConvergenceSuccessful = false;
            _log(logattribute::ERR, "ScraperConstructConvergedManifest",
                 "Selected Converged Manifest content hash check failed!");
            // Reinitialize StructConvergedManifest
            StructConvergedManifest = {};
        }
        else // Content matches so we have a confirmed convergence.
        {
            if (StructConvergedManifest.ConvergedManifestPartPtrsMap.find("BeaconList")
                    == StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
            {
                _log(logattribute::WARNING, "ScraperConstructConvergedManifest",
                     "BeaconList was not found in the converged manifests from the scrapers. \n"
                     "Falling back to attempt convergence by project.");

                bConvergenceSuccessful = false;

                // Since we are falling back to project level and discarding this convergence, no need to process any
                // more if BeaconList is missing.
            } else {
                // Determine if there is an excluded project. If so, set convergence back to false and drop back to project level
                // to try and recover project by project.
                for (const auto& iProjects : projectWhitelist)
                {
                    // If project is greylisted, push project name to greylist vector.
                    if (iProjects.m_status == GRC::ProjectEntryStatus::MAN_GREYLISTED
                            || iProjects.m_status == GRC::ProjectEntryStatus::AUTO_GREYLISTED) {
                        StructConvergedManifest.vGreylistedProjects.push_back(std::make_pair(iProjects.m_name,
                                                                                             iProjects.m_status.Value()));
                    }

                    if (StructConvergedManifest.ConvergedManifestPartPtrsMap.find(iProjects.m_name)
                            == StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
                    {
                        _log(logattribute::WARNING, "ScraperConstructConvergedManifest", "Project "
                             + iProjects.m_name
                             + " was excluded because the converged manifests from the scrapers all excluded the project. \n"
                             + "Falling back to attempt convergence by project to try and recover excluded project.");

                        bConvergenceSuccessful = false;

                        // Since we are falling back to project level and discarding this convergence, no need to process any
                        // more once one missed project is found.
                        break;
                    }
                }
            }
        }
    }

    if (!bConvergenceSuccessful)
    {
        _log(logattribute::INFO, "ScraperConstructConvergedManifest", "No convergence on manifests by content at the manifest level.");

        // Reinitialize StructConvergedManifest
        StructConvergedManifest = {};

        // Try to form a convergence by project objects (parts)...
        bConvergenceSuccessful = ScraperConstructConvergedManifestByProject(projectWhitelist, mMapCSManifestsBinnedByScraper,
                                                                            StructConvergedManifest);

        // If we have reached here. All attempts at convergence have failed. Reinitialize StructConvergedManifest to
        // eliminate stale or partially filled-in data.
        if (!bConvergenceSuccessful)
            StructConvergedManifest = {};
    }

    // Signal UI of the status of convergence attempt.
    if (bConvergenceSuccessful)
        uiInterface.NotifyScraperEvent(scrapereventtypes::Convergence, CT_NEW, {});
    else
        uiInterface.NotifyScraperEvent(scrapereventtypes::Convergence, CT_DELETED, {});

    return bConvergenceSuccessful;
}

// Subordinate function to ScraperConstructConvergedManifest to try to find a convergence at the Project (part) level
// if there is no convergence at the manifest level.
// ------------------------------------------------------------------------ In ------------------------------------------------- Out
bool ScraperConstructConvergedManifestByProject(const WhitelistSnapshot& projectWhitelist,
                                                mmCSManifestsBinnedByScraper& mMapCSManifestsBinnedByScraper, ConvergedManifest& StructConvergedManifest)
{
    bool bConvergenceSuccessful = false;

    CDataStream ss(SER_NETWORK,1);
    uint256 nConvergedConsensusBlock;
    int64_t nConvergedConsensusTime = 0;
    uint256 nManifestHashForConvergedBeaconList;

    // Holds every manifest this pass reads. Another thread can delete a manifest from mapManifest after it was binned;
    // holding it keeps the object, and so the parts it references, alive. This function keeps raw pointers to those
    // parts until the converged manifest takes its own references to them.
    std::set<CScraperManifest_shared_ptr> setPinnedManifests;

    StructConvergedManifest.CScraperConvergedManifest_ptr = std::shared_ptr<CScraperManifest>(new CScraperManifest);

    // We are going to do this for each project in the whitelist.
    unsigned int iCountSuccessfulConvergedProjects = 0;
    unsigned int nScraperCount = mMapCSManifestsBinnedByScraper.size();

    _log(logattribute::INFO, __func__, "Number of projects in the whitelist = " + ToString(projectWhitelist.size()));
    _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject",
         "Number of Scrapers with manifests = " + ToString(nScraperCount));

    for (const auto& iWhitelistProject : projectWhitelist)
    {
        // If project is greylisted, push project name to greylist vector for later use.
        if (iWhitelistProject.m_status == GRC::ProjectEntryStatus::MAN_GREYLISTED
                ||iWhitelistProject.m_status == GRC::ProjectEntryStatus::AUTO_GREYLISTED) {
            StructConvergedManifest.vGreylistedProjects.push_back(std::make_pair(iWhitelistProject.m_name,
                                                                                 iWhitelistProject.m_status.Value()));
        }

        // Do a map for unique ProjectObject times ordered by descending time then content hash. Note that for Project
        // Objects (Parts), the content hash is the object hash. We also need the consensus block here, because we are
        // "composing" the manifest by parts, so we will need to choose the latest consensus block by manifest time. This
        // will occur naturally below if tracked in this manner. We will also want the BeaconList from the associated
        // manifest.
        // ------ manifest time --- object hash - consensus block hash - manifest hash.
        std::multimap<int64_t, std::tuple<uint256, uint256, uint256>, std::greater<int64_t>> mProjectObjectsBinnedByTime;
        // and also by project object (content) hash, then scraperID and project.
        std::multimap<uint256, std::pair<ScraperID, std::string>> mProjectObjectsBinnedbyContent;
        std::multimap<uint256, std::pair<ScraperID, std::string>>::iterator ProjectConvergence;

        {
            LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

            // For the selected project in the whitelist, walk each scraper.
            for (const auto& iter : mMapCSManifestsBinnedByScraper)
            {
                // iter.second is the mCSManifest. Walk each manifest in each scraper.
                for (const auto& iter_inner : iter.second)
                {
                    // This is the referenced CScraperManifest hash
                    uint256 nCSManifestHash = iter_inner.second.first;

                    // Select manifest based on provided hash.
                    auto pair = CScraperManifest::mapManifest.find(nCSManifestHash);

                    // The manifests were binned under an earlier hold of cs_mapManifest. Another thread can have
                    // deleted this one since. Skip it; the project can still converge on the manifests that remain.
                    if (pair == CScraperManifest::mapManifest.end())
                    {
                        _log(logattribute::WARNING, "ScraperConstructConvergedManifestByProject",
                             "Manifest " + nCSManifestHash.GetHex() + " from scraper " + iter.first
                             + " is no longer in the manifest map. Skipping it for project "
                             + iWhitelistProject.m_name + ".");
                        continue;
                    }

                    CScraperManifest_shared_ptr manifest = pair->second;
                    setPinnedManifests.insert(manifest);

                    LOCK(manifest->cs_manifest);

                    // Find the part number in the manifest that corresponds to the whitelisted project.
                    // Once we find a part that corresponds to the selected project in the given manifest, then break,
                    // because there can only be one part in a manifest corresponding to a given project.
                    int nPart = -1;
                    int64_t nProjectObjectTime = 0;
                    uint256 nProjectObjectHash;
                    for (const auto& vectoriter : manifest->projects)
                    {
                        if (vectoriter.project == iWhitelistProject.m_name)
                        {
                            nPart = vectoriter.part1;
                            nProjectObjectTime = vectoriter.LastModified;
                            break;
                        }
                    }

                    // Part -1 means not found, Part 0 is the beacon list, so needs to be greater than zero.
                    if (nPart > 0)
                    {
                        // Get the hash of the part referenced in the manifest.
                        nProjectObjectHash = manifest->vParts[nPart]->hash;

                        // Insert into mManifestsBinnedByTime multimap.
                        mProjectObjectsBinnedByTime.insert(std::make_pair(nProjectObjectTime,
                                                                          std::make_tuple(nProjectObjectHash,
                                                                                          manifest->ConsensusBlock,
                                                                                          *manifest->phash)));

                        // Even though this is a multimap on purpose because we are going to count occurrences of the same
                        // key, We need to prevent the insertion of a second entry with the same content from the same
                        // scraper. This is even more true here at the part level than at the manifest level, because if
                        // both SCRAPER_CMANIFEST_RETAIN_NONCURRENT and SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES are
                        // true, then there can be many references to the same part by different manifests of the same
                        // scraper in addition to across scrapers.
                        auto range = mProjectObjectsBinnedbyContent.equal_range(nProjectObjectHash);
                        bool bAlreadyExists = false;
                        for (auto iter3 = range.first; iter3 != range.second; ++iter3)
                        {
                            // ---- ScraperID ------ Candidate scraperID to insert
                            if (iter3->second.first == iter.first)
                                bAlreadyExists = true;
                        }

                        if (!bAlreadyExists)
                        {
                            // Insert into mProjectObjectsBinnedbyContent -------- content hash ------------------- ScraperID -------- Project.
                            mProjectObjectsBinnedbyContent.insert(std::make_pair(nProjectObjectHash, std::make_pair(iter.first, iWhitelistProject.m_name)));
                            _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject",
                                 "mProjectObjectsBinnedbyContent insert, timestamp "
                                 + DateTimeStrFormat("%x %H:%M:%S", manifest->nTime)
                                 + ", content hash "+ nProjectObjectHash.GetHex()
                                 + ", scraper ID " + iter.first
                                 + ", project " + iWhitelistProject.m_name
                                 + ", manifest hash " + nCSManifestHash.GetHex());
                        }
                    }
                }
            }
        }

        // Walk the time map (backwards in time because the sort order is descending), and select the first
        // Project Part (Object) content hash that meets the convergence rule.
        for (const auto& iter : mProjectObjectsBinnedByTime)
        {
            // Notice the below is NOT using the time. We switch to the content only. The time is only used to make sure
            // we test the convergence of the project objects in time order, but once a content hash is selected based on
            // the time, only the content hash is used to count occurrences in the multimap, because the times for the same
            // project object (part hash) will be different across different manifests and different scrapers.
            unsigned int nIdenticalContentManifestCount = mProjectObjectsBinnedbyContent.count(std::get<0>(iter.second));
            if (nIdenticalContentManifestCount >= NumScrapersForSupermajority(nScraperCount))
            {
                // Find the first one of equivalent parts ------------------ by object hash.
                ProjectConvergence = mProjectObjectsBinnedbyContent.find(std::get<0>(iter.second));

                _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject",
                     "Found convergence on project object " + ProjectConvergence->first.GetHex()
                     + " for project " + iWhitelistProject.m_name
                     + " with " + ToString(nIdenticalContentManifestCount) + " scrapers out of " + ToString(nScraperCount)
                     + " agreeing.");

                // Get the actual part ----------------- by object hash.

                std::map<uint256, CSplitBlob::CPart>::iterator iPart;
                bool bPartFound = false;
                {
                    LOCK(CSplitBlob::cs_mapParts);

                    iPart = CSplitBlob::mapParts.find(std::get<0>(iter.second));
                    bPartFound = iPart != CSplitBlob::mapParts.end();
                }

                // The manifest the part was binned from is held in setPinnedManifests, which keeps the part in
                // mapParts. Check anyway rather than use end().
                if (!bPartFound)
                {
                    _log(logattribute::WARNING, "ScraperConstructConvergedManifestByProject",
                         "Selected converged project object " + std::get<0>(iter.second).GetHex()
                         + " for project " + iWhitelistProject.m_name + " is no longer in the part map.");
                    break;
                }

                uint256 nContentHashCheck = Hash(iPart->second.data);

                if (nContentHashCheck != iPart->first)
                {
                    _log(logattribute::ERR, "ScraperConstructConvergedManifestByProject",
                         "Selected Converged Project Object content hash check failed! nContentHashCheck = "
                         + nContentHashCheck.GetHex() + " and nContentHash = " + iPart->first.GetHex());
                    break;
                }

                auto ProjectConvergenceRange = mProjectObjectsBinnedbyContent.equal_range(std::get<0>(iter.second));

                // Record included scrapers included for the project level convergence keyed by project and the reverse.
                // A multimap is convenient here for both.
                for (auto iter2 = ProjectConvergenceRange.first; iter2 != ProjectConvergenceRange.second; ++iter2)
                {
                    // ------------------------------------------------------------------------- project -------------- ScraperID.
                    StructConvergedManifest.mIncludedScrapersbyProject.insert(std::make_pair(iter2->second.second, iter2->second.first));
                    // ------------------------------------------------------------------------ ScraperID -------------- project.
                    StructConvergedManifest.mIncludedProjectsbyScraper.insert(std::make_pair(iter2->second.first, iter2->second.second));
                }

                // Put Project Object (Part) in StructConvergedManifest keyed by project.
                StructConvergedManifest.ConvergedManifestPartPtrsMap.insert(std::make_pair(iWhitelistProject.m_name,
                                                                                           &(iPart->second)));

                // If the indirectly referenced manifest has a consensus time that is greater than already recorded, replace
                // with that time, and also change the consensus block to the referred to consensus block. (Note that this
                // is scoped at even above the individual project level, so the result after iterating through all projects
                // will be the latest manifest time and consensus block that corresponds to any of the parts that meet
                // convergence.) We will also get the manifest hash too, so we can retrieve the associated BeaconList
                // that was used.
                if (iter.first > nConvergedConsensusTime)
                {
                    nConvergedConsensusTime = iter.first;
                    nConvergedConsensusBlock = std::get<1>(iter.second);
                    nManifestHashForConvergedBeaconList = std::get<2>(iter.second);
                }

                iCountSuccessfulConvergedProjects++;

                // Note this break is VERY important, it prevents considering essentially the same project object that meets
                // convergence multiple times.
                break;
            }
        }
    } // projectWhitelist for loop

    _log(logattribute::INFO, __func__, "StructConvergedManifest.ConvergedManifestPartPtrsMap.size() = "
        + ToString(StructConvergedManifest.ConvergedManifestPartPtrsMap.size()));

    // If we meet the rule of CONVERGENCE_BY_PROJECT_RATIO, then proceed to fill out the rest of the map. Note that the greylisted
    // projects are excluded from the count in the denominator as it is not expected to necessarily achieve convergence on those.
    //
    // With every whitelisted project greylisted the denominator is zero. The ratio is then the value the division gave:
    // +infinity if any project converged, which meets any ratio, and NaN if none did, which meets none. It is spelled
    // out so the comparison sees exactly what it always did without dividing by zero.
    const size_t projects_expected = projectWhitelist.size() - StructConvergedManifest.vGreylistedProjects.size();
    const double converged_project_ratio = projects_expected > 0
        ? (double)iCountSuccessfulConvergedProjects / (double)projects_expected
        : (iCountSuccessfulConvergedProjects > 0 ? std::numeric_limits<double>::infinity()
                                                 : std::numeric_limits<double>::quiet_NaN());

    if (converged_project_ratio >= CONVERGENCE_BY_PROJECT_RATIO.load())
    {
        AppCacheSection mScrapers = GetScrapersCache();

        // Fill out the rest of the ConvergedManifest structure. Note this assumes one-to-one part to project statistics
        // BLOB. Needs to be fixed for more than one part per BLOB. This is easy in this case, because it is all
        // from/referring to one manifest.

        // Lets use the BeaconList from the manifest referred to by nManifestHashForConvergedBeaconList. Technically there
        // is no exact answer to the BeaconList that should be used in the convergence when putting it together at the
        // individual part level, because each project part could have used a different BeaconList (subject to the consensus
        // ladder). It makes sense to use the "newest" one that is associated with a manifest that has the newest part
        // associated with a successful part (project) level convergence.

        LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

        // Select manifest based on provided hash.
        auto pair = CScraperManifest::mapManifest.find(nManifestHashForConvergedBeaconList);

        // Bail if the manifest is not in the map. Another thread can have deleted it since the manifests were binned
        // under an earlier hold of cs_mapManifest, and the hash is null if no converged project set it, for example
        // when none converged under a CONVERGENCE_BY_PROJECT_RATIO of zero or less.
        if (pair == CScraperManifest::mapManifest.end())
        {
            _log(logattribute::WARNING, "ScraperConstructConvergedManifestByProject",
                 "BeaconList manifest " + nManifestHashForConvergedBeaconList.GetHex()
                 + " is not in the manifest map.");

            bConvergenceSuccessful = false;
        }
        else
        {
            CScraperManifest_shared_ptr manifest = pair->second;

            LOCK(manifest->cs_manifest);

            // Bail if BeaconList is empty.
            if (manifest->vParts[0]->data.size() == 0)
            {
                _log(logattribute::WARNING, "ScraperConstructConvergedManifestByProject",
                     "BeaconList was not found in the converged manifests from the scrapers.");

                bConvergenceSuccessful = false;
            }
            else
            {
                // The vParts[0] is always the BeaconList.
                StructConvergedManifest.ConvergedManifestPartPtrsMap.insert(std::make_pair("BeaconList", manifest->vParts[0]));

                // Also include the VerifiedBeaconList, ProjectsAllCpidTotalCredits, and ProjectPublicKeys
                // "projects" if present in the parts.
                for (const auto& iter : manifest->projects)
                {
                    // The normal (active) beacon list is always part 0, so skip part 0 for this loop.
                    if (iter.part1 == 0) {
                        continue;
                    }

                    if (IsManifestPseudoProject(iter.project)) {
                        StructConvergedManifest.ConvergedManifestPartPtrsMap.insert(std::make_pair(iter.project,
                                                                                                   manifest->vParts[iter.part1]));
                    }
                }

                _log(logattribute::INFO, __func__,
                     "After BeaconList, VerifiedBeacons, ProjectsAllCpidTotalCredits, and ProjectPublicKeys insert "
                     "StructConvergedManifest.ConvergedManifestPartPtrsMap.size() = "
                     + ToString(StructConvergedManifest.ConvergedManifestPartPtrsMap.size()));

                StructConvergedManifest.ConsensusBlock = nConvergedConsensusBlock;

                // At this point all of the projects that meet convergence rules, along with the
                // BeaconList and the VerfiedBeacons are now in the ConvergedManifestPartPtrsMap.
                // We also need to populate them into the underlying CScraperConvergedManifest, because
                // that manifest will hold the references to the part pointers to ensure they don't disappear
                // until the converged manifest is removed from the global cache. Note that the projects vector
                // of project dentrys is not filled out, because it is actually not used in this context.

                // The BeaconList is element 0, do that first.
                {
                    LOCK(StructConvergedManifest.CScraperConvergedManifest_ptr->cs_manifest);

                    auto iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("BeaconList");

                    StructConvergedManifest.CScraperConvergedManifest_ptr->addPart(iter->second->hash);

                    iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("VerifiedBeacons");

                    if (iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
                    {
                        StructConvergedManifest.CScraperConvergedManifest_ptr->addPart(iter->second->hash);
                    }

                    iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("ProjectsAllCpidTotalCredits");

                    if (iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
                    {
                        StructConvergedManifest.CScraperConvergedManifest_ptr->addPart(iter->second->hash);
                    }

                    iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("ProjectPublicKeys");

                    if (iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
                    {
                        StructConvergedManifest.CScraperConvergedManifest_ptr->addPart(iter->second->hash);
                    }

                    // Now the rest of the projects (parts).

                    for (iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.begin();
                         iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end(); ++iter)
                    {
                        if (iter->first != "BeaconList" && !IsManifestPseudoProject(iter->first))
                        {
                            StructConvergedManifest.CScraperConvergedManifest_ptr->addPart(iter->second->hash);
                        }
                    }
                }

                StructConvergedManifest.ComputeConvergedContentHash();

                StructConvergedManifest.timestamp = GetAdjustedTime();
                StructConvergedManifest.bByParts = true;

                bConvergenceSuccessful = true;

                _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject", "Successful convergence by project: "
                     + ToString(iCountSuccessfulConvergedProjects) + " out of " + ToString(projectWhitelist.size())
                     + " projects at "
                     + DateTimeStrFormat("%x %H:%M:%S",  StructConvergedManifest.timestamp));

                // Fill out the excluded projects vector and the included scraper count (by project) map
                for (const auto& iProjects : projectWhitelist)
                {
                    if (StructConvergedManifest.ConvergedManifestPartPtrsMap.find(iProjects.m_name)
                            == StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
                    {
                        // Project in whitelist was not in the map, so it goes in the exclusion vector.
                        StructConvergedManifest.vExcludedProjects.push_back(iProjects.m_name);
                        _log(logattribute::WARNING, "ScraperConstructConvergedManifestByProject", "Project "
                             + iProjects.m_name
                             + " was excluded because there was no convergence from the scrapers for"
                               " this project at the project level.");

                        continue;
                    }

                    unsigned int nScraperConvergenceCount =
                            StructConvergedManifest.mIncludedScrapersbyProject.count(iProjects.m_name);
                    StructConvergedManifest.mScraperConvergenceCountbyProject.insert(std::make_pair(iProjects.m_name,
                                                                                                    nScraperConvergenceCount));

                    _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject", "Project " + iProjects.m_name
                                      + ": " + ToString(nScraperConvergenceCount) + " scraper(s) converged");
                }

                // Fill out the included and excluded scraper vector for scrapers that did not participate in any project
                // level convergence.
                for (const auto& iScraper : mMapCSManifestsBinnedByScraper)
                {
                    if (StructConvergedManifest.mIncludedProjectsbyScraper.count(iScraper.first))
                    {
                        StructConvergedManifest.vIncludedScrapers.push_back(iScraper.first);
                        _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject", "Scraper "
                                          + iScraper.first
                                          + " was included in one or more project level convergences.");
                    }
                    else
                    {
                        StructConvergedManifest.vExcludedScrapers.push_back(iScraper.first);
                        _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject", "Scraper "
                             + iScraper.first
                             + " was excluded because it was not included in any project level convergence.");
                    }
                }

                for (const auto& iScraper : mScrapers)
                {
                    // Only include scrapers enabled in protocol.
                    if (iScraper.second.value == "true" || iScraper.second.value == "1")
                    {
                        if (std::find(std::begin(StructConvergedManifest.vExcludedScrapers),
                                      std::end(StructConvergedManifest.vExcludedScrapers),
                                      iScraper.first) == std::end(StructConvergedManifest.vExcludedScrapers)
                            && std::find(std::begin(StructConvergedManifest.vIncludedScrapers),
                                         std::end(StructConvergedManifest.vIncludedScrapers),
                                         iScraper.first) == std::end(StructConvergedManifest.vIncludedScrapers))
                        {
                             StructConvergedManifest.vScrapersNotPublishing.push_back(iScraper.first);
                             _log(logattribute::INFO, "ScraperConstructConvergedManifesByProject",
                                  "Scraper " + iScraper.first + " authorized but not publishing.");
                        }
                    }
                }
            }
        }
    }

    if (!bConvergenceSuccessful)
    {
        // Reinitialize StructConvergedManifest.
        StructConvergedManifest = {};

        _log(logattribute::INFO, "ScraperConstructConvergedManifestByProject", "No convergence on manifests by projects.");
    }

    return bConvergenceSuccessful;
}

mmCSManifestsBinnedByScraper BinCScraperManifestsByScraper() EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    mmCSManifestsBinnedByScraper mMapCSManifestsBinnedByScraper;

    // Make use of the ordered element feature of above map to bin by scraper and then order by manifest time.
    for (auto iter = CScraperManifest::mapManifest.begin(); iter != CScraperManifest::mapManifest.end(); ++iter)
    {
        CScraperManifest_shared_ptr manifest = iter->second;

        std::string sManifestName;
        int64_t nTime = 0;
        uint256 nHash;
        uint256 nContentHash;
        {
            LOCK(manifest->cs_manifest);

            // Do not consider manifests that do not have all of their parts.
            if (!manifest->isComplete()) continue;

            sManifestName = manifest->sCManifestName;
            nTime = manifest->nTime;
            nHash = *manifest->phash;
            nContentHash = manifest->nContentHash;
        }

        mCSManifest mManifestInner;

        auto BinIter = mMapCSManifestsBinnedByScraper.find(sManifestName);

        // No scraper bin yet - so new insert.
        if (BinIter == mMapCSManifestsBinnedByScraper.end())
        {
            mManifestInner.insert(std::make_pair(nTime, std::make_pair(nHash, nContentHash)));
            mMapCSManifestsBinnedByScraper.insert(std::make_pair(sManifestName, mManifestInner));
        }
        else
        {
            mManifestInner = BinIter->second;
            mManifestInner.insert(std::make_pair(nTime, std::make_pair(nHash, nContentHash)));
            std::swap(mManifestInner, BinIter->second);
        }
    }

    return mMapCSManifestsBinnedByScraper;
}

mmCSManifestsBinnedByScraper ScraperCullAndBinCScraperManifests()
{
    uint64_t manifest_generation = 0;

    return ScraperCullAndBinCScraperManifests(manifest_generation);
}

mmCSManifestsBinnedByScraper ScraperCullAndBinCScraperManifests(uint64_t& manifest_generation)
{
    // Apply the SCRAPER_CMANIFEST_RETAIN_NONCURRENT bool and if false delete any existing
    // CScraperManifests other than the current one for each scraper.

    _log(logattribute::INFO, "ScraperDeleteCScraperManifests", "Deleting old CScraperManifests.");

    auto scraper_cmanifest_retention_time = []() { LOCK(cs_ScraperGlobals); return SCRAPER_CMANIFEST_RETENTION_TIME; };

    // First check for unauthorized manifests just in case a scraper has been deauthorized.
    // This is only done if in sync.
    if (!ScraperOutOfSync())
    {
        unsigned int nDeleted = ScraperDeleteUnauthorizedCScraperManifests();
        if (nDeleted)
        {
            _log(logattribute::WARNING, "ScraperDeleteCScraperManifests",
                           "Deleted " + ToString(nDeleted) + " unauthorized manifests.");
        }
    }

    LOCK(CScraperManifest::cs_mapManifest);

    // Bin by scraper and order by manifest time within scraper bin.
    mmCSManifestsBinnedByScraper mMapCSManifestsBinnedByScraper = BinCScraperManifestsByScraper();

    _log(logattribute::INFO, "ScraperDeleteCScraperManifests",
         "mMapCSManifestsBinnedByScraper size = " + ToString(mMapCSManifestsBinnedByScraper.size()));

    if (!SCRAPER_CMANIFEST_RETAIN_NONCURRENT.load())
    {
        // For each scraper, delete every manifest EXCEPT the latest.
        for (auto iter = mMapCSManifestsBinnedByScraper.begin(); iter != mMapCSManifestsBinnedByScraper.end(); ++iter)
        {
            mCSManifest mManifestInner = iter->second;

            _log(logattribute::INFO, "ScraperDeleteCScraperManifests",
                 "mManifestInner size = " + ToString(mManifestInner.size()) +
                 " for " + iter->first + " scraper");

            // This preserves the LATEST CScraperManifest entry for the given scraper, because the inner map is in
            // descending order, and the first element is therefore the LATEST, and is skipped.
            for (auto iter_inner = ++mManifestInner.begin(); iter_inner != mManifestInner.end(); ++iter_inner)
            {

                _log(logattribute::INFO, "ScraperDeleteCScraperManifests",
                     "Deleting non-current manifest " + iter_inner->second.first.GetHex()
                     + " from scraper source " + iter->first);

                // Delete from CScraperManifest map
                CScraperManifest::DeleteManifest(iter_inner->second.first);
            }
        }
    }

    // If any CScraperManifest has exceeded SCRAPER_CMANIFEST_RETENTION_TIME, then delete.
    for (auto iter = CScraperManifest::mapManifest.begin(); iter != CScraperManifest::mapManifest.end(); )
    {
        CScraperManifest_shared_ptr manifest = iter->second;

        // The manifest's time is copied out here. cs_mapManifest stays held, so the iterator stays valid.
        const int64_t manifest_time = WITH_LOCK(manifest->cs_manifest, return manifest->nTime);

        if (GetAdjustedTime() - manifest_time > scraper_cmanifest_retention_time())
        {
            _log(logattribute::INFO, "ScraperDeleteCScraperManifests",
                 "Deleting old CScraperManifest with hash " + iter->first.GetHex());
            // Delete from CScraperManifest map
            iter = CScraperManifest::DeleteManifest(iter);
        }
        else
            ++iter;
    }

    // Also delete old entries that have exceeded retention time from the ConvergedScraperStatsCache. This follows
    // SCRAPER_CMANIFEST_RETENTION_TIME as well.
    {
        LOCK(cs_ConvergedScraperStatsCache);

        ConvergedScraperStatsCache.DeleteOldConvergenceFromPastConvergencesMap();
    }

    unsigned int nPendingDeleted = 0;

    _log(logattribute::INFO, "ScraperDeleteCScraperManifests", "Size of mapPendingDeletedManifest before delete = "
         + ToString(CScraperManifest::mapPendingDeletedManifest.size()));

    // Clear old CScraperManifests out of mapPendingDeletedManifest.
    nPendingDeleted = CScraperManifest::DeletePendingDeletedManifests();
    _log(logattribute::INFO, "ScraperDeleteCScraperManifests",
         "Permanently deleted " + ToString(nPendingDeleted) + " manifest(s) pending permanent deletion.");
    _log(logattribute::INFO, "ScraperDeleteCScraperManifests", "Size of mapPendingDeletedManifest = "
         + ToString(CScraperManifest::mapPendingDeletedManifest.size()));

    // The count is read after the deletions above, which add to it, and before the manifests are binned for the
    // caller. A manifest that is completed or deleted after it was passed over or binned below adds to the count
    // after this read, so the count no longer has this value.
    manifest_generation = CScraperManifest::nManifestGeneration.load();

    // Reload mMapCSManifestsBinnedByScraper after deletions. This is not particularly efficient, but the map is not
    // that large. (The lock on CScraperManifest::cs_mapManifest is still held from above.)
    mMapCSManifestsBinnedByScraper = BinCScraperManifestsByScraper();

    return mMapCSManifestsBinnedByScraper;
}

// ---------------------------------------------- In ---------------------------------------- Out
bool LoadBeaconListFromConvergedManifest(const ConvergedManifest& StructConvergedManifest, ScraperBeaconMap& mBeaconMap)
{
    // Find the beacon list.
    auto iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("BeaconList");

    // Bail if the beacon list is not found, or the part is zero size (missing referenced part)
    if (iter == StructConvergedManifest.ConvergedManifestPartPtrsMap.end() || iter->second->data.size() == 0)
    {
        return false;
    }

    boostio::basic_array_source<char> input_source((char*)&iter->second->data[0], iter->second->data.size());
    boostio::stream<boostio::basic_array_source<char>> ingzss(input_source);

    boostio::filtering_istream in;
    in.push(boostio::gzip_decompressor());
    in.push(ingzss);

    std::string line;

    int64_t ntimestamp;

    // Header -- throw away.
    std::getline(in, line);

    while (std::getline(in, line))
    {
        ScraperBeaconEntry LoadEntry;
        std::string key;

        std::vector<std::string> vline = split(line, ",");

        key = vline[0];

        std::istringstream sstimestamp(vline[1]);
        sstimestamp >> ntimestamp;
        LoadEntry.timestamp = ntimestamp;

        LoadEntry.value = vline[2];

        mBeaconMap[key] = LoadEntry;
    }

    _log(logattribute::INFO, "LoadBeaconListFromConvergedManifest",
         "mBeaconMap element count: " + ToString(mBeaconMap.size()));

    // We used to return false if the beacon map had no entries, but this is a valid
    // condition if all beacons have expired. So return true. (False is returned above
    // if there is an error deserializing the part.)
    return true;
}

std::vector<uint160> GetVerifiedBeaconIDs(const ConvergedManifest& StructConvergedManifest)
{
    std::vector<uint160> result;
    ScraperPendingBeaconMap VerifiedBeaconMap;

    const auto& iter = StructConvergedManifest.ConvergedManifestPartPtrsMap.find("VerifiedBeacons");
    if (iter != StructConvergedManifest.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> VerifiedBeaconMap;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize verified beacons part: " + std::string(e.what()));
        }

        for (const auto& entry : VerifiedBeaconMap)
        {
            CKeyID KeyID;

            KeyID.SetHex(entry.first);

            result.push_back(KeyID);
        }
    }

    return result;
}

std::vector<uint160> GetVerifiedBeaconIDs(const ScraperPendingBeaconMap& VerifiedBeaconMap)
{
    std::vector<uint160> result;

    for (const auto& entry : VerifiedBeaconMap)
    {
        CKeyID KeyID;

        KeyID.SetHex(entry.first);

        result.push_back(KeyID);
    }

    return result;
}

ScraperStatsVerifiedBeaconsTotalCredits GetScraperStatsVerifiedBeaconsTotalCredits(const ConvergedScraperStats &stats)
{
    ScraperStatsVerifiedBeaconsTotalCredits stats_verified_beacons_tc;

    auto iter = stats.Convergence.ConvergedManifestPartPtrsMap.find("VerifiedBeacons");
    if (iter != stats.Convergence.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> stats_verified_beacons_tc.mVerifiedMap;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize verified beacons part: " + std::string(e.what()));
        }
    }

    iter = stats.Convergence.ConvergedManifestPartPtrsMap.find("ProjectsAllCpidTotalCredits");
    if (iter != stats.Convergence.ConvergedManifestPartPtrsMap.end())
    {
        CDataStream part(iter->second->data, SER_NETWORK, 1);

        try
        {
            part >> stats_verified_beacons_tc.m_total_credit_map;
        }
        catch (const std::exception& e)
        {
            _log(logattribute::WARNING, __func__, "failed to deserialize ProjectsAllCpidTotalCredits part: " + std::string(e.what()));
        }
    }

    stats_verified_beacons_tc.mScraperStats = stats.mScraperConvergedStats.mScraperStats;

    // The statistics were computed under one set of rules for statistics values. The total credits read again
    // here follow the same set.
    stats_verified_beacons_tc.m_checked_values = stats.mScraperConvergedStats.m_checked_values;

    if (stats_verified_beacons_tc.m_checked_values) {
        ZeroUnusableTotalCredits(stats_verified_beacons_tc.m_total_credit_map);
    }

    return stats_verified_beacons_tc;
}

ScraperPendingBeaconMap GetPendingBeaconsForReport()
{
    return GetConsensusBeaconList().mPendingMap;
}

ScraperPendingBeaconMap GetVerifiedBeaconsForReport(bool from_global)
{
    ScraperPendingBeaconMap VerifiedBeacons;

    if (from_global)
    {
        LOCK(cs_VerifiedBeacons);

        // An intentional copy.
        VerifiedBeacons = GetVerifiedBeacons().mVerifiedMap;
    }
    else
    {
        LOCK(cs_ConvergedScraperStatsCache);

        // An intentional copy.
        VerifiedBeacons = GetScraperStatsVerifiedBeaconsTotalCredits(ConvergedScraperStatsCache).mVerifiedMap;
    }

    return VerifiedBeacons;
}

// Subscriber

Superblock ScraperGetSuperblockContract(bool bStoreConvergedStats, bool bContractDirectFromStatsUpdate,
                                        bool bFromHousekeeping)
{
    // This selects the correct superblock contract version, since it may or may not be aligned with block V13 mandatory height.
    uint32_t superblock_contract_version = Superblock::CURRENT_VERSION;

    // A superblock made from the convergence formed here is staked in the block after the best block, and it is
    // validated with the rules of the height of the block it is in.
    int convergence_height = 0;

    // Whether the rules for statistics values that begin with block version 15 apply. Like the contract version,
    // this goes by the chain height this node sees when it computes the statistics.
    bool checked_values = false;

    {
        LOCK(cs_main);

        if (!IsSuperblockV3Enabled(nBestHeight)) {
            superblock_contract_version = 2;
        }

        convergence_height = nBestHeight + 1;

        checked_values = IsV15Enabled(nBestHeight);
    }

    Superblock empty_superblock(superblock_contract_version);

    auto scraper_sleep = []() { LOCK(cs_ScraperGlobals); return nScraperSleep; };

    // If not in sync then immediately bail with an empty superblock.
    if (ScraperOutOfSync(convergence_height)) return empty_superblock;

    // Check the age of the ConvergedScraperStats cache. If less than nScraperSleep / 1000 old (for seconds) or clean,
    // then simply report back the cache contents. This prevents the relatively heavyweight stats computations from
    // running too often. The time here may not exactly align with the scraper loop if it is running, but that is ok.
    // The scraper loop updates the time in the cache too.
    bool bConvergenceUpdateNeeded = true;
    {
        LOCK(cs_ConvergedScraperStatsCache);

        // If the cache is less than nScraperSleep in minutes old OR not dirty...
        if (GetAdjustedTime() - ConvergedScraperStatsCache.nTime < (scraper_sleep() / 1000)
                || IsConvergedScraperStatsCacheClean(ConvergedScraperStatsCache))
        {
            bConvergenceUpdateNeeded = false;
            _log(logattribute::INFO, __func__, "Cached convergence is fresh, convergence update not needed.");
        }
    }

    ConvergedManifest StructConvergedManifest;
    uint64_t manifest_generation = 0;
    ScraperBeaconMap mBeaconMap;
    Superblock superblock;

    // if bConvergenceUpdate is needed, and...
    // If bContractDirectFromStatsUpdate is set to true, this means that this is being called from
    // ScraperSynchronizeDPOR() in fallback mode to force a single shot update of the stats files and
    // direct generation of the contract from the single shot run. This will return immediately with an empty SB if
    // IsScraperAuthorized() evaluates to false, because that means that by network policy, no non-scraper
    // stats downloads are allowed by unauthorized scraper nodes.
    // (If bConvergenceUpdate is not needed, then the scraper is operating by convergence already...
    if (bConvergenceUpdateNeeded)
    {
        if (!bContractDirectFromStatsUpdate)
        {
            // ScraperConstructConvergedManifest also culls old CScraperManifests. If no convergence, then
            // you can't make a SB core and you can't make a contract, so return the empty string. Also check
            // to make sure the BeaconMap has been populated properly.
            if (ScraperConstructConvergedManifest(GetWhitelist().Snapshot(GreylistState::PENDING,
                                                      GRC::ProjectEntry::ProjectFilterFlag::ALL_BUT_DELETED),
                                                  StructConvergedManifest, manifest_generation, convergence_height)
                    && LoadBeaconListFromConvergedManifest(StructConvergedManifest, mBeaconMap))
            {
                ScraperStatsVerifiedBeaconsTotalCredits mScraperConvergedStats
                        = GetScraperStatsByConvergedManifest(GetWhitelist().Snapshot(GreylistState::PENDING,
                                                                 GRC::ProjectEntry::ProjectFilterFlag::GREYLISTED),
                                                             StructConvergedManifest,
                                                             checked_values);

                _log(logattribute::INFO, "ScraperGetSuperblockContract",
                     "mScraperStats has the following number of elements: "
                     + ToString(mScraperConvergedStats.mScraperStats.size()));

                if (bStoreConvergedStats)
                {
                    if (!StoreStats(pathScraper / "ConvergedStats.csv.gz", mScraperConvergedStats.mScraperStats))
                        _log(logattribute::ERR, "ScraperGetSuperblockContract", "StoreStats error occurred");
                    else
                        _log(logattribute::INFO, "ScraperGetSuperblockContract", "Stored converged stats.");
                }

                Superblock superblock_Prev;

                // Narrow-anchor rule: cs_main pays for anchor capture, never for the walk.
                // The tip pointer is captured under a brief cs_main; the V2 candidate path
                // then binds and walks from it with no cs_main (the ancestor topology and
                // disk blocks it reads are immutable). BELOW the redesign gate the frozen V1
                // path still reads pindexBest internally, so that arm keeps cs_main held for
                // the duration (canonical order cs_main -> subsystem locks, as at the
                // testnewsb site) -- a temporary cost that ends at the gate.
                const CBlockIndex* anchor_index;
                {
                    LOCK(cs_main);
                    anchor_index = pindexBest;
                }

                const auto install_convergence = [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_ConvergedScraperStatsCache) {
                    ConvergedScraperStatsCache.AddConvergenceToPastConvergencesMap();

                    superblock_Prev = ConvergedScraperStatsCache.NewFormatSuperblock;

                    ConvergedScraperStatsCache.mScraperConvergedStats = mScraperConvergedStats;

                    ConvergedScraperStatsCache.nTime = GetAdjustedTime();

                    ConvergedScraperStatsCache.Convergence = StructConvergedManifest;

                    superblock = Superblock::FromConvergence(ConvergedScraperStatsCache, superblock_contract_version,
                                                         /*update_pending_cache=*/true, anchor_index);

                    if (!superblock.WellFormed())
                    {
                        _log(logattribute::WARNING, __func__, "Superblock is not well formed. m_version = "
                             + ToString(superblock.m_version) + ", m_cpids.size() = " + ToString(superblock.m_cpids.size())
                             + ", m_projects.size() = " + ToString(superblock.m_projects.size()));
                    }

                    ConvergedScraperStatsCache.NewFormatSuperblock = superblock;

                    // Mark the cache clean, because it was just updated, and record the count of manifest changes
                    // that the convergence goes with. A manifest completed or deleted since the manifests were binned
                    // for this convergence has moved the count on, and the cache is then not used as clean.
                    ConvergedScraperStatsCache.bClean = true;
                    ConvergedScraperStatsCache.nManifestGeneration = manifest_generation;

                    // If called from housekeeping, mark bMinHousekeepingComplete true
                    if (bFromHousekeeping) ConvergedScraperStatsCache.bMinHousekeepingComplete = true;
                };

                // ONE critical section per arm: the convergence fields, the pending greylist
                // state and bClean must change atomically with respect to readers, exactly as
                // in the original single-lock block.
                if (anchor_index != nullptr && IsAutoGreylistRedesignEnabled(anchor_index->nHeight)) {
                    LOCK(cs_ConvergedScraperStatsCache);

                    install_convergence();
                } else {
                    LOCK2(cs_main, cs_ConvergedScraperStatsCache);

                    install_convergence();
                }

                // Signal UI of SBContract status. cs_ConvergedScraperStatsCache is released before this, because
                // BitcoinGUI::updateScraperIcon takes a lock on cs_ConvergedScraperStatsCache itself.
                if (superblock.WellFormed())
                {
                    if (superblock_Prev.WellFormed())
                    {
                        // If the current is not empty and the previous is not empty and not the same, then there is
                        // an updated contract.
                        if (superblock.GetHash() != superblock_Prev.GetHash())
                            uiInterface.NotifyScraperEvent(scrapereventtypes::SBContract, CT_UPDATED, {});
                    }
                    else
                        // If the previous was empty and the current is not empty, then there is a new contract.
                        uiInterface.NotifyScraperEvent(scrapereventtypes::SBContract, CT_NEW, {});
                }
                else
                    if (superblock_Prev.WellFormed())
                        // If the current is empty and the previous was not empty, then the contract has been deleted.
                        uiInterface.NotifyScraperEvent(scrapereventtypes::SBContract, CT_DELETED, {});

                _log(logattribute::INFO, "ScraperGetSuperblockContract", "Superblock object generated from convergence");

                return superblock;
            }
            else
                return empty_superblock;
        }
        // If bContractDirectFromStatsUpdate is true, then this is the single shot pass.
        else if (IsScraperAuthorized())
        {
            // This part is the "second trip through from ScraperSynchronizeDPOR() as a fallback, if
            // authorized.

            // Do a single shot through the main scraper function to update all of the files.
            ScraperSingleShot();

            // Notice there is NO update to the ConvergedScraperStatsCache here, as that is not
            // appropriate for the single shot.
            ScraperStatsVerifiedBeaconsTotalCredits stats_verified_beacons_tc = GetScraperStatsByCurrentFileManifestState(
                GetWhitelist().Snapshot(GreylistState::PENDING,
                                        GRC::ProjectEntry::ProjectFilterFlag::GREYLISTED));
            superblock = Superblock::FromStats(stats_verified_beacons_tc, superblock_contract_version);

            // Signal the UI there is a contract.
            if(superblock.WellFormed())
                uiInterface.NotifyScraperEvent(scrapereventtypes::SBContract, CT_NEW, {});

            _log(logattribute::INFO, "ScraperGetSuperblockContract", "Superblock object generated from single shot");

            return superblock;
        }
    }
    else
    {
        // If we are here, we are using cached information.

        LOCK(cs_ConvergedScraperStatsCache);

        superblock = ConvergedScraperStatsCache.NewFormatSuperblock;

        // Signal the UI of the "updated" contract. This needs to be sent because the scraper loop could
        // have changed the state to something else, even though an update to the contract really hasn't happened,
        // because it is cached.
        uiInterface.NotifyScraperEvent(scrapereventtypes::SBContract, CT_UPDATED, {});

        _log(logattribute::INFO, "ScraperGetSuperblockContract", "Superblock object from cached converged stats");
    }

    return superblock;
}

// RPC functions

/**
 * @brief Publishes a CScraperManifest to the network from the current file manifest IF the node is authorized.
 * @param params
 * @return bool true if successful
 */
static const RPCHelpMan sendscraperfilemanifest_help{
    "sendscraperfilemanifest",
    "Send a CScraperManifest object from the current ScraperFileManifest.",
    {},
    RPCResult{RPCResult::Type::BOOL, "", "True if the manifest was broadcast successfully."},
    RPCExamples{
        HelpExampleCli("sendscraperfilemanifest", "") +
        HelpExampleRpc("sendscraperfilemanifest", "")},
};
const RPCHelpMan& sendscraperfilemanifest_helpman() { return sendscraperfilemanifest_help; }

UniValue sendscraperfilemanifest(const UniValue& params)
{
    // The scraper thread signs with its staking access, which a request does
    // not have. On an encrypted wallet the request needs the keys: a full
    // unlock, or the wallet passphrase sent with it.
    EnsureWalletIsUnlocked();

    CTxDestination AddressOut;
    CKey KeyOut;
    bool ret;
    if (IsScraperAuthorizedToBroadcastManifests(AddressOut, KeyOut, nullptr))
    {
        LOCK2(cs_StructScraperFileManifest, CScraperManifest::cs_mapManifest);

        ret = ScraperSendFileManifestContents(AddressOut, KeyOut);
        uiInterface.NotifyScraperEvent(scrapereventtypes::Manifest, CT_NEW, {});
    }
    else
        ret = false;

    return UniValue(ret);
}

/**
 * @brief Saves a CScraperManifest to disk
 * @param params Takes a single parameter which is the hash of the manifest to save to disk.
 * @return bool true if successful
 */
static const RPCHelpMan savescraperfilemanifest_help{
    "savescraperfilemanifest",
    "Save a CScraperManifest object to disk.",
    {
        {"hash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "Hash of the manifest to save to disk."},
    },
    RPCResult{RPCResult::Type::BOOL, "", "True if the manifest was written successfully."},
    RPCExamples{
        HelpExampleCli("savescraperfilemanifest", "\"<hash>\"") +
        HelpExampleRpc("savescraperfilemanifest", "\"<hash>\"")},
};
const RPCHelpMan& savescraperfilemanifest_helpman() { return savescraperfilemanifest_help; }

UniValue savescraperfilemanifest(const UniValue& params)
{
    bool ret = ScraperSaveCScraperManifestToFiles(uint256S(params[0].get_str()));

    return UniValue(ret);
}

/**
 * @brief Deletes a CScraperManifest entry from the global mapManifest map. Note this is immediate and does not
 * create a grace period entry in the pending deleted manifest map. It also will not delete the underlying manifest object
 * if a shared pointer to the manifest object is also held by the global convergence cache.
 * @param params Takes a single parameter which is the hash if the manifest to delete.
 * @return bool true if successful
 */
static const RPCHelpMan deletecscrapermanifest_help{
    "deletecscrapermanifest",
    "Delete a CScraperManifest entry from the global mapManifest map.\n"
    "Deletion is immediate and does not create a grace-period entry in the pending-deleted-manifest map.\n"
    "The underlying manifest object will not be deleted if a shared pointer to it is also held by the\n"
    "global convergence cache.",
    {
        {"hash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
            "Hash of the manifest to delete."},
    },
    RPCResult{RPCResult::Type::BOOL, "", "True if the manifest entry was deleted."},
    RPCExamples{
        HelpExampleCli("deletecscrapermanifest", "\"<hash>\"") +
        HelpExampleRpc("deletecscrapermanifest", "\"<hash>\"")},
};
const RPCHelpMan& deletecscrapermanifest_helpman() { return deletecscrapermanifest_help; }

UniValue deletecscrapermanifest(const UniValue& params)
{
    LOCK(CScraperManifest::cs_mapManifest);

    bool ret = CScraperManifest::DeleteManifest(uint256S(params[0].get_str()), true);

    return UniValue(ret);
}

/**
 * @brief Immediately archives the specified log, either the debug.log of scraper.log
 * @param params Takes a single parameter specifying the log to archive, debug or scraper.
 * @return bool true if successful
 */
static const RPCHelpMan archivelog_help{
    "archivelog",
    "Immediately archive the specified log. Currently valid values are \"debug\" and \"scraper\".",
    {
        {"log", RPCArg::Type::STR, RPCArg::Optional::NO,
            "Which log to archive: either \"debug\" or \"scraper\"."},
    },
    RPCResult{RPCResult::Type::BOOL, "", "True if the log was archived successfully."},
    RPCExamples{
        HelpExampleCli("archivelog", "debug") +
        HelpExampleRpc("archivelog", "\"scraper\"")},
};
const RPCHelpMan& archivelog_helpman() { return archivelog_help; }

UniValue archivelog(const UniValue& params)
{
    std::string sLogger = params[0].get_str();

    fs::path pfile_out;
    bool ret;

    if (sLogger == "debug")
    {
        ret = LogInstance().archive(true, pfile_out);
    }
    else if (sLogger == "scraper")
    {
        ret = ScraperLogInstance().archive(true, pfile_out);
    }
    else ret = false;

    return UniValue(ret);
}

/**
 * @brief Outputs the contents of the input ConvergedScraperStats to JSON
 * @param ConvergedScraperStatsIn
 * @return JSON representation of input ConvergedScraperStats
 */
UniValue ConvergedScraperStatsToJson(ConvergedScraperStats& ConvergedScraperStatsIn,
                                     const CBlockIndex* anchor_index)
{
    UniValue ret(UniValue::VOBJ);

    UniValue current_convergence(UniValue::VOBJ);

    current_convergence.pushKV("current_cache_clean_flag",
                               IsConvergedScraperStatsCacheClean(ConvergedScraperStatsIn));
    current_convergence.pushKV("current_cache_timestamp", ConvergedScraperStatsIn.nTime);
    current_convergence.pushKV("current_cache_datetime",
                               DateTimeStrFormat("%x %H:%M:%S UTC",  ConvergedScraperStatsIn.nTime));

    current_convergence.pushKV("convergence_content_hash", ConvergedScraperStatsIn.Convergence.nContentHash.ToString());

    current_convergence.pushKV("superblock_from_current_convergence_quorum_hash",
                               ConvergedScraperStatsIn.NewFormatSuperblock.GetHash().ToString());
    current_convergence.pushKV("superblock_from_current_convergence",
                               SuperblockToJson(ConvergedScraperStatsIn.NewFormatSuperblock));

    UniValue past_convergences_array(UniValue::VARR);

    for (const auto& iter : ConvergedScraperStatsIn.PastConvergences)
    {
        UniValue entry(UniValue::VOBJ);

        const ConvergedManifest& PastConvergence = iter.second.second;

        entry.pushKV("past_convergence_timestamp", PastConvergence.timestamp);
        entry.pushKV("past_convergence_datetime", DateTimeStrFormat("%x %H:%M:%S UTC", PastConvergence.timestamp));

        entry.pushKV("past_convergence_content_hash", iter.second.first.ToString());
        entry.pushKV("past_convergence_reduced_content_hash", (uint64_t) iter.first);

        const ConvergedScraperStats dummy_converged_stats(PastConvergence.timestamp, PastConvergence,
                                                          GetWhitelist().Snapshot(GreylistState::PENDING,
                                                              GRC::ProjectEntry::ProjectFilterFlag::GREYLISTED),
                                                          anchor_index != nullptr
                                                              && IsV15Enabled(anchor_index->nHeight));

        // A PAST convergence: update_pending_cache = false, so this diagnostic re-derivation
        // cannot clobber the live pending greylist state above the redesign gate.
        Superblock superblock = Superblock::FromConvergence(dummy_converged_stats, Superblock::CURRENT_VERSION,
                                                            /*update_pending_cache=*/false, anchor_index);

        entry.pushKV("superblock_from_this_past_convergence_quorumhash", superblock.GetHash().ToString());

        entry.pushKV("superblock_from_this_past_convergence", SuperblockToJson(superblock));

        past_convergences_array.push_back(entry);
    }

    ret.pushKV("current_convergence", current_convergence);
    ret.pushKV("past_convergences", past_convergences_array);

    return ret;
}

/**
 * @brief Reports on the state of the convergence on the local node.
 * @param params bool true to provide detailed output
 * @return JSON report of convergence state with optional details
 */
static const RPCHelpMan convergencereport_help{
    "convergencereport",
    "Display the local node's report of scraper convergence.",
    {
        {"convergence_cache_details", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, include detailed output from the convergence cache. Default: false."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "",
            "Convergence report; the shape depends on the convergence_cache_details flag. See source."}}},
    RPCExamples{
        HelpExampleCli("convergencereport", "") +
        HelpExampleCli("convergencereport", "true") +
        HelpExampleRpc("convergencereport", "true")},
};
const RPCHelpMan& convergencereport_helpman() { return convergencereport_help; }

UniValue convergencereport(const UniValue& params)
{
    auto scraper_sleep = []() { LOCK(cs_ScraperGlobals); return nScraperSleep; };

    // See if converged stats/contract update needed...
    bool bConvergenceUpdateNeeded = true;
    {
        LOCK(cs_ConvergedScraperStatsCache);

        if (GetAdjustedTime() - ConvergedScraperStatsCache.nTime < (scraper_sleep() / 1000)
                || IsConvergedScraperStatsCacheClean(ConvergedScraperStatsCache))
        {
            bConvergenceUpdateNeeded = false;
        }
    }

    if (bConvergenceUpdateNeeded)
    {
        // Don't need the output but will use the global cache, which will be updated.
        ScraperGetSuperblockContract(false, false);
    }

    UniValue result(UniValue::VOBJ);

    // Narrow-anchor rule: capture the tip under a brief cs_main; above the redesign gate the
    // past-convergence re-derivations below then run without cs_main, while below the gate
    // the frozen V1 path reads pindexBest internally and cs_main stays held (canonical
    // order, cs_main before the subsystem lock).
    const CBlockIndex* anchor_index;
    {
        LOCK(cs_main);
        anchor_index = pindexBest;
    }

    const bool redesign_active = anchor_index != nullptr
                                 && IsAutoGreylistRedesignEnabled(anchor_index->nHeight);

    const auto build_report = [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_ConvergedScraperStatsCache) {
        result.pushKV("superblock_well_formed", ConvergedScraperStatsCache.NewFormatSuperblock.WellFormed());

        if (params.size() && params[0].get_bool())
        {
            result.pushKV("detailed_convergence_output", ConvergedScraperStatsToJson(ConvergedScraperStatsCache, anchor_index));
        }
        else
        {
            int64_t nConvergenceTime = ConvergedScraperStatsCache.nTime;

            result.pushKV("convergence_timestamp", nConvergenceTime);
            result.pushKV("convergence_datetime", DateTimeStrFormat("%x %H:%M:%S UTC",  nConvergenceTime));
        }

        UniValue ExcludedProjects(UniValue::VARR);

        for (const auto& entry : ConvergedScraperStatsCache.Convergence.vExcludedProjects)
        {
            ExcludedProjects.push_back(entry);
        }

        result.pushKV("excluded_projects", ExcludedProjects);

        UniValue GreylistedProjects(UniValue::VARR);

        for (const auto& entry : ConvergedScraperStatsCache.Convergence.vGreylistedProjects) {
            ProjectEntry::Status status = GRC::EnumByte<GRC::ProjectEntryStatus>(entry.second);

            ProjectEntry dummy_project(3, entry.first, "foo", false, false, status, 0);

            UniValue greylisted_project_entry(UniValue::VOBJ);

            greylisted_project_entry.pushKV("project_name", dummy_project.m_name);
            greylisted_project_entry.pushKV("status", dummy_project.StatusToString());

            GreylistedProjects.push_back(greylisted_project_entry);
        }

        result.pushKV("greylisted_projects", GreylistedProjects);

        UniValue IncludedScrapers(UniValue::VARR);

        for (const auto& entry : ConvergedScraperStatsCache.Convergence.vIncludedScrapers)
        {
            IncludedScrapers.push_back(entry);
        }

        result.pushKV("included_scrapers", IncludedScrapers);


        UniValue ExcludedScrapers(UniValue::VARR);

        for (const auto& entry : ConvergedScraperStatsCache.Convergence.vExcludedScrapers)
        {
            ExcludedScrapers.push_back(entry);
        }

        result.pushKV("excluded_scrapers", ExcludedScrapers);


        UniValue ScrapersNotPublishing(UniValue::VARR);

        for (const auto& entry : ConvergedScraperStatsCache.Convergence.vScrapersNotPublishing)
        {
            ScrapersNotPublishing.push_back(entry);
        }

        result.pushKV("scrapers_not_publishing", ScrapersNotPublishing);

        // The list of projects that actually have a converged user-statistics part in the current convergence.
        // This is the part-pointer map keyed by project, MINUS the four special side-channel parts (BeaconList,
        // VerifiedBeacons, ProjectsAllCpidTotalCredits, ProjectPublicKeys), which are not BOINC projects.
        //
        // This is the airtight discriminator for the auto-greylist "no records" condition: a project that appears
        // in the superblock's ProjectsAllCpidTotalCredits map (i.e. has a total-credit entry) but is ABSENT from
        // this list had its user-statistics export come back with no usable records this cycle. Such a project's
        // total credit is a spurious zero (its part was excluded from the manifest, but the total-credit entry was
        // still emitted), and the greylist mitigation service uses the (PACTC-present, part-absent) signature to
        // distinguish it from a legitimately scraped zero and pin it Active-by-Override.
        UniValue ConvergedProjects(UniValue::VARR);

        for (const auto& entry : ConvergedScraperStatsCache.Convergence.ConvergedManifestPartPtrsMap)
        {
            if (entry.first == "BeaconList" || IsManifestPseudoProject(entry.first)) {
                continue;
            }

            ConvergedProjects.push_back(entry.first);
        }

        result.pushKV("converged_projects", ConvergedProjects);
    };

    if (redesign_active) {
        LOCK(cs_ConvergedScraperStatsCache);

        build_report();
    } else {
        LOCK2(cs_main, cs_ConvergedScraperStatsCache);

        build_report();
    }

    return result;
}

/**
 * @brief Tests superblock formation
 * @param params unsigned int to specify the number of bits for the reduced hash hint to force more duplicates to check. This
 * is clamped between 4 and 32, with 32 as the default, which is the normal hint bits.
 * @return report of test results
 */
static const RPCHelpMan testnewsb_help{
    "testnewsb",
    "Tests superblock formation.",
    {
        {"hint_bits", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
            "Number of bits for the reduced hash hint for the uncached test. "
            "Clamped to a range of 4 to 32; default: 32 (the normal hint bits)."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Test report; see source for shape."}}},
    RPCExamples{
        HelpExampleCli("testnewsb", "") +
        HelpExampleCli("testnewsb", "16") +
        HelpExampleRpc("testnewsb", "16")},
};
const RPCHelpMan& testnewsb_helpman() { return testnewsb_help; }

UniValue testnewsb(const UniValue& params)
{
    unsigned int nReducedCacheBits = 32;

    if (params.size() == 1) nReducedCacheBits = params[0].get_int();

    UniValue res(UniValue::VOBJ);

    {
        LOCK(cs_ConvergedScraperStatsCache);

        if (!ConvergedScraperStatsCache.NewFormatSuperblock.WellFormed())
        {
            UniValue error(UniValue::VOBJ);
            error.pushKV("Error:", "Wait until a convergence is formed.");

            return error;
        }

        _log(logattribute::INFO, "testnewsb",
             "Size of the PastConvergences map = " + ToString(ConvergedScraperStatsCache.PastConvergences.size()));
        res.pushKV("Size of the PastConvergences map", ToString(ConvergedScraperStatsCache.PastConvergences.size()));
    }

    // Contract binary pack/unpack check...
    _log(logattribute::INFO, "testnewsb",
         "Checking compatibility with binary SB pack/unpack by packing then unpacking, then comparing to the original");

    SuperblockPtr NewFormatSuperblock = SuperblockPtr::Empty();
    QuorumHash nNewFormatSuperblockHash;
    uint32_t nNewFormatSuperblockReducedContentHashFromConvergenceHint;
    uint32_t nNewFormatSuperblockReducedContentHashFromUnderlyingManifestHint;

    {
        // pindexBest read below requires cs_main; canonical order is
        // cs_main -> subsystem locks, so acquire cs_main first.
        LOCK2(cs_main, cs_ConvergedScraperStatsCache);

        NewFormatSuperblock = SuperblockPtr::BindShared(
            Superblock::FromConvergence(ConvergedScraperStatsCache, Superblock::CURRENT_VERSION,
                                        /*update_pending_cache=*/true, pindexBest),
            pindexBest);

        _log(logattribute::INFO, "testnewsb",
             "ConvergedScraperStatsCache.Convergence.bByParts = "
             + ToString(ConvergedScraperStatsCache.Convergence.bByParts));
    }

    _log(logattribute::INFO, "testnewsb", "m_projects size = " + ToString(NewFormatSuperblock->m_projects.size()));
    res.pushKV("m_projects size", (uint64_t) NewFormatSuperblock->m_projects.size());
    _log(logattribute::INFO, "testnewsb", "m_cpids size = " + ToString(NewFormatSuperblock->m_cpids.size()));
    res.pushKV("m_cpids size", (uint64_t) NewFormatSuperblock->m_cpids.size());
    _log(logattribute::INFO, "testnewsb", "zero-mag count = " + ToString(NewFormatSuperblock->m_cpids.Zeros()));
    res.pushKV("zero-mag count", (uint64_t) NewFormatSuperblock->m_cpids.Zeros());

    nNewFormatSuperblockHash = NewFormatSuperblock->GetHash();

    _log(logattribute::INFO, "testnewsb", "NewFormatSuperblock.m_version = " + ToString(NewFormatSuperblock->m_version));
    res.pushKV("NewFormatSuperblock.m_version", (uint64_t) NewFormatSuperblock->m_version);

    nNewFormatSuperblockReducedContentHashFromConvergenceHint = NewFormatSuperblock->m_convergence_hint;
    nNewFormatSuperblockReducedContentHashFromUnderlyingManifestHint = NewFormatSuperblock->m_manifest_content_hint;

    res.pushKV("nNewFormatSuperblockReducedContentHashFromConvergenceHint",
               (uint64_t) nNewFormatSuperblockReducedContentHashFromConvergenceHint);
    _log(logattribute::INFO, "testnewsb",
         "nNewFormatSuperblockReducedContentHashFromConvergenceHint = "
         + ToString(nNewFormatSuperblockReducedContentHashFromConvergenceHint));
    res.pushKV("nNewFormatSuperblockReducedContentHashFromUnderlyingManifestHint",
               (uint64_t) nNewFormatSuperblockReducedContentHashFromUnderlyingManifestHint);
    _log(logattribute::INFO, "testnewsb",
         "nNewFormatSuperblockReducedContentHashFromUnderlyingManifestHint = "
         + ToString(nNewFormatSuperblockReducedContentHashFromUnderlyingManifestHint));

    // Log the number of bits used to force key collisions.
    _log(logattribute::INFO, "testnewsb", "nReducedCacheBits = " + ToString(nReducedCacheBits));
    res.pushKV("nReducedCacheBits", ToString(nReducedCacheBits));

    // nReducedCacheBits is only used for non-cached tests.

    //
    // SuperblockValidator class tests (current convergence)
    //

    if (Quorum::ValidateSuperblock(NewFormatSuperblock))
    {
        _log(logattribute::INFO, "testnewsb", "ValidateSuperblock validation against current (using cache) passed");
        res.pushKV("ValidateSuperblock validation against current (using cache)", "passed");
    }
    else
    {
        _log(logattribute::INFO, "testnewsb", "ValidateSuperblock validation against current (using cache) failed");
        res.pushKV("ValidateSuperblock validation against current (using cache)", "failed");
    }

    if (Quorum::ValidateSuperblock(NewFormatSuperblock, false, nReducedCacheBits))
    {
        _log(logattribute::INFO, "testnewsb", "ValidateSuperblock validation against current (without using cache) passed");
        res.pushKV("ValidateSuperblock validation against current (without using cache)", "passed");
    }
    else
    {
        _log(logattribute::INFO, "testnewsb", "ValidateSuperblock validation against current (without using cache) failed");
        res.pushKV("ValidateSuperblock validation against current (without using cache)", "failed");
    }

    ConvergedManifest RandomPastConvergedManifest;
    bool bPastConvergencesEmpty = true;

    {
        LOCK(cs_ConvergedScraperStatsCache);

        auto iPastSB = ConvergedScraperStatsCache.PastConvergences.begin();

        unsigned int PastConvergencesSize = ConvergedScraperStatsCache.PastConvergences.size();

        if (PastConvergencesSize > 1)
        {
            int i = GetRand<int>(PastConvergencesSize - 1);

            _log(logattribute::INFO, "testnewsb",
                 "ValidateSuperblock random past RandomPastConvergedManifest index " + ToString(i) + " selected.");
            res.pushKV("ValidateSuperblock random past RandomPastConvergedManifest index selected", i);

            std::advance(iPastSB, i);

            RandomPastConvergedManifest = iPastSB->second.second;

            bPastConvergencesEmpty = false;
        }
        else if (PastConvergencesSize == 1)
        {
            //Use the first and only element.
            RandomPastConvergedManifest = iPastSB->second.second;

            bPastConvergencesEmpty = false;
        }
    }

    if (!bPastConvergencesEmpty)
    {
        ScraperStatsVerifiedBeaconsTotalCredits RandomPastSBStatsAndVerifiedBeacons =
                GetScraperStatsByConvergedManifest(GetWhitelist().Snapshot(GreylistState::PENDING,
                                                       GRC::ProjectEntry::ProjectFilterFlag::GREYLISTED),
                                                   RandomPastConvergedManifest,
                                                   // The validation calls below are given no block height, and
                                                   // validate as at the default one.
                                                   IsV15Enabled(std::numeric_limits<int>::max()));

        Superblock RandomPastSB = Superblock::FromStats(RandomPastSBStatsAndVerifiedBeacons);

        // This should really be done in the superblock class as an overload on Superblock::FromConvergence.
        RandomPastSB.m_convergence_hint = RandomPastConvergedManifest.nContentHash.GetUint64(0) >> 32;

        if (RandomPastConvergedManifest.bByParts)
        {
            Superblock::ProjectIndex& projects = RandomPastSB.m_projects;

            // Add hints created from the hashes of converged manifest parts to each
            // superblock project section to assist receiving nodes with validation:
            //
            for (const auto& part_pair : RandomPastConvergedManifest.ConvergedManifestPartPtrsMap)
            {
                const std::string& project_name = part_pair.first;
                const CSplitBlob::CPart* part_data_ptr = part_pair.second;

                projects.SetHint(project_name, part_data_ptr); // This also sets m_converged_by_project to true.
            }
        }
        else
        {
            RandomPastSB.m_manifest_content_hint =
                    RandomPastConvergedManifest.nUnderlyingManifestContentHash.GetUint64(0) >> 32;
        }

        //
        // SuperblockValidator class tests (past convergence)
        //

        SuperblockPtr RandomPastSBPtr;
        {
            // pindexBest read requires cs_main; scoped tight so the
            // ValidateSuperblock calls below run without cs_main held.
            LOCK(cs_main);
            RandomPastSBPtr = SuperblockPtr::BindShared(
                std::move(RandomPastSB),
                pindexBest);
        }

        if (Quorum::ValidateSuperblock(RandomPastSBPtr))
        {
            _log(logattribute::INFO, "testnewsb", "ValidateSuperblock validation against random past (using cache) passed");
            res.pushKV("ValidateSuperblock validation against random past (using cache)", "passed");
        }
        else
        {
            _log(logattribute::INFO, "testnewsb", "ValidateSuperblock validation against random past (using cache) failed");
            res.pushKV("ValidateSuperblock validation against random past (using cache)", "failed");
        }

        if (Quorum::ValidateSuperblock(RandomPastSBPtr, false, nReducedCacheBits))
        {
            _log(logattribute::INFO, "testnewsb",
                 "ValidateSuperblock validation against random past (without using cache) passed");
            res.pushKV("ValidateSuperblock validation against random past (without using cache)", "passed");
        }
        else
        {
            _log(logattribute::INFO, "testnewsb",
                 "ValidateSuperblock validation against random past (without using cache) failed");
            res.pushKV("ValidateSuperblock validation against random past (without using cache)", "failed");
        }
    }

    return res;
}

/**
 * @brief Generates a comprehensive report of the scraper convergence, manifest and parts objects. This report is mainly
 * used for integrity checking of the scraper's internal operation
 * @param params none
 * @return JSON report of scraper status
 */
static const RPCHelpMan scraperreport_help{
    "scraperreport",
    "Report containing various statistics about the scraper.",
    {},
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "",
            "Scraper diagnostics object including global scraper network sizes and converged-stats cache detail."}}},
    RPCExamples{
        HelpExampleCli("scraperreport", "") +
        HelpExampleRpc("scraperreport", "")},
};
const RPCHelpMan& scraperreport_helpman() { return scraperreport_help; }

UniValue scraperreport(const UniValue& params)
{
    UniValue ret(UniValue::VOBJ);

    UniValue global_scraper_net(UniValue::VOBJ);
    UniValue converged_scraper_stats_cache(UniValue::VOBJ);

    uint64_t manifest_map_size = 0;
    uint64_t pending_deleted_manifest_map_size = 0;
    uint64_t parts_map_size = 0;

    UniValue part_references(UniValue::VOBJ);
    UniValue part_references_array(UniValue::VARR);

    std::set<CSplitBlob::CPart*> global_cache_unique_parts;
    std::set<CSplitBlob*> global_cache_unique_part_references;

    {
        // This lock order is required to avoid potential deadlocks between this function and other threads.
        LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

        manifest_map_size = CScraperManifest::mapManifest.size();
        pending_deleted_manifest_map_size = CScraperManifest::mapPendingDeletedManifest.size();

        global_scraper_net.pushKV("manifest_map_size", manifest_map_size);
        global_scraper_net.pushKV("pending_deleted_manifest_map_size", pending_deleted_manifest_map_size);

        parts_map_size = CSplitBlob::mapParts.size();

        // Note that we would want to, but cannot, hold the cs_ConvergedScraperStatsCache continuously as the outside lock
        // during this function, because in other areas of the code, cs_ConvergedScraperStatsCache is taken as the INSIDE
        // lock, and this results in a potential deadlock situation. So, cs_ConvergedScraperStatsCache is locked three
        // different times here. The third one is the most important, where it is locked AFTER cs_manifest.
        if (WITH_LOCK(cs_ConvergedScraperStatsCache, return ConvergedScraperStatsCache.NewFormatSuperblock.WellFormed()))
        {
            uint64_t current_convergence_publishing_scrapers = 0;
            uint64_t current_convergence_part_pointer_map_size = 0;
            uint64_t past_convergence_map_size = 0;
            uint64_t number_of_convergences_by_parts = 0;
            int64_t part_objects_reduced = 0;
            uint64_t total_part_references = 0;
            uint64_t total_unique_part_references_to_manifests = 0;
            uint64_t total_part_references_to_manifests_not_in_manifest_maps = 0;
            uint64_t total_part_references_to_manifests_with_null_phashes = 0;
            uint64_t total_part_references_to_csplitblobs_not_valid_manifests = 0;
            uint64_t total_part_data_size = 0;

            UniValue manifests_not_in_manifest_maps(UniValue::VARR);
            UniValue manifests_with_null_phashes(UniValue::VARR);
            UniValue csplitblobs_invalid_manifests(UniValue::VARR);

            uint64_t total_convergences_part_pointer_maps_size = 0;

            {
                LOCK(cs_ConvergedScraperStatsCache);

                current_convergence_publishing_scrapers =
                        ConvergedScraperStatsCache.Convergence.vIncludedScrapers.size()
                        + ConvergedScraperStatsCache.Convergence.vExcludedScrapers.size();

                current_convergence_part_pointer_map_size =
                        ConvergedScraperStatsCache.Convergence.ConvergedManifestPartPtrsMap.size();

                past_convergence_map_size =
                        ConvergedScraperStatsCache.PastConvergences.size();

                // Count the number of convergences that are by part (project). Note that these WILL NOT be in the
                // manifest maps, because they are composite manifests that are LOCAL ONLY. If the convergences
                // are at the manifest level, then the CScraperManifest_shared_ptr CScraperConvergedManifest_ptr
                // will point to a manifest that IS ALREADY IN THE mapManifest.
                if (ConvergedScraperStatsCache.Convergence.bByParts) ++number_of_convergences_by_parts;

                // Finish adding the number of convergences by parts below in the for loop for the PastConvergences so we
                // don't have to traverse twice.

                // This next section will form a set of unique pointers in the global cache
                // and also add the pointers up arithmetically. The difference is the efficiency gain
                // from using pointers rather than copies into the global cache.
                for (const auto& iter : ConvergedScraperStatsCache.Convergence.ConvergedManifestPartPtrsMap)
                {
                    global_cache_unique_parts.insert(iter.second);
                }

                total_convergences_part_pointer_maps_size = current_convergence_part_pointer_map_size;

                for (const auto& iter : ConvergedScraperStatsCache.PastConvergences)
                {
                    // This increments if the past convergence is by parts because these will NOT be in the manifest maps.
                    if (iter.second.second.bByParts) ++number_of_convergences_by_parts;

                    for (const auto& iter2 : iter.second.second.ConvergedManifestPartPtrsMap)
                    {
                        global_cache_unique_parts.insert(iter2.second);
                    }

                    total_convergences_part_pointer_maps_size +=
                            iter.second.second.ConvergedManifestPartPtrsMap.size();
                }
            }

            global_scraper_net.pushKV("number_of_convergences_by_parts", number_of_convergences_by_parts);

            uint64_t total_convergences_part_unique_pointer_maps_size = 0;

            total_convergences_part_unique_pointer_maps_size = global_cache_unique_parts.size();

            // The part objects reduced is EQUAL to the total size of all of the convergence part pointers
            // added up, because those would be the additional parts needed in the old parts map. The
            // new maps are all pointers to the already existing parts in the global map.
            part_objects_reduced = total_convergences_part_pointer_maps_size;

            for (const auto& iter : CSplitBlob::mapParts)
            {
                UniValue part_reference(UniValue::VOBJ);

                const CSplitBlob::CPart& part = iter.second;

                uint64_t part_data_size = part.data.size();

                total_part_data_size += part_data_size;

                uint64_t part_ref_count = part.refs.size();

                for (const auto&iter2 : part.refs)
                {
                    global_cache_unique_part_references.insert(iter2.first);
                }

                total_part_references += part_ref_count;

                part_reference.pushKV("part_hash", part.hash.ToString());
                part_reference.pushKV("part_data_size", part_data_size);
                part_reference.pushKV("ref_count", part_ref_count);

                part_references_array.push_back(part_reference);
            }

            total_unique_part_references_to_manifests = global_cache_unique_part_references.size();

            for (auto iter : global_cache_unique_part_references)
            {
                // For scraper purposes, there should not be any CSplitBlobs that are not actually a manifest.
                // Casting the CSplitBlob pointer to CScraperManifest and then checking the hash pointed at by the
                // phash against the manifest maps...
                CScraperManifest* manifest_ptr = dynamic_cast<CScraperManifest*>(iter);

                if (manifest_ptr != nullptr) { //valid manifest
                    LOCK(manifest_ptr->cs_manifest);

                    if (manifest_ptr->phash != nullptr) // pointer to index hash is not null... find in map(s)
                    {
                        auto manifest_found = CScraperManifest::mapManifest.find(*(manifest_ptr->phash));

                        // Is it in mapManifest?
                        if (manifest_found == CScraperManifest::mapManifest.end())
                        {
                            auto pending_deleted_manifest_found =
                                    CScraperManifest::mapPendingDeletedManifest.find(*(manifest_ptr->phash));

                            // mapPendingDeletedManifest?
                            if (pending_deleted_manifest_found == CScraperManifest::mapPendingDeletedManifest.end())
                            {
                                manifests_not_in_manifest_maps.push_back(manifest_ptr->ToJson());

                                ++total_part_references_to_manifests_not_in_manifest_maps;
                            } // In mapPendingDeletedManifest?
                        } // In mapManifest?
                    } // valid manifest but null pointer to index hash
                    else
                    {
                        LOCK(cs_ConvergedScraperStatsCache);

                        // The current convergence (i.e. a by parts convergence in the local global cache but not in
                        // the published maps?
                        if (ConvergedScraperStatsCache.Convergence.CScraperConvergedManifest_ptr.get() != manifest_ptr)
                        {
                            bool found = false;

                            // Past convergence?
                            for (const auto& past : ConvergedScraperStatsCache.PastConvergences)
                            {
                                if (past.second.second.CScraperConvergedManifest_ptr.get() == manifest_ptr)
                                {
                                    found = true;
                                    break;
                                }
                            }

                            if (!found)
                            {
                                manifests_with_null_phashes.push_back(manifest_ptr->ToJson());

                                ++total_part_references_to_manifests_with_null_phashes;
                            } // In a past convergence?
                        } // In the current convergence?
                    }
                }
                else // not a valid manifest
                {
                    // If after casting the CScraperManifest* is a nullptr, then that means this CSplitBlob is not actually
                    // a manifest. Right now, since the parts system is only being used for manifests, this should be zero.
                    // If the CSplitBlob is used as the parent class for other things besides manifests, then this will
                    // naturally not be zero.
                    LOCK(iter->cs_manifest);

                    UniValue csplitblobs_invalid_manifest(UniValue::VOBJ);

                    csplitblobs_invalid_manifest.pushKV("vParts.size()", (uint64_t) iter->vParts.size());
                    csplitblobs_invalid_manifest.pushKV("cntPartsRcvd", (uint64_t) iter->cntPartsRcvd);

                    csplitblobs_invalid_manifests.push_back(csplitblobs_invalid_manifest);

                    ++total_part_references_to_csplitblobs_not_valid_manifests;
                }
            }

            part_references.pushKV("part_references", part_references_array);
            part_references.pushKV("total_part_references", total_part_references);
            part_references.pushKV("total_unique_part_references_to_manifests", total_unique_part_references_to_manifests);
            part_references.pushKV("total_part_references_to_manifests_not_in_manifest_maps",
                                   total_part_references_to_manifests_not_in_manifest_maps);
            part_references.pushKV("total_part_references_to_manifests_with_null_phashes",
                                   total_part_references_to_manifests_with_null_phashes);
            part_references.pushKV("total_part_references_to_csplitblobs_invalid_manifests",
                                   total_part_references_to_csplitblobs_not_valid_manifests);
            part_references.pushKV("total_part_data_size", total_part_data_size);
            part_references.pushKV("manifests_not_in_manifest_maps", manifests_not_in_manifest_maps);
            part_references.pushKV("manifests_with_null_phashes", manifests_with_null_phashes);
            part_references.pushKV("csplitblobs_invalid_manifests", csplitblobs_invalid_manifests);

            global_scraper_net.pushKV("total_manifests_in_maps", manifest_map_size
                                      + pending_deleted_manifest_map_size + number_of_convergences_by_parts);
            global_scraper_net.pushKV("parts_map_size", parts_map_size);
            global_scraper_net.pushKV("global_parts_map_references", part_references);

            converged_scraper_stats_cache.pushKV("current_convergence_publishing_scrapers",
                                                 current_convergence_publishing_scrapers);

            converged_scraper_stats_cache.pushKV("current_convergence_part_pointer_map_size",
                                                 current_convergence_part_pointer_map_size);

            converged_scraper_stats_cache.pushKV("past_convergence_map_size",
                                                 past_convergence_map_size);

            converged_scraper_stats_cache.pushKV("total_convergences_part_pointer_maps_size",
                                                 total_convergences_part_pointer_maps_size);

            converged_scraper_stats_cache.pushKV("total_convergences_part_unique_pointer_maps_size",
                                                 total_convergences_part_unique_pointer_maps_size);

            converged_scraper_stats_cache.pushKV("part_objects_reduced", part_objects_reduced);
        }
    }

    ret.pushKV("global_scraper_net", global_scraper_net);
    ret.pushKV("converged_scraper_stats_cache", converged_scraper_stats_cache);

    return ret;
}

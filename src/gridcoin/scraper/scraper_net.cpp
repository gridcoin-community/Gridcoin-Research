// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

/* Define this if you want to show pubkey as address, otherwise hex id */
#define SCRAPER_NET_PK_AS_ADDRESS

#include "validation.h"
#include <memory>
#include <atomic>
#include <stdexcept>
#include "net.h"
#include "net_processing.h"
#include "rpc/server.h"
#include "rpc/protocol.h"
#include "rpc/util.h"
#include "util/check.h"
#include "serialize.h"
#include "sigscheme_node.h"
#ifdef SCRAPER_NET_PK_AS_ADDRESS
#include <key_io.h>
#endif
#include "gridcoin/appcache.h"
#include "gridcoin/project.h"
#include "gridcoin/scraper/fwd.h"
#include "gridcoin/scraper/scraper_net.h"
#include "gridcoin/superblock.h"

//Globals
std::map<uint256, std::pair<int64_t, std::shared_ptr<CScraperManifest>>> CScraperManifest::mapPendingDeletedManifest;
extern unsigned int SCRAPER_MISBEHAVING_NODE_BANSCORE;
extern int64_t SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD;
extern int64_t SCRAPER_CMANIFEST_RETENTION_TIME;
extern std::atomic<double> CONVERGENCE_BY_PROJECT_RATIO;
extern CCriticalSection cs_ScraperGlobals;
extern unsigned int nScraperSleep;
extern std::atomic<int64_t> g_nTimeBestReceived;
extern ConvergedScraperStats ConvergedScraperStatsCache;
extern CCriticalSection cs_ConvergedScraperStatsCache;
extern AppCacheSectionExt GetExtendedScrapersCache();
extern bool IsScraperMaximumManifestPublishingRateExceeded(int64_t& nTime, CPubKey& PubKey) EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest);

namespace {
//! \brief Maximum number of part hashes a manifest may declare.
//!
//! A COUNT of uint256, matching what the CompactSize prefix denotes for a
//! vector<T> -- not a byte size. 1024 hashes is 32 KiB of vector storage,
//! against a measured worst case of 20 (640 bytes) across 164 mainnet manifests
//! spanning the full retention window. Our publisher emits exactly one part per
//! project dentry plus one for the beacon list (partc and BeaconList_c are
//! hardcoded 0), so this accommodates 1023 dentries against a current 19.
//!
//! This bounds the ALLOCATION only, and exists solely because vph is the first
//! field on the wire, read before `projects`: at this point there is nothing to
//! validate the count against.
//!
//! Deliberately a flat constant rather than a limit derived from the whitelist.
//! The derived limit is nMaxProjects below, which is gated on !OutOfSyncByAge()
//! and so is not in force during initial sync -- which is exactly when this has
//! to hold.
constexpr uint64_t MAX_MANIFEST_PART_HASHES = 1024;

//! \brief Maximum number of project entries a manifest may declare.
//!
//! The companion to MAX_MANIFEST_PART_HASHES, and deliberately the same value
//! rather than a second magic number: a manifest cannot carry more dentries than
//! it carries parts. The publisher emits exactly one part per dentry plus one for
//! the beacon list (partc and BeaconList_c are hardcoded 0), so parts =
//! dentries + 1.
//!
//! Which means the effective headroom is a little under the constant, and that
//! is the number worth remembering when judging whether this is generous:
//!
//!     1024 parts  ->  1023 dentries  ->  ~1020 real projects
//!
//! because three of the dentries are the injected pseudo-projects --
//! VerifiedBeacons, ProjectsAllCpidTotalCredits and ProjectPublicKeys -- which
//! ride in this vector without being whitelist entries. Against a current
//! whitelist of 17-18, that is roughly sixty times over.
//!
//! Bounds the ALLOCATION, and has to be a flat constant for the same reason the
//! part-hash cap is: nMaxProjects below is derived from the whitelist and gated
//! on !OutOfSyncByAge(), so it is not in force during initial sync, which is
//! when this needs to hold.
//!
//! Without it a dentry vector is bounded only by the message ceiling, and a
//! dentry costs about 20 bytes on the wire against roughly 88 resident -- two
//! std::string plus scalars -- so the deserialization amplifies about 4.4x.
constexpr uint64_t MAX_MANIFEST_PROJECTS = MAX_MANIFEST_PART_HASHES;

//! Longest string field a manifest may carry: sCManifestName, and each dentry's
//! project and ETag.
//!
//! All three deserialize as plain std::string, which sizes the string from a
//! declared CompactSize before reading anything, so each is a 32 MiB allocation
//! waiting to be asked for. Real values are short -- BOINC project names and
//! HTTP entity tags -- so 1 KiB is an order of magnitude of headroom. At the
//! dentry cap this bounds the string content of a manifest at about 2 MB.
constexpr size_t MAX_MANIFEST_STRING_BYTES = 1024;

//! \brief Maximum wire size of a single part.
//!
//! Deliberately coarse, and NOT the real bound. A part arrives gzipped, so its
//! compressed size says little about what it expands to; what limits the
//! expansion is applied where the part is parsed, as a cap on the number of
//! records (MAX_PART_RECORDS) and on the length of any one of them
//! (MAX_PART_LINE_BYTES), both in scraper.cpp. There is no ceiling on total
//! decompressed bytes, and parsing stays streaming so none is needed.
//!
//! This exists only to stop the compressed bytes being STORED. mapParts is
//! process-global and a manifest may declare up to MAX_MANIFEST_PART_HASHES
//! parts, so without it one peer could park a large multiple of that in memory
//! before anything is ever decompressed.
//!
//! Set well clear of the largest part the derivation admits -- roughly 9 MB
//! compressed under pessimistic assumptions -- because tripping this rejects an
//! honest scraper's part and breaks convergence. It is still half the 32 MiB
//! wire ceiling it replaces for this message type.
//! This bounds one part, not the total held at once. The total is bounded
//! elsewhere and by a different mechanism: manifests accepted before the wallet
//! is in sync carry bCheckedAuthorized = false, and
//! ScraperDeleteUnauthorizedCScraperManifests() removes those on the transition
//! to in-sync, with ~CSplitBlob dropping each part's reference and erasing it
//! from mapParts once the last one goes. Retention for that class is therefore
//! scoped to the sync window rather than to this constant.
//!
//! Worth knowing before adding an aggregate cap here: the parts that a cap
//! would evict are not the ones convergence reads, and the two classes should
//! not be conflated. See the scraper notes in the maintainer documentation.
constexpr size_t MAX_PART_WIRE_BYTES = 16 * 1024 * 1024;

//! \brief The double-SHA256 of zero-length content.
//!
//! A manifest that declares a part with this hash is malformed: RecvPart
//! discards empty parts, so no delivery can ever satisfy such an entry and the
//! manifest could never complete. Computed rather than hardcoded so it cannot
//! drift from the hash function actually in use.
const uint256& EmptyPartHash()
{
    static const uint256 hash = Hash(std::vector<unsigned char>{});
    return hash;
}
} // anonymous namespace

bool CSplitBlob::RecvPart(CNode* pfrom, CDataStream& vRecv)
{
   /* Part of larger hashed blob. Currently only used for scraper data sharing.
    * retrieve parent object from mapBlobParts
    * notify object or ignore if no object found
    * erase from mapAlreadyAskedFor
    */
    // Bound the part before anything touches its contents. Hashing and storing
    // are both proportional to size, and nothing upstream of here limits what a
    // peer may send in a single part message.
    if (vRecv.size() > MAX_PART_WIRE_BYTES)
    {
        if (pfrom)
        {
            LOCK(cs_ScraperGlobals);

            pfrom->Misbehaving(SCRAPER_MISBEHAVING_NODE_BANSCORE / 5);
            LogPrintf("WARNING: CSplitBlob::RecvPart: Oversized part (%u bytes) received from %s. Adding %u banscore.",
                      vRecv.size(), pfrom->addr.ToString(), SCRAPER_MISBEHAVING_NODE_BANSCORE / 5);
        }

        return error("Oversized part received!");
    }

    // An empty part carries no data and can never satisfy a manifest's part
    // list. Receiving one is a peer or filesystem condition, not a programming
    // error, so discard it rather than aborting: the caller reports the failure
    // and a peer that sent it earns the same banscore as a spurious part.
    if (vRecv.empty())
    {
        if (pfrom)
        {
            LOCK(cs_ScraperGlobals);

            pfrom->Misbehaving(SCRAPER_MISBEHAVING_NODE_BANSCORE / 5);
            LogPrintf("WARNING: CSplitBlob::RecvPart: Empty part received from %s. Adding %u banscore.",
                      pfrom->addr.ToString(), SCRAPER_MISBEHAVING_NODE_BANSCORE / 5);
        }

        return error("Empty part received!");
    }

    auto& ss = vRecv;
    uint256 hash(Hash(ss));
    if (g_peerman) g_peerman->ForgetInventoryRequest(CInv(MSG_PART, hash));

    LOCK(cs_mapParts);

    auto ipart = mapParts.find(hash);

    if (ipart != mapParts.end())
    {
        CPart& part = ipart->second;

        if (!part.present())
        {
            LogPrint(BCLog::LogFlags::MANIFEST, "received part %s %u refs", hash.GetHex(), (unsigned) part.refs.size());

            part.data = SerializeData(vRecv.begin(), vRecv.end());
            for (const auto& ref : part.refs)
            {
                CSplitBlob& split = *ref.first;

                LOCK(split.cs_manifest);

                ++split.cntPartsRcvd;

                // Invariant: cntPartsRcvd <= vParts.size(). This is a theorem of
                // the counter's writers, not an assumption: addPart() and
                // addPartData() pair each new vParts slot with one immediate
                // count (part already present) or with one refs entry that
                // this branch counts, and this branch counts each ref exactly
                // once, on the part's single absent-to-present transition
                // (part data is never cleared while refs exist). So the count
                // equals the number of slots whose parts are present.
                //
                // Assume() rather than a bare assert: it halts in
                // ABORT_ON_FAILED_ASSUME builds, so a future edit that breaks the
                // writer discipline fails loudly in development, and it is a
                // no-abort identity in production -- this runs on peer data, and
                // the failure mode is benign anyway: isComplete() compares with
                // equality, so an overshot manifest never completes and is culled
                // like any other stalled one.
                //
                // The counts are read into locals under cs_manifest first:
                // Assume() wraps its argument in a lambda, and thread-safety
                // analysis does not carry lock-held state across lambda
                // boundaries.
                const size_t parts_received = split.cntPartsRcvd;
                const size_t parts_declared = split.vParts.size();
                if (!Assume(parts_received <= parts_declared)) {
                    LogPrintf("WARN: %s: part %s pushed a manifest to %u received parts "
                              "against %u declared; the count is corrupt, so the manifest "
                              "will never complete and will be culled.",
                              __func__, hash.GetHex(),
                              (unsigned)parts_received, (unsigned)parts_declared);
                }

                if (split.isComplete())
                {
                    split.Complete();
                }
            }
            return true;
        }
        else
        {
            LogPrint(BCLog::LogFlags::MANIFEST, "received duplicate part %s", hash.GetHex());
            return false;
        }
    }
    else
    {
        if (pfrom)
        {
            LOCK(cs_ScraperGlobals);

            pfrom->Misbehaving(SCRAPER_MISBEHAVING_NODE_BANSCORE / 5);
            LogPrintf("WARNING: CSplitBlob::RecvPart: Spurious part received from %s. Adding %u banscore.",
                     pfrom->addr.ToString(), SCRAPER_MISBEHAVING_NODE_BANSCORE / 5);
        }
        return error("Spurious part received!");
    }
}

bool CSplitBlob::isComplete() const EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest)
{
    return (!m_publish_in_progress && cntPartsRcvd == vParts.size());
}

void CSplitBlob::addPart(const uint256& ihash)
{
    LOCK2(cs_mapParts, cs_manifest);

    // No guard here: addPart() returns void and so cannot reject anything. The
    // empty-part-hash check that used to sit here as an assert is enforced by
    // CScraperManifest::UnserializeCheck(), which can refuse the whole manifest.
    unsigned n = vParts.size();
    auto rc = mapParts.emplace(ihash,CPart(ihash));
    CPart& part = rc.first->second;

    /* add to local vector */
    vParts.push_back(&part);

    if (part.present()) cntPartsRcvd++;

    /* nature of set ensures no duplicates */
    part.refs.emplace(this, n);
}

int CSplitBlob::addPartData(CDataStream&& vData, const bool& publish_in_progress)
{
    LOCK2(cs_mapParts, cs_manifest);

    m_publish_in_progress = publish_in_progress;

    // Our own publishing path. RecvPart's return value is discarded below, so
    // anything RecvPart would refuse has to be refused HERE -- before mapParts
    // and vParts are touched -- or the caller gets a valid index for a part
    // that will never hold data, Complete() is still called, and the manifest
    // is advertised with a part no peer can ever be served.
    //
    // A zero-byte part file: a truncated write, a full disk, an interrupted
    // gzip.
    if (vData.empty())
    {
        LogPrintf("ERROR: %s: refusing to add an empty part to the manifest.", __func__);
        return -1;
    }

    // And oversize, for the same reason in the other direction: a part this
    // side accepts but every receiver rejects would leave the published
    // manifest permanently incompletable, project-wide. The write side has to
    // agree with the read side.
    if (vData.size() > MAX_PART_WIRE_BYTES)
    {
        LogPrintf("ERROR: %s: refusing to add a %u byte part to the manifest; the maximum is %u.",
                  __func__, vData.size(), MAX_PART_WIRE_BYTES);
        return -1;
    }

    uint256 hash(Hash(vData));

    auto it = mapParts.emplace(hash, CPart(hash));

    /* common part */
    CPart& part = it.first->second;
    unsigned n = vParts.size();
    vParts.push_back(&part);

    part.refs.emplace(this, n);

    /* check if the part already has data */
    if (!part.present())
    {
        /* missing data; use the supplied data */
        CSplitBlob::RecvPart(nullptr, vData);
    }
    else
    {
        // The data is here already, because another object or an earlier slot of this one references the same
        // part. RecvPart() counts a reference when the part's data arrives, so it does not count this one. It is
        // counted here, as addPart() counts a part whose data is present.
        ++cntPartsRcvd;
    }

    return n;
}

// Takes a lock on cs_mapParts.
CSplitBlob::~CSplitBlob()
{
    LOCK(cs_mapParts);

    for (unsigned int n = 0; n < vParts.size(); ++n)
    {
        CPart& part = *vParts[n];

        part.refs.erase(std::pair<CSplitBlob*, unsigned int>(this, n));

        if (part.refs.empty()) mapParts.erase(part.hash);
    }
}

void CSplitBlob::UseAsSource(CNode* pfrom) EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest, CSplitBlob::cs_mapParts)
{
    if (pfrom)
    {
        for (const CPart* part : vParts)
        {
            if (!part->present())
            {
                /*Actually request the part. Inventory system will prevent redundant requests.*/
                if (g_peerman) g_peerman->AskFor(pfrom, CInv(MSG_PART, part->hash));
            }
        }
    }
}

bool CSplitBlob::PartNeeded(const uint256& hash)
{
    LOCK(cs_mapParts);

    const auto part = mapParts.find(hash);

    return part != mapParts.end() && !part->second.present();
}

bool CSplitBlob::CopyPart(const uint256& hash, CDataStream& out)
{
    LOCK(cs_mapParts);

    auto ipart = mapParts.find(hash);

    if (ipart != mapParts.end())
    {
        if (ipart->second.present())
        {
            out = ipart->second.getReader();
            return true;
        }
    }
    return false;
}

CScraperManifest::CScraperManifest() {}

CScraperManifest::CScraperManifest(CScraperManifest& manifest)
{
    // The custom copy constructor here is to copy everything except the mutex cs_manifest, which is actually taken during
    // the copy.
    LOCK(manifest.cs_manifest);

    phash = manifest.phash;
    sCManifestName = manifest.sCManifestName;

    pubkey = manifest.pubkey;
    signature = manifest.signature;

    projects = manifest.projects;

    BeaconList = manifest.BeaconList;
    BeaconList_c = manifest.BeaconList_c;
    ConsensusBlock = manifest.ConsensusBlock;
    nTime = manifest.nTime;

    nContentHash = manifest.nContentHash;

    bCheckedAuthorized = manifest.bCheckedAuthorized;

    vParts = manifest.vParts;
    cntPartsRcvd = manifest.cntPartsRcvd;
}

bool CScraperManifest::AlreadyHave(CNode* pfrom, const CInv& inv) EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    if (MSG_PART == inv.type)
    {
        // The part store answers for a part, as it does for a peer's announcement of one. SendMessages sends
        // a queued request for a part while a manifest object on this node references the part and its data
        // has not arrived. The reply to a request for any other part is of no use here.
        return !PartNeeded(inv.hash);
    }

    if (MSG_SCRAPERINDEX != inv.type)
    {
        // For any other objects, just say that we do not need it:
        return true;
    }

   // Inventory notification about scraper data index--see if we already have it.
   // If yes, relay pfrom to Parts system as a fetch source and return true
   // else return false.
    auto found = mapManifest.find(inv.hash);
    if (found != mapManifest.end())
    {
        // Only record UseAsSource if manifest is current to avoid spurious parts.
        {
            // The lock order is important here
            LOCK2(cs_mapParts, found->second->cs_manifest);

            if (found->second->IsManifestCurrent()) found->second->UseAsSource(pfrom);
        }

        return true;
    }
    else
    {
        if (pfrom) LogPrint(BCLog::LogFlags::MANIFEST, "new manifest %s from %s", inv.hash.GetHex(), pfrom->addrName);
        return false;
    }
}

void CScraperManifest::PushInvTo(CNode* pto) EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest,
                                                                      CSplitBlob::cs_mapParts)
{
    // Announce the manifests whose parts are all here. A peer that takes a manifest from this node asks this node
    // for the parts it lacks, so a manifest is announced when this node can supply every one of them.
    for (auto const& obj : mapManifest)
    {
        if (!WITH_LOCK(obj.second->cs_manifest, return obj.second->isComplete())) continue;

        pto->PushInventory(CInv(MSG_SCRAPERINDEX, obj.first));
    }
}

// The exclusive lock on cs_mapParts is required because the part hashes are serialized as part of the manifest
// serialization. These hashes are contained in the part objects in the mapParts, which is POINTED TO by the manifest
// vParts vector. We need to ensure that the mapParts is not changing while the vParts vector is traversed.
CDataStream CScraperManifest::SerializeForSend(const std::shared_ptr<CScraperManifest>& manifest)
EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_mapParts)
{
    LOCK(manifest->cs_manifest);

    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss << *manifest;

    return ss;
}

void CScraperManifest::dentry::Serialize(CDataStream& ss) const
{
    ss << project;
    ss << ETag;
    ss << LastModified;
    ss << part1 << partc;
    ss << GridcoinTeamID;
    ss << current;
    ss << last;
}

void CScraperManifest::dentry::Unserialize(CDataStream& ss)
{
    // Bounded at the length prefix. Plain `ss >> project` reads a CompactSize
    // and resizes the string to it before reading anything back, so a dentry
    // declaring 32 MiB costs that allocation from a message a few bytes long.
    // Capping the NUMBER of dentries does nothing about the size of each one.
    ss >> LIMITED_STRING(project, MAX_MANIFEST_STRING_BYTES);
    ss >> LIMITED_STRING(ETag, MAX_MANIFEST_STRING_BYTES);
    ss >> LastModified;
    ss >> part1 >> partc;
    ss >> GridcoinTeamID;
    ss >> current;
    ss >> last;
}

void CScraperManifest::SerializeWithoutSignature(CDataStream& ss) const
EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest, CSplitBlob::cs_mapParts)
{
    WriteCompactSize(ss, vParts.size());
    for (const CPart* part : vParts)
    {
        ss << part->hash;
    }

    ss << pubkey;
    ss << sCManifestName;
    ss << nTime;
    ss << ConsensusBlock;
    ss << BeaconList << BeaconList_c;
    ss << projects;
    ss << nContentHash;
}

// This is to compare manifest content quickly. We just need the parts and the consensus block.
void CScraperManifest::SerializeForManifestCompare(CDataStream& ss) const
EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest, CSplitBlob::cs_mapParts)
{
    WriteCompactSize(ss, vParts.size());
    for (const CPart* part : vParts)
    {
        ss << part->hash;
    }

    ss << ConsensusBlock;
}

void CScraperManifest::Serialize(CDataStream& ss) const
EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest, CSplitBlob::cs_mapParts)
{
    SerializeWithoutSignature(ss);
    ss << signature;
}


// This is the complement to IsScraperAuthorizedToBroadcastManifests in the scraper.
// It is used to determine whether received manifests are authorized.
//
// This check is SKIPPED while the receiving node is out of sync, at the
// ScraperOutOfSync() branch in UnserializeCheck(). That is deliberate and is
// documented there. It is safe because of a design property that is easy to miss
// when reading this function alone:
//
//   An in-sync node TERMINATES a rogue manifest rather than passing it on.
//   RecvManifest() emplaces speculatively, UnserializeCheck() rejects an
//   unauthorized key here, and the caller then erases the entry and scores the
//   sender. The MSG_SCRAPERINDEX relay runs from Complete(), which is reached
//   only on success -- so an unauthorized manifest is not stored, not served and
//   not relayed.
//
// Since the great majority of nodes on a working network are in sync, injection
// cannot propagate through them: every victim needs a direct connection from the
// attacker. The exposure is point to point, not network wide, which is why the
// skip is tolerable rather than alarming.
bool CScraperManifest::IsManifestAuthorized(int64_t& nTime, CPubKey& PubKey, unsigned int& banscore_out)
EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    bool bIsValid = PubKey.IsValid();

    if (!bIsValid) return false;

    CKeyID ManifestKeyID = PubKey.GetID();

    CTxDestination ManifestAddress(ManifestKeyID);

    // This is the address corresponding to the manifest public key.
    std::string sManifestAddress = EncodeDestination(ManifestAddress);

    AppCacheSectionExt mScrapersExtended = GetExtendedScrapersCache();

    // Now mScrapersExtended is up to date. Walk and see if there is an entry with a value of true that matches
    // manifest address. If so the manifest is authorized. Note that no grace period has to be considered
    // for the authorized case. To prevent islanding in the unauthorized case, we must allow a grace period
    // before we return a banscore > 0. The grace period must extend SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD
    // from the timestamp of the last updated entry in mScraperExt or the time the wallet went in sync, whichever is later.
    bool bAuthorized = false;
    int64_t nLastFalseEntryTime = 0;
    int64_t nGracePeriodEnd = 0;

    for (auto const& entry : mScrapersExtended)
    {
        if (entry.second.value == "true" || entry.second.value == "1")
        {
            // If the entry key (address) matches the manifest address, then the scraper is authorized, so
            // set banscore_out equal to 0 and bAuthorized = true and break.
            if (sManifestAddress == entry.first)
            {
                banscore_out = 0;
                bAuthorized = true;
                break;
            }
        }
        else
            // Track the latest timestamp of the false/deleted entries.
            nLastFalseEntryTime = std::max(nLastFalseEntryTime, entry.second.timestamp);
    }

    // Check for excessive manifest publishing rate by the associated scraper. If the maximum rate is exceeded
    // Then return false. This is exempt from the grace period below.
    if (IsScraperMaximumManifestPublishingRateExceeded(nTime, PubKey))
    {
        // Immediate ban
        banscore_out = gArgs.GetArg("-banscore", 100);
        return false;
    }

    if (bAuthorized)
    {
        return true;
    }
    else
    {
        LOCK(cs_ScraperGlobals);

        nGracePeriodEnd = std::max<int64_t>(g_nTimeBestReceived.load(), nLastFalseEntryTime)
                + SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD;

        // If the current time is past the grace period end then set SCRAPER_MISBEHAVING_NODE_BANSCORE, otherwise 0.
        if (nGracePeriodEnd < GetAdjustedTime())
        {
            banscore_out = SCRAPER_MISBEHAVING_NODE_BANSCORE;
        }
        else
        {
            banscore_out = 0;
        }

        LogPrintf("WARNING: CScraperManifest::IsManifestAuthorized: Manifest from %s is not authorized.", sManifestAddress);

        return false;
    }
}

[[nodiscard]] bool CScraperManifest::UnserializeCheck(CDataStream& ss, unsigned int& banscore_out,
                                                     const bool v15_enabled)
EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest, CSplitBlob::cs_manifest)
{
    const auto pbegin = ss.begin();

    std::vector<uint256> vph;

    {
        // Read the part-hash vector by hand rather than with `ss >> vph`. The
        // vector deserializer grows in 5,000,000/sizeof(T) element steps and
        // allocates against the declared count before reading the data behind
        // it, so a short message declaring a large count costs a multi-megabyte
        // allocate-and-memset before the stream runs dry and throws. Checking
        // the CompactSize prefix is the only point at which that is preventable.
        const uint64_t part_count = ReadCompactSize(ss);

        if (part_count > MAX_MANIFEST_PART_HASHES) {
            // Reject the manifest without penalising the peer, and say so
            // explicitly rather than leaning on RecvManifest's zero
            // initialisation: a ceiling this far above any legitimate manifest
            // must not ban if it ever turns out to be wrong. Nothing in this
            // function has written banscore_out yet -- IsManifestAuthorized()
            // below is the first -- so this cannot override a decision already
            // made.
            banscore_out = 0;

            return error("CScraperManifest::UnserializeCheck: manifest declares %u part hashes, "
                         "maximum is %u", part_count, MAX_MANIFEST_PART_HASHES);
        }

        vph.resize(part_count);

        for (uint256& ph : vph) {
            ss >> ph;
        }
    }

    ss >> pubkey;
    // Same treatment, same reason.
    ss >> LIMITED_STRING(sCManifestName, MAX_MANIFEST_STRING_BYTES);
    ss >> nTime;

    // This will set the bCheckAuthorized flag to false if a message
    // is received while the wallet is not in sync. If in sync and
    // the manifest is authorized, then set the checked flag to true,
    // otherwise terminate the unserializecheck and return false,
    // which will also result in an increase in banscore, if past the grace period.
    //
    // THE SKIP BELOW IS DELIBERATE AND LOAD-BEARING. Do not "fix" it by gating
    // manifest ingest on sync state, and do not add a getmanifests message. Two
    // separate reasons, both of which cost more than the skip does:
    //
    //   1. Authorization is evaluated against the appcache, which is not usable
    //      while out of sync. Checking anyway would ban a NEWLY AUTHORIZED
    //      scraper, because this node cannot yet see the authorization.
    //
    //   2. Refill precedes housekeeping, and that ORDERING is the safety
    //      property. PushInvTo() fires at the version handshake and is not gated
    //      on our own sync state, so a syncing node fills to a complete manifest
    //      set within seconds of connecting, while housekeeping stays blocked
    //      until in sync. Housekeeping's first pass therefore always sees a
    //      COMPLETE set. Gating ingest here inverts that: refill would begin
    //      after sync, concurrent with housekeeping, so the first pass could run
    //      on a PARTIAL set. Because the supermajority denominator is the
    //      locally observed scraper count, a partial set can self-converge on a
    //      minority view, permanently latch bMinHousekeepingComplete, and
    //      thereafter return INVALID for legitimate superblocks -- a stall, and
    //      honest peers banned. Scrapers are also quiescent roughly 20 hours in
    //      24, so a node syncing in the quiet window would hold no manifests at
    //      all for hours under such a gate.
    //
    // What makes the skip acceptable is documented above IsManifestAuthorized():
    // an in-sync node terminates a rogue manifest instead of relaying it, so the
    // exposure is point to point rather than network wide. The bounds checks in
    // this function are what actually limit what an unauthenticated sender can
    // cost us.
    if (ScraperOutOfSync())
    {
        bCheckedAuthorized = false;

        LogPrint(BCLog::LogFlags::MANIFEST, "CScraperManifest::UnserializeCheck: accepting manifest "
                 "\"%s\" without an authorization check: this node is out of sync. See the "
                 "comment above for why this is deliberate.", sCManifestName);
    }
    else if (IsManifestAuthorized(nTime, pubkey, banscore_out))
    {
        bCheckedAuthorized = true;
    }
    else
    {
        return error("CScraperManifest::UnserializeCheck: Unapproved scraper ID");
    }

    // A scraper names a manifest with the address of the key it signs the
    // manifest with. A manifest whose name is not that address is refused. This
    // does not depend on the sync state. banscore_out is not written.
    // IsManifestAuthorized() may have set it above.
    const std::string key_address = EncodeDestination(CTxDestination(pubkey.GetID()));

    if (sCManifestName != key_address)
    {
        return error("CScraperManifest::UnserializeCheck: manifest named \"%s\" is not named with the "
                     "address of its key, %s", SanitizeString(sCManifestName), key_address);
    }

    // We need to do an additional check here for non-current manifests, because the sending node may not
    // be filtering it on the send side, depending on the version on the sending node. Also, the
    // AlreadyHave only checks for whether the manifest is current if it is already in the map.
    if (!IsManifestCurrent())
    {
        return error("CScraperManifest::UnserializeCheck: Received non-current manifest.");
    }

    ss >> ConsensusBlock;
    ss >> BeaconList >> BeaconList_c;
    {
        // Read by hand for the same reason as the part-hash vector above: the
        // default vector deserializer allocates against the declared count
        // before reading what backs it, so only a check on the CompactSize
        // prefix prevents the allocation.
        const uint64_t project_count = ReadCompactSize(ss);

        if (project_count > MAX_MANIFEST_PROJECTS) {
            // banscore_out is deliberately NOT set here, unlike the part-hash
            // cap. That one runs before anything has written it;
            // IsManifestAuthorized() has already run by this point and may have
            // recorded a verdict, so assigning would override a decision
            // already made.
            return error("CScraperManifest::UnserializeCheck: manifest declares %u projects, "
                         "maximum is %u", project_count, MAX_MANIFEST_PROJECTS);
        }

        projects.resize(project_count);

        for (dentry& project_entry : projects) {
            ss >> project_entry;
        }
    }

    // Reference validity. The comparison is >= rather than >: the ranges are
    // inclusive, so partc == 0 names exactly one part and a reference ending at
    // vph.size() names one PAST the end. ResolvePartsFor in quorum.cpp guards
    // the index it reads, but ScraperConstructConvergedManifestByProject in scraper.cpp
    // indexes vParts[part1] unguarded, so admitting that value here is not
    // harmless. An empty vph is rejected by the same comparison, which is
    // correct: a manifest with no parts carries nothing.
    //
    // Negative starts are rejected EXPLICITLY, and the range arithmetic is done
    // in int64_t.
    //
    // BeaconList and part1 are int (default -1) while BeaconList_c and partc are
    // unsigned. Writing this as `part1 + partc >= vph.size()` converts part1 to
    // unsigned before the addition, so part1 = -1 with partc = 1 wraps to 0 and
    // PASSES -- and the coverage loop below, iterating an unsigned i from
    // 0xFFFFFFFF, contributes nothing, so the manifest can still be fully
    // covered by its other references. The result is an accepted manifest whose
    // dentry holds part1 = -1, and quorum.cpp guards only the upper bound while
    // scraper.cpp does not guard at all: vParts[-1], dereferenced.
    //
    // int64_t holds every int and every unsigned, so no operand is converted and
    // a negative start stays negative.
    if (BeaconList < 0
        || static_cast<int64_t>(BeaconList) + BeaconList_c >= static_cast<int64_t>(vph.size()))
    {
        return error("CScraperManifest::UnserializeCheck: beacon part out of range");
    }

    for (const dentry& prj : projects)
    {
        if (prj.part1 < 0
            || static_cast<int64_t>(prj.part1) + prj.partc >= static_cast<int64_t>(vph.size()))
        {
            return error("CScraperManifest::UnserializeCheck: project part out of range");
        }
    }

    // Coverage. The checks above reject references pointing outside vph; this
    // rejects the converse -- parts declared and then never referenced by the
    // beacon list or any project. Without it a manifest may declare parts it
    // never uses, and every one is registered in the process-global mapParts by
    // addPart() below and held until the manifest ages out of the retention
    // window. Reclamation is refcount-driven (~CSplitBlob) and therefore only
    // happens after the fact, which is sufficient for housekeeping and not
    // sufficient against a peer constructing manifests to sit in that window.
    //
    // This needs no whitelist, no registry and no sync state, so unlike the
    // project-count cap below it behaves identically during initial sync. It is
    // also purely intra-message: it reads only fields of this manifest and says
    // nothing about whether the part DATA has arrived, so it is unaffected by
    // the order in which parts or manifests are received.
    //
    // banscore_out is deliberately not touched, unlike the length-prefix cap
    // above: IsManifestAuthorized() has already run by this point and may have
    // set a score, so assigning here would override a decision already made.
    {
        std::vector<bool> referenced(vph.size(), false);

        // The bounds test in each loop is belt-and-suspenders. The range checks
        // above already reject any reference that reaches this far, so it cannot
        // fire today -- but it is what stands between a weakened check up there
        // and an out-of-bounds write down here, and an index that is skipped
        // simply reads as uncovered and is rejected below.
        // int64_t for the same reason as the range checks above: an unsigned
        // induction variable starting from a negative index begins at
        // 0xFFFFFFFF, fails its own condition immediately, and silently marks
        // nothing -- which reads as "covered by something else" rather than as
        // the malformed reference it is.
        for (int64_t i = BeaconList; i <= static_cast<int64_t>(BeaconList) + BeaconList_c
                                     && i < static_cast<int64_t>(referenced.size()); ++i)
        {
            if (i >= 0) referenced[i] = true;
        }

        for (const dentry& prj : projects)
        {
            for (int64_t i = prj.part1; i <= static_cast<int64_t>(prj.part1) + prj.partc
                                        && i < static_cast<int64_t>(referenced.size()); ++i)
            {
                if (i >= 0) referenced[i] = true;
            }
        }

        for (size_t i = 0; i < referenced.size(); ++i)
        {
            if (!referenced[i])
            {
                return error("CScraperManifest::UnserializeCheck: part %u is declared but never "
                             "referenced by the beacon list or a project", i);
            }
        }
    }

    // It is not reasonable for a manifest to contain more than nMaxProjects, where this is
    // calculated by dividing the current whitelist size by the CONVERGENCE_BY_PROJECT_RATIO,
    // taking the ceiling and then adding 2. The motivation behind this is the corner case where
    // the whitelist has been reduced in size by that ratio as a corrective action in the situation
    // where suddenly a number of projects are not available, and a convergence was not able to be formed.
    // Then existing manifests on the network would have the reciprocal of that ratio projects. I
    // take the ceiling and add 2 for a safety measure. For a CONVERGENCE_BY_PROJECT_RATIO of 0.75, which
    // is the network default, and a whitelist count of 20, this would come out to ceil(20.0/0.75)+2 = 29.
    // Or if the whitelist were suddenly reduced from 20 to 15, then it would be ceil(15.0/0.75)+2 = 22.
    // Note that this places limits on the change of the whitelist without causing nodes to ban the scrapers
    // But it is exceedingly unlikely to need to change the whitelist by more than this ratio.
    // Let's look at several scenarios to see the actual constraints using a
    // CONVERGENCE_BY_PROJECT_RATIO of 0.75 ...

    // Whitelist = 0 .... nMaxProjects = 2. (So whitelist could be reduced by 2 from 2 to 0 without tripping.)
    // Whitelist = 1 .... nMaxProjects = 4. (So whitelist could be reduced by 3 from 4 to 1 without tripping.)
    // Whitelist = 5 .... nMaxProjects = 9. (So whitelist could be reduced by 4 from 9 to 5 without tripping.)
    // Whitelist = 10 ... nMaxProjects = 16. (So whitelist could be reduced by 6 from 16 to 10 without tripping.)
    // Whitelist = 15 ... nMaxProjects = 22. (So whitelist could be reduced by 7 from 22 to 15 without tripping.)
    // Whitelist = 20 ... nMaxProjects = 29. (So whitelist could be reduced by 9 from 29 to 20 without tripping.)

    // There is also a clamp on the divisor to ensure it is never less than 0.5, even if the CONVERGENCE_BY_PROJECT_RATIO
    // is set to below 0.5, both to prevent a divide by zero exception, and also prevent unreasonably lose limits. So this
    // means the loosest limit that is allowed is essentially 2 * whitelist + 2.

    // Note that the whitelist size is taken from the snapshot including all projects but deleted.
    // GreylistState::NONE: this is a pure ALL_BUT_DELETED membership COUNT (the overlay
    // rewrites status, never membership of this filter, so the integer is identical
    // either way) -- and it removes a live greylist-cache dependency from a path that
    // feeds a peer-banning decision.
    const unsigned int nMaxProjects = static_cast<unsigned int>(
        std::ceil(static_cast<double>(GRC::GetWhitelist().Snapshot(GRC::GreylistState::NONE,
                      GRC::ProjectEntry::ProjectFilterFlag::ALL_BUT_DELETED).size()) /
                  std::max(0.5, CONVERGENCE_BY_PROJECT_RATIO.load())) + 2);

    // The two sides of this comparison count different things, and at v15 they
    // stop doing so.
    //
    // projects.size() counts every dentry, including the pseudo-projects the
    // publisher injects (MANIFEST_PSEUDO_PROJECTS). nMaxProjects is derived from
    // the whitelist alone, and none of those is a whitelist entry. The +2 and
    // the divisor above exist to tolerate the whitelist SHRINKING between the
    // publisher's snapshot and the receiver's without banning an honest scraper;
    // the pseudo-projects were spending that tolerance instead. Measured on
    // mainnet: 19 dentries against a limit of 24-25, so three of a five-to-six
    // margin went to entries the formula never accounted for, and every
    // pseudo-project added in future narrowed it again.
    //
    // Gated because correcting it changes when a node BANS a peer, at
    // -banscore, immediately. Nodes on either side of the change would disagree
    // about which manifests are acceptable and would score each other's honest
    // relays, so it has to roll over together rather than on upgrade.
    // Taken from the caller rather than read here.
    //
    // This runs holding cs_mapManifest and cs_manifest, and nBestHeight is
    // guarded by cs_main. Reaching for cs_main from inside those is the
    // ordering net_processing.cpp warns about above its own manifest handling:
    // the net thread takes cs_main and then cs_mapManifest, while the scraper
    // thread takes cs_mapManifest first and reaches authorization from there.
    // Holding both concatenated in the other order is what that comment exists
    // to prevent, so the height is read in RecvManifest() before any of these
    // locks are acquired.
    const unsigned int max_projects = v15_enabled
        ? nMaxProjects + MANIFEST_PSEUDO_PROJECTS.size()
        : nMaxProjects;

    if (!OutOfSyncByAge() && projects.size() > max_projects)
    {
        // Immediately ban the node from which the manifest was received.
        banscore_out = gArgs.GetArg("-banscore", 100);

        return error("CScraperManifest::UnserializeCheck: Too many projects in the manifest.");
    }

    // A scraper publishes a manifest in one layout. The beacon list is part 0
    // alone, project n is part n + 1 alone, counting the projects from 0, and
    // there is no other part. A manifest in another layout is refused. This does
    // not depend on the sync state. banscore_out is not written. The tests above
    // may have set it. This test is after them, so a manifest that one of them
    // refuses is refused as it was. A scraper that is to publish another layout
    // needs this test changed on the nodes first.
    if (BeaconList != 0 || BeaconList_c != 0 || vph.size() != projects.size() + 1)
    {
        return error("CScraperManifest::UnserializeCheck: manifest is not in the layout of a published "
                     "manifest: beacon list at part %i and %u parts after it, %u parts, %u projects",
                     BeaconList, BeaconList_c, vph.size(), projects.size());
    }

    for (size_t n = 0; n < projects.size(); ++n)
    {
        if (static_cast<int64_t>(projects[n].part1) != static_cast<int64_t>(n) + 1 || projects[n].partc != 0)
        {
            return error("CScraperManifest::UnserializeCheck: manifest is not in the layout of a published "
                         "manifest: project %u at part %i and %u parts after it",
                         n, projects[n].part1, projects[n].partc);
        }
    }

    ss >> nContentHash;

    uint256 hash = Hash(Span<const std::byte>{(std::byte*)&pbegin[0], (std::byte*)&ss.begin()[0]});

    // Bounded like every other wire-driven length in this function, and for the
    // same reason: the default vector deserializer reserves against the declared
    // count before reading what backs it, so a short message can declare a large
    // signature and charge us the allocation on the way to failing.
    //
    // This is reached unauthenticated. The out-of-sync branch above sets
    // bCheckedAuthorized = false and carries on, which is what makes the bounds
    // in this function -- rather than the authorization check -- the thing that
    // limits what an unknown sender can cost.
    //
    // CPubKey::SIGNATURE_SIZE is the largest DER signature CKey::Sign() can
    // produce, so this cannot refuse a signature a scraper actually made.
    ss >> LIMITED_VECTOR(signature, CPubKey::SIGNATURE_SIZE);
    LogPrint(BCLog::LogFlags::MANIFEST, "CScraperManifest::UnserializeCheck: hash of signature = %s",
             Hash(signature).GetHex());

    if (!pubkey.Verify(hash, signature)) return error("CScraperManifest: Invalid manifest signature");

    // A scraper signs a manifest with CKey::Sign(). When v15 is enabled at the
    // height of the best block, a received manifest's signature must have the
    // form that CKey::Sign() writes. Otherwise the form is not tested. This does
    // not depend on the sync state. banscore_out is not written. The tests above
    // may have set it. This test is after them, so a manifest that one of them
    // refuses is refused as it was.
    if (v15_enabled && !CPubKey::CheckSignatureForm(signature))
    {
        return error("CScraperManifest::UnserializeCheck: manifest signature does not have the form that "
                     "CKey::Sign() writes");
    }

    // The signature is the last field of a manifest.
    if (!ss.empty()) return error("CScraperManifest: manifest has data after its signature");

    // Validate the whole part list before registering any of it, so a rejected
    // manifest never leaves half its parts in the shared mapParts.
    for (const uint256& ph : vph)
    {
        if (ph == EmptyPartHash())
        {
            return error("CScraperManifest: manifest declares a part with the empty-content hash");
        }
    }

    for (const uint256& ph : vph)
    {
        addPart(ph);
    }

    return true;
}

bool CScraperManifest::IsManifestCurrent() const EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest)
{
    LOCK(cs_ScraperGlobals);

    // This checks to see if the manifest is current, i.e. not about to be deleted.
    return (nTime >= GetAdjustedTime() - SCRAPER_CMANIFEST_RETENTION_TIME + (int64_t) nScraperSleep / 1000);
}


bool CScraperManifest::DeleteManifest(const uint256& nHash, const bool& fImmediate)
EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    bool fDeleted = false;

    auto iter = mapManifest.find(nHash);

    if (iter != mapManifest.end())
    {
        // phash points at the key of the map entry that holds the manifest. When that entry is erased, point it at the
        // key of the pending-deleted entry instead, or at nothing: a convergence in ConvergedScraperStatsCache can keep
        // the manifest alive after both entries are gone.
        const uint256* phashPending = nullptr;

        if (!fImmediate)
        {
            auto iter2 = mapPendingDeletedManifest.insert(std::make_pair(nHash, std::make_pair(GetAdjustedTime(),
                                                                                               iter->second)));
            if (!iter2.second)
            {
                LogPrintf("WARN: %s: Manifest insertion attempt into pending deleted map failed because an entry with the same "
                          "hash = %s, already exists. This should not happen.", __func__, nHash.GetHex());
            }
            else
            {
                phashPending = &iter2.first->first;
            }
        }

        {
            CScraperManifest_shared_ptr manifest = iter->second;

            LOCK(manifest->cs_manifest);

            manifest->phash = phashPending;
        }

        mapManifest.erase(nHash);

        nManifestGeneration.fetch_add(1);

        // lock cs_ConvergedScraperStatsCache and mark ConvergedScraperStatsCache dirty because a manifest has been deleted
        // that could have been used in the cached convergence, so the convergence may change.
        {
            LOCK(cs_ConvergedScraperStatsCache);

            ConvergedScraperStatsCache.bClean = false;
        }

        fDeleted = true;
    }

    // Note that this will be false if an entry was not found and deleted in the mapManifest.
    return fDeleted;
}

std::map<uint256, std::shared_ptr<CScraperManifest>>::iterator
CScraperManifest::DeleteManifest(std::map<uint256, std::shared_ptr<CScraperManifest>>::iterator& iter,
                                 const bool& fImmediate) EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    // phash points at the key of the map entry that holds the manifest. When that entry is erased, point it at the key
    // of the pending-deleted entry instead, or at nothing: a convergence in ConvergedScraperStatsCache can keep the
    // manifest alive after both entries are gone.
    const uint256* phashPending = nullptr;

    if (!fImmediate)
    {
        auto iter2 = mapPendingDeletedManifest.insert(std::make_pair(iter->first, std::make_pair(GetAdjustedTime(),
                                                                                           iter->second)));
        if (!iter2.second)
        {
            LogPrintf("WARN: %s: Manifest insertion attempt into pending deleted map failed because an entry with the same "
                      "hash = %s, already exists. This should not happen.", __func__, iter->first.GetHex());
        }
        else
        {
            phashPending = &iter2.first->first;
        }
    }

    {
        CScraperManifest_shared_ptr manifest = iter->second;

        LOCK(manifest->cs_manifest);

        manifest->phash = phashPending;
    }

    iter = mapManifest.erase(iter);

    nManifestGeneration.fetch_add(1);

    // lock cs_ConvergedScraperStatsCache and mark ConvergedScraperStatsCache dirty because a manifest has been deleted
    // that could have been used in the cached convergence, so the convergence may change. This is not conditional, because
    // the iterator must be valid.
    {
        LOCK(cs_ConvergedScraperStatsCache);

        ConvergedScraperStatsCache.bClean = false;
    }
    return iter;
}

unsigned int CScraperManifest::DeletePendingDeletedManifests() EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest)
{
    unsigned int nDeleted = 0;

    int64_t nDeleteThresholdTime = 0;
    {
        LOCK(cs_ScraperGlobals);

        nDeleteThresholdTime = GetAdjustedTime() - nScraperSleep / 1000;
    }

    std::map<uint256, std::pair<int64_t, std::shared_ptr<CScraperManifest>>>::iterator iter;
    for (iter = mapPendingDeletedManifest.begin(); iter != mapPendingDeletedManifest.end();)
    {
        // Delete any entry more than nScraperSleep old.
        if (iter->second.first < nDeleteThresholdTime)
        {
            // A convergence in ConvergedScraperStatsCache can keep the manifest alive after this entry is erased, so
            // phash must not be left pointing at the entry's key.
            {
                CScraperManifest_shared_ptr manifest = iter->second.second;

                LOCK(manifest->cs_manifest);

                manifest->phash = nullptr;
            }

            iter = mapPendingDeletedManifest.erase(iter);
            ++nDeleted;
        }
        else
        {
            ++iter;
        }
    }

    return nDeleted;
}

bool CScraperManifest::RecvManifest(CNode* pfrom, CDataStream& vRecv)
{
    // General procedure here:
    //
    // Index object for scraper data.
    // deserialize message
    // hash
    // see if we do not already have it
    // validate the message
    // populate the maps
    // request parts

    unsigned int banscore = 0;

    // hash the object
    uint256 hash(Hash(vRecv));

    // Read the chain height BEFORE taking any of the manifest locks, and let go
    // of cs_main again immediately. UnserializeCheck() needs to know whether
    // v15 is enabled at that height, but it runs under cs_mapManifest and
    // cs_manifest, and taking cs_main from there is the lock ordering
    // net_processing.cpp explicitly avoids for this same pair.
    const bool v15_enabled = WITH_LOCK(cs_main, return IsV15Enabled(nBestHeight));

    LOCK(cs_mapManifest);

    // see if we do not already have it
    if (AlreadyHave(pfrom, CInv(MSG_SCRAPERINDEX, hash)))
    {
        LogPrint(BCLog::LogFlags::SCRAPER, "INFO: ScraperManifest::RecvManifest: Already have CScraperManifest %s from "
                                           "node %s.", hash.GetHex(), pfrom->addrName);
        return false;
    }

    CScraperManifest_shared_ptr manifest = std::shared_ptr<CScraperManifest>(new CScraperManifest());

    const auto it = mapManifest.emplace(hash, manifest);

    {
        // Hold cs_mapParts together with cs_manifest in canonical order. UnserializeCheck() calls
        // addPart() which acquires both locks via LOCK2. Without cs_mapParts held here, the recursive
        // re-lock of cs_manifest inside addPart() establishes the reverse ordering cs_manifest ->
        // cs_mapParts, conflicting with the canonical cs_mapParts -> cs_manifest lock ordering
        // established by the LOCK2(cs_mapParts, manifest->cs_manifest) below.
        LOCK2(cs_mapParts, manifest->cs_manifest);

        // The phash in the manifest points to the actual hash which is the index to the element in the map.
        manifest->phash = &it.first->first;

        try
        {
            if (!manifest->UnserializeCheck(vRecv, banscore, v15_enabled))
            {
                mapManifest.erase(hash);
                LogPrint(BCLog::LogFlags::MANIFEST, "invalid manifest %s received", hash.GetHex());

                if (pfrom)
                {
                    LogPrintf("WARNING: CScraperManifest::RecvManifest: Invalid manifest %s received from %s. Increasing banscore "
                              "by %u.", hash.GetHex(), pfrom->addr.ToString(), banscore);
                    pfrom->Misbehaving(banscore);
                }
                return false;
            }
        } catch(std::ios_base::failure& e)
        {
            mapManifest.erase(hash);
            LogPrint(BCLog::LogFlags::MANIFEST, "invalid manifest %s received", hash.GetHex());

            if (pfrom)
            {
                LogPrintf("WARNING: CScraperManifest::RecvManifest: Invalid manifest %s received from %s. Increasing banscore "
                          "by %u.", hash.GetHex(), pfrom->addr.ToString(), banscore);
                pfrom->Misbehaving(banscore);
            }
            return false;
        }
    }

    // lock cs_ConvergedScraperStatsCache and mark ConvergedScraperStatsCache dirty because a new manifest is present,
    // so the convergence may change.
    {
        LOCK(cs_ConvergedScraperStatsCache);

        ConvergedScraperStatsCache.bClean = false;
    }

    // Lock mapParts and relock manifest
    LOCK2(cs_mapParts, manifest->cs_manifest);

    LogPrint(BCLog::LogFlags::MANIFEST, "received manifest %s with %u / %u parts", hash.GetHex(),
             (unsigned) manifest->cntPartsRcvd, (unsigned) manifest->vParts.size());

    if (manifest->isComplete())
    {
        // If we already got all the parts in memory, signal completion...
        manifest->Complete();
    }
    else
    {
        // ... else request missing parts from the sender
        // Note: As an additional buffer to prevent spurious part receipts, if the manifest timestamp is within nScraperSleep
        // of expiration (i.e. about to go on the pending delete list, then do not request missing parts, as it is possible
        // that the manifest will be deleted by the housekeeping loop in between the receipt of the manifest, request for
        // parts, and receipt of parts otherwise.
        if (manifest->IsManifestCurrent()) manifest->UseAsSource(pfrom);
    }

    return true;
}

bool CScraperManifest::addManifest(std::shared_ptr<CScraperManifest> m, CKey& keySign)
EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts)
{
    uint256 hash;

    {
        LOCK(m->cs_manifest);

        m->pubkey = keySign.GetPubKey();

        CDataStream sscomp(SER_NETWORK, 1);
        CDataStream ss(SER_NETWORK, 1);

        // serialize the content for comparison purposes and put in manifest.
        m->SerializeForManifestCompare(sscomp);
        m->nContentHash = Hash(sscomp);

        // serialize the object without its signature and sign the hash of that
        m->SerializeWithoutSignature(ss);

        // A manifest that is not signed is not published. The manifest names its key from the signing key, so there
        // is no other key to hold the signature against: the check before release proves only that the signing did
        // not fail (sigscheme_node.h).
        if (!sigscheme::SignDigest(keySign, m->pubkey, sigscheme::Role::SCRAPER,
                                   sigscheme::SignedKind::SCRAPER_MANIFEST, sigscheme::TipHeight(), Hash(ss),
                                   m->signature)) {
            return false;
        }

        // The manifest is kept in the map under the hash of the message a peer is sent for it, which is the
        // serialized object followed by the signature. RecvManifest() keeps a received manifest under the hash of
        // the message it was given, so a peer that is sent this message keeps the manifest under this hash too.
        ss << m->signature;
        hash = Hash(ss);

        LogPrint(BCLog::LogFlags::MANIFEST, "INFO: CScraperManifest::addManifest: hash of manifest contents = %s",
                 m->nContentHash.ToString());
        LogPrint(BCLog::LogFlags::MANIFEST, "INFO: CScraperManifest::addManifest: hash of manifest = %s",
                 hash.ToString());
        LogPrint(BCLog::LogFlags::MANIFEST, "INFO: CScraperManifest::addManifest: hash of signature = %s",
                 Hash(m->signature).GetHex());
        LogPrint(BCLog::LogFlags::MANIFEST, "INFO: CScraperManifest::addManifest: datetime = %s",
                 DateTimeStrFormat("%x %H:%M:%S", m->nTime));

        LogPrint(BCLog::LogFlags::MANIFEST, "adding new local manifest");
    }

    // try inserting into map
    const auto it = mapManifest.emplace(hash, m);

    // Already exists, do nothing
    if (it.second == false)
        return false;

    // Lock the manifest again to set its hash pointer and announce it.
    {
        CScraperManifest& manifest = *it.first->second;

        // Relock the manifest pointed to by the iterator.
        LOCK(manifest.cs_manifest);

        // set the hash pointer inside
        manifest.phash = &it.first->first;

        // We do not need to do a deserialize check here, because the
        // manifest originates from THIS node, and the scraper's authorization
        // to send has already been checked before the call.
        // We also do not need to do a manifest.isComplete to see if all
        // parts are available, because they have to be - this manifest was constructed
        // on THIS node.

        // Call manifest complete to notify peers of new manifest.
        manifest.Complete();
    }

    // The caller marks ConvergedScraperStatsCache dirty after it has released cs_mapParts. See the declaration.
    return true;
}

void CScraperManifest::Complete() EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest, CSplitBlob::cs_mapParts)
{
    m_publish_in_progress = false;

    // The manifest is now one that a convergence is formed from. Nothing marks ConvergedScraperStatsCache dirty here,
    // because its lock is taken before cs_mapParts. The count tells the cache that the manifests have changed.
    nManifestGeneration.fetch_add(1);

    // phash may legitimately be null here: a manifest built/completed locally can reach
    // Complete() before it is inserted into mapManifest and has phash repointed at the
    // map key (e.g. CSplitBlob::RecvPart completing a manifest with no source node, or a
    // unit-test fixture). Both the log formatting below and the relay therefore handle a
    // null phash explicitly; the inline ternary keeps GetHex() inside LogPrint's category
    // guard so it is still only evaluated when the category is enabled.

    // Notify peers that we have a new manifest
    LogPrint(BCLog::LogFlags::MANIFEST, "manifest %s complete with %u parts",
             phash ? phash->GetHex() : "(none)", (unsigned)vParts.size());
    // Relay via the CConnman node-access API instead of a raw cs_vNodes loop, so the
    // node list can be fully encapsulated into CConnman (#2558 — this is the last
    // external raw consumer of vNodes/cs_vNodes). RelayInventory is ForEachNode(
    // PushInventory) over the same node set under the node mutex (innermost), so the
    // relay is byte-identical and the lock order is unchanged (cs_manifest ->
    // cs_mapParts -> node mutex). The phash guard mirrors the old per-peer loop, which
    // dereferenced *phash only while iterating: with phash null it relayed nothing and
    // never touched *phash, whereas RelayInventory constructs the CInv{*phash} argument
    // unconditionally. g_connman is null only in early init / shutdown / unit tests, when
    // there are no peers.
    if (g_connman && phash) g_connman->RelayInventory(CInv{MSG_SCRAPERINDEX, *phash});

    LogPrint(BCLog::LogFlags::SCRAPER, "INFO: CScraperManifest::Complete(): from %s with hash %s",
             sCManifestName, phash ? phash->GetHex() : "(none)");
}

UniValue CScraperManifest::ToJson() const EXCLUSIVE_LOCKS_REQUIRED(CSplitBlob::cs_manifest, CSplitBlob::cs_mapParts)
{
    UniValue r(UniValue::VOBJ);

#ifdef SCRAPER_NET_PK_AS_ADDRESS
    r.pushKV("pubkey", EncodeDestination(pubkey.GetID()));
#else
    r.pushKV("pubkey", pubkey.GetID().ToString());
#endif
    r.pushKV("sCManifestName", sCManifestName);

    r.pushKV("nTime", (int64_t) nTime);
    r.pushKV("nTime", DateTimeStrFormat(nTime));
    r.pushKV("ConsensusBlock", ConsensusBlock.GetHex());
    r.pushKV("nContentHash", nContentHash.GetHex());
    r.pushKV("BeaconList", (int64_t) BeaconList);
    r.pushKV("BeaconList_c", (int64_t) BeaconList_c);

    UniValue projects(UniValue::VARR);
    UniValue project_all_cpid_total_credits(UniValue::VARR);

    std::map<std::string, double> total_credit_map;

    for (const dentry& part : this->projects)
    {
        UniValue project(UniValue::VOBJ);

        if (part.project != "ProjectsAllCpidTotalCredits") {
            projects.push_back(part.ToJson());

        } else if (!vParts[part.part1]->data.empty()) {
            CDataStream ss(vParts[part.part1]->data, SER_NETWORK, 1);

            ss >> total_credit_map;

            for (const auto& iter : total_credit_map) {
                UniValue tc_entry(UniValue::VOBJ);

                tc_entry.pushKV("project", iter.first);
                tc_entry.pushKV("all_cpid_total_credit", iter.second);

                project_all_cpid_total_credits.push_back(tc_entry);
            }
        }
    }

    r.pushKV("projects", projects);
    r.pushKV("project_all_cpid_total_credits", project_all_cpid_total_credits);

    UniValue parts(UniValue::VARR);
    for (const CPart* part : this->vParts)
    {
        parts.push_back(part->hash.GetHex());
    }

    r.pushKV("parts", parts);

    return r;
}

UniValue CScraperManifest::dentry::ToJson() const
{
    UniValue r(UniValue::VOBJ);

    r.pushKV("project", project);
    r.pushKV("ETag", ETag);
    r.pushKV("LastModified", DateTimeStrFormat(LastModified));
    r.pushKV("part1", (int64_t) part1);
    r.pushKV("partc", (int64_t) partc);
    r.pushKV("GridcoinTeamID", (int64_t) GridcoinTeamID);
    r.pushKV("current", current);
    r.pushKV("last", last);

    return r;
}

/** RPC function to list manifests and optionally provide their contents in JSON form. */
static const RPCHelpMan listmanifests_help{
    "listmanifests",
    "Show list of known ScraperManifest objects.",
    {
        {"details", RPCArg::Type::BOOL, RPCArg::Optional::OMITTED,
            "If true, show full details of each manifest. Default: false."},
        {"manifest_hash", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED,
            "Hash of a specific manifest. If omitted, all are returned."},
    },
    RPCResult{RPCResult::Type::OBJ_DYN, "", "Mapping of manifest hash to manifest detail",
        {{RPCResult::Type::ELISION, "", "Manifest object; shape depends on the 'details' flag."}}},
    RPCExamples{
        HelpExampleCli("listmanifests", "") +
        HelpExampleCli("listmanifests", "true") +
        HelpExampleRpc("listmanifests", "true")},
};
const RPCHelpMan& listmanifests_helpman() { return listmanifests_help; }

UniValue listmanifests(const UniValue& params)
{
    UniValue obj(UniValue::VOBJ);
    UniValue subset(UniValue::VOBJ);

    bool bShowDetails = false;

    if (params.size() > 0)
        bShowDetails = params[0].get_bool();

    LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

    if (params.size() > 1)
    {
        uint256 manifest_hash = uint256S(params[1].get_str());

        auto pair = CScraperManifest::mapManifest.find(manifest_hash);

        if (pair == CScraperManifest::mapManifest.end())
        {
            throw JSONRPCError(RPC_MISC_ERROR, "Manifest with specified hash not found.");
        }

        const uint256& hash = pair->first;
        const CScraperManifest& manifest = *pair->second;

        LOCK(manifest.cs_manifest);

        if (bShowDetails)
            obj.pushKV(hash.GetHex(), manifest.ToJson());
        else
        {
#ifdef SCRAPER_NET_PK_AS_ADDRESS
            subset.pushKV("scraper (manifest) address", EncodeDestination(manifest.pubkey.GetID()));
#else
            subset.pushKV("scraper (manifest) pubkey", manifest.pubkey.GetID().ToString());
#endif
            subset.pushKV("manifest datetime", DateTimeStrFormat(manifest.nTime));
            subset.pushKV("manifest content hash", manifest.nContentHash.GetHex());
            obj.pushKV(hash.GetHex(), subset);
        }
    }
    else
    {
        for (const auto& pair : CScraperManifest::mapManifest)
        {
            const uint256& hash = pair.first;
            const CScraperManifest& manifest = *pair.second;

            LOCK(manifest.cs_manifest);

            if (bShowDetails)
                obj.pushKV(hash.GetHex(), manifest.ToJson());
            else
            {
    #ifdef SCRAPER_NET_PK_AS_ADDRESS
                subset.pushKV("scraper (manifest) address", EncodeDestination(manifest.pubkey.GetID()));
    #else
                subset.pushKV("scraper (manifest) pubkey", manifest.pubkey.GetID().ToString());
    #endif
                subset.pushKV("manifest datetime", DateTimeStrFormat(manifest.nTime));
                subset.pushKV("manifest content hash", manifest.nContentHash.GetHex());
                obj.pushKV(hash.GetHex(), subset);
            }
        }
    }

    return obj;
}

/** Provides hex string output of part object contents. */
static const RPCHelpMan getmpart_help{
    "getmpart",
    "Show content of a CPart object.",
    {
        {"hash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hash of the CPart to look up."},
    },
    RPCResult{RPCResult::Type::STR_HEX, "", "Hex-encoded CPart contents."},
    RPCExamples{
        HelpExampleCli("getmpart", "\"<hash>\"") +
        HelpExampleRpc("getmpart", "\"<hash>\"")},
};
const RPCHelpMan& getmpart_helpman() { return getmpart_help; }

UniValue getmpart(const UniValue& params)
{
    LOCK(CSplitBlob::cs_mapParts);

    auto ipart = CSplitBlob::mapParts.find(uint256S(params[0].get_str()));

    if (ipart == CSplitBlob::mapParts.end())
    {
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Object not found");
    }

    return UniValue(HexStr(ipart->second.data));
}

// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file license.txt or https://opensource.org/licenses/mit-license.php.

#include <algorithm>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include <leveldb/env.h>
#include <leveldb/cache.h>
#include <leveldb/filter_policy.h>
#include <leveldb/helpers/memenv/memenv.h>

#include "chainparams.h"
#include "clientversion.h"
#include "gridcoin/staking/kernel.h"
#include "index/txindex.h"
#include "node/coherence.h"  // GRC::PackBlockFilePos
#include "txdb.h"
#include "node/shutdown.h"
#include "node/blockstorage.h"
#include "node/chainman.h"
#include "node/ui_interface.h"
#include "util.h"
#include "validation.h"

using namespace std;
using namespace boost;

extern bool fQtActive;

leveldb::DB *txdb; // global pointer for LevelDB object instance

// The block cache and filter policy txdb was opened with. LevelDB does not take
// ownership of either, and every CTxDB after the first shares txdb without
// options of its own, so CTxDB::Close() frees these rather than its own copy.
static leveldb::Cache* txdb_block_cache = nullptr;
static const leveldb::FilterPolicy* txdb_filter_policy = nullptr;

static leveldb::Options GetOptions() {
    leveldb::Options options;

    int nCacheSizeMB = std::clamp<int>(gArgs.GetArg("-txindexdbcache", nDefaultDbCache), nMinDbCache, nMaxTxIndexCache);

    options.block_cache = leveldb::NewLRUCache(nCacheSizeMB * 1048576);
    options.filter_policy = leveldb::NewBloomFilterPolicy(10);
    return options;
}

void init_blockindex(leveldb::Options& options) {
    // First time init.
    fs::path directory = GetDataDir() / "txleveldb";

    fs::create_directory(directory);
    LogPrintf("Opening LevelDB in %s", directory.string());
    // LevelDB's Windows port reads the path as UTF-8 (MultiByteToWideChar(CP_UTF8)), which is
    // what fs::path::string() returns there: SetupEnvironment() makes it UTF-8.
    leveldb::Status status = leveldb::DB::Open(options, directory.string(), &txdb);
    if (!status.ok()) {
        throw runtime_error(strprintf("init_blockindex(): error opening database environment %s", status.ToString()));
    }
}

// CDB subclasses are created and destroyed VERY OFTEN. That's why
// we shouldn't treat this as a free operations.
CTxDB::CTxDB(const char* pszMode)
{
    assert(pszMode);
    activeBatch = nullptr;
    fReadOnly = (!strchr(pszMode, '+') && !strchr(pszMode, 'w'));

    if (txdb) {
        pdb = txdb;
        return;
    }

    bool fCreate = strchr(pszMode, 'c');

    options = GetOptions();
    options.create_if_missing = fCreate;
    txdb_block_cache = options.block_cache;
    txdb_filter_policy = options.filter_policy;

    init_blockindex(options); // Init directory
    pdb = txdb;

    if (Exists(string("version")))
    {
        // Refuse a database that cannot be read, and leave it and the block files
        // as they are: the error may be temporary, and -reindex rebuilds the
        // database from the block files. Close it first, because every later CTxDB
        // would use the open txdb without this check.
        if (!ReadVersion(nVersion))
        {
            Close();
            throw runtime_error(strprintf("the database in %s could not be read; the block files were not changed",
                                          (GetDataDir() / "txleveldb").string()));
        }

        LogPrintf("Transaction index version is %d", nVersion);

        // No Gridcoin release wrote a lower version, so this one is damage.
        if (nVersion < DATABASE_VERSION)
        {
            Close();
            throw runtime_error(strprintf("the database in %s holds version %d, which is lower than %d; the block files "
                                          "were not changed",
                                          (GetDataDir() / "txleveldb").string(), nVersion, DATABASE_VERSION));
        }
    }
    else if (fCreate)
    {
        bool fTmp = fReadOnly;
        fReadOnly = false;
        WriteVersion(DATABASE_VERSION);
        fReadOnly = fTmp;
    }

    LogPrintf("Opened LevelDB successfully");
}

void CTxDB::Close()
{
    delete txdb;
    txdb = pdb = nullptr;
    delete txdb_filter_policy;
    txdb_filter_policy = nullptr;
    delete txdb_block_cache;
    txdb_block_cache = nullptr;
    options.filter_policy = nullptr;
    options.block_cache = nullptr;
    delete activeBatch;
    activeBatch = nullptr;
}

bool CTxDB::TxnBegin()
{
    assert(!activeBatch);
    activeBatch = new leveldb::WriteBatch();
    return true;
}

bool CTxDB::TxnCommit()
{
    assert(activeBatch);
    leveldb::Status status = pdb->Write(leveldb::WriteOptions(), activeBatch);
    delete activeBatch;
    activeBatch = nullptr;
    if (!status.ok()) {
        LogPrintf("LevelDB batch commit failure: %s", status.ToString());
        return false;
    }
    return true;
}

bool CTxDB::Sync()
{
    if (fReadOnly) {
        return true;
    }
    leveldb::WriteOptions opts;
    opts.sync = true;
    leveldb::WriteBatch empty_batch;
    leveldb::Status status = pdb->Write(opts, &empty_batch);
    if (!status.ok()) {
        LogPrintf("LevelDB Sync failure: %s", status.ToString());
        return false;
    }
    return true;
}

class CBatchScanner : public leveldb::WriteBatch::Handler {
public:
    std::string needle;
    bool *deleted;
    std::string *foundValue;
    bool foundEntry;

    CBatchScanner() : foundEntry(false) {}

    virtual void Put(const leveldb::Slice& key, const leveldb::Slice& value) {
        if (key.ToString() == needle) {
            foundEntry = true;
            *deleted = false;
            *foundValue = value.ToString();
        }
    }

    virtual void Delete(const leveldb::Slice& key) {
        if (key.ToString() == needle) {
            foundEntry = true;
            *deleted = true;
        }
    }
};

// When performing a read, if we have an active batch we need to check it first
// before reading from the database, as the rest of the code assumes that once
// a database transaction begins reads are consistent with it. It would be good
// to change that assumption in future and avoid the performance hit, though in
// practice it does not appear to be large.
bool CTxDB::ScanBatch(const CDataStream &key, string *value, bool *deleted) const {
    assert(activeBatch);
    *deleted = false;
    CBatchScanner scanner;
    scanner.needle = key.str();
    scanner.deleted = deleted;
    scanner.foundValue = value;
    leveldb::Status status = activeBatch->Iterate(&scanner);
    if (!status.ok()) {
        throw runtime_error(status.ToString());
    }
    return scanner.foundEntry;
}

bool CTxDB::ReadTxIndex(uint256 hash, CTxIndex& txindex)
{
    txindex.SetNull();
    return Read(make_pair(string("tx"), hash), txindex);
}

bool CTxDB::UpdateTxIndex(uint256 hash, const CTxIndex& txindex)
{
    return Write(make_pair(string("tx"), hash), txindex);
}

bool CTxDB::AddTxIndex(const CTransaction& tx, const CDiskTxPos& pos, int nHeight)
{
    // Add to tx index
    uint256 hash = tx.GetHash();
    CTxIndex txindex(pos, tx.vout.size());
    return Write(make_pair(string("tx"), hash), txindex);
}

bool CTxDB::EraseTxIndex(const CTransaction& tx)
{
    uint256 hash = tx.GetHash();

    return Erase(make_pair(string("tx"), hash));
}

bool CTxDB::CleanAbandonedRange(const std::unordered_set<uint64_t>& abandoned_positions,
                                uint64_t* out_entries_deleted,
                                uint64_t* out_vspent_cleared,
                                uint64_t* out_entries_scanned)
{
    // Initialize out-params defensively. The cleanup itself runs even if
    // abandoned_positions is empty (it's a no-op scan); the early-return
    // below just spares us the iterator setup cost.
    if (out_entries_deleted) *out_entries_deleted = 0;
    if (out_vspent_cleared)  *out_vspent_cleared  = 0;
    if (out_entries_scanned) *out_entries_scanned = 0;

    if (abandoned_positions.empty()) {
        return true;
    }

    const int64_t nStart = GetTimeMillis();

    // Pass 1: scan all ("tx", *) entries with a read-only iterator and
    // collect the mutations we want to apply. We can't safely mutate via
    // Erase/Write while a snapshot-based iterator is alive on the same
    // pdb, and we want a single atomic commit at the end -- so build the
    // mutation list in memory first.
    //
    // Per-entry cost is dominated by deserializing CTxIndex (~100 bytes
    // typical). On mainnet (~10M tx index entries) this is a one-shot scan
    // measured in 1-30 seconds on SSD, 10-60 seconds on HDD. It runs only
    // when the Phase 2 walk-back detected real corruption -- the common
    // (no-corruption) path never hits this function because the caller
    // short-circuits when abandoned_positions is empty.
    std::vector<uint256> to_erase;
    std::vector<std::pair<uint256, CTxIndex>> to_rewrite;
    uint64_t scanned = 0;

    {
        leveldb::Iterator* iterator = pdb->NewIterator(leveldb::ReadOptions());

        CDataStream ssStartKey(SER_DISK, CLIENT_VERSION);
        ssStartKey << make_pair(string("tx"), uint256());
        iterator->Seek(ssStartKey.str());

        bool scan_error = false;

        while (iterator->Valid()) {
            try {
                CDataStream ssKey(SER_DISK, CLIENT_VERSION);
                ssKey.write(MakeByteSpan(iterator->key()));

                string strType;
                ssKey >> strType;
                if (strType != "tx") break;  // walked past the ("tx", *) range

                uint256 hashTx;
                ssKey >> hashTx;

                CDataStream ssValue(SER_DISK, CLIENT_VERSION);
                ssValue.write(MakeByteSpan(iterator->value()));

                CTxIndex txindex;
                ssValue >> txindex;

                ++scanned;

                const uint64_t tx_pos_key = GRC::PackBlockFilePos(txindex.pos.nFile, txindex.pos.nBlockPos);

                if (abandoned_positions.count(tx_pos_key)) {
                    // This tx was created by ConnectBlock in an abandoned
                    // block. Delete its CTxIndex outright. No need to also
                    // sweep its vSpent because by definition no later tx
                    // in a non-abandoned block could have spent it (the
                    // abandoned block was the tip of the chain).
                    //
                    // NOTE: do NOT `continue` here. `iterator->Next()` is
                    // outside the try/catch, and `continue` would skip past
                    // it, leaving the iterator parked on the same entry and
                    // re-entering the body forever. (Hit this in the
                    // 2026-05-16 isolated-testnet Tier 3 run -- 11 min spin
                    // pushing the same hashTx until bad_alloc.) Fall
                    // through to the end of the try body and let the
                    // post-try iterator->Next() advance.
                    to_erase.push_back(hashTx);
                } else {
                    // The tx itself was confirmed in a kept block, but one
                    // or more of its outputs may carry a vSpent[i] marker
                    // pointing into an abandoned block (a child tx in that
                    // block spent the output). Clear those specific
                    // entries; rewrite the CTxIndex only if at least one
                    // slot changed.
                    bool modified = false;
                    for (CDiskTxPos& spent : txindex.vSpent) {
                        if (spent.IsNull()) continue;
                        const uint64_t spent_key = GRC::PackBlockFilePos(spent.nFile, spent.nBlockPos);
                        if (abandoned_positions.count(spent_key)) {
                            spent.SetNull();
                            modified = true;
                            if (out_vspent_cleared) ++(*out_vspent_cleared);
                        }
                    }
                    if (modified) {
                        to_rewrite.emplace_back(hashTx, std::move(txindex));
                    }
                }
            } catch (const std::exception& e) {
                LogPrintf("ERROR: %s: deserialize error during ('tx', *) scan: %s", __func__, e.what());
                scan_error = true;
                break;
            }

            iterator->Next();
        }

        delete iterator;

        if (scan_error) {
            return false;
        }
    }

    if (out_entries_scanned) *out_entries_scanned = scanned;

    LogPrintf("INFO: %s: scanned %u CTxIndex entries in %" PRId64 "ms; %u entries to delete, %u entries to rewrite "
              "(%u vSpent slot(s) cleared total).", __func__, (unsigned) scanned, GetTimeMillis() - nStart,
              (unsigned) to_erase.size(), (unsigned) to_rewrite.size(),
              (unsigned) (out_vspent_cleared ? *out_vspent_cleared : 0));

    if (to_erase.empty() && to_rewrite.empty()) {
        return true;
    }

    // Pass 2: apply mutations atomically.
    if (!TxnBegin()) {
        return error("%s: TxnBegin failed", __func__);
    }

    for (const uint256& hashTx : to_erase) {
        if (!Erase(make_pair(string("tx"), hashTx))) {
            TxnAbort();
            return error("%s: Erase(tx, %s) failed", __func__, hashTx.GetHex());
        }
    }
    if (out_entries_deleted) *out_entries_deleted = to_erase.size();

    for (const auto& [hashTx, txindex] : to_rewrite) {
        if (!Write(make_pair(string("tx"), hashTx), txindex)) {
            TxnAbort();
            return error("%s: Write(tx, %s) for vSpent clear failed", __func__, hashTx.GetHex());
        }
    }

    if (!TxnCommit()) {
        return error("%s: TxnCommit failed", __func__);
    }
    if (!Sync()) {
        return error("%s: CTxDB::Sync failed after CleanAbandonedRange commit", __func__);
    }

    return true;
}

bool CTxDB::ContainsTx(uint256 hash)
{
    return Exists(make_pair(string("tx"), hash));
}

bool CTxDB::ReadDiskTx(uint256 hash, CTransaction& tx, CTxIndex& txindex)
{
    if (!ReadTxIndex(hash, txindex))
        return false;
    return ReadTxFromDisk(tx, txindex.pos);
}

bool CTxDB::ReadDiskTx(uint256 hash, CTransaction& tx)
{
    CTxIndex txindex;
    return ReadDiskTx(hash, tx, txindex);
}

bool CTxDB::ReadDiskTx(COutPoint outpoint, CTransaction& tx, CTxIndex& txindex)
{
    return ReadDiskTx(outpoint.hash, tx, txindex);
}

bool CTxDB::ReadDiskTx(COutPoint outpoint, CTransaction& tx)
{
    CTxIndex txindex;
    return ReadDiskTx(outpoint.hash, tx, txindex);
}

bool CTxDB::ReadBlockIndex(uint256 hash, CDiskBlockIndex& blockindex)
{
    return Read(make_pair(string("blockindex"), hash), blockindex);
}

bool CTxDB::WriteBlockIndex(const CDiskBlockIndex& blockindex)
{
    return Write(make_pair(string("blockindex"), blockindex.GetBlockHash()), blockindex);
}

bool CTxDB::EraseBlockIndex(uint256 hash)
{
    return Erase(make_pair(string("blockindex"), hash));
}

bool CTxDB::ReadHashBestChain(uint256& hashBestChain)
{
    return Read(string("hashBestChain"), hashBestChain);
}

bool CTxDB::WriteHashBestChain(uint256 hashBestChain)
{
    return Write(string("hashBestChain"), hashBestChain);
}

bool CTxDB::ReadGenericData(std::string KeyName, std::string& strValue)
{
    return Read(string(KeyName.c_str()), strValue);
}

bool CTxDB::WriteGenericData(const std::string& strKey,const std::string& strData)
{
    return Write(string(strKey), strData);
}

static CBlockIndex *InsertBlockIndex(const uint256& hash) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (hash.IsNull())
        return nullptr;

    // Return existing
    BlockMap::iterator mi = mapBlockIndex.find(hash);
    if (mi != mapBlockIndex.end())
        return mi->second;

    // Create new
    CBlockIndex* pindexNew = GRC::BlockIndexPool::GetNextBlockIndex();
    if (!pindexNew)
        throw runtime_error("LoadBlockIndex() : new CBlockIndex failed");
    mi = mapBlockIndex.insert(make_pair(hash, pindexNew)).first;
    pindexNew->phashBlock = &(mi->first);

    return pindexNew;
}

//Halford - todo - 6/19/2015 - Load block index on dedicated thread to decrease startup time by 90% - move checkblocks to separate thread

namespace {
bool ReadBlockHeight(CTxDB& txdb, const uint256 hash, int& height)
{
    CDiskBlockIndex block_index;

    if (!txdb.ReadBlockIndex(hash, block_index)) {
        return error("%s: failed to load height for %s", __func__, hash.ToString());
    }

    height = block_index.nHeight;

    return true;
}
} // anonymous namespace

bool CTxDB::HoldsNoChain()
{
    if (Exists(string("hashBestChain"))) {
        return error("%s: the hashBestChain record could not be read", __func__);
    }

    std::unique_ptr<leveldb::Iterator> iterator(pdb->NewIterator(leveldb::ReadOptions()));
    CDataStream ssStartKey(SER_DISK, CLIENT_VERSION);
    ssStartKey << make_pair(string("blockindex"), uint256());

    int records = 0;

    for (iterator->Seek(ssStartKey.str()); iterator->Valid() && records < 2; iterator->Next()) {
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        ssKey.write(MakeByteSpan(iterator->key()));
        string strType;
        ssKey >> strType;

        if (strType != "blockindex") break;

        ++records;
    }

    if (!iterator->status().ok()) {
        return error("%s: LevelDB read failure: %s", __func__, iterator->status().ToString());
    }

    if (records > 1) {
        return error("%s: the database holds block index records but no hashBestChain record", __func__);
    }

    return true;
}

bool CTxDB::LoadBlockIndex() EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    // Load hashBestChain pointer to end of best chain
    if (!ReadHashBestChain(hashBestChain)) {
        if (pindexGenesisBlock != nullptr) {
            return error("%s: hashBestChain not found", __func__);
        }

        // The caller starts a new chain in an empty database, so a database that
        // only looks empty because a read failed must not pass for one.
        return HoldsNoChain();
    }

    int64_t nStart = GetTimeMillis();
    int nHighest = 0;
    uint32_t nBlockCount = 0;

    if (mapBlockIndex.size() > 0) {
        // Already loaded once in this session. It can happen during migration
        // from BDB.
        return true;
    }

    if (!ReadBlockHeight(*this, hashBestChain, nHighest)) {
        return false;
    }

    // Avoid division by zero for the progress percentage without a condition:
    nHighest = std::max(nHighest, 1);

    // The block index is an in-memory structure that maps hashes to on-disk
    // locations where the contents of the block can be found. Here, we scan it
    // out of the DB and into mapBlockIndex.
    std::unique_ptr<leveldb::Iterator> iterator(pdb->NewIterator(leveldb::ReadOptions()));
    // Seek to start key.
    CDataStream ssStartKey(SER_DISK, CLIENT_VERSION);
    ssStartKey << make_pair(string("blockindex"), uint256());
    iterator->Seek(ssStartKey.str());

    int nLoaded = 0;

    // Now read each entry.
    LogPrintf("Loading DiskIndex %d",nHighest);
    while (iterator->Valid())
    {
        // Unpack keys and values.
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        ssKey.write(MakeByteSpan(iterator->key()));
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        ssValue.write(MakeByteSpan(iterator->value()));
        string strType;
        ssKey >> strType;
        // Did we reach the end of the data to read?
        if (ShutdownRequested() || strType != "blockindex")
            break;
        CDiskBlockIndex diskindex;
        ssValue >> diskindex;

        uint256 blockHash = diskindex.GetBlockHash();

        // Construct block index object
        CBlockIndex* pindexNew    = InsertBlockIndex(blockHash);
        pindexNew->pprev          = InsertBlockIndex(diskindex.hashPrev);
        pindexNew->pnext          = InsertBlockIndex(diskindex.hashNext);
        pindexNew->nFile          = diskindex.nFile;
        pindexNew->nBlockPos      = diskindex.nBlockPos;
        pindexNew->nHeight        = diskindex.nHeight;
        pindexNew->nMoneySupply   = diskindex.nMoneySupply;
        pindexNew->nFlags         = diskindex.nFlags;
        pindexNew->nStakeModifier = diskindex.nStakeModifier;
        pindexNew->hashProof      = diskindex.hashProof;
        pindexNew->nVersion       = diskindex.nVersion;
        pindexNew->hashMerkleRoot = diskindex.hashMerkleRoot;
        pindexNew->nTime          = diskindex.nTime;
        pindexNew->nBits          = diskindex.nBits;
        pindexNew->nNonce         = diskindex.nNonce;
        pindexNew->m_researcher   = diskindex.m_researcher;
        pindexNew->m_mrc_researchers = diskindex.m_mrc_researchers;

        nBlockCount++;
        // Watch for genesis block
        if (pindexGenesisBlock == nullptr && blockHash == (Params().IsMockableChain() ? hashGenesisBlockRegTest : !OnTestnet() ? hashGenesisBlock : hashGenesisBlockTestNet))
            pindexGenesisBlock = pindexNew;

        if(fQtActive)
        {
            if ((pindexNew->nHeight % 10000) == 0)
            {
                nLoaded +=10000;
                if (nLoaded > nHighest) nHighest=nLoaded;

                uiInterface.InitMessage(strprintf(
                    "%" PRId64 "/%" PRId64 " %s (%d%%)",
                    nLoaded,
                    nHighest,
                    _("Blocks Loaded"),
                    (100 * nLoaded / nHighest)));

                tfm::format(std::cout,"%d ",nLoaded); fflush(stdout);
            }
        }

        iterator->Next();
    }

    // The iterator steps past a table or a block that it cannot read, and only its
    // status says so.
    if (!iterator->status().ok()) {
        return error("%s: LevelDB read failure in the block index scan: %s", __func__, iterator->status().ToString());
    }
    iterator.reset();

    // The entries come out of the database in the order of their hashes, so an entry can come before its parent. The
    // skip pointers are built from the lowest height up, when every parent is in place.
    if (!ShutdownRequested()) {
        const int64_t skip_start = GetTimeMillis();
        // Each height is kept beside its pointer, so that the sort does not read the entries themselves.
        std::vector<std::pair<int, CBlockIndex*>> by_height;
        by_height.reserve(mapBlockIndex.size());

        for (const auto& entry : mapBlockIndex) {
            by_height.emplace_back(entry.second->nHeight, entry.second);
        }

        std::sort(by_height.begin(), by_height.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });

        for (const auto& entry : by_height) {
            entry.second->BuildSkip();
        }

        LogPrintf("Time to build the skip pointers of %u blocks : %15" PRId64 "ms", by_height.size(), GetTimeMillis() - skip_start);
    }

    LogPrintf("Time to memorize diskindex containing %i blocks : %15" PRId64 "ms", nBlockCount, GetTimeMillis() - nStart);
    nStart = GetTimeMillis();


    // Load hashBestChain pointer to end of best chain
    if (!ReadHashBestChain(hashBestChain))
        return error("CTxDB::LoadBlockIndex() : hashBestChain not loaded");
    if (!mapBlockIndex.count(hashBestChain))
        return error("CTxDB::LoadBlockIndex() : hashBestChain not found in the block index");
    pindexBest = mapBlockIndex[hashBestChain];
    nBestHeight = pindexBest->nHeight;
    g_tip_height.store(nBestHeight);

    LogPrintf("LoadBlockIndex(): hashBestChain=%s  height=%d  date=%s",
      hashBestChain.ToString().substr(0,20),
      nBestHeight,
      DateTimeStrFormat("%x %H:%M:%S", pindexBest->GetBlockTime()));

    // Verify blocks in the best chain
    int nCheckLevel = gArgs.GetArg("-checklevel", 1);
    int nCheckDepth = gArgs.GetArg( "-checkblocks", 1000);

    LogPrintf("Verifying last %i blocks at level %i", nCheckDepth, nCheckLevel);
    int nInconsistencies = 0;
    map<pair<unsigned int, unsigned int>, CBlockIndex*> mapBlockPos;
    for (CBlockIndex* pindex = pindexBest; pindex && pindex->pprev; pindex = pindex->pprev)
    {
        int nCurrentDepth = nBestHeight - pindex->nHeight + 1;
        if (ShutdownRequested() || nCurrentDepth > nCheckDepth)
            break;
        CBlock block;
        if (!ReadBlockFromDisk(block, pindex, Params().GetConsensus()))
        {
            // Soft-fail rather than hard-fail. A read failure here means the
            // on-disk block at this index entry's (nFile, nBlockPos) is
            // unreadable -- exactly the Scenario C corruption from issue
            // #2865 that the Phase 2 startup coherence-recovery hook
            // (GRC::RunStartupCoherenceRecovery in src/node/coherence.cpp,
            // called from init.cpp right after this function returns) is
            // designed to detect and recover from.
            //
            // The legacy behaviour was to return error() here, which
            // propagates up to AppInit2 in init.cpp and surfaces the modal
            // block index load error -- aborting init BEFORE the Phase 2 hook
            // gets a chance to run. That made Phase 2 a no-op for the very
            // condition it was designed to handle.
            //
            // Break out of the verification loop and leave the tip alone.
            // Phase 2 walks back from pindexBest, identifies the last coherent
            // block, AbandonChainTo's there, then CleanAbandonedRange wipes the
            // stale CTxIndex / vSpent entries surgically -- which the legacy
            // rewind that used to live below this loop did not do (it used
            // SetBestChain, leaving those markers in place). That rewind has
            // since been removed outright; see the note where it was.
            LogPrintf("WARN: LoadBlockIndex() : block.ReadFromDisk failed at height %d (hash %s); "
                      "leaving corruption recovery to Phase 2 startup hook (issue #2865). "
                      "Skipping rest of verification pass.",
                      pindex->nHeight, pindex->GetBlockHash().ToString());
            break;
        }
        // check level 1: verify block validity
        // check level 7: verify block signature too

        if(fQtActive)
        {
            if ((nCurrentDepth % 1000) == 0)
            {
                uiInterface.InitMessage(strprintf("%" PRId64 "/%" PRId64 " %s", nCurrentDepth, nCheckDepth, _("Blocks Verified")));
            }
        }

        CValidationState check_state;
        if (nCheckLevel>0 && !CheckBlock(block, check_state, pindex->nHeight, true, true, (nCheckLevel>6), true))
        {
            LogPrintf("LoadBlockIndex() : *** found bad block at %d, hash=%s", pindex->nHeight, pindex->GetBlockHash().ToString());
            ++nInconsistencies;
        }
        // check level 2: verify transaction index validity
        if (nCheckLevel>1)
        {
            pair<unsigned int, unsigned int> pos = make_pair(pindex->nFile, pindex->nBlockPos);
            mapBlockPos[pos] = pindex;
            for (auto const& tx : block.vtx)
            {
                uint256 hashTx = tx.GetHash();
                CTxIndex txindex;
                if (ReadTxIndex(hashTx, txindex))
                {
                    // check level 3: checker transaction hashes
                    if (nCheckLevel>2 || pindex->nFile != txindex.pos.nFile || pindex->nBlockPos != txindex.pos.nBlockPos)
                    {
                        // either an error or a duplicate transaction
                        CTransaction txFound;
                        if (!ReadTxFromDisk(txFound, txindex.pos))
                        {
                            LogPrintf("LoadBlockIndex() : *** cannot read mislocated transaction %s", hashTx.ToString());
                            ++nInconsistencies;
                        }
                        else
                            if (txFound.GetHash() != hashTx) // not a duplicate tx
                            {
                                LogPrintf("LoadBlockIndex(): *** invalid tx position for %s", hashTx.ToString());
                                ++nInconsistencies;
                            }
                    }
                    // check level 4: check whether spent txouts were spent within the main chain
                    unsigned int nOutput = 0;
                    if (nCheckLevel>3)
                    {
                        for (auto const& txpos : txindex.vSpent)
                        {
                            if (!txpos.IsNull())
                            {
                                pair<unsigned int, unsigned int> posFind = make_pair(txpos.nFile, txpos.nBlockPos);
                                if (!mapBlockPos.count(posFind))
                                {
                                    LogPrintf("LoadBlockIndex(): *** found bad spend at %d, hashBlock=%s, hashTx=%s", pindex->nHeight, pindex->GetBlockHash().ToString(), hashTx.ToString());
                                    ++nInconsistencies;
                                }
                                // check level 6: check whether spent txouts were spent by a valid transaction that consume them
                                if (nCheckLevel>5)
                                {
                                    CTransaction txSpend;
                                    if (!ReadTxFromDisk(txSpend, txpos))
                                    {
                                        LogPrintf("LoadBlockIndex(): *** cannot read spending transaction of %s:%i from disk", hashTx.ToString(), nOutput);
                                        ++nInconsistencies;
                                    }
                                    else if (CValidationState spend_state; !CheckTransaction(txSpend, spend_state))
                                    {
                                        LogPrintf("LoadBlockIndex(): *** spending transaction of %s:%i is invalid", hashTx.ToString(), nOutput);
                                        ++nInconsistencies;
                                    }
                                    else
                                    {
                                        bool fFound = false;
                                        for (auto const& txin : txSpend.vin)
                                            if (txin.prevout.hash == hashTx && txin.prevout.n == nOutput)
                                                fFound = true;
                                        if (!fFound)
                                        {
                                            LogPrintf("LoadBlockIndex(): *** spending transaction of %s:%i does not spend it", hashTx.ToString(), nOutput);
                                            ++nInconsistencies;
                                        }
                                    }
                                }
                            }
                            nOutput++;
                        }
                    }
                }
                // check level 5: check whether all prevouts are marked spent
                if (nCheckLevel>4)
                {
                    for (auto const& txin : tx.vin)
                    {
                        CTxIndex txindex;
                        if (ReadTxIndex(txin.prevout.hash, txindex))
                            if (txindex.vSpent.size()-1 < txin.prevout.n || txindex.vSpent[txin.prevout.n].IsNull())
                            {
                                LogPrintf("LoadBlockIndex(): *** found unspent prevout %s:%i in %s", txin.prevout.hash.ToString(), txin.prevout.n, hashTx.ToString());
                                ++nInconsistencies;
                            }
                    }
                }
            }
        }
    }



    LogPrintf("Time to Verify Blocks %15" PRId64 "ms", GetTimeMillis() - nStart);

    // What the checks above find is reported, not repaired.
    //
    // Until this was removed, an inconsistency armed a rewind to the fork point
    // through SetBestChain(). That could never have completed. LoadBlockIndex()
    // runs in AppInit2 step 7 and pwalletMain is not constructed until step 8
    // (a zero-initialized global, so provably null here), while SetBestChain()
    // -> ReorganizeChain() dereferences pwalletMain the moment it disconnects
    // anything: the FixSpentCoins call in ReorganizeChain's disconnect branch
    // (node/chainman.cpp) fires on every disconnect with no null check. (The
    // connect-side dereferences in the same function are gated on stale
    // mempool MRCs and cannot fire during startup.) A rewind to an ancestor
    // always disconnects, since pcommon is the fork point and therefore never
    // pindexBest.
    // So the repair path could only ever segfault a node that reached it. It has
    // been that way since the rewind was introduced: in that same tree init.cpp
    // already loaded the block index before constructing the wallet.
    //
    // Removing it also makes the two Phase 2 fallthroughs above honest -- they
    // described deferring to Phase 2 "rather than" a rewind that would have
    // crashed -- and leaves SetBestChain() with exactly one caller
    // (validation.cpp), which runs long after the wallet exists.
    //
    // Corruption that Phase 2 does cover -- a block that is unreadable or whose
    // on-disk contents no longer hash to its index entry -- is still recovered
    // automatically by GRC::RunStartupCoherenceRecovery, which init.cpp calls
    // immediately after this function returns (issue #2865).
    if (nInconsistencies > 0)
    {
        LogPrintf("WARN: LoadBlockIndex() : verification found %d %s, listed above. The tip "
                  "has not been moved. Startup coherence recovery handles unreadable or mis-hashed blocks; "
                  "start with -reindex if the chain does not recover.",
                  nInconsistencies, nInconsistencies == 1 ? "inconsistency" : "inconsistencies");
    }

    return true;
}

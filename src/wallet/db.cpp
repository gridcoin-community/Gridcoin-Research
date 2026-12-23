// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "wallet/db.h"
#include "crypto/common.h"
#include "node/shutdown.h"
#include "dbwrapper.h"
#include "net.h"
#include "node/ui_interface.h"
#include "util.h"
#include "util/fsmodes.h"

#include <stdint.h>
#include <iterator>
#include <stdexcept>

#ifndef WIN32
#include "sys/stat.h"
#endif

using namespace std;

std::atomic<unsigned int> nWalletDBUpdated{0};

//
// CDB
//

CDBEnv bitdb;

void CDBEnv::EnvShutdown()
{
    if (!fDbEnvInit)
        return;

    fDbEnvInit = false;
    int ret = dbenv.close(0);
    if (ret != 0)
        LogPrintf("EnvShutdown exception: %s (%d)", DbEnv::strerror(ret), ret);
    if (!fMockDb)
        DbEnv((uint32_t)0).remove(strPath.c_str(),0);
}

CDBEnv::CDBEnv() : dbenv(DB_CXX_NO_EXCEPTIONS)
{
    fDbEnvInit = false;
    fMockDb = false;
}

CDBEnv::~CDBEnv()
{
    EnvShutdown();
}

void CDBEnv::Close()
{
    EnvShutdown();
}

bool CDBEnv::Open(fs::path pathEnv_)
{
    if (fDbEnvInit)
        return true;

    if (ShutdownInProgress())
        return false;

    pathEnv = pathEnv_;
    fs::path pathDataDir = pathEnv;
    // Berkeley DB takes narrow paths, and file names relative to them. The bundled copy is built
    // with UNICODE on Windows (src/bdb53/CMakeLists.txt), so it reads them as UTF-8 there, which
    // is what fs::path::string() returns.
    strPath = pathDataDir.string();
    fs::path pathLogDir = pathDataDir / "database";
    fs::create_directory(pathLogDir);
    fs::path pathErrorFile = pathDataDir / "db.log";
    LogPrintf("dbenv.open LogDir=%s ErrorFile=%s", pathLogDir.string(), pathErrorFile.string());

    unsigned int nEnvFlags = 0;
    if (gArgs.GetBoolArg("-privdb", true))
        nEnvFlags |= DB_PRIVATE;

    int nDbCache = std::clamp<int>(gArgs.GetArg("-dbcache", nDefaultDbCache), nMinDbCache, nMaxDbCache);
    dbenv.set_lg_dir(pathLogDir.string().c_str());
    dbenv.set_cachesize(nDbCache / 1024, (nDbCache % 1024)*1048576, 1);
    dbenv.set_lg_bsize(1048576);
    dbenv.set_lg_max(10485760);

    // Bugfix: Bump lk_max_locks default to 537000, to safely handle reorgs with up to 5 blocks reversed
    // dbenv.set_lk_max_locks(10000);
    dbenv.set_lk_max_locks(537000);

    dbenv.set_lk_max_objects(10000);
    dbenv.set_errfile(fsbridge::fopen(pathErrorFile, "a")); /// debug
    dbenv.set_flags(DB_AUTO_COMMIT, 1);
    dbenv.set_flags(DB_TXN_WRITE_NOSYNC, 1);
#ifdef DB_LOG_AUTO_REMOVE
    dbenv.log_set_config(DB_LOG_AUTO_REMOVE, 1);
#endif
    int ret = dbenv.open(strPath.c_str(),
                     DB_CREATE     |
                     DB_INIT_LOCK  |
                     DB_INIT_LOG   |
                     DB_INIT_MPOOL |
                     DB_INIT_TXN   |
                     DB_THREAD     |
                     DB_RECOVER    |
                     nEnvFlags,
                     S_IRUSR | S_IWUSR);
    if (ret != 0) {
        dbenv.close(0);
        return error("CDB() : error %s (%d) opening database environment", DbEnv::strerror(ret), ret);
    }

    fDbEnvInit = true;
    fMockDb = false;

    return true;
}

// Route BerkeleyDB error text for the mock (regtest) environment to the debug
// log. The on-disk Open() path sets an errfile; MakeMock() historically left the
// error stream at libdb's default (stderr), so benign mock-env messages (e.g.
// "wallet.dat: No such file or directory" during a shutdown flush) leaked to
// stderr and intermittently tripped the functional framework's clean-shutdown
// stderr check. Regtest-only (MakeMock is the mock-wallet path).
static void MockDbErrcall(const DbEnv*, const char* errpfx, const char* msg)
{
    LogPrintf("BerkeleyDB(mock): %s%s", errpfx ? errpfx : "", msg ? msg : "");
}

// The environment that resets a file's log sequence numbers in Verify() has no error file. Its
// messages go to the debug log, not to libdb's default, which is stderr.
static void LsnResetErrcall(const DbEnv*, const char* errpfx, const char* msg)
{
    LogPrintf("BerkeleyDB(lsn reset): %s%s", errpfx ? errpfx : "", msg ? msg : "");
}

void CDBEnv::MakeMock()
{
    if (fDbEnvInit)
        throw runtime_error("CDBEnv::MakeMock(): already initialized");

    if (ShutdownInProgress())
        throw runtime_error("CDBEnv::MakeMock(): during shutdown");

    LogPrint(BCLog::LogFlags::WALLETDB, "CDBEnv::MakeMock()");

    dbenv.set_cachesize(1, 0, 1);
    dbenv.set_lg_bsize(10485760*4);
    dbenv.set_lg_max(10485760);
    dbenv.set_lk_max_locks(10000);
    dbenv.set_lk_max_objects(10000);
    dbenv.set_flags(DB_AUTO_COMMIT, 1);
    dbenv.set_errcall(MockDbErrcall);
#ifdef DB_LOG_IN_MEMORY
    dbenv.log_set_config(DB_LOG_IN_MEMORY, 1);
#endif
    int ret = dbenv.open(nullptr,
                         DB_CREATE |
                             DB_INIT_LOCK |
                             DB_INIT_LOG |
                             DB_INIT_MPOOL |
                             DB_INIT_TXN |
                             DB_THREAD |
                             DB_PRIVATE,
                         S_IRUSR | S_IWUSR);
    // ret != 0, not ret > 0. Berkeley DB returns a positive errno for system
    // errors but a NEGATIVE code for its own (DB_RUNRECOVERY -30973,
    // DB_NOTFOUND -30988, ...), so a > 0 test silently accepted every
    // BDB-level failure -- the panic return included -- and then set
    // fDbEnvInit/fMockDb anyway, leaving the whole test suite running against
    // an environment that had failed to open. Close the handle and decode the
    // code the same way CDBEnv::Open() above does.
    if (ret != 0) {
        dbenv.close(0);
        throw runtime_error(strprintf("CDBEnv::MakeMock(): error %s (%d) opening database environment",
                                      DbEnv::strerror(ret), ret));
    }

    fDbEnvInit = true;
    fMockDb = true;
}

//! The bytes of \p path, or nullopt when they cannot be read.
static std::optional<std::string> ReadFileBytes(const fs::path& path)
{
    fsbridge::ifstream in(path, std::ios_base::in | std::ios_base::binary);
    if (!in.is_open()) return std::nullopt;
    std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (in.bad()) return std::nullopt;
    return bytes;
}

//! Writes \p bytes to \p out, commits them to the disk and closes \p out.
static bool WriteBytesAndClose(FILE* out, const std::string& bytes)
{
    const bool written = fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size() && fflush(out) == 0
                         && FileCommit(out);
    return fclose(out) == 0 && written;
}

//! Writes the bytes of \p from over \p to, through a link if \p to is one, and commits them to
//! the disk before it returns.
static bool CopyFileBytes(const fs::path& from, const fs::path& to)
{
    const std::optional<std::string> bytes = ReadFileBytes(from);
    if (!bytes) return false;

    FILE* out = fsbridge::fopen(to, "wb");
    if (!out) return false;
    return WriteBytesAndClose(out, *bytes);
}

//! Writes the bytes of \p from to \p to, a new file that is owner-only before a byte is written
//! to it (fsmodes::CreateNewOwnerOnlyFile), and commits them to the disk before it returns. A
//! name that is taken, by a link too, is refused, and nothing there is opened or changed.
//! \p created says whether \p to was made here, so that after a failure the caller removes only
//! a file of its own.
static bool CopyFileBytesToNewFile(const fs::path& from, const fs::path& to, bool& created)
{
    created = false;
    const std::optional<std::string> bytes = ReadFileBytes(from);
    if (!bytes) return false;

    bool taken = false;
    std::optional<std::string> not_owner_only;
    std::string error;
    FILE* out = fsmodes::CreateNewOwnerOnlyFile(to, taken, not_owner_only, error, /*binary=*/true);
    if (!out) {
        LogPrintf("%s: %s", __func__, error);
        return false;
    }
    created = true;
    if (not_owner_only) {
        LogPrintf("WARNING: %s is not owner-only (%s)", to.string(), *not_owner_only);
    }
    return WriteBytesAndClose(out, *bytes);
}

//! Whether two files hold the same bytes.
static bool SameFileBytes(const fs::path& a, const fs::path& b)
{
    fsbridge::ifstream in_a(a, std::ios_base::in | std::ios_base::binary);
    fsbridge::ifstream in_b(b, std::ios_base::in | std::ios_base::binary);
    if (!in_a.is_open() || !in_b.is_open()) return false;

    const std::string bytes_a{std::istreambuf_iterator<char>(in_a), std::istreambuf_iterator<char>()};
    const std::string bytes_b{std::istreambuf_iterator<char>(in_b), std::istreambuf_iterator<char>()};
    return bytes_a == bytes_b;
}

//! The page size of a Berkeley DB btree file, from the metadata in its first page, or nullopt when
//! the first page does not hold it.
static std::optional<uint32_t> BtreePageSize(const fs::path& path)
{
    fsbridge::ifstream in(path, std::ios_base::in | std::ios_base::binary);
    unsigned char meta[24];
    if (!in.read(reinterpret_cast<char*>(meta), sizeof(meta))) return std::nullopt;

    // The magic number is at byte 12 and the page size at byte 20, in the byte order of the
    // machine that made the file. The magic number shows which order that is.
    uint32_t page_size;
    if (ReadLE32(meta + 12) == DB_BTREEMAGIC) {
        page_size = ReadLE32(meta + 20);
    } else if (ReadBE32(meta + 12) == DB_BTREEMAGIC) {
        page_size = ReadBE32(meta + 20);
    } else {
        return std::nullopt;
    }

    // A page is a power of two from 512 to 65536 bytes.
    if (page_size < 512 || page_size > 65536 || (page_size & (page_size - 1)) != 0) return std::nullopt;
    return page_size;
}

CDBEnv::VerifyResult CDBEnv::Verify(std::string strFile, bool (*recoverFunc)(CDBEnv& dbenv, std::string strFile))
{
    LOCK(cs_db);
    assert(mapFileUseCount.count(strFile) == 0);

    {
        Db db(&dbenv, 0);
        if (db.verify(strFile.c_str(), nullptr, nullptr, 0) == 0)
            return VERIFY_OK;
    }

    // A file that left its database environment without a clean shutdown, or whose log files
    // were not moved with it, carries that environment's log sequence numbers in its pages.
    // The verify fails on them although every record may be intact, and a salvage then finds
    // nothing. Berkeley DB's remedy is to reset the numbers. The reset writes to every page,
    // so the file as it was is kept beside it first, in a new file that is owner-only before a
    // byte of the wallet goes into it. A mock environment has no files.
    if (!fMockDb) {
        const fs::path file = pathEnv / strFile;
        const fs::path kept = pathEnv / strprintf("%s.%" PRId64 ".lsn.bak", fs::path(strFile).stem().string(), GetTime());

        bool created = false;
        if (!CopyFileBytesToNewFile(file, kept, created)) {
            LogPrintf("%s: cannot copy %s to %s before a reset of its log sequence numbers",
                      __func__, strFile, kept.filename().string());
            if (created) {
                boost::system::error_code ignored;
                fs::remove(kept, ignored);
            }
        } else {
            // The copy then takes the wallet file's permissions. Where they cannot be carried, it
            // stays owner-only.
            (void)CDB::KeepRewrittenFilePermissions(file, kept);

            // A copy that stopped part way ends inside a page, and the reset refuses a file that is
            // not a whole number of pages. The records of a page are packed from its end down, so
            // the part that is there can hold whole records. The file is filled out with zeros to
            // a whole page, which keeps them for the salvage. A failed reset puts the copy back.
            boost::system::error_code size_error;
            const uintmax_t size = fs::file_size(file, size_error);
            if (const std::optional<uint32_t> page_size = BtreePageSize(file);
                !size_error && page_size && size % *page_size != 0) {
                const uint32_t part = static_cast<uint32_t>(size % *page_size);
                boost::system::error_code pad_error;
                fs::resize_file(file, size - part + *page_size, pad_error);
                if (pad_error) {
                    LogPrintf("%s: %s ends %u bytes into a page of %u bytes, and cannot be filled out with "
                              "zeros to a whole page: %s",
                              __func__, strFile, part, *page_size, pad_error.message());
                } else {
                    LogPrintf("%s: %s ends %u bytes into a page of %u bytes. It is filled out with zeros to "
                              "a whole page, so that the records in that part can be read.",
                              __func__, strFile, part, *page_size);
                }
            }

            // This environment will not do the reset. It checks the numbers against its own log
            // before it opens the file, which is the failure at hand. An environment of its own
            // with no log does it, as db_load -r lsn does. The path is given as Open() gives it.
            int reset = -1;
            {
                DbEnv plain(DB_CXX_NO_EXCEPTIONS);
                plain.set_errcall(LsnResetErrcall);
                if (plain.open(nullptr, DB_CREATE | DB_PRIVATE | DB_INIT_MPOOL, S_IRUSR | S_IWUSR) == 0) {
                    reset = plain.lsn_reset(file.string().c_str(), 0);
                }
                plain.close(0);
            }

            // The copy goes back over the file when the reset failed part way, and it goes away
            // when the reset changed nothing, as at a later start on a file reset already. The
            // copy is written over the file rather than renamed onto it, so that a wallet file
            // that is a link stays one.
            boost::system::error_code ignored;
            bool kept_copy = true;
            if (reset != 0) {
                if (!CopyFileBytes(kept, file)) {
                    // A salvage of what the failed reset left could lose what the copy holds.
                    LogPrintf("%s: cannot put %s back as %s after a failed reset. The file as it was is %s.",
                              __func__, kept.filename().string(), strFile, kept.filename().string());
                    return RECOVER_FAIL;
                }
                fs::remove(kept, ignored);
                kept_copy = false;
            } else if (SameFileBytes(file, kept)) {
                fs::remove(kept, ignored);
                kept_copy = false;
            }

            Db db(&dbenv, 0);
            if (reset == 0 && db.verify(strFile.c_str(), nullptr, nullptr, 0) == 0) {
                LogPrintf("%s: %s carried the log sequence numbers of another database environment. They "
                          "were reset, and the file verifies.%s",
                          __func__, strFile,
                          kept_copy ? strprintf(" The file as it was is kept as %s.", kept.filename().string()) : "");
                return VERIFY_OK;
            }

            // A file that still does not verify goes to the salvage with its numbers reset, which
            // the salvage needs to read it.
            if (kept_copy) {
                LogPrintf("%s: %s does not verify. The file as it was is kept as %s.", __func__, strFile,
                          kept.filename().string());
            }
        }
    }

    if (recoverFunc == nullptr)
        return RECOVER_FAIL;

    // Try to recover:
    bool fRecovered = (*recoverFunc)(*this, strFile);
    return (fRecovered ? RECOVER_OK : RECOVER_FAIL);
}

bool CDBEnv::Salvage(std::string strFile, bool fAggressive,
                     std::vector<CDBEnv::KeyValPair >& vResult)
{
    LOCK(cs_db);
    assert(mapFileUseCount.count(strFile) == 0);

    u_int32_t flags = DB_SALVAGE;
    if (fAggressive) flags |= DB_AGGRESSIVE;

    stringstream strDump;

    Db db(&dbenv, 0);
    int result = db.verify(strFile.c_str(), nullptr, &strDump, flags);
    if (result == DB_VERIFY_BAD)
    {
        // What the salvage could read is still in the dump, and is returned. The caller
        // decides whether an aggressive salvage is to add to it.
        LogPrintf("Error: Salvage%s found errors, all data may not be recoverable.", fAggressive ? "(aggressive)" : "");
    }
    if (result != 0 && result != DB_VERIFY_BAD)
    {
        LogPrintf("ERROR: db salvage failed: %d", result);
        return false;
    }

    // Format of bdb dump is ascii lines:
    // header lines...
    // HEADER=END
    // hexadecimal key
    // hexadecimal value
    // ... repeated
    // DATA=END

    string strLine;
    while (!strDump.eof() && strLine != "HEADER=END")
        getline(strDump, strLine); // Skip past header

    std::string keyHex, valueHex;
    while (!strDump.eof() && keyHex != "DATA=END")
    {
        getline(strDump, keyHex);
        if (keyHex != "DATA=END" && !keyHex.empty())
        {
            getline(strDump, valueHex);
            vResult.push_back(make_pair(ParseHex(keyHex),ParseHex(valueHex)));
        }
    }

    return (result == 0);
}


void CDBEnv::CheckpointLSN(std::string strFile)
{
    dbenv.txn_checkpoint(0, 0, 0);
    if (fMockDb)
        return;
    // The below line is commented out. LSN reset is not necessary and improper. Txn_checkpoint alone will flush in memory log to the database file.
    // This was causing extraordinary long flush times for large wallets.
    // Flush is called when the wallet is closed upon client shutdown, and the below line is included there to ensure portability of wallet.dat.
    //dbenv.lsn_reset(strFile.c_str(), 0);
}

void CDBEnv::lsn_reset(const std::string& strFile)
{
    // A mock environment keeps its databases in memory and has no home
    // directory, so the name would resolve against the process's working
    // directory and reset a file there that this environment never opened.
    // Flush() and CheckpointLSN() skip it under a mock for the same reason.
    if (fMockDb)
        return;

    dbenv.lsn_reset(strFile.c_str(),0);
}

CDB::CDB(const std::string& strFilename, const char* pszMode, bool fFlushOnCloseIn) : pdb(nullptr), activeTxn(nullptr)
{
    int ret;

    if (strFilename.empty())
            return;

    fReadOnly = (!strchr(pszMode, '+') && !strchr(pszMode, 'w'));
    fFlushOnClose = fFlushOnCloseIn;
    bool fCreate = strchr(pszMode, 'c');
    unsigned int nFlags = DB_THREAD;
    if (fCreate)
        nFlags |= DB_CREATE;

    {
        LOCK(bitdb.cs_db);
        if (!bitdb.Open(GetDataDir()))
            throw runtime_error("env open failed");

        strFile = strFilename;
        ++bitdb.mapFileUseCount[strFile];
        pdb = bitdb.mapDb[strFile];
        if (pdb == nullptr) {
            pdb = new Db(&bitdb.dbenv, 0);

            bool fMockDb = bitdb.IsMock();
            if (fMockDb)
            {
                DbMpoolFile*mpf = pdb->get_mpf();
                ret = mpf->set_flags(DB_MPOOL_NOFILE, 1);
                if (ret != 0)
                    throw runtime_error(strprintf("CDB() : failed to configure for no temp file backing for database %s", strFile));
            }

            ret = pdb->open(nullptr,                             // Txn pointer
                            fMockDb ? nullptr : strFile.c_str(), // Filename
                            "main",                              // Logical db name
                            DB_BTREE,                            // Database type
                            nFlags,                              // Flags
                            0);

            if (ret != 0)
            {
                delete pdb;
                pdb = nullptr;
                string error = strprintf("CDB() : can't open database file %s, error %d", strFile, ret);
                --bitdb.mapFileUseCount[strFile];
                strFile = "";
                throw runtime_error(error);
            }

            if (fCreate && !Exists(string("version")))
            {
                bool fTmp = fReadOnly;
                fReadOnly = false;
                WriteVersion(CLIENT_VERSION);
                fReadOnly = fTmp;
            }

            bitdb.mapDb[strFile] = pdb;
        }
    }
}

void CDB::Flush()
{
    if (activeTxn)
        return;

    // Flush database activity from memory pool to disk log
    unsigned int nMinutes = 0;
    if (fReadOnly)
        nMinutes = 1;

    bitdb.dbenv.txn_checkpoint(nMinutes ? gArgs.GetArg("-dblogsize", 100) * 1024 : 0, nMinutes, 0);
}

void CDB::Close()
{
    if (!pdb)
        return;
    if (activeTxn)
        activeTxn->abort();
    activeTxn = nullptr;
    pdb = nullptr;

    if (fFlushOnClose)
        Flush();

    {
        LOCK(bitdb.cs_db);
        --bitdb.mapFileUseCount[strFile];
    }
}

void CDBEnv::CloseDb(const string& strFile)
{
    {
        LOCK(cs_db);
        if (mapDb[strFile] != nullptr) {
            // Close the database handle
            Db* pdb = mapDb[strFile];
            pdb->close(0);
            delete pdb;
            mapDb[strFile] = nullptr;
        }
    }
}

bool CDBEnv::RemoveDb(const string& strFile)
{
    this->CloseDb(strFile);

    LOCK(cs_db);
    int rc = dbenv.dbremove(nullptr, strFile.c_str(), nullptr, DB_AUTO_COMMIT);
    return (rc == 0);
}

bool CDB::KeepRewrittenFilePermissions(const fs::path& original, const fs::path& rewritten)
{
    const fsmodes::KeepResult kept = fsmodes::KeepPermissions(original, rewritten);
    if (kept.kind == fsmodes::KeepResult::Kind::NotKept) {
        LogPrintf("WARNING: the permissions of %s could not be kept on the rewritten file %s (%s)",
                  original.string(), rewritten.string(), kept.error);
        return false;
    }

    return true;
}

bool CDB::Rewrite(const string& strFile, const char* pszSkip)
{
    while (!ShutdownInProgress())
    {
        {
            LOCK(bitdb.cs_db);
            if (!bitdb.mapFileUseCount.count(strFile) || bitdb.mapFileUseCount[strFile] == 0)
            {
                // Flush log data to the dat file
                bitdb.CloseDb(strFile);
                bitdb.CheckpointLSN(strFile);
                bitdb.mapFileUseCount.erase(strFile);

                bool fSuccess = true;
                LogPrintf("Rewriting %s...", strFile);
                string strFileRes = strFile + ".rewrite";
                { // surround usage of db with extra {}
                    CDB db(strFile.c_str(), "r");
                    Db* pdbCopy = new Db(&bitdb.dbenv, 0);

                    int ret = pdbCopy->open(nullptr,            // Txn pointer
                                            strFileRes.c_str(), // Filename
                                            "main",             // Logical db name
                                            DB_BTREE,           // Database type
                                            DB_CREATE,          // Flags
                                            0);
                    if (ret > 0) {
                        LogPrintf("Cannot create database file %s", strFileRes);
                        pdbCopy->close(0);
                        fSuccess = false;
                    }

                    Dbc* pcursor = db.GetCursor();
                    if (pcursor)
                        while (fSuccess)
                        {
                            CDataStream ssKey(SER_DISK, CLIENT_VERSION);
                            CDataStream ssValue(SER_DISK, CLIENT_VERSION);
                            int ret = db.ReadAtCursor(pcursor, ssKey, ssValue, DB_NEXT);
                            if (ret == DB_NOTFOUND)
                            {
                                pcursor->close();
                                break;
                            }
                            else if (ret != 0)
                            {
                                pcursor->close();
                                fSuccess = false;
                                break;
                            }
                            if (pszSkip &&
                                strncmp((const char*)&ssKey[0], pszSkip, std::min(ssKey.size(), strlen(pszSkip))) == 0)
                                continue;
                            if (strncmp((const char*)&ssKey[0], "\x07version", 8) == 0)
                            {
                                // Update version:
                                ssValue.clear();
                                ssValue << CLIENT_VERSION;
                            }
                            Dbt datKey(&ssKey[0], ssKey.size());
                            Dbt datValue(&ssValue[0], ssValue.size());
                            int ret2 = pdbCopy->put(nullptr, &datKey, &datValue, DB_NOOVERWRITE);
                            if (ret2 > 0)
                                fSuccess = false;
                        }
                    if (fSuccess) {
                        db.Close();
                        bitdb.CloseDb(strFile);
                        if (pdbCopy->close(0))
                            fSuccess = false;
                    } else {
                        pdbCopy->close(0);
                    }
                    delete pdbCopy;
                }
                if (fSuccess)
                {
                    // The rewritten file is complete and closed. It takes the permissions of the
                    // file it replaces, which are not changed. A mock environment has no files.
                    if (!bitdb.IsMock()) {
                        (void)KeepRewrittenFilePermissions(GetDataDir() / strFile, GetDataDir() / strFileRes);
                    }
                    Db dbA(&bitdb.dbenv, 0);
                    if (dbA.remove(strFile.c_str(), nullptr, 0))
                        fSuccess = false;
                    Db dbB(&bitdb.dbenv, 0);
                    if (dbB.rename(strFileRes.c_str(), nullptr, strFile.c_str(), 0))
                        fSuccess = false;
                }
                if (!fSuccess)
                    LogPrintf("Rewriting of %s FAILED!", strFileRes);
                return fSuccess;
            }
        }
        UninterruptibleSleep(std::chrono::milliseconds{100});
    }
    return false;
}


void CDBEnv::Flush(bool fShutdown)
{
    int64_t nStart = GetTimeMillis();
    // Flush log data to the actual data file
    //  on all files that are not in use
    LogPrint(BCLog::LogFlags::WALLETDB, "Flush(%s)%s", fShutdown ? "true" : "false", fDbEnvInit ? "" : " db not started");
    if (!fDbEnvInit)
        return;
    {
        LOCK(cs_db);
        map<string, int>::iterator mi = mapFileUseCount.begin();
        while (mi != mapFileUseCount.end())
        {
            string strFile = mi->first;
            int nRefCount = mi->second;
            LogPrint(BCLog::LogFlags::WALLETDB, "%s refcount=%d", strFile, nRefCount);
            if (nRefCount == 0)
            {
                // Move log data to the dat file
                CloseDb(strFile);
                LogPrint(BCLog::LogFlags::WALLETDB, "%s checkpoint", strFile);
                dbenv.txn_checkpoint(0, 0, 0);
                LogPrint(BCLog::LogFlags::WALLETDB, "%s detach", strFile);
                if (!fMockDb)
                    dbenv.lsn_reset(strFile.c_str(), 0);
                LogPrint(BCLog::LogFlags::WALLETDB, "%s closed", strFile);
                mapFileUseCount.erase(mi++);
            }
            else
                mi++;
        }
        LogPrint(BCLog::LogFlags::WALLETDB, "DBFlush(%s)%s ended %15" PRId64 "ms", fShutdown ? "true" : "false", fDbEnvInit ? "" : " db not started", GetTimeMillis() - nStart);
        if (fShutdown)
        {
            char** listp;
            if (mapFileUseCount.empty())
            {
                dbenv.log_archive(&listp, DB_ARCH_REMOVE);
                Close();
            }
        }
    }
}

// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "streams.h"
#include "wallet/walletdb.h"
#include "wallet/wallet.h"
#include "node/shutdown.h"
#include "init.h"

#include <stdexcept>
#include <variant>

using namespace std;

static uint64_t nAccountingEntryNumber = 0;

//
// CWalletDB
//

bool CWalletDB::WriteName(const string& strAddress, const string& strName)
{
    nWalletDBUpdated++;
    return Write(make_pair(string("name"), strAddress), strName);
}

bool CWalletDB::EraseName(const string& strAddress)
{
    // This should only be used for sending addresses, never for receiving addresses,
    // receiving addresses must always have an address book entry if they're not change return.
    nWalletDBUpdated++;
    return Erase(make_pair(string("name"), strAddress));
}

bool CWalletDB::WritePurpose(const string& strAddress, const string& strPurpose)
{
    nWalletDBUpdated++;
    return Write(make_pair(string("purpose"), strAddress), strPurpose);
}

bool CWalletDB::ErasePurpose(const string& strAddress)
{
    nWalletDBUpdated++;
    return Erase(make_pair(string("purpose"), strAddress));
}

bool CWalletDB::WriteBestBlock(const CBlockLocator& locator)
{
    nWalletDBUpdated++;
    Write(std::string("bestblock"), CBlockLocator()); // Write empty block locator so versions that require a merkle branch automatically rescan
    return Write(std::string("bestblock_nomerkle"), locator);
}

bool CWalletDB::ReadBestBlock(CBlockLocator& locator)
{
    if (Read(std::string("bestblock"), locator) && !locator.vHave.empty()) return true;
    return Read(std::string("bestblock_nomerkle"), locator);
}

bool CWalletDB::ReadAccount(const string& strAccount, CAccount& account)
{
    account.SetNull();
    return Read(make_pair(string("acc"), strAccount), account);
}

bool CWalletDB::WriteAccount(const string& strAccount, const CAccount& account)
{
    return Write(make_pair(string("acc"), strAccount), account);
}

bool CWalletDB::WriteAccountingEntry(const uint64_t nAccEntryNum, const CAccountingEntry& acentry)
{
    return Write(std::make_tuple(string("acentry"), acentry.strAccount, nAccEntryNum), acentry);
}

bool CWalletDB::WriteAccountingEntry(const CAccountingEntry& acentry)
{
    return WriteAccountingEntry(++nAccountingEntryNumber, acentry);
}

int64_t CWalletDB::GetAccountCreditDebit(const string& strAccount)
{
    list<CAccountingEntry> entries;
    ListAccountCreditDebit(strAccount, entries);

    int64_t nCreditDebit = 0;
    for (auto const& entry : entries)
        nCreditDebit += entry.nCreditDebit;

    return nCreditDebit;
}

void CWalletDB::ListAccountCreditDebit(const string& strAccount, list<CAccountingEntry>& entries)
{
    bool fAllAccounts = (strAccount == "*");

    Dbc* pcursor = GetCursor();
    if (!pcursor)
        throw runtime_error("CWalletDB::ListAccountCreditDebit() : cannot create DB cursor");
    unsigned int fFlags = DB_SET_RANGE;
    while (true)
    {
        // Read next record
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        if (fFlags == DB_SET_RANGE)
            ssKey << std::make_tuple(string("acentry"), (fAllAccounts? string("") : strAccount), uint64_t(0));
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        int ret = ReadAtCursor(pcursor, ssKey, ssValue, fFlags);
        fFlags = DB_NEXT;
        if (ret == DB_NOTFOUND)
            break;
        else if (ret != 0)
        {
            pcursor->close();
            throw runtime_error("CWalletDB::ListAccountCreditDebit() : error scanning DB");
        }

        // Unserialize
        string strType;
        ssKey >> strType;
        if (strType != "acentry")
            break;
        CAccountingEntry acentry;
        ssKey >> acentry.strAccount;
        if (!fAllAccounts && acentry.strAccount != strAccount)
            break;

        ssValue >> acentry;
        ssKey >> acentry.nEntryNo;
        entries.push_back(acentry);
    }

    pcursor->close();
}


DBErrors
CWalletDB::ReorderTransactions(CWallet* pwallet)
{
    LOCK(pwallet->cs_wallet);
    // Old wallets didn't have any defined order for transactions
    // Probably a bad idea to change the output of this

    // First: get all CWalletTx and CAccountingEntry into a sorted-by-time multimap.
    // Use value-based storage for accounting entries to avoid dangling pointers
    // when the acentries list goes out of scope
    typedef pair<CWalletTx*, std::optional<CAccountingEntry>> TxPair;
    typedef multimap<int64_t, TxPair > TxItems;
    TxItems txByTime;

    for (map<uint256, CWalletTx>::iterator it = pwallet->mapWallet.begin(); it != pwallet->mapWallet.end(); ++it)
    {
        CWalletTx* wtx = &(it->second);
        txByTime.insert(make_pair(wtx->nTimeReceived, TxPair(wtx, std::nullopt)));
    }
    list<CAccountingEntry> acentries;
    ListAccountCreditDebit("", acentries);
    for (auto &entry : acentries)
    {
        // Store a COPY of the accounting entry, not a pointer
        // The acentries list is local to this function and will go out of scope
        // Storing a pointer would result in dangling pointers later
        txByTime.insert(make_pair(entry.nTime, TxPair(nullptr, entry)));
    }

    int64_t& nOrderPosNext = pwallet->nOrderPosNext;
    nOrderPosNext = 0;
    std::vector<int64_t> nOrderPosOffsets;
    for (TxItems::iterator it = txByTime.begin(); it != txByTime.end(); ++it)
    {
        CWalletTx* const pwtx = it->second.first;
        const auto& pacentry_opt = it->second.second;

        // Get nOrderPos from whichever source exists
        // We use a local variable since we can't bind const optional value to non-const reference
        int64_t nOrderPos;
        if (pwtx != nullptr) {
            nOrderPos = pwtx->nOrderPos;
        } else if (pacentry_opt.has_value()) {
            nOrderPos = pacentry_opt.value().nOrderPos;
        } else {
            continue; // Neither exists, skip
        }

        if (nOrderPos == -1)
        {
            nOrderPos = nOrderPosNext++;
            nOrderPosOffsets.push_back(nOrderPos);

            if (pwtx != nullptr) {
                pwtx->nOrderPos = nOrderPos;

                // Persist the repair (upstream parity): without this the
                // record keeps -1 on disk, ReorderTransactions re-runs on
                // every load, and every valid-position transaction sorting
                // after this one is shifted and rewritten at each restart.
                if (!WriteTx(pwtx->GetHash(), *pwtx))
                    return DB_LOAD_FAIL;
            } else if (pacentry_opt.has_value()) {
                // Have to write accounting regardless, since we don't keep it in memory
                CAccountingEntry entry_copy = pacentry_opt.value();
                entry_copy.nOrderPos = nOrderPos;
                if (!WriteAccountingEntry(entry_copy.nEntryNo, entry_copy))
                    return DB_LOAD_FAIL;
            }
        }
        else
        {
            int64_t nOrderPosOff = 0;
            for (auto const& nOffsetStart : nOrderPosOffsets)
            {
                if (nOrderPos >= nOffsetStart)
                    ++nOrderPosOff;
            }
            nOrderPos += nOrderPosOff;
            nOrderPosNext = std::max(nOrderPosNext, nOrderPos + 1);

            if (!nOrderPosOff)
                continue;

            // Since we're changing the order, write it back
            if (pwtx)
            {
                pwtx->nOrderPos = nOrderPos;
                if (!WriteTx(pwtx->GetHash(), *pwtx))
                    return DB_LOAD_FAIL;
            }
            else if (pacentry_opt.has_value())
            {
                CAccountingEntry entry_copy = pacentry_opt.value();
                entry_copy.nOrderPos = nOrderPos;
                if (!WriteAccountingEntry(entry_copy.nEntryNo, entry_copy))
                    return DB_LOAD_FAIL;
            }
        }
    }

    return DB_LOAD_OK;
}

class CWalletScanState {
public:
    unsigned int nKeys;
    unsigned int nCKeys;
    unsigned int nKeyMeta;
    bool fIsEncrypted;
    bool fAnyUnordered;
    int nFileVersion;
    vector<uint256> vWalletUpgrade;

    CWalletScanState() {
        nKeys = nCKeys = nKeyMeta = 0;
        fIsEncrypted = false;
        fAnyUnordered = false;
        nFileVersion = 0;
    }
};

bool
ReadKeyValue(CWallet* pwallet, CDataStream& ssKey, CDataStream& ssValue,
             CWalletScanState &wss, string& strType, string& strErr) EXCLUSIVE_LOCKS_REQUIRED(pwallet->cs_wallet)
{
    try {
        // Unserialize
        // Taking advantage of the fact that pair serialization
        // is just the two items serialized one after the other
        ssKey >> strType;
        if (strType == "name")
        {
            string strAddress;
            ssKey >> strAddress;
            ssValue >> pwallet->mapAddressBook[DecodeDestination(strAddress)].name;
        }
        else if (strType == "purpose")
        {
            string strAddress;
            ssKey >> strAddress;
            ssValue >> pwallet->mapAddressBook[DecodeDestination(strAddress)].purpose;
        }
        else if (strType == "tx")
        {
            uint256 hash;
            ssKey >> hash;
            // Deserialize into a temporary first to avoid leaving a partial
            // CWalletTx in mapWallet if deserialization throws or validation fails.
            CWalletTx wtx_tmp;
            ssValue >> wtx_tmp;
            CValidationState wtx_state;
            if (!CheckTransaction(wtx_tmp, wtx_state) || (wtx_tmp.GetHash() != hash))
            {
                // Invalid tx - do NOT insert into mapWallet
                return false;
            }
            // Valid - move into mapWallet and get a reference for further processing
            CWalletTx& wtx = pwallet->mapWallet[hash];
            wtx = std::move(wtx_tmp);
            wtx.BindWallet(pwallet);

            // Record which outputs this transaction spends, as AddToWalletIfInvolvingMe does for one seen live.
            // At load nothing else records the spends of an unconfirmed transaction that is not in the mempool (a
            // rescan covers only the blocks it scans, and none on a clean restart); without them AbandonTransaction
            // cannot find the unconfirmed descendants of what it abandons. An abandoned transaction is skipped:
            // AbandonTransaction erased its rows, and rebuilding them here would undo that on every load.
            if (!pwallet->IsAbandoned(hash)) {
                pwallet->AddToSpends(wtx, hash);
            }

            // Undo serialize changes in 31600
            if (31404 <= wtx.fTimeReceivedIsTxTime && wtx.fTimeReceivedIsTxTime <= 31703)
            {
                if (!ssValue.empty())
                {
                    char fTmp;
                    char fUnused;
                    ssValue >> fTmp >> fUnused >> wtx.strFromAccount;
                    strErr = strprintf("LoadWallet() upgrading tx ver=%d %d '%s' %s",
                                       wtx.fTimeReceivedIsTxTime, fTmp, wtx.strFromAccount, hash.ToString());
                    wtx.fTimeReceivedIsTxTime = fTmp;
                }
                else
                {
                    strErr = strprintf("LoadWallet() repairing tx ver=%d %s", wtx.fTimeReceivedIsTxTime, hash.ToString());
                    wtx.fTimeReceivedIsTxTime = 0;
                }
                wss.vWalletUpgrade.push_back(hash);
            }

            if (wtx.nOrderPos == -1)
                wss.fAnyUnordered = true;
        }
        else if (strType == "acentry")
        {
            string strAccount;
            ssKey >> strAccount;
            uint64_t nNumber;
            ssKey >> nNumber;
            if (nNumber > nAccountingEntryNumber)
                nAccountingEntryNumber = nNumber;

            if (!wss.fAnyUnordered)
            {
                CAccountingEntry acentry;
                ssValue >> acentry;
                if (acentry.nOrderPos == -1)
                    wss.fAnyUnordered = true;
            }
        }
        else if (strType == "key" || strType == "wkey")
        {
            vector<unsigned char> vchPubKey;
            ssKey >> vchPubKey;
            CPubKey pubkey(vchPubKey);
            CKey key;
            if (strType == "key")
            {
                wss.nKeys++;
                CPrivKey pkey;
                ssValue >> pkey;
                if (!key.Load(pkey, pubkey, /*fSkipCheck=*/false))
                {
                    strErr = "Error reading wallet database: CPrivKey corrupt";
                    return false;
                }
            }
            else
            {
                CWalletKey wkey;
                ssValue >> wkey;
                if (!key.Load(wkey.vchPrivKey, pubkey, /*fSkipCheck=*/false))
                {
                    strErr = "Error reading wallet database: CPrivKey corrupt";
                    return false;
                }
            }
            if (!pwallet->LoadKey(key))
            {
                strErr = "Error reading wallet database: LoadKey failed";
                return false;
            }
        }
        else if (strType == "mkey")
        {
            unsigned int nID;
            ssKey >> nID;
            CMasterKey kMasterKey;
            ssValue >> kMasterKey;
            if(pwallet->mapMasterKeys.count(nID) != 0)
            {
                strErr = strprintf("Error reading wallet database: duplicate CMasterKey id %u", nID);
                return false;
            }
            pwallet->mapMasterKeys[nID] = kMasterKey;
            if (pwallet->nMasterKeyMaxID < nID)
                pwallet->nMasterKeyMaxID = nID;
        }
        else if (strType == "ckey")
        {
            wss.nCKeys++;
            vector<unsigned char> vchPubKey;
            ssKey >> vchPubKey;
            vector<unsigned char> vchPrivKey;
            ssValue >> vchPrivKey;
            if (!pwallet->LoadCryptedKey(CPubKey(vchPubKey), vchPrivKey))
            {
                strErr = "Error reading wallet database: LoadCryptedKey failed";
                return false;
            }
            wss.fIsEncrypted = true;
        }
        else if (strType == "keymeta")
        {
            CPubKey vchPubKey;
            ssKey >> vchPubKey;
            CKeyMetadata keyMeta;
            ssValue >> keyMeta;
            wss.nKeyMeta++;

            pwallet->LoadKeyMetadata(vchPubKey, keyMeta);

            // find earliest key creation time, as wallet birthday
            if (!pwallet->nTimeFirstKey ||
                (keyMeta.nCreateTime < pwallet->nTimeFirstKey))
                pwallet->nTimeFirstKey = keyMeta.nCreateTime;
        }
        else if (strType == "defaultkey")
        {
            ssValue >> pwallet->vchDefaultKey;
        }
        else if (strType == "pool")
        {
            int64_t nIndex;
            ssKey >> nIndex;
            CKeyPool keypool;
            ssValue >> keypool;
            pwallet->setKeyPool.insert(nIndex);

            // If no metadata exists yet, create a default with the pool key's
            // creation time. Note that this may be overwritten by actually
            // stored metadata for that key later, which is fine.
            CKeyID keyid = keypool.vchPubKey.GetID();
            if (pwallet->mapKeyMetadata.count(keyid) == 0)
                pwallet->mapKeyMetadata[keyid] = CKeyMetadata(keypool.nTime);

        }
        else if (strType == "version")
        {
            ssValue >> wss.nFileVersion;
            if (wss.nFileVersion == 10300)
                wss.nFileVersion = 300;
        }
        else if (strType == "cscript")
        {
            uint160 hash;
            ssKey >> hash;
            CScript script;
            ssValue >> script;
            if (!pwallet->LoadCScript(script))
            {
                strErr = "Error reading wallet database: LoadCScript failed";
                return false;
            }
        }
        else if (strType == "orderposnext")
        {
            ssValue >> pwallet->nOrderPosNext;
        }
        else if (strType == "hdchain")
        {
            CHDChain chain;
            ssValue >> chain;
            if (!pwallet->SetHDChain(chain, true))
            {
                strErr = "Error reading wallet database: SetHDChain failed";
                return false;
            }
        }
        else if (strType == "walletuuid")
        {
            std::vector<unsigned char> vchUuid;
            ssValue >> vchUuid;
            // The UUID is always exactly 16 bytes; reject any other size (a
            // corrupted record) rather than binding to garbage. Treated as absent,
            // so LoadWallet re-mints a fresh one.
            if (vchUuid.size() == 16) {
                pwallet->LoadWalletUuid(vchUuid);
            } else {
                LogPrintf("%s: WARNING: ignoring walletuuid record of unexpected size %u",
                          __func__, static_cast<unsigned>(vchUuid.size()));
            }
        }
        else if (strType == "seedphrase" || strType == "cseedphrase")
        {
            CSeedPhraseData seed_phrase;
            ssValue >> seed_phrase;
            if (!pwallet->LoadSeedPhraseData(seed_phrase, /*crypted=*/strType == "cseedphrase"))
            {
                strErr = "Error reading wallet database: LoadSeedPhraseData failed";
                return false;
            }
        }
    } catch (...)
    {
        return false;
    }
    return true;
}

static bool IsKeyType(string strType)
{
    return (strType== "key" || strType == "wkey" ||
            strType == "mkey" || strType == "ckey");
}

DBErrors CWalletDB::LoadWallet(CWallet* pwallet)
{
    LOCK(pwallet->cs_wallet);

    pwallet->vchDefaultKey = CPubKey();
    CWalletScanState wss;
    bool fNoncriticalErrors = false;
    DBErrors result = DB_LOAD_OK;

    try {
        int nMinVersion = 0;
        if (Read((string)"minversion", nMinVersion))
        {
            if (nMinVersion > CLIENT_VERSION)
                return DB_TOO_NEW;
            pwallet->LoadMinVersion(nMinVersion);
        }

        // Get cursor
        Dbc* pcursor = GetCursor();
        if (!pcursor)
        {
            LogPrintf("Error getting wallet database cursor");
            return DB_CORRUPT;
        }

        while (true)
        {
            // Read next record
            CDataStream ssKey(SER_DISK, CLIENT_VERSION);
            CDataStream ssValue(SER_DISK, CLIENT_VERSION);
            int ret = ReadAtCursor(pcursor, ssKey, ssValue);
            if (ret == DB_NOTFOUND)
                break;
            else if (ret != 0)
            {
                LogPrintf("Error reading next record from wallet database");
                return DB_CORRUPT;
            }

            // Try to be tolerant of single corrupt records:
            string strType, strErr;
            if (!ReadKeyValue(pwallet, ssKey, ssValue, wss, strType, strErr))
            {
                // losing keys is considered a catastrophic error, anything else
                // we assume the user can live with:
                if (IsKeyType(strType))
                    result = DB_CORRUPT;
                else
                {
                    // Leave other errors alone, if we try to fix them we might make things worse.
                    fNoncriticalErrors = true; // ... but do warn the user there is something wrong.
                    if (strType == "tx")
                        // Rescan if there is a bad transaction record:
                        gArgs.SoftSetBoolArg("-rescan", true);
                }
            }
            if (!strErr.empty())
                LogPrintf("%s", strErr);
        }
        pcursor->close();
    }
    catch (...)
    {
        result = DB_CORRUPT;
    }

    if (fNoncriticalErrors && result == DB_LOAD_OK)
        result = DB_NONCRITICAL_ERROR;

    // Any wallet corruption at all: skip any rewriting or
    // upgrading, we don't want to make it worse.
    if (result != DB_LOAD_OK)
        return result;

    LogPrintf("nFileVersion = %d", wss.nFileVersion);

    // A wallet last written by a newer client is not corruption; genuine
    // incompatibility is governed by the "minversion" check above.
    if (wss.nFileVersion > CLIENT_VERSION) {
        LogPrintf("Wallet file version %d was last written by a newer client (this client: %d)",
                  wss.nFileVersion, CLIENT_VERSION);
    }

    LogPrintf("Keys: %u plaintext, %u encrypted, %u w/ metadata, %u total",
           wss.nKeys, wss.nCKeys, wss.nKeyMeta, wss.nKeys + wss.nCKeys);

    // nTimeFirstKey is only reliable if all keys have metadata
    if ((wss.nKeys + wss.nCKeys) != wss.nKeyMeta)
        pwallet->nTimeFirstKey = 1; // 0 would be considered 'no value'


    for (auto const& hash : wss.vWalletUpgrade)
        WriteTx(hash, pwallet->mapWallet[hash]);

    // Rewrite encrypted wallets of versions 0.4.0 and 0.5.0rc:
    if (wss.fIsEncrypted && (wss.nFileVersion == 40000 || wss.nFileVersion == 50000))
        return DB_NEED_REWRITE;

    if (wss.nFileVersion < CLIENT_VERSION) // Update
        WriteVersion(CLIENT_VERSION);

    if (wss.fAnyUnordered)
        result = ReorderTransactions(pwallet);

    return result;
}


DBErrors CWalletDB::FindWalletTx(CWallet* pwallet, vector<uint256>& vTxHash, vector<CWalletTx>& vWtx)
{
    LOCK(pwallet->cs_wallet);

    pwallet->vchDefaultKey = CPubKey();
    DBErrors result = DB_LOAD_OK;

    try {
        int nMinVersion = 0;
        if (Read((string)"minversion", nMinVersion))
        {
            if (nMinVersion > CLIENT_VERSION)
                return DB_TOO_NEW;
            pwallet->LoadMinVersion(nMinVersion);
        }

        // Get cursor
        Dbc* pcursor = GetCursor();
        if (!pcursor)
        {
            LogPrintf("Error getting wallet database cursor");
            return DB_CORRUPT;
        }

        while (true)
        {
            // Read next record
            CDataStream ssKey(SER_DISK, CLIENT_VERSION);
            CDataStream ssValue(SER_DISK, CLIENT_VERSION);
            int ret = ReadAtCursor(pcursor, ssKey, ssValue);
            if (ret == DB_NOTFOUND)
                break;
            else if (ret != 0)
            {
                LogPrintf("Error reading next record from wallet database");
                return DB_CORRUPT;
            }

            string strType;
            ssKey >> strType;
            if (strType == "tx") {
                uint256 hash;
                ssKey >> hash;

                CWalletTx wtx;
                ssValue >> wtx;

                vTxHash.push_back(hash);
                vWtx.push_back(wtx);
            }
        }
        pcursor->close();
    }
    catch (const boost::thread_interrupted&) {
        throw;
    }
    catch (...) {
        result = DB_CORRUPT;
    }

    return result;
}


DBErrors CWalletDB::ZapWalletTx(CWallet* pwallet, vector<CWalletTx>& vWtx)
{
    // build list of wallet TXs
    vector<uint256> vTxHash;
    DBErrors err = FindWalletTx(pwallet, vTxHash, vWtx);
    if (err != DB_LOAD_OK)
        return err;

    // erase each wallet TX
    for (auto const& hash : vTxHash) {
        if (!EraseTx(hash))
            return DB_CORRUPT;
    }

    return DB_LOAD_OK;
}



void ThreadFlushWalletDB(void* parg)
{
    // Make this thread recognisable as the wallet flushing thread
    RenameThread("grc-wallet");

    const string& strFile = ((const string*)parg)[0];
    static bool fOneThread;
    if (fOneThread)
        return;
    fOneThread = true;
    if (!gArgs.GetBoolArg("-flushwallet", true))
        return;

    unsigned int nLastSeen = nWalletDBUpdated;
    unsigned int nLastFlushed = nWalletDBUpdated;
    int64_t nLastWalletUpdate = GetTime();
    while (!ShutdownInProgress())
    {
        UninterruptibleSleep(std::chrono::milliseconds{500});

        if (nLastSeen != nWalletDBUpdated)
        {
            nLastSeen = nWalletDBUpdated;
            nLastWalletUpdate = GetTime();
        }

        if (nLastFlushed != nWalletDBUpdated && GetTime() - nLastWalletUpdate >= 2)
        {
            TRY_LOCK(bitdb.cs_db,lockDb);
            if (lockDb)
            {
                // Don't do this if any databases are in use
                int nRefCount = 0;
                map<string, int>::iterator mi = bitdb.mapFileUseCount.begin();
                while (mi != bitdb.mapFileUseCount.end())
                {
                    nRefCount += mi->second;
                    mi++;
                }

                if (nRefCount == 0 && !ShutdownInProgress())
                {
                    map<string, int>::iterator mi = bitdb.mapFileUseCount.find(strFile);
                    if (mi != bitdb.mapFileUseCount.end())
                    {
                        LogPrint(BCLog::LogFlags::WALLETDB, "Flushing wallet.dat");
                        nLastFlushed = nWalletDBUpdated;
                        int64_t nStart = GetTimeMillis();

                        // Flush wallet.dat so it's self contained
                        bitdb.CloseDb(strFile);
                        bitdb.CheckpointLSN(strFile);
                        // The below line is commented out, because the above line (CheckpointLSN) should have never had
                        // lsn_reset in it. lsn_reset should only be called on the final flush when the wallet is closed.
                        // This is handled in CDB::Flush, which has a while loop that also does in the right place what
                        // the intention of the below line was.
                        // bitdb.mapFileUseCount.erase(mi++);
                        LogPrint(BCLog::LogFlags::WALLETDB, "Flushed wallet.dat %" PRId64 "ms", GetTimeMillis() - nStart);
                    }
                }
            }
        }
    }
}

//
// Try to (very carefully!) recover wallet.dat if there is a problem.
//
// The salvage class of every record type the wallet database holds. A type that is not here
// is not written back, and test/lint/lint-wallet-record-types.py fails when the wallet code
// reads or writes a type that has no row, so a new record type gets its class on purpose.
//
// KEEP is key material and what describes it, and the user's own data that is in no other
// place. REBUILD is what the node makes again, from the key pool or from the chain. The best
// block records must not survive, because their absence is what orders the rescan.
// SALVAGE-RECORD-CLASSES-BEGIN
static const std::pair<const char*, SalvageClass> SALVAGE_RECORD_CLASSES[] = {
    {"key", SalvageClass::KEEP},
    {"wkey", SalvageClass::KEEP},
    {"ckey", SalvageClass::KEEP},
    {"mkey", SalvageClass::KEEP},
    {"hdchain", SalvageClass::KEEP},
    {"seedphrase", SalvageClass::KEEP},
    {"cseedphrase", SalvageClass::KEEP},
    {"keymeta", SalvageClass::KEEP},
    {"cscript", SalvageClass::KEEP},
    {"minversion", SalvageClass::KEEP},
    {"walletuuid", SalvageClass::KEEP},
    {"name", SalvageClass::KEEP},
    {"purpose", SalvageClass::KEEP},
    {"defaultkey", SalvageClass::REBUILD},
    {"pool", SalvageClass::REBUILD},
    {"tx", SalvageClass::REBUILD},
    {"orderposnext", SalvageClass::REBUILD},
    {"bestblock", SalvageClass::REBUILD},
    {"bestblock_nomerkle", SalvageClass::REBUILD},
    {"version", SalvageClass::REBUILD},
    {"backuptime", SalvageClass::REBUILD},
    {"attribute", SalvageClass::REBUILD},
    {"acc", SalvageClass::DROP},
    {"acentry", SalvageClass::DROP},
};
// SALVAGE-RECORD-CLASSES-END

std::optional<SalvageClass> SalvageClassOf(const std::string& type)
{
    for (const auto& [name, salvage_class] : SALVAGE_RECORD_CLASSES) {
        if (type == name) return salvage_class;
    }
    return std::nullopt;
}

namespace {
//! The record type at the front of a record key, or nothing if the key does not start with one.
std::optional<std::string> SalvagedRecordType(const std::vector<unsigned char>& key)
{
    try {
        CDataStream stream(key, SER_DISK, CLIENT_VERSION);
        std::string type;
        stream >> type;
        return type;
    } catch (...) {
        return std::nullopt;
    }
}

//! What a salvaged record of a KEEP type must satisfy beyond being readable. \p error says
//! what failed.
bool ValidSalvagedRecord(const std::string& type, const CDBEnv::KeyValPair& row, std::string& error)
{
    try {
        CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
        CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
        std::string read_type;
        key >> read_type;

        if (type == "ckey") {
            CPubKey pubkey;
            std::vector<unsigned char> crypted_secret;
            key >> pubkey;
            value >> crypted_secret;
            if (!pubkey.IsFullyValid()) {
                error = "the public key is not valid";
                return false;
            }
            // The cipher works in blocks of 16 bytes and pads, so no secret encrypts to less.
            if (crypted_secret.empty() || crypted_secret.size() % 16 != 0) {
                error = "the encrypted secret is not whole";
                return false;
            }
        } else if (type == "cscript") {
            uint160 hash;
            CScript script;
            key >> hash;
            value >> script;
            if (CScriptID(script) != CScriptID(hash)) {
                error = "the script does not match its hash";
                return false;
            }
        } else if (type == "name" || type == "purpose") {
            std::string address;
            key >> address;
            if (!IsValidDestination(DecodeDestination(address))) {
                error = "the address is not valid";
                return false;
            }
        } else if (type == "minversion") {
            int version;
            value >> version;
            if (!value.empty()) {
                error = "the version is not whole";
                return false;
            }
        }
    } catch (...) {
        error = "the record cannot be read";
        return false;
    }

    return true;
}

//! What a salvage did with the records of one type.
struct SalvageTally
{
    unsigned int kept{0};
    unsigned int rebuilt{0};
    unsigned int dropped{0};
    unsigned int failed{0};
    unsigned int repeated{0};
};
} // namespace

bool CWalletDB::Recover(CDBEnv& dbenv, std::string filename)
{
    // Recovery procedure:
    // move wallet.dat to wallet.timestamp.bak
    // Call Salvage with fAggressive=true to
    // get as much data as possible.
    // Write the salvaged records back to wallet.dat by their salvage class.
    // The missing best block record orders the rescan that finds
    // the transactions again.
    int64_t now = GetTime();
    std::string newFilename = strprintf("wallet.%" PRId64 ".bak", now);

    int result = dbenv.dbenv.dbrename(nullptr, filename.c_str(), nullptr,
                                      newFilename.c_str(), DB_AUTO_COMMIT);
    if (result == 0)
        LogPrintf("Renamed %s to %s", filename, newFilename);
    else
    {
        LogPrintf("Failed to rename %s to %s", filename, newFilename);
        return false;
    }

    // A salvage that recovers nothing must not leave the data directory without its wallet
    // file. The next start would make a new, empty wallet there and say nothing of the one
    // that was renamed aside.
    const auto restore_name = [&]() {
        if (dbenv.dbenv.dbrename(nullptr, newFilename.c_str(), nullptr, filename.c_str(), DB_AUTO_COMMIT) == 0)
            LogPrintf("Renamed %s back to %s", newFilename, filename);
        else
            LogPrintf("Failed to rename %s back to %s", newFilename, filename);
    };

    // The records the database holds come first. Only where that salvage meets errors does an
    // aggressive one add to it, behind it, so that a record read from the database itself
    // wins over a copy of it found on some page. An aggressive salvage reads every page as it
    // lies. It returns records the database has deleted or replaced, and it pairs a key with
    // data that is not its own, on a sound file too. An encrypted key with another key's data
    // cannot be told from a good one before the passphrase is known.
    std::vector<CDBEnv::KeyValPair> salvagedData;
    const bool allOK = dbenv.Salvage(newFilename, false, salvagedData);
    LogPrintf("Salvage found %" PRIszu " records%s", salvagedData.size(), allOK ? "" : ", and errors in the file");
    if (!allOK)
    {
        std::vector<CDBEnv::KeyValPair> more;
        dbenv.Salvage(newFilename, true, more);
        LogPrintf("Salvage(aggressive) found %" PRIszu " records", more.size());
        salvagedData.insert(salvagedData.end(), more.begin(), more.end());
    }
    if (salvagedData.empty())
    {
        LogPrintf("Salvage found no records in %s.", newFilename);
        restore_name();
        return false;
    }

    //Db* pdbCopy = new Db(&dbenv.dbenv, 0);
    boost::scoped_ptr<Db> pdbCopy(new Db(&dbenv.dbenv, 0));
    int ret = pdbCopy->open(nullptr,          // Txn pointer
                            filename.c_str(), // Filename
                            "main",           // Logical db name
                            DB_BTREE,         // Database type
                            DB_CREATE,        // Flags
                            0);
    if (ret != 0)
    {
        LogPrintf("Cannot create database file %s", filename);
        restore_name();
        return false;
    }

    // The records are read into wallets that exist only to check them. Plain keys go into one
    // of their own, because a wallet that has loaded an encrypted key is locked and refuses a
    // plain one.
    CWallet plain_keys;
    CWallet others;

    // Lock to prevent Clang from complaining, although this is most certainly single-threaded access.
    LOCK(plain_keys.cs_wallet);
    LOCK(others.cs_wallet);

    CWalletScanState wss;

    std::map<std::string, SalvageTally> tally;
    unsigned int keys_kept = 0;

    // What follows the type in the record key of a key that was written back. Key data is
    // kept only for such a key.
    std::set<std::vector<unsigned char>> kept_keys;
    std::vector<const CDBEnv::KeyValPair*> key_data;

    // The encrypted secret of each encrypted key, to see one held by two keys.
    std::map<std::vector<unsigned char>, CPubKey> secret_owner;

    DbTxn* ptxn = dbenv.TxnBegin();

    const auto write_back = [&](const std::string& type, const CDBEnv::KeyValPair& row) {
        Dbt datKey(const_cast<unsigned char*>(row.first.data()), row.first.size());
        Dbt datValue(const_cast<unsigned char*>(row.second.data()), row.second.size());
        const int put = pdbCopy->put(ptxn, &datKey, &datValue, DB_NOOVERWRITE);
        if (put == 0) {
            ++tally[type].kept;
            return true;
        }
        // An aggressive salvage can return a record more than once. The first one stays.
        if (put == DB_KEYEXIST) ++tally[type].repeated;
        else ++tally[type].failed;
        return false;
    };

    for (const CDBEnv::KeyValPair& row : salvagedData)
    {
        const std::optional<std::string> type = SalvagedRecordType(row.first);
        const std::optional<SalvageClass> salvage_class = type ? SalvageClassOf(*type) : std::nullopt;
        if (!salvage_class) {
            // No record type the wallet code writes. An aggressive salvage returns such pairs,
            // among them the data of one record in the place of a key.
            ++tally["(no record type)"].dropped;
            continue;
        }
        if (*salvage_class == SalvageClass::REBUILD) {
            ++tally[*type].rebuilt;
            continue;
        }
        if (*salvage_class == SalvageClass::DROP) {
            ++tally[*type].dropped;
            continue;
        }
        if (*type == "keymeta") {
            key_data.push_back(&row);
            continue;
        }

        CDataStream ssKey(row.first, SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(row.second, SER_DISK, CLIENT_VERSION);
        string strType, strErr;
        const bool plain_key = (*type == "key" || *type == "wkey");
        bool fReadOK = plain_key ? ReadKeyValue(&plain_keys, ssKey, ssValue, wss, strType, strErr)
                                 : ReadKeyValue(&others, ssKey, ssValue, wss, strType, strErr);
        if (fReadOK && !ValidSalvagedRecord(*type, row, strErr)) fReadOK = false;
        if (!fReadOK)
        {
            LogPrintf("WARNING: CWalletDB::Recover leaving out a %s record: %s", *type, strErr);
            ++tally[*type].failed;
            continue;
        }

        if (!write_back(*type, row)) continue;

        if (plain_key || *type == "ckey") {
            ++keys_kept;
            kept_keys.insert(std::vector<unsigned char>(row.first.begin() + 1 + type->size(), row.first.end()));
        }

        if (*type == "ckey") {
            CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
            CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
            std::string read_type;
            CPubKey pubkey;
            std::vector<unsigned char> crypted_secret;
            key >> read_type >> pubkey;
            value >> crypted_secret;
            const auto [owner, first] = secret_owner.emplace(crypted_secret, pubkey);
            if (!first) {
                // The secret is encrypted under the public key it belongs to, so one of the
                // two records holds the other's data. Which one, the passphrase tells.
                LogPrintf("WARNING: CWalletDB::Recover: the encrypted keys of %s and %s hold the same data. "
                          "One of the two will not open with the passphrase.",
                          EncodeDestination(owner->second.GetID()), EncodeDestination(pubkey.GetID()));
            }
        }
    }

    for (const CDBEnv::KeyValPair* row : key_data)
    {
        if (!kept_keys.count(std::vector<unsigned char>(row->first.begin() + 1 + strlen("keymeta"), row->first.end()))) {
            ++tally["keymeta"].dropped;
            continue;
        }

        CDataStream ssKey(row->first, SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(row->second, SER_DISK, CLIENT_VERSION);
        string strType, strErr;
        if (!ReadKeyValue(&others, ssKey, ssValue, wss, strType, strErr)) {
            LogPrintf("WARNING: CWalletDB::Recover leaving out a keymeta record: %s", strErr);
            ++tally["keymeta"].failed;
            continue;
        }
        write_back("keymeta", *row);
    }

    ptxn->commit(0);
    pdbCopy->close(0);

    for (const auto& [type, count] : tally) {
        LogPrintf("Salvage: %s: %u kept, %u left to be made again, %u dropped, %u unreadable, %u repeated",
                  type, count.kept, count.rebuilt, count.dropped, count.failed, count.repeated);
    }

    if (keys_kept == 0)
    {
        LogPrintf("Salvage recovered no key from %s.", newFilename);
        if (dbenv.dbenv.dbremove(nullptr, filename.c_str(), nullptr, DB_AUTO_COMMIT) != 0)
            LogPrintf("Failed to remove the %s without keys", filename);
        restore_name();
        return false;
    }

    // The recreated wallet file takes the permissions of the one renamed aside. A mock
    // environment has no files.
    if (!dbenv.IsMock()) {
        (void)CDB::KeepRewrittenFilePermissions(GetDataDir() / newFilename, GetDataDir() / filename);
    }

    // True says that a wallet file with what could be recovered is in place. The salvage may
    // have met errors on the way, which the log has.
    LogPrintf("Salvage recovered %u keys of %s. The file as it was is %s.", keys_kept, filename, newFilename);
    return true;
}

bool CWalletDB::WriteHDChain(const CHDChain& chain)
{
    nWalletDBUpdated++;
    return Write(std::string("hdchain"), chain);
}

bool CWalletDB::WriteWalletUuid(const std::vector<unsigned char>& uuid)
{
    nWalletDBUpdated++;
    return Write(std::string("walletuuid"), uuid);
}

bool CWalletDB::ReadRawRecords(std::vector<CDBEnv::KeyValPair>& records)
{
    records.clear();

    Dbc* pcursor = GetCursor();
    if (!pcursor) {
        return false;
    }

    bool ok = true;
    while (true) {
        CDataStream ssKey(SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(SER_DISK, CLIENT_VERSION);
        const int ret = ReadAtCursor(pcursor, ssKey, ssValue);
        if (ret == DB_NOTFOUND) {
            break;
        }
        if (ret != 0) {
            ok = false;
            break;
        }
        records.emplace_back(std::vector<unsigned char>{UCharCast(ssKey.data()), UCharCast(ssKey.data()) + ssKey.size()},
                             std::vector<unsigned char>{UCharCast(ssValue.data()), UCharCast(ssValue.data()) + ssValue.size()});
    }
    pcursor->close();

    return ok;
}

bool CWalletDB::WriteRawRecord(const std::vector<unsigned char>& key, const std::vector<unsigned char>& value)
{
    if (!pdb || fReadOnly || key.empty()) {
        return false;
    }

    Dbt datKey(const_cast<unsigned char*>(key.data()), key.size());
    Dbt datValue(const_cast<unsigned char*>(value.data()), value.size());

    return pdb->put(activeTxn, &datKey, &datValue, 0) == 0;
}

bool CWalletDB::EraseRawRecord(const std::vector<unsigned char>& key)
{
    if (!pdb || fReadOnly || key.empty()) {
        return false;
    }

    Dbt datKey(const_cast<unsigned char*>(key.data()), key.size());

    return pdb->del(activeTxn, &datKey, 0) == 0;
}

bool CWalletDB::WriteSeedPhrase(const CSeedPhraseData& data)
{
    nWalletDBUpdated++;
    return Write(std::string("seedphrase"), data);
}

bool CWalletDB::WriteCryptedSeedPhrase(const CSeedPhraseData& data)
{
    nWalletDBUpdated++;
    if (!Write(std::string("cseedphrase"), data)) {
        return false;
    }

    // Erase returns true when the record is simply absent (DB_NOTFOUND); a
    // false here is a real database error, and the caller must not commit a
    // conversion that would leave the plaintext record behind.
    return Erase(std::string("seedphrase"));
}

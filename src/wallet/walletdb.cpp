// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "streams.h"
#include "wallet/walletdb.h"
#include "wallet/wallet.h"
#include "node/shutdown.h"
#include "init.h"
#include "crypto/aes.h"
#include "gridcoin/mnemonics.h"

#include <stdexcept>
#include <utility>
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

bool CWalletDB::EraseBestBlock()
{
    nWalletDBUpdated++;
    const bool erased = Erase(std::string("bestblock"));
    return Erase(std::string("bestblock_nomerkle")) && erased;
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
    //! The keys that have a key data record.
    std::set<CKeyID> key_data;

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
            wss.key_data.insert(vchPubKey.GetID());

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
        else if (strType == "lostkeyack")
        {
            CKeyID id;
            ssKey >> id;
            int64_t time;
            ssValue >> time;
            pwallet->LoadLostKeyAcknowledged(id);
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

namespace {
//! The type of a record and, for a key record, the public key its record key names.
struct RecordName
{
    std::string type;
    std::optional<CPubKey> pubkey;
};

RecordName NameOfRecord(CDataStream key)
{
    RecordName name;
    try {
        key >> name.type;
        if (name.type == "key" || name.type == "wkey" || name.type == "ckey") {
            std::vector<unsigned char> raw;
            key >> raw;
            const CPubKey pubkey(raw);
            if (pubkey.IsValid()) name.pubkey = pubkey;
        }
    } catch (...) {
    }
    return name;
}
} // namespace

DBErrors CWalletDB::LoadWallet(CWallet* pwallet)
{
    LOCK(pwallet->cs_wallet);

    pwallet->vchDefaultKey = CPubKey();
    CWalletScanState wss;
    bool fNoncriticalErrors = false;
    DBErrors result = DB_LOAD_OK;

    // The key records that could not be read.
    unsigned int key_records_unread = 0;

    // A master key record that is whole says that a wallet is encrypted, as it says to a salvage:
    // an unencrypted wallet has none.
    bool encrypted_keys = false;

    // Whether the file has a master key record at all, whole or not.
    bool master_key_record = false;

    try {
        int nMinVersion = 0;
        if (Read((string)"minversion", nMinVersion))
        {
            if (nMinVersion > CLIENT_VERSION)
                return DB_TOO_NEW;
            pwallet->LoadMinVersion(nMinVersion);
        }

        // A plain key record in an encrypted wallet is left from before the encryption. It is not
        // loaded: a key store that holds a plain key refuses every encrypted one, and the plain
        // key records come first in the file. A salvage leaves them out the same way. A master
        // key record that is not whole, and an encrypted key record that nothing could open, do
        // not cost a wallet its plain keys.
        encrypted_keys = HasSoundRecordOfType("mkey");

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

            // What the record is, read before ReadKeyValue() takes the key apart.
            const RecordName name = NameOfRecord(ssKey);
            if (name.type == "mkey") master_key_record = true;
            if (encrypted_keys && (name.type == "key" || name.type == "wkey")) {
                LogPrintf("WARNING: %s: the wallet is encrypted, and a plain key record of %s is from before the "
                          "encryption. It is not loaded, and stays in the file.", __func__,
                          name.pubkey ? EncodeDestination(name.pubkey->GetID()) : "(unreadable)");
                continue;
            }

            // Try to be tolerant of single corrupt records:
            string strType, strErr;
            if (!ReadKeyValue(pwallet, ssKey, ssValue, wss, strType, strErr))
            {
                if (IsKeyType(strType))
                {
                    // A key record that cannot be read costs that key, not the wallet. The key
                    // is set aside, and the wallet says so.
                    fNoncriticalErrors = true;
                    if (strType != "mkey") {
                        ++key_records_unread;
                        pwallet->LoadUnreadableKey(name.pubkey);
                    } else {
                        LogPrintf("WARNING: %s: a master key record cannot be read. It stays in the file.", __func__);
                    }
                }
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

    // A file with key records none of which can be read gives the wallet nothing to start from,
    // and so does one with a master key record and no key that loads, whether the master key
    // record is whole or not: no passphrase unlocks it, since an unlock needs a key that the master
    // key opens. The load fails for both rather than let the start take the file for a new wallet
    // or make keys in it, which the next load passes over where the master key record is whole.
    std::set<CKeyID> loaded;
    pwallet->GetKeys(loaded);
    if (loaded.empty() && key_records_unread > 0) {
        LogPrintf("ERROR: %s: the wallet file has %u key records and none of them can be read.", __func__,
                  key_records_unread);
        result = DB_CORRUPT;
    } else if (loaded.empty() && master_key_record) {
        LogPrintf("ERROR: %s: the wallet file has a master key record and no key that loads.", __func__);
        result = DB_CORRUPT;
    }

    // nTimeFirstKey is only reliable if every key the wallet holds has metadata. The key data of
    // a key it does not hold, which a salvage keeps for every key it could not keep, does not
    // make up for a key without any. A load with errors it can live with is used too, and its
    // rescan starts from the same time.
    for (const CKeyID& id : loaded) {
        if (!wss.key_data.count(id)) {
            pwallet->nTimeFirstKey = 1; // 0 would be considered 'no value'
            break;
        }
    }

    // An acknowledgement of a lost key that the wallet holds is left from a key that came back
    // when its record could not be erased. It goes, so that a later loss of the key is said
    // again. The record goes too where the load may write.
    for (auto it = pwallet->m_lost_keys_acknowledged.begin(); it != pwallet->m_lost_keys_acknowledged.end();) {
        if (!pwallet->HaveKey(*it)) {
            ++it;
            continue;
        }
        if (result == DB_LOAD_OK && !fNoncriticalErrors) EraseLostKeyAcknowledged(*it);
        it = pwallet->m_lost_keys_acknowledged.erase(it);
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
// place. KEEP_HELD is the wallet's own records of transactions and accounts: what the user wrote
// on a transaction, when it was first seen, a send that is not in a block yet, and the moves
// between accounts are on no chain. They are kept only as the database holds them, because the
// wallet deletes transactions on purpose (one replaced in the memory pool, one that became
// invalid), and an aggressive salvage can bring such a one back. The order counter is written
// from the records kept. The acknowledgement of a lost key is kept only as the database holds it
// too: the wallet erases it when the key comes back, and one brought back would hide a later loss
// of the key, where one left out only says the loss again. REBUILD is what the node makes again,
// from the key pool or from the chain. The best block records must not survive, because their
// absence is what orders the rescan, which also brings every kept transaction up to date with the
// chain.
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
    {"tx", SalvageClass::KEEP_HELD},
    {"orderposnext", SalvageClass::KEEP_HELD},
    {"acc", SalvageClass::KEEP_HELD},
    {"acentry", SalvageClass::KEEP_HELD},
    {"lostkeyack", SalvageClass::KEEP_HELD},
    {"defaultkey", SalvageClass::REBUILD},
    {"pool", SalvageClass::REBUILD},
    {"bestblock", SalvageClass::REBUILD},
    {"bestblock_nomerkle", SalvageClass::REBUILD},
    {"version", SalvageClass::REBUILD},
    {"backuptime", SalvageClass::REBUILD},
    {"attribute", SalvageClass::REBUILD},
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

//! The size of what the wallet's cipher, AES-256 in CBC mode, makes of a secret of \p size
//! bytes. It pads every secret to whole blocks, by one whole block where the secret fills its
//! last.
constexpr size_t EncryptedSize(size_t size)
{
    return (size / AES_BLOCKSIZE + 1) * AES_BLOCKSIZE;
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

        // The records of a key are under its public key, with nothing after it. The load reads
        // the same public key from a record key with more bytes, so such a record would stand
        // beside the key's own, and the one read later would win.
        CPubKey pubkey;
        if (type == "key" || type == "wkey" || type == "ckey" || type == "keymeta") {
            key >> pubkey;
            if (!key.empty()) {
                error = "the record key does not end at the public key";
                return false;
            }
        }

        if (type == "ckey") {
            std::vector<unsigned char> crypted_secret;
            value >> crypted_secret;
            if (!pubkey.IsFullyValid()) {
                error = "the public key is not valid";
                return false;
            }
            // A key's secret is 32 bytes, and only an encrypted secret of the size the cipher
            // makes of 32 bytes opens to that many.
            if (crypted_secret.size() != EncryptedSize(WALLET_CRYPTO_KEY_SIZE)) {
                error = "the encrypted secret is not the size of an encrypted key";
                return false;
            }
        } else if (type == "mkey") {
            unsigned int id;
            CMasterKey master_key;
            key >> id;
            value >> master_key;
            // An unlock derives a key from the passphrase and the record's salt, by one of the
            // two methods the wallet knows (0, or 1 for scrypt) over at least one round, and
            // opens with it a master key of 32 bytes. Every wallet writes a salt of one size. A
            // record that fails any of these opens with no passphrase. Bytes after what the
            // wallet reads do not keep the passphrase from opening the record, and are no reason
            // to leave the wallet without it.
            if (master_key.vchSalt.size() != WALLET_CRYPTO_SALT_SIZE
                || master_key.nDerivationMethod > 1 || master_key.nDeriveIterations < 1
                || master_key.vchCryptedKey.size() != EncryptedSize(WALLET_CRYPTO_KEY_SIZE)) {
                error = "the master key record is not whole";
                return false;
            }
        } else if (type == "seedphrase" || type == "cseedphrase") {
            CSeedPhraseData seed_phrase;
            value >> seed_phrase;
            // The phrase is one enciphered seed, which an encrypted wallet encrypts again. The
            // wallet refuses a phrase of another size where it reads it. Where the size is what
            // is damaged, the seed's id and the birthday after the phrase are misread too.
            const size_t size = type == "seedphrase" ? size_t{GRC::Mnemonics::ENCIPHERED_LENGTH}
                                                     : EncryptedSize(GRC::Mnemonics::ENCIPHERED_LENGTH);
            if (seed_phrase.vchBlob.size() != size) {
                error = "the seed phrase is not the size of one";
                return false;
            }
            // Bytes after what the wallet reads cost nothing, and the phrase is kept.
            if (!value.empty()) {
                LogPrintf("WARNING: CWalletDB::Recover: a %s record has %u bytes after what the wallet reads. It is "
                          "kept.", type, (unsigned int) value.size());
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
        } else if (type == "lostkeyack") {
            // Under the key's id. An erase of the acknowledgement reaches only a record under the
            // id and nothing after it, which the check below asks of every record.
            CKeyID id;
            key >> id;
        } else if (type == "hdchain") {
            // Key material, kept whenever it reads. Bytes after what the wallet reads cost nothing,
            // and leaving the record out for them could cost the wallet every key.
            CHDChain chain;
            value >> chain;
            if (!value.empty()) {
                LogPrintf("WARNING: CWalletDB::Recover: a %s record has %u bytes after what the wallet reads. It is "
                          "kept.", type, (unsigned int) value.size());
            }
        } else if (type == "orderposnext") {
            int64_t next;
            value >> next;
            if (!value.empty() || next < 0) {
                error = "the order counter is not whole";
                return false;
            }
        } else if (type == "acc") {
            std::string account;
            CAccount record;
            key >> account;
            value >> record;
            if (!value.empty() || !record.vchPubKey.IsFullyValid()) {
                error = "the account's key is not valid";
                return false;
            }
        } else if (type == "acentry") {
            std::string account;
            uint64_t number;
            CAccountingEntry entry;
            key >> account >> number;
            value >> entry;
            if (!value.empty() || entry.nCreditDebit < -MAX_MONEY || entry.nCreditDebit > MAX_MONEY) {
                error = "the account entry is not whole";
                return false;
            }
        } else if (type == "tx") {
            // Under its hash. The load reads the transaction, checks it, and checks its hash
            // against this one.
            uint256 hash;
            key >> hash;
        }

        // The load reads a record key only as far as its type needs, so a record whose key
        // goes on would stand beside the record it names, and the one read later would win.
        if (!key.empty()) {
            error = "the record key goes on after what the wallet reads";
            return false;
        }
    } catch (...) {
        error = "the record cannot be read";
        return false;
    }

    return true;
}

//! The position of a kept transaction or account entry in the wallet's order, or nothing if it
//! has none.
std::optional<int64_t> SalvagedOrderPosition(const std::string& type, const CDBEnv::KeyValPair& row)
{
    if (type != "tx" && type != "acentry") return std::nullopt;

    try {
        CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
        int64_t position = -1;
        if (type == "tx") {
            CWalletTx wtx;
            value >> wtx;
            position = wtx.nOrderPos;
        } else if (type == "acentry") {
            CAccountingEntry entry;
            value >> entry;
            position = entry.nOrderPos;
        }
        if (position >= 0) return position;
    } catch (...) {
    }
    return std::nullopt;
}

//! What a salvage did with the records of one type.
struct SalvageTally
{
    unsigned int kept{0};
    unsigned int rebuilt{0};
    unsigned int dropped{0};
    unsigned int failed{0};
    unsigned int repeated{0};
    unsigned int not_held{0};
};
} // namespace

bool CWalletDB::RecoverDamaged(CDBEnv& dbenv, std::string filename)
{
    return Recover(dbenv, filename, /*damaged=*/true);
}

bool CWalletDB::Recover(CDBEnv& dbenv, std::string filename, bool damaged)
{
    // Recovery procedure:
    // Salvage wallet.dat where it is, which reads it and changes nothing.
    // Write the salvaged records by their salvage class to a new file of its own.
    // Only when that file holds a key, move wallet.dat to wallet.timestamp.bak
    // and give the new file its name, one rename after the other. Until then
    // wallet.dat stays as it is under its name, whatever stops the salvage.
    // The missing best block record orders the rescan that finds
    // the transactions again and brings the kept ones up to date.
    int64_t now = GetTime();
    std::string newFilename = strprintf("wallet.%" PRId64 ".bak", now);

    // The file built and removed and the renames below are in the environment's log. Nothing
    // else checkpoints them when the start stops after the salvage, and the recovery at the next
    // open of the environment replays them over the files as they are then; that once gave an
    // empty database under the wallet's name. A checkpoint when Recover() returns leaves nothing
    // of the salvage for that recovery to replay.
    struct CheckpointOnExit
    {
        DbEnv& env;
        ~CheckpointOnExit()
        {
            if (const int ret = env.txn_checkpoint(0, 0, 0); ret != 0) {
                LogPrintf("WARNING: CWalletDB::Recover: the checkpoint after the salvage failed: %s",
                          DbEnv::strerror(ret));
            }
        }
    } checkpoint{dbenv.dbenv};

    // The records the database holds come first. For a file that does not verify, or where that
    // salvage meets errors, an aggressive one adds to it, behind it, so that a record read from
    // the database itself wins over a copy of it found on some page. The plain salvage passes
    // over a damaged page without a word, and what was on it only the aggressive one finds. It
    // reads every page as it lies, and it returns records the database has deleted or replaced,
    // and pairs a key with data that is not its own, on a sound file too. An encrypted key with
    // another key's data cannot be told from a good one before the passphrase is known.
    std::vector<CDBEnv::KeyValPair> salvagedData;
    const bool allOK = dbenv.Salvage(filename, false, salvagedData);
    LogPrintf("Salvage found %" PRIszu " records%s", salvagedData.size(), allOK ? "" : ", and errors in the file");
    const size_t plain_records = salvagedData.size();
    if (damaged || !allOK)
    {
        std::vector<CDBEnv::KeyValPair> more;
        dbenv.Salvage(filename, true, more);
        std::set<std::vector<unsigned char>> known;
        for (const CDBEnv::KeyValPair& row : salvagedData) known.insert(row.first);
        size_t new_keys = 0;
        for (const CDBEnv::KeyValPair& row : more) {
            if (!known.count(row.first)) ++new_keys;
        }
        LogPrintf("Salvage(aggressive) found %" PRIszu " records, %" PRIszu " of them under record keys the "
                  "plain salvage did not find", more.size(), new_keys);
        salvagedData.insert(salvagedData.end(), more.begin(), more.end());
    }
    if (salvagedData.empty())
    {
        LogPrintf("Salvage found no records in %s. It keeps its name and is not changed.", filename);
        return false;
    }

    // The new file is built under a name of its own, and takes the wallet's name only once it
    // holds a key. A file without keys never stands under that name, where the next start
    // would take it for a new wallet.
    const std::string building = filename + ".salvage";
    if (fs::exists(GetDataDir() / building)
        && dbenv.dbenv.dbremove(nullptr, building.c_str(), nullptr, DB_AUTO_COMMIT) != 0)
    {
        LogPrintf("Cannot remove %s, left by an earlier salvage. %s keeps its name and is not changed.", building,
                  filename);
        return false;
    }

    //Db* pdbCopy = new Db(&dbenv.dbenv, 0);
    boost::scoped_ptr<Db> pdbCopy(new Db(&dbenv.dbenv, 0));
    int ret = pdbCopy->open(nullptr,          // Txn pointer
                            building.c_str(), // Filename
                            "main",           // Logical db name
                            DB_BTREE,         // Database type
                            DB_CREATE,        // Flags
                            0);
    if (ret != 0)
    {
        LogPrintf("Cannot create database file %s. %s keeps its name and is not changed.", building, filename);
        return false;
    }

    // The rows of the plain salvage are the records the database holds. The aggressive one adds
    // copies from every page as it lies, among them items deleted long ago.
    const auto from_database = [&](const CDBEnv::KeyValPair& row) {
        return static_cast<size_t>(&row - salvagedData.data()) < plain_records;
    };

    // An encrypted wallet holds no plain key material, and a plain wallet no encrypted record: a
    // file with both does not load. Which one the wallet is, the records the database holds
    // say, and only those that pass the checks of a kept record. A master key record is written
    // by the encryption that erases the plain keys, so with one the wallet is encrypted, and a
    // plain key or seed phrase record beside it is from before the encryption. Without one,
    // plain keys say the wallet is plain, and an encrypted record beside them is from an
    // encryption that did not finish, or a copy that the aggressive salvage found. Encrypted
    // keys alone say the wallet is encrypted and lost its master key record, and a copy found
    // on some page can stand in for it. Where the database gave no such key record at all, the
    // records of the aggressive salvage decide in the same order. The records of the other
    // kind are left out, and stay in the file as it was.
    bool encrypted = false;
    {
        // Plain keys are read into a wallet of their own, which exists only to check them.
        CWallet deciding;
        LOCK(deciding.cs_wallet);

        bool master_key = false;
        bool plain = false;
        bool crypted = false;
        for (const bool database_only : {true, false})
        {
            for (const CDBEnv::KeyValPair& row : salvagedData)
            {
                if (database_only && !from_database(row)) break;
                const std::optional<std::string> type = SalvagedRecordType(row.first);
                if (!type || (*type != "mkey" && *type != "ckey" && *type != "key" && *type != "wkey")) continue;

                std::string error;
                if (!ValidSalvagedRecord(*type, row, error)) continue;
                if (*type == "mkey") {
                    master_key = true;
                } else if (*type == "ckey") {
                    crypted = true;
                } else if (!plain) {
                    // The private key must belong to the public key. One sound plain key is enough.
                    CDataStream ssKey(row.first, SER_DISK, CLIENT_VERSION);
                    CDataStream ssValue(row.second, SER_DISK, CLIENT_VERSION);
                    CWalletScanState scan;
                    std::string read_type;
                    if (ReadKeyValue(&deciding, ssKey, ssValue, scan, read_type, error)) plain = true;
                }
            }
            if (master_key || plain || crypted) break;
        }
        encrypted = master_key || (!plain && crypted);
    }

    // The copies of each encrypted key that the salvage returned, those that pass the checks
    // a kept record must pass. The record the database holds is kept, unless another key's
    // record there holds the same data: a key's data is encrypted under its own public key, so
    // one of the two is not its own. A copy whose data no other key holds is then kept.
    struct CryptedCopy
    {
        const CDBEnv::KeyValPair* row;
        CPubKey pubkey;
        std::vector<unsigned char> secret;
        bool from_database;
    };
    std::map<std::vector<unsigned char>, std::vector<CryptedCopy>> crypted_copies;
    std::map<std::vector<unsigned char>, std::set<CKeyID>> database_holders;
    std::map<std::vector<unsigned char>, std::set<CKeyID>> all_holders;

    for (const CDBEnv::KeyValPair& row : salvagedData)
    {
        if (!encrypted || SalvagedRecordType(row.first) != std::optional<std::string>("ckey")) continue;

        std::string error;
        if (!ValidSalvagedRecord("ckey", row, error)) continue;

        try {
            CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
            CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
            std::string read_type;
            CryptedCopy copy{&row, CPubKey(), {}, from_database(row)};
            key >> read_type >> copy.pubkey;
            value >> copy.secret;
            all_holders[copy.secret].insert(copy.pubkey.GetID());
            if (copy.from_database) database_holders[copy.secret].insert(copy.pubkey.GetID());
            crypted_copies[row.first].push_back(std::move(copy));
        } catch (...) {
            // Unreadable, and the checks below leave it out.
        }
    }

    std::set<const CDBEnv::KeyValPair*> other_crypted;
    for (const auto& [record_key, copies] : crypted_copies)
    {
        const CryptedCopy* database_copy = nullptr;
        for (const CryptedCopy& copy : copies) {
            if (copy.from_database) {
                database_copy = &copy;
                break;
            }
        }

        const CryptedCopy* pick = nullptr;
        std::string why;
        if (database_copy && database_holders[database_copy->secret].size() == 1) {
            pick = database_copy;
            why = "The one the database holds is kept.";
        } else {
            for (const CryptedCopy& copy : copies) {
                if (all_holders[copy.secret].size() == 1) {
                    pick = &copy;
                    why = "The first one whose data no other key holds is kept.";
                    break;
                }
            }
        }
        if (!pick) {
            pick = database_copy ? database_copy : &copies.front();
            why = "No one of them stands out, and the first is kept.";
        }

        bool differ = false;
        for (const CryptedCopy& copy : copies) {
            if (copy.row == pick->row) continue;
            other_crypted.insert(copy.row);
            if (copy.secret != pick->secret) differ = true;
        }

        if (differ) {
            LogPrintf("WARNING: CWalletDB::Recover: the salvage found %u different records for the encrypted key of %s. "
                      "%s The others stay in the file as it was.",
                      (unsigned int) copies.size(), EncodeDestination(pick->pubkey.GetID()), why);
        }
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

    // The ids of the keys written back: a key the records name and that is not among them is
    // lost, and the seed of the HD chain written back should be among them.
    std::set<CKeyID> kept_ids;
    CKeyID chain_seed;
    std::vector<const CDBEnv::KeyValPair*> key_data;

    // The encrypted secret of each encrypted key, to see one held by two keys.
    std::map<std::vector<unsigned char>, CPubKey> secret_owner;

    // The value written under each record key, to tell a repeated record from a different one.
    std::map<std::vector<unsigned char>, std::vector<unsigned char>> written;

    // The order counter the database holds, and the highest position of a kept transaction or
    // account entry. The counter written back follows every kept position, so that a transaction
    // made after the salvage does not take the position of one kept.
    std::optional<int64_t> held_order_next;
    std::optional<int64_t> highest_order;

    // The records are written in transactions of a thousand writes. A transaction keeps the lock
    // of every page it writes until it ends, and the environment locks at most 10000 pages at a
    // time (set_lk_max_objects in CDBEnv::Open()): one transaction for every record of a large
    // wallet ran out of them, and every write after that failed. A write locks the page its record
    // goes on and the pages of a split; a record too large for a page goes on overflow pages, which
    // take no lock of their own. A thousand writes stay far below that. The file being built
    // takes the wallet's name only after the last write, and what was committed to it before a
    // stop is in that file alone, which the next salvage removes.
    constexpr unsigned int WRITES_PER_TRANSACTION = 1000;
    unsigned int writes_in_transaction = 0;

    DbTxn* ptxn = dbenv.TxnBegin();
    if (!ptxn) {
        LogPrintf("Cannot begin a transaction for %s. %s keeps its name and is not changed.", building, filename);
        return false;
    }

    // A transaction that an exception leaves behind is ended, and the file built so far is not
    // used: the wallet file keeps its name, and the next salvage removes it.
    struct AbortUnlessCommitted
    {
        DbTxn*& txn;
        ~AbortUnlessCommitted()
        {
            if (txn) txn->abort();
        }
    } abort_unless_committed{ptxn};

    // A record that cannot be written, other than one written already, stops the salvage: a file
    // without it is not the wallet that the salvage read, and the wallet file keeps its name.
    bool write_failed = false;

    const auto write_back = [&](const std::string& type, const CDBEnv::KeyValPair& row) {
        if (write_failed) return false;
        if (writes_in_transaction == WRITES_PER_TRANSACTION) {
            // A commit ends the transaction whether it succeeds or not, so the guard lets go of it
            // first.
            const int committed = std::exchange(ptxn, nullptr)->commit(0);
            if (committed == 0) ptxn = dbenv.TxnBegin();
            if (!ptxn) {
                LogPrintf("WARNING: CWalletDB::Recover: %s. The salvage stops.",
                          committed != 0 ? strprintf("the records written to %s could not be committed: %s", building,
                                                     DbEnv::strerror(committed))
                                         : strprintf("cannot begin a transaction for %s", building));
                write_failed = true;
                return false;
            }
            writes_in_transaction = 0;
        }
        ++writes_in_transaction;

        Dbt datKey(const_cast<unsigned char*>(row.first.data()), row.first.size());
        Dbt datValue(const_cast<unsigned char*>(row.second.data()), row.second.size());
        const int put = pdbCopy->put(ptxn, &datKey, &datValue, DB_NOOVERWRITE);
        if (put == 0) {
            ++tally[type].kept;
            written.emplace(row.first, row.second);
            return true;
        }
        // An aggressive salvage can return a record more than once. The first one stays.
        if (put == DB_KEYEXIST) {
            ++tally[type].repeated;
            const auto first = written.find(row.first);
            if (first != written.end() && first->second != row.second) {
                LogPrintf("WARNING: CWalletDB::Recover: the salvage found two different %s records under one key. "
                          "The first is kept, and the other stays in the file as it was.", type);
            }
            return false;
        }
        LogPrintf("WARNING: CWalletDB::Recover: a %s record could not be written to %s: %s. The salvage stops.",
                  type, building, DbEnv::strerror(put));
        write_failed = true;
        return false;
    };

    for (const CDBEnv::KeyValPair& row : salvagedData)
    {
        if (write_failed) break;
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
        if (*salvage_class == SalvageClass::KEEP_HELD && !from_database(row)) {
            ++tally[*type].not_held;
            continue;
        }
        if (*type == "orderposnext") {
            std::string error;
            if (!ValidSalvagedRecord(*type, row, error)) {
                LogPrintf("WARNING: CWalletDB::Recover leaving out an orderposnext record: %s", error);
                ++tally[*type].failed;
                continue;
            }
            CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
            int64_t next;
            value >> next;
            held_order_next = next;
            continue;
        }
        if (*type == "keymeta") {
            key_data.push_back(&row);
            continue;
        }
        if (other_crypted.count(&row)) {
            ++tally[*type].repeated;
            continue;
        }

        const bool plain_key = (*type == "key" || *type == "wkey");
        if (encrypted && *type == "seedphrase") {
            LogPrintf("WARNING: CWalletDB::Recover: the wallet is encrypted, and a plain seed phrase record is left "
                      "out. It is from before the encryption, and stays in the file as it was.");
            ++tally[*type].dropped;
            continue;
        }
        if (plain_key && encrypted) {
            std::string address = "(unreadable)";
            try {
                CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
                std::string read_type;
                CPubKey pubkey;
                key >> read_type >> pubkey;
                address = EncodeDestination(pubkey.GetID());
            } catch (...) {
            }
            LogPrintf("WARNING: CWalletDB::Recover: the wallet is encrypted, and a plain key record of %s is left "
                      "out. It is from before the encryption, and stays in the file as it was.", address);
            ++tally[*type].dropped;
            continue;
        }
        if (!encrypted && (*type == "ckey" || *type == "mkey" || *type == "cseedphrase")) {
            std::string what = "a master key record";
            if (*type == "cseedphrase") {
                what = "an encrypted seed phrase record";
            } else if (*type == "ckey") {
                what = "an encrypted key record of (unreadable)";
                try {
                    CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
                    std::string read_type;
                    CPubKey pubkey;
                    key >> read_type >> pubkey;
                    what = "an encrypted key record of " + EncodeDestination(pubkey.GetID());
                } catch (...) {
                }
            }
            LogPrintf("WARNING: CWalletDB::Recover: the wallet is not encrypted, and %s is left out. It stays in the "
                      "file as it was.", what);
            ++tally[*type].dropped;
            continue;
        }

        CDataStream ssKey(row.first, SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(row.second, SER_DISK, CLIENT_VERSION);
        string strType, strErr;
        // The checks come before the read. A record read into the wallets that check them stays
        // there: a master key record that reads and is not whole would refuse a whole copy of
        // itself, found later, as a second record of its id.
        bool fReadOK = ValidSalvagedRecord(*type, row, strErr);
        if (fReadOK) {
            fReadOK = plain_key ? ReadKeyValue(&plain_keys, ssKey, ssValue, wss, strType, strErr)
                                : ReadKeyValue(&others, ssKey, ssValue, wss, strType, strErr);
        }
        if (!fReadOK)
        {
            // A transaction that fails the checks of the load says nothing of why.
            if (strErr.empty()) strErr = "the record does not pass the checks of the wallet's load";
            LogPrintf("WARNING: CWalletDB::Recover leaving out a %s record: %s", *type, strErr);
            ++tally[*type].failed;
            continue;
        }

        if (!write_back(*type, row)) continue;

        if (const std::optional<int64_t> position = SalvagedOrderPosition(*type, row)) {
            highest_order = std::max(highest_order.value_or(*position), *position);
        }

        if (*type == "hdchain") {
            try {
                CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
                CHDChain chain;
                value >> chain;
                chain_seed = chain.masterKeyID;
            } catch (...) {
            }
        }

        if (plain_key || *type == "ckey") {
            ++keys_kept;
            try {
                CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
                std::string read_type;
                CPubKey pubkey;
                key >> read_type >> pubkey;
                kept_ids.insert(pubkey.GetID());
            } catch (...) {
            }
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

    // The keys that the key pool had not handed out, as the database holds its entries. Nothing
    // was paid to such a key, so one that the salvage could not keep is not named as lost.
    std::set<CKeyID> in_pool;
    for (const CDBEnv::KeyValPair& row : salvagedData)
    {
        if (!from_database(row)) break;
        if (SalvagedRecordType(row.first) != std::optional<std::string>("pool")) continue;
        try {
            CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
            CKeyPool entry;
            value >> entry;
            if (entry.vchPubKey.IsFullyValid()) in_pool.insert(entry.vchPubKey.GetID());
        } catch (...) {
        }
    }

    // The key data of every key is kept, also where the key's own record was lost: the key data
    // of a key made from an HD seed names the seed and the key's place under it, from which the
    // key is made again, and the key data of any key lets the wallet go on naming a key it lost.
    // The key data of a lost key that the key pool had not handed out goes.
    std::set<CKeyID> key_data_written;
    for (const CDBEnv::KeyValPair* row : key_data)
    {
        if (write_failed) break;
        CDataStream ssKey(row->first, SER_DISK, CLIENT_VERSION);
        CDataStream ssValue(row->second, SER_DISK, CLIENT_VERSION);
        string strType, strErr;
        bool fReadOK = ValidSalvagedRecord("keymeta", *row, strErr);
        if (fReadOK) fReadOK = ReadKeyValue(&others, ssKey, ssValue, wss, strType, strErr);
        if (!fReadOK) {
            LogPrintf("WARNING: CWalletDB::Recover leaving out a keymeta record: %s", strErr);
            ++tally["keymeta"].failed;
            continue;
        }
        // The check above read the public key.
        CDataStream key(row->first, SER_DISK, CLIENT_VERSION);
        std::string read_type;
        CPubKey pubkey;
        key >> read_type >> pubkey;
        if (in_pool.count(pubkey.GetID()) && !kept_ids.count(pubkey.GetID())) {
            ++tally["keymeta"].dropped;
            continue;
        }
        if (write_back("keymeta", *row)) {
            key_data_written.insert(pubkey.GetID());
        }
    }

    // The keys that the salvaged records name: a key record or key data names its key in its
    // record key, from either salvage. The default key and an account name a key in their data,
    // and only the records the database holds are read for them: the aggressive salvage can pair
    // a record key with the data of another record.
    std::map<CKeyID, CPubKey> named;
    for (const CDBEnv::KeyValPair& row : salvagedData)
    {
        const std::optional<std::string> type = SalvagedRecordType(row.first);
        if (!type) continue;
        try {
            CDataStream key(row.first, SER_DISK, CLIENT_VERSION);
            CDataStream value(row.second, SER_DISK, CLIENT_VERSION);
            std::string read_type;
            key >> read_type;
            CPubKey pubkey;
            if (*type == "key" || *type == "wkey" || *type == "ckey" || *type == "keymeta") {
                key >> pubkey;
            } else if (!from_database(row)) {
                continue;
            } else if (*type == "defaultkey") {
                value >> pubkey;
            } else if (*type == "acc") {
                CAccount account;
                value >> account;
                pubkey = account.vchPubKey;
            } else {
                continue;
            }
            if (!pubkey.IsFullyValid()) continue;
            named.emplace(pubkey.GetID(), pubkey);
        } catch (...) {
        }
    }

    // A key named and not kept is lost. Its key data stays, so that the wallet names it among
    // the keys it lost until the key is back; a key the records give no key data gets some. When
    // it was made is then not known, and the start of the chain stands for it, as for an
    // imported key. A key that the key pool had not handed out is not named, and neither is the
    // seed of the HD chain, which has a message of its own below.
    unsigned int keys_lost = 0;
    unsigned int pool_keys_lost = 0;
    for (const auto& [id, pubkey] : named)
    {
        if (write_failed) break;
        if (kept_ids.count(id) || id == chain_seed) continue;
        if (in_pool.count(id)) {
            ++pool_keys_lost;
            continue;
        }
        ++keys_lost;
        if (!key_data_written.count(id)) {
            const CKeyMetadata meta(1);
            CDataStream key(SER_DISK, CLIENT_VERSION);
            CDataStream value(SER_DISK, CLIENT_VERSION);
            key << std::string("keymeta") << pubkey;
            value << meta;
            write_back("keymeta", CDBEnv::KeyValPair{
                std::vector<unsigned char>{UCharCast(key.data()), UCharCast(key.data()) + key.size()},
                std::vector<unsigned char>{UCharCast(value.data()), UCharCast(value.data()) + value.size()}});
            if (write_failed) break;
        }
        LogPrintf("WARNING: CWalletDB::Recover: the salvage could not keep the key of %s. Its key data stays.",
                  EncodeDestination(id));
    }
    if (!write_failed && keys_lost > 0) {
        LogPrintf("Salvage: %u keys could not be kept. The file as it was holds what is left of their records.",
                  keys_lost);
    }
    if (!write_failed && pool_keys_lost > 0) {
        LogPrintf("Salvage: %u keys that the key pool had not handed out could not be kept. Nothing was paid to "
                  "them, and the wallet does not name them.", pool_keys_lost);
    }

    // The HD chain names the seed that new keys come from. A salvage that could not keep that
    // seed says so here; the wallet makes it again from the seed phrase record where it can,
    // and gets a new seed otherwise, when its keys are next open.
    if (!write_failed && !chain_seed.IsNull() && !kept_ids.count(chain_seed)) {
        LogPrintf("WARNING: CWalletDB::Recover: the HD chain names the seed %s, which the salvage could not keep. "
                  "The wallet makes it again from the seed phrase record where it can, and otherwise gets a new "
                  "seed, when its keys are next open.", chain_seed.GetHex());
    }

    if (held_order_next || highest_order) {
        const int64_t next = std::max(held_order_next.value_or(0), highest_order ? *highest_order + 1 : 0);
        CDataStream key(SER_DISK, CLIENT_VERSION);
        CDataStream value(SER_DISK, CLIENT_VERSION);
        key << std::string("orderposnext");
        value << next;
        const CDBEnv::KeyValPair row{
            std::vector<unsigned char>{UCharCast(key.data()), UCharCast(key.data()) + key.size()},
            std::vector<unsigned char>{UCharCast(value.data()), UCharCast(value.data()) + value.size()}};
        if (write_back("orderposnext", row)) {
            LogPrintf("Salvage: the next transaction takes the order position %d", next);
        }
    }

    // A commit ends the transaction whether it succeeds or not, so the guard lets go of it
    // first. The close writes the pages of the file out.
    bool all_written = !write_failed;
    if (all_written) {
        if (const int committed = std::exchange(ptxn, nullptr)->commit(0); committed != 0) {
            LogPrintf("WARNING: CWalletDB::Recover: the records written to %s could not be committed: %s", building,
                      DbEnv::strerror(committed));
            all_written = false;
        }
    } else if (ptxn) {
        ptxn->abort();
    }
    ptxn = nullptr;
    if (const int closed = pdbCopy->close(0); closed != 0) {
        LogPrintf("WARNING: CWalletDB::Recover: %s could not be closed: %s", building, DbEnv::strerror(closed));
        all_written = false;
    }

    for (const auto& [type, count] : tally) {
        LogPrintf("Salvage: %s: %u kept, %u left to be made again, %u dropped, %u unreadable, %u repeated, "
                  "%u copies from the aggressive salvage left out",
                  type, count.kept, count.rebuilt, count.dropped, count.failed, count.repeated, count.not_held);
    }

    if (keys_kept == 0 || !all_written)
    {
        LogPrintf("Salvage recovered no key from %s%s. It keeps its name and is not changed.", filename,
                  !all_written ? ", because the records could not be written" : "");
        if (dbenv.dbenv.dbremove(nullptr, building.c_str(), nullptr, DB_AUTO_COMMIT) != 0)
            LogPrintf("Failed to remove %s", building);
        return false;
    }

    // The wallet file is set aside and the new one takes its name, both in one transaction, so
    // that the wallet's name is never without a file: either both renames happen or neither.
    bool renamed = false;
    if (DbTxn* rename_txn = dbenv.TxnBegin()) {
        if (dbenv.dbenv.dbrename(rename_txn, filename.c_str(), nullptr, newFilename.c_str(), 0) == 0
            && dbenv.dbenv.dbrename(rename_txn, building.c_str(), nullptr, filename.c_str(), 0) == 0) {
            // A commit ends the transaction whether it succeeds or not.
            renamed = rename_txn->commit(0) == 0;
        } else {
            rename_txn->abort();
        }
    }
    if (!renamed)
    {
        LogPrintf("Failed to rename %s to %s and %s to %s. %s keeps its name and is not changed, and the salvaged "
                  "records are in %s.", filename, newFilename, building, filename, filename, building);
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

bool CWalletDB::HasSoundRecordOfType(const std::string& type)
{
    Dbc* pcursor = GetCursor();
    if (!pcursor) {
        return false;
    }

    // From the first record whose key is not below the type alone, while the records are of the
    // type, until one passes the checks.
    CDataStream ssKey(SER_DISK, CLIENT_VERSION);
    CDataStream ssValue(SER_DISK, CLIENT_VERSION);
    ssKey << type;
    unsigned int flags = DB_SET_RANGE;
    bool found = false;
    while (!found && ReadAtCursor(pcursor, ssKey, ssValue, flags) == 0) {
        flags = DB_NEXT;
        const CDBEnv::KeyValPair row{
            std::vector<unsigned char>{UCharCast(ssKey.data()), UCharCast(ssKey.data()) + ssKey.size()},
            std::vector<unsigned char>{UCharCast(ssValue.data()), UCharCast(ssValue.data()) + ssValue.size()}};
        if (SalvagedRecordType(row.first) != type) break;
        std::string error;
        found = ValidSalvagedRecord(type, row, error);
    }
    pcursor->close();

    return found;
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

// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "keystore.h"
#include "logging.h"
#include "script.h"

#include <atomic>
#include <thread>

//! One grant's place on the stack of grants of the thread that took it.
//!
//! Held both by the grant and by that thread's stack, and freed by whichever
//! lets go of it last, so that the stack never points at a grant that has
//! ended elsewhere: a grant that ends on another thread clears \p live, and
//! the thread that took it drops the entry when it next looks at its stack.
//! If that thread ends first, the entry is never freed; it takes a grant ended
//! on the wrong thread, which is logged as an error, to leave one behind.
struct ElevationGrantEntry
{
    ElevationGrantEntry(const CCryptoKeyStore& store_in, ElevationGrantEntry* previous_in)
        : store(&store_in)
        , previous(previous_in)
        , owner(std::this_thread::get_id())
    {
    }

    //! The store the grant names.
    const CCryptoKeyStore* const store;

    //! The entry below this one on the same thread's stack.
    ElevationGrantEntry* const previous;

    //! The thread that took the grant, whose stack holds this entry.
    const std::thread::id owner;

    //! False once the grant has ended, or was withdrawn.
    std::atomic<bool> live{true};

    //! The grant and the stack.
    std::atomic<int> holders{2};
};

namespace {

// The innermost entry on this thread's stack of grants, or nullptr when there
// is none. A plain pointer, because a thread_local must be trivially
// destructible (see test/lint/lint-thread-local.sh).
thread_local ElevationGrantEntry* g_top_entry{nullptr};

// Set by the first grant that ends out of order, so that the report is made
// once per process.
std::atomic<bool> g_out_of_order_reported{false};

//! Let go of \p entry for one holder, the last of which frees it.
void LetGo(ElevationGrantEntry* entry)
{
    if (entry->holders.fetch_sub(1) == 1) delete entry;
}

//! Take the top entry off this thread's stack.
void PopTop()
{
    ElevationGrantEntry* const top = g_top_entry;

    g_top_entry = top->previous;
    LetGo(top);
}

//! Take off this thread's stack the entries on top whose grants have ended,
//! on another thread, so that the innermost grant still live is on top.
void PopEnded()
{
    while (g_top_entry && !g_top_entry->live) {
        PopTop();
    }
}

} // namespace

ElevationGrant::ElevationGrant(const CCryptoKeyStore& store)
{
    PopEnded();

    m_entry = new ElevationGrantEntry(store, g_top_entry);
    g_top_entry = m_entry;
}

ElevationGrant::~ElevationGrant()
{
    // Ended on a thread other than the one that took it. That thread's stack
    // cannot be reached from here, so the entry is marked ended, and that
    // thread drops it, and stops counting the grant, when it next looks. The
    // stack of this thread is left alone.
    if (m_entry->owner != std::this_thread::get_id()) {
        m_entry->live = false;
        LetGo(m_entry);

        LogPrintf("ERROR: %s: an elevation grant ended on a thread other than the one that took it; "
                  "it no longer counts on either", __func__);
        return;
    }

    PopEnded();

    if (g_top_entry == m_entry) {
        // The innermost grant hands back whatever it displaced, so an inner
        // grant ending leaves the outer one in force rather than clearing it.
        m_entry->live = false;
        PopTop();
        PopEnded();
    } else if (m_entry->live) {
        // Ending out of order. What it displaced may itself have ended, and
        // restoring it would leave the thread elevated with no grant alive, so
        // every grant on this thread is withdrawn instead. Their own ends then
        // find them withdrawn and change nothing.
        while (g_top_entry) {
            g_top_entry->live = false;
            PopTop();
        }

        if (!g_out_of_order_reported.exchange(true)) {
            LogPrintf("ERROR: %s: an elevation grant ended out of order; every grant on the thread was withdrawn",
                      __func__);
        }
    }

    LetGo(m_entry);
}

bool ElevationGrant::IsActiveFor(const CCryptoKeyStore* store)
{
    // Without the null test, a thread holding no grant would report one for a
    // null store.
    if (store == nullptr) return false;

    PopEnded();

    return g_top_entry != nullptr && g_top_entry->store == store;
}

bool CKeyStore::GetPubKey(const CKeyID &address, CPubKey &vchPubKeyOut) const
{
    CKey key;
    if (!GetKey(address, key))
        return false;
    vchPubKeyOut = key.GetPubKey();
    return true;
}

bool CKeyStore::AddKey(const CKey &key) {
     return AddKeyPubKey(key, key.GetPubKey());
}

bool CBasicKeyStore::AddKeyPubKey(const CKey& key, const CPubKey &pubkey)
{
    LOCK(cs_KeyStore);
    mapKeys[pubkey.GetID()] = key;
    return true;
}

bool CBasicKeyStore::AddCScript(const CScript& redeemScript)
{
    if (redeemScript.size() > MAX_SCRIPT_ELEMENT_SIZE)
        return error("CBasicKeyStore::AddCScript() : redeemScripts > %i bytes are invalid", MAX_SCRIPT_ELEMENT_SIZE);

    {
        LOCK(cs_KeyStore);
        mapScripts[redeemScript.GetID()] = redeemScript;
    }
    return true;
}

bool CBasicKeyStore::HaveCScript(const CScriptID& hash) const
{
    bool result;
    {
        LOCK(cs_KeyStore);
        result = (mapScripts.count(hash) > 0);
    }
    return result;
}


bool CBasicKeyStore::GetCScript(const CScriptID &hash, CScript& redeemScriptOut) const
{
    {
        LOCK(cs_KeyStore);
        ScriptMap::const_iterator mi = mapScripts.find(hash);
        if (mi != mapScripts.end())
        {
            redeemScriptOut = mi->second;
            return true;
        }
    }
    return false;
}

bool CCryptoKeyStore::SetCrypted()
{
    {
        LOCK(cs_KeyStore);
        if (fUseCrypto)
            return true;
        if (!mapKeys.empty())
            return false;
        fUseCrypto = true;
    }
    return true;
}

std::optional<CCryptoKeyStore::UnlockState> CCryptoKeyStore::LockAndCapture()
{
    if (!SetCrypted())
        return std::nullopt;

    UnlockState prior;

    {
        LOCK(cs_KeyStore);

        // Read under the acquisition that clears them, so what is reported is
        // exactly the unlock this call ended and not one a concurrent relock
        // had already replaced.
        prior.scope = m_unlock_scope;
        prior.deadline = m_unlock_deadline;

        vMasterKey.clear();
        m_unlock_scope = UnlockScope::Locked;
        m_unlock_deadline.reset();

        // Ends the current unlock, so any relock armed for it is now stale.
        ++m_unlock_epoch;
    }

    NotifyStatusChanged(this);
    return prior;
}

bool CCryptoKeyStore::Lock()
{
    return LockAndCapture().has_value();
}

bool CCryptoKeyStore::Unlock(const CKeyingMaterial& vMasterKeyIn, UnlockScope scope,
                            std::optional<int64_t> deadline, uint64_t* epoch_out)
{
    // Asking to unlock "to Locked" is not a thing. Fail closed rather than pick
    // a scope for the caller: silently widening it to Full would hand a future
    // caller that read a scope back off a locked wallet a full unlock.
    if (scope == UnlockScope::Locked) {
        return error("%s: refusing to unlock with a Locked scope", __func__);
    }

    {
        LOCK(cs_KeyStore);
        if (!SetCrypted())
            return false;

        std::vector<CKeyID> unopened;
        if (!OpensKeysLocked(vMasterKeyIn, &unopened))
            return false;

        // What did not open leaves the store with this unlock, before the master key is
        // installed, so that no reader meets a key the store cannot use.
        for (const CKeyID& id : unopened) {
            const CryptedKeyMap::iterator it = mapCryptedKeys.find(id);
            if (it != mapCryptedKeys.end()) {
                m_unopened_keys.insert(*it);
                mapCryptedKeys.erase(it);
            }
        }

        // The key, what it permits, and when it expires, set together under one
        // lock. A reader between two separate writes is the defect this
        // replaces, and the deadline now belongs to this unlock rather than to
        // a process-wide global no unlock owned.
        vMasterKey = vMasterKeyIn;
        m_unlock_scope = scope;
        m_unlock_deadline = deadline;

        // Begins a new unlock, so a relock armed for the previous one is stale.
        ++m_unlock_epoch;

        // Reported from inside the same acquisition that installed it. Reading
        // it back afterwards is a second acquisition, and the unlock it names
        // may not be this one by the time the caller arms a relock against it.
        if (epoch_out) *epoch_out = m_unlock_epoch;

        fDecryptionThoroughlyChecked = true;
    }
    NotifyStatusChanged(this);
    return true;
}

bool CCryptoKeyStore::AddKeyPubKey(const CKey& key, const CPubKey &pubkey)
{
    {
        LOCK(cs_KeyStore);
        if (!IsCrypted())
            return CBasicKeyStore::AddKeyPubKey(key, pubkey);

        if (IsLocked())
            return false;

        if (RefusedForStakingOnly()) {
            LogPrint(BCLog::LogFlags::WALLETDB, "%s: refused, wallet unlocked for staking only", __func__);
            return false;
        }

        std::vector<unsigned char> vchCryptedSecret;
        CKeyingMaterial vchSecret(key.begin(), key.end());
        if (!EncryptSecret(vMasterKey, vchSecret, pubkey.GetHash(), vchCryptedSecret))
            return false;

        if (!AddCryptedKey(pubkey, vchCryptedSecret))
            return false;
    }
    return true;
}


bool CCryptoKeyStore::AddCryptedKey(const CPubKey &vchPubKey, const std::vector<unsigned char> &vchCryptedSecret)
{
    {
        LOCK(cs_KeyStore);
        if (!SetCrypted())
            return false;

        mapCryptedKeys[vchPubKey.GetID()] = make_pair(vchPubKey, vchCryptedSecret);

        // A key added for one that was set aside, by an import of its secret or by deriving it
        // again from its seed, is encrypted under the installed master key and so opens.
        m_unopened_keys.erase(vchPubKey.GetID());
    }
    return true;
}

bool CCryptoKeyStore::IsUnopenedKey(const CKeyID& id) const
{
    LOCK(cs_KeyStore);

    return m_unopened_keys.count(id) > 0;
}

bool CCryptoKeyStore::RefusedForStakingOnly() const
{
    return IsCrypted()
        && m_unlock_scope == UnlockScope::StakingOnly
        && !ElevationGrant::IsActiveFor(this);
}

bool CCryptoKeyStore::DecryptKeyLocked(const CKeyID& address, CKey& keyOut) const
{
    CryptedKeyMap::const_iterator mi = mapCryptedKeys.find(address);
    if (mi == mapCryptedKeys.end())
        return false;

    const CPubKey& vchPubKey = mi->second.first;
    const std::vector<unsigned char>& vchCryptedSecret = mi->second.second;
    CKeyingMaterial vchSecret;
    if (!DecryptSecret(vMasterKey, vchCryptedSecret, vchPubKey.GetHash(), vchSecret))
        return false;
    if (vchSecret.size() != 32)
        return false;
    keyOut.Set(vchSecret.begin(), vchSecret.end(), vchPubKey.IsCompressed());
    return keyOut.IsValid();
}

bool CCryptoKeyStore::GetKey(const CKeyID &address, CKey& keyOut) const
{
    LOCK(cs_KeyStore);
    if (!IsCrypted())
        return CBasicKeyStore::GetKey(address, keyOut);

    if (RefusedForStakingOnly()) {
        LogPrint(BCLog::LogFlags::WALLETDB, "%s: refused, wallet unlocked for staking only", __func__);
        return false;
    }

    return DecryptKeyLocked(address, keyOut);
}

bool CCryptoKeyStore::GetKeyForStaking(const CKeyID& id, CKey& key_out, const StakingKeyAccess& /* access */) const
{
    LOCK(cs_KeyStore);
    if (!IsCrypted())
        return CBasicKeyStore::GetKey(id, key_out);

    // StakingOnly and Full both admit the staking paths; a locked store admits
    // nothing. A locked store has no master key, so decryption would fail
    // anyway; the scope is checked explicitly so the rule does not rest on that.
    if (m_unlock_scope == UnlockScope::Locked)
        return false;

    return DecryptKeyLocked(id, key_out);
}

bool CCryptoKeyStore::OpensKeysLocked(const CKeyingMaterial& master_key, std::vector<CKeyID>* unopened) const
{
    bool keyPass = false;

    if (unopened) unopened->clear();

    // The first check of a session goes through every key. A key that does not open under a
    // master key that opens others is reported in \p unopened and does not fail the check. One
    // such record, which a salvage of a damaged wallet can leave, must not keep the owner from
    // every other key. A master key that opens no key at all fails. After the first check one
    // key is enough: the keys that did not open are no longer among them.
    CryptedKeyMap::const_iterator mi = mapCryptedKeys.begin();
    for (; mi != mapCryptedKeys.end(); ++mi)
    {
        const CPubKey &vchPubKey = (*mi).second.first;
        const std::vector<unsigned char> &vchCryptedSecret = (*mi).second.second;
        CKey key;
        if (DecryptKey(master_key, vchCryptedSecret, vchPubKey, key))
        {
            keyPass = true;
        }
        else if (unopened && !fDecryptionThoroughlyChecked)
        {
            unopened->push_back((*mi).first);
        }
        if (fDecryptionThoroughlyChecked)
            break;
    }
    if (!keyPass && unopened) unopened->clear();

    // div72: The memset below is necessary because of a GCC(seen on 12.1.0) bug where
    // keyPass and !keyPass can both evaluate to true at the same time when the value
    // of keyPass is other than 1.
    static_assert(sizeof(bool) == 1);
    if (keyPass) std::memset(&keyPass, 1, sizeof(bool));
    return keyPass;
}

bool CCryptoKeyStore::MasterKeyOpensKeys(const CKeyingMaterial& master_key) const
{
    if (!IsCrypted())
        return false;

    LOCK(cs_KeyStore);

    return OpensKeysLocked(master_key, nullptr);
}

std::vector<CPubKey> CCryptoKeyStore::UnopenedKeys() const
{
    LOCK(cs_KeyStore);

    std::vector<CPubKey> keys;
    keys.reserve(m_unopened_keys.size());
    for (const auto& entry : m_unopened_keys) {
        keys.push_back(entry.second.first);
    }
    return keys;
}

bool CCryptoKeyStore::MatchesMasterKey(const CKeyingMaterial& key) const
{
    if (!IsCrypted())
        return false;

    LOCK(cs_KeyStore);

    if (m_unlock_scope == UnlockScope::Locked || vMasterKey.empty())
        return false;

    // A master key's length is fixed and public, so a length mismatch can be
    // answered at once without saying anything about the key.
    if (key.size() != vMasterKey.size())
        return false;

    // Every byte is examined whatever the earlier ones held, so the time taken
    // does not depend on where the operands first differ.
    unsigned char difference{0};
    for (size_t i = 0; i < vMasterKey.size(); ++i) {
        difference |= static_cast<unsigned char>(key[i] ^ vMasterKey[i]);
    }

    return difference == 0;
}

bool CCryptoKeyStore::GetPubKey(const CKeyID &address, CPubKey& vchPubKeyOut) const
{
    {
        LOCK(cs_KeyStore);
        if (!IsCrypted())
            return CKeyStore::GetPubKey(address, vchPubKeyOut);

        CryptedKeyMap::const_iterator mi = mapCryptedKeys.find(address);
        if (mi != mapCryptedKeys.end())
        {
            vchPubKeyOut = mi->second.first;
            return true;
        }
    }
    return false;
}

bool CCryptoKeyStore::EncryptKeys(CKeyingMaterial& vMasterKeyIn)
{
    {
        LOCK(cs_KeyStore);
        if (!mapCryptedKeys.empty() || IsCrypted())
            return false;

        fUseCrypto = true;
        for(KeyMap::value_type& mKey : mapKeys)
        {
            const CKey &key = mKey.second;
            CPubKey vchPubKey = key.GetPubKey();
            CKeyingMaterial vchSecret(key.begin(), key.end());
            std::vector<unsigned char> vchCryptedSecret;
            if (!EncryptSecret(vMasterKeyIn, vchSecret, vchPubKey.GetHash(), vchCryptedSecret))
                return false;
            if (!AddCryptedKey(vchPubKey, vchCryptedSecret))
                return false;
        }
        mapKeys.clear();
    }
    return true;
}

bool CCryptoKeyStore::EncryptSecretWithMasterKey(const CKeyingMaterial& plaintext, const uint256& iv,
                                                 std::vector<unsigned char>& ciphertext_out) const
{
    LOCK(cs_KeyStore);

    if (!IsCrypted() || vMasterKey.empty()) {
        return false;
    }

    if (RefusedForStakingOnly()) {
        LogPrint(BCLog::LogFlags::WALLETDB, "%s: refused, wallet unlocked for staking only", __func__);
        return false;
    }

    return EncryptSecret(vMasterKey, plaintext, iv, ciphertext_out);
}

bool CCryptoKeyStore::DecryptSecretWithMasterKey(const std::vector<unsigned char>& ciphertext, const uint256& iv,
                                                 CKeyingMaterial& plaintext_out) const
{
    LOCK(cs_KeyStore);

    if (!IsCrypted() || vMasterKey.empty()) {
        return false;
    }

    if (RefusedForStakingOnly()) {
        LogPrint(BCLog::LogFlags::WALLETDB, "%s: refused, wallet unlocked for staking only", __func__);
        return false;
    }

    return DecryptSecret(vMasterKey, ciphertext, iv, plaintext_out);
}

bool HaveKey(const SigningProvider& store, const CKey& key)
{
    CKey key2;
    key2.Set(key.begin(), key.end(), !key.IsCompressed());
    return store.HaveKey(key.GetPubKey().GetID()) || store.HaveKey(key2.GetPubKey().GetID());
}

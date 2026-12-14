// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_KEYSTORE_H
#define BITCOIN_KEYSTORE_H

#include "crypter.h"
#include <optional>
#include "sync.h"
#include <boost/signals2/signal.hpp>

class CScript;
class CScriptID;

/** Read-only interface for key and script access, used by signing code.
 *  Unlike CKeyStore, this has no Add* or enumeration methods.
 */
class SigningProvider
{
public:
    virtual ~SigningProvider() {}
    virtual bool HaveKey(const CKeyID &address) const { return false; }
    virtual bool GetKey(const CKeyID &address, CKey& keyOut) const { return false; }
    virtual bool GetPubKey(const CKeyID &address, CPubKey& vchPubKeyOut) const { return false; }
    virtual bool HaveCScript(const CScriptID &hash) const { return false; }
    virtual bool GetCScript(const CScriptID &hash, CScript& redeemScriptOut) const { return false; }
};

/** A virtual base class for key stores */
class CKeyStore : public SigningProvider
{
protected:
    mutable CCriticalSection cs_KeyStore;

public:
    virtual ~CKeyStore() {}

    // Add a key to the store.
    virtual bool AddKeyPubKey(const CKey &key, const CPubKey &pubkey) =0;
    virtual bool AddKey(const CKey &key);

    // Check whether a key corresponding to a given address is present in the store.
    virtual bool HaveKey(const CKeyID &address) const =0;
    virtual bool GetKey(const CKeyID &address, CKey& keyOut) const =0;
    virtual void GetKeys(std::set<CKeyID> &setAddress) const =0;
    virtual bool GetPubKey(const CKeyID &address, CPubKey& vchPubKeyOut) const;

    // Support for BIP 0013 : see https://github.com/bitcoin/bips/blob/master/bip-0013.mediawiki
    virtual bool AddCScript(const CScript& redeemScript) =0;
    virtual bool HaveCScript(const CScriptID &hash) const =0;
    virtual bool GetCScript(const CScriptID &hash, CScript& redeemScriptOut) const =0;
};

typedef std::map<CKeyID, CKey> KeyMap;
typedef std::map<CScriptID, CScript > ScriptMap;

/** Basic key store, that keeps keys in an address->secret map */
class CBasicKeyStore : public CKeyStore
{
protected:
    KeyMap mapKeys GUARDED_BY(cs_KeyStore);
    ScriptMap mapScripts GUARDED_BY(cs_KeyStore);

public:
    bool AddKeyPubKey(const CKey& key, const CPubKey &pubkey);
    bool HaveKey(const CKeyID &address) const
    {
        bool result;
        {
            LOCK(cs_KeyStore);
            result = (mapKeys.count(address) > 0);
        }
        return result;
    }
    void GetKeys(std::set<CKeyID> &setAddress) const
    {
        setAddress.clear();
        {
            LOCK(cs_KeyStore);
            KeyMap::const_iterator mi = mapKeys.begin();
            while (mi != mapKeys.end())
            {
                setAddress.insert(mi->first);
                mi++;
            }
        }
    }
    bool GetKey(const CKeyID &address, CKey &keyOut) const
    {
        {
            LOCK(cs_KeyStore);
            KeyMap::const_iterator mi = mapKeys.find(address);
            if (mi != mapKeys.end())
            {
                keyOut = mi->second;
                return true;
            }
        }
        return false;
    }
    virtual bool AddCScript(const CScript& redeemScript);
    virtual bool HaveCScript(const CScriptID &hash) const;
    virtual bool GetCScript(const CScriptID &hash, CScript& redeemScriptOut) const;
};

typedef std::map<CKeyID, std::pair<CPubKey, std::vector<unsigned char> > > CryptedKeyMap;

//! \brief What the current unlock permits.
//!
//! One value, not a lock flag plus a restriction flag. It is written in the same
//! cs_KeyStore section that installs or clears the master key, so no reader can
//! observe an unlocked store carrying the previous unlock's restriction. That
//! pair being separately written is what let a full unlock's cleared restriction
//! survive into a staking-only unlock.
//!
//! Ephemeral by construction: the master key is secure-allocated and never
//! serialized, and no startup path unlocks, so an encrypted wallet begins every
//! run Locked. What wallet.dat persists is the encrypted master key records,
//! which say nothing about scope.
enum class UnlockScope : uint8_t {
    //! No master key. Nothing that needs one may proceed.
    Locked,

    //! Unlocked for staking only. The kernel may be signed; spends may not.
    StakingOnly,

    //! Unlocked without restriction.
    Full,
};

class CCryptoKeyStore;
class CapabilityScope;

//! A grant's place on the stack of grants of the thread that took it. Defined
//! in keystore.cpp.
struct ElevationGrantEntry;

//! \brief Lets the calling thread reach one store's private keys while that
//! store is unlocked for staking only.
//!
//! Under StakingOnly the general routes to key material -- GetKey(),
//! AddKeyPubKey(), EncryptSecretWithMasterKey() and
//! DecryptSecretWithMasterKey() -- refuse unless a grant for that store is live
//! on the calling thread. The grant changes nothing else: the store's scope
//! stays StakingOnly, and every other thread is still refused.
//!
//! RAII. It is held for one operation and ends with the scope that holds it.
//! Grants on one thread nest: the innermost one, when it ends, restores the
//! grant it displaced, and scoped objects end in that order. A grant that ends
//! while it is not the innermost, as one held on the heap can, withdraws every
//! grant on its thread instead: what it displaced may already have ended, and
//! restoring that would leave the thread elevated with no grant alive. Neither
//! copyable nor movable; a holder must end it on the thread that took it.
//!
//! A grant that ends on another thread anyway, as one held on the heap or as
//! a member of an object torn down elsewhere can, fails closed: it no longer
//! counts on the thread that took it, which drops it when it next looks, and
//! the end is logged as an error. It never touches the grants of the thread it
//! ends on.
//!
//! Only CapabilityScope makes one, after it has checked the capability it was
//! given.
class ElevationGrant
{
public:
    ~ElevationGrant();

    ElevationGrant(const ElevationGrant&) = delete;
    ElevationGrant& operator=(const ElevationGrant&) = delete;
    ElevationGrant(ElevationGrant&&) = delete;
    ElevationGrant& operator=(ElevationGrant&&) = delete;

    //! True iff a grant for \p store is live on the calling thread. False for
    //! nullptr.
    static bool IsActiveFor(const CCryptoKeyStore* store);

private:
    explicit ElevationGrant(const CCryptoKeyStore& store);

    friend class CapabilityScope;
    friend struct ElevationGrantTestPeer;

    //! This grant's place on the stack of the thread that took it, shared
    //! with that stack, so that the grant can end on any thread.
    ElevationGrantEntry* m_entry{nullptr};
};

//! \brief Proof that the caller is one of the staking paths.
//!
//! CCryptoKeyStore::GetKeyForStaking() demands one, and it decrypts a key under
//! StakingOnly where GetKey() refuses. It carries no state; what restricts it is
//! who can make one. Only the factories named below can, and each belongs to one
//! path: the miner (block and claim signing), the automated beacon renewal, and
//! the scraper thread. test/lint/lint-staking-key-access.py fails if a factory
//! is used outside the file of its path.
//!
//! Copyable, so a path can hand its token down to the code that signs for it.
class StakingKeyAccess
{
private:
    //! User-provided rather than defaulted. Under C++17 a class whose only
    //! constructor is defaulted is still an aggregate, and empty braces would
    //! then make a token anywhere without calling this constructor at all.
    StakingKeyAccess() {}

    friend StakingKeyAccess MinerStakingKeyAccess();
    friend StakingKeyAccess RenewalStakingKeyAccess();
    friend StakingKeyAccess ScraperStakingKeyAccess();
    friend struct StakingKeyAccessTestPeer;
};

/** Keystore which keeps the private keys encrypted.
 * It derives from the basic key store, which is used if no encryption is active.
 */
class CCryptoKeyStore : public CBasicKeyStore
{
private:
    CryptedKeyMap mapCryptedKeys GUARDED_BY(cs_KeyStore);

    //! Encrypted keys that did not open under the master key at the first unlock of this
    //! session, although others did: a damaged record, or one that carries the data of
    //! another key, as a salvage can leave it. Unlock() moves them here out of mapCryptedKeys,
    //! so the store neither has nor uses them, and they do not keep the owner from the keys
    //! that opened. Their records stay in the wallet file.
    CryptedKeyMap m_unopened_keys GUARDED_BY(cs_KeyStore);

    CKeyingMaterial vMasterKey GUARDED_BY(cs_KeyStore);

    //! Written only alongside vMasterKey, under the same lock, so the two cannot
    //! disagree. Locked exactly when vMasterKey is empty.
    UnlockScope m_unlock_scope GUARDED_BY(cs_KeyStore){UnlockScope::Locked};

    //! When this unlock expires, absolute, or nullopt for an unlock with no
    //! deadline. Set and cleared with the key and the scope, so it cannot
    //! outlive the unlock that asked for it -- the defect in the global it
    //! replaces, which no unlock owned.
    std::optional<int64_t> m_unlock_deadline GUARDED_BY(cs_KeyStore);

    //! Identifies the current unlock, so a relock scheduled for an earlier one
    //! can recognise itself as superseded and do nothing.
    //!
    //! CScheduler cannot cancel a task, so an armed relock always arrives. It
    //! carries the counter it was armed with and is a no-op unless that still
    //! matches. Bumped when an unlock BEGINS and when one ENDS.
    //!
    //! Deliberately NOT bumped by RestrictToStakingOnly: narrowing changes the
    //! scope without changing when the unlock expires, so bumping there would
    //! retire the armed relock and the wallet would never lock.
    uint64_t m_unlock_epoch GUARDED_BY(cs_KeyStore){0};

    // if fUseCrypto is true, mapKeys must be empty
    // if fUseCrypto is false, vMasterKey must be empty
    bool fUseCrypto;

    bool fDecryptionThoroughlyChecked;

    //! True when general access to key material must refuse: the store is
    //! encrypted, unlocked for staking only, and no grant for it is live on the
    //! calling thread.
    bool RefusedForStakingOnly() const EXCLUSIVE_LOCKS_REQUIRED(cs_KeyStore);

    //! Decrypt one key from mapCryptedKeys under the installed master key. It
    //! applies no scope rule of its own; GetKey() and GetKeyForStaking() each
    //! decide first whether the current unlock permits the access.
    bool DecryptKeyLocked(const CKeyID& address, CKey& keyOut) const EXCLUSIVE_LOCKS_REQUIRED(cs_KeyStore);

    //! Whether \p master_key opens the crypted keys: each key checked decrypts
    //! to the key its public key names. One key once the store has been
    //! checked through, every key before that.
    bool OpensKeysLocked(const CKeyingMaterial& master_key, std::vector<CKeyID>* unopened) const
        EXCLUSIVE_LOCKS_REQUIRED(cs_KeyStore);

protected:
    bool SetCrypted();

    // will encrypt previously unencrypted keys
    bool EncryptKeys(CKeyingMaterial& vMasterKeyIn);

    bool Unlock(const CKeyingMaterial& vMasterKeyIn, UnlockScope scope,
                std::optional<int64_t> deadline = std::nullopt,
                uint64_t* epoch_out = nullptr);

    //! \brief Whether \p key is the master key the current unlock installed.
    //!
    //! For a caller that has derived keying material from a passphrase and must
    //! check it against the unlock in progress without changing that unlock. The
    //! comparison takes the same time wherever the operands differ.
    //!
    //! False when the store is locked or unencrypted: there is then no installed
    //! key to match.
    bool MatchesMasterKey(const CKeyingMaterial& key) const;

    //! \brief Whether \p master_key opens this store's keys, without
    //! installing it.
    //!
    //! For a caller that has derived a master key from a passphrase and must
    //! prove it whatever the state of the unlock, and leave that state as it
    //! is: scope, deadline and epoch are untouched, and a locked store stays
    //! locked. The keys are checked as Unlock() checks them. False on an
    //! unencrypted store.
    bool MasterKeyOpensKeys(const CKeyingMaterial& master_key) const;

    //! \brief Narrow the current unlock to staking only.
    //!
    //! PROTECTED deliberately, and CWallet::RestrictToStakingOnly is the entry
    //! point. cs_KeyStore alone does not serialise this against a spend: the
    //! chokepoint in CreateTransaction reads the scope while holding cs_wallet
    //! for the whole build, so a narrowing that took only cs_KeyStore could
    //! land after that read and the build would go on to sign. The wrapper
    //! takes cs_wallet first, which is also the canonical order.
    //!
    //! Narrowing only: it can remove permission, never add it, so unlike
    //! Unlock() it needs no passphrase -- the master key is already installed
    //! and stays installed. Returns false when there is nothing to narrow,
    //! which covers BOTH a locked wallet and an unencrypted one; a caller must
    //! not read false as "it was locked". A no-op on one already restricted.
    //!
    //! This exists so an elevation taken for one operation can be handed back.
    //! Locking instead would silently stop staking on a wallet the user had
    //! deliberately left staking.
    bool RestrictToStakingOnly()
    {
        // False on an UNENCRYPTED wallet as well as a locked one: there is
        // nothing to restrict in either case. A caller must not read false as
        // "the wallet was locked".
        if (!IsCrypted()) return false;

        {
            LOCK(cs_KeyStore);
            if (m_unlock_scope == UnlockScope::Locked) return false;
            if (m_unlock_scope == UnlockScope::StakingOnly) return true;

            m_unlock_scope = UnlockScope::StakingOnly;
        }

        // Announce it, as Lock() and Unlock() do. This changes exactly the bit
        // WalletLockState publishes over IPC, and a subscriber that refreshes
        // cached lock state on the status signal would otherwise miss the
        // transition. Emitted outside the lock, matching the other two.
        NotifyStatusChanged(this);
        return true;
    }

    //! Encrypt/decrypt an arbitrary non-key wallet secret (e.g. the seed
    //! phrase blob) under the store's keying material. The store must be
    //! crypted and unlocked. The IV must be deterministic and unique to the
    //! secret, mirroring the per-key pubkey-hash IV used for private keys.
    //! Encryption writes key material, as AddKeyPubKey() does, and decryption
    //! is general access to a secret, as GetKey() is, so both refuse under
    //! StakingOnly unless a grant for this store is live on the thread.
    bool EncryptSecretWithMasterKey(const CKeyingMaterial& plaintext, const uint256& iv,
                                    std::vector<unsigned char>& ciphertext_out) const;
    bool DecryptSecretWithMasterKey(const std::vector<unsigned char>& ciphertext, const uint256& iv,
                                    CKeyingMaterial& plaintext_out) const;

public:
    CCryptoKeyStore()
        : fUseCrypto(false)
        , fDecryptionThoroughlyChecked(false)
    {
    }

    bool IsCrypted() const
    {
        return fUseCrypto;
    }

    //! The keys an unlock of this session set aside because they did not open.
    std::vector<CPubKey> UnopenedKeys() const;

    //! Whether an unlock of this session set aside the key \p id because it did not open.
    bool IsUnopenedKey(const CKeyID& id) const;

    //! \brief What the current unlock permits.
    //!
    //! An unencrypted wallet has nothing to restrict, so it reads Full: every
    //! caller asking "may this proceed" gets yes, which is what it got before
    //! there was a scope at all.
    UnlockScope GetUnlockScope() const
    {
        if (!IsCrypted())
            return UnlockScope::Full;

        LOCK(cs_KeyStore);
        return m_unlock_scope;
    }

    bool IsLocked() const
    {
        return GetUnlockScope() == UnlockScope::Locked;
    }

    //! \brief When the current unlock expires, or nullopt if it has no deadline.
    std::optional<int64_t> GetUnlockDeadline() const
    {
        LOCK(cs_KeyStore);
        return m_unlock_deadline;
    }

    //! \brief Identifies the current unlock, for arming a relock against it.
    uint64_t GetUnlockEpoch() const
    {
        LOCK(cs_KeyStore);
        return m_unlock_epoch;
    }

    //! \brief Lock, but only if \p epoch is still the current unlock.
    //!
    //! What a scheduled relock calls on arrival. CScheduler cannot cancel a
    //! task, so a relock armed for an unlock that has since been superseded --
    //! by a manual lock, or by a later unlock with its own deadline -- still
    //! fires. Comparing the epoch makes every one of those a no-op.
    //!
    //! Validates and clears under ONE acquisition. Checking the epoch, then
    //! releasing, then calling Lock() would let a new unlock land in the gap
    //! and be locked by a task that had already decided it was current.
    bool LockIfCurrent(uint64_t epoch)
    {
        if (!SetCrypted()) return false;

        {
            LOCK(cs_KeyStore);
            if (epoch != m_unlock_epoch) return false;

            vMasterKey.clear();
            m_unlock_scope = UnlockScope::Locked;
            m_unlock_deadline.reset();
            ++m_unlock_epoch;
        }

        NotifyStatusChanged(this);
        return true;
    }

    //! What an unlock permitted, and when it was due to expire.
    struct UnlockState {
        UnlockScope scope{UnlockScope::Locked};
        std::optional<int64_t> deadline;
    };

    //! \brief Lock, reporting what the unlock it ended had permitted.
    //!
    //! Reads the scope and the deadline under the SAME acquisition that clears
    //! them, which is what makes the answer usable. A caller that reads them
    //! first and locks afterwards can be overtaken by the scheduled relock in
    //! the gap and then restore an unlock the timer had already ended.
    //!
    //! nullopt only when the store cannot be put into the crypted state, which
    //! is the condition Lock() reports as false.
    std::optional<UnlockState> LockAndCapture();

    bool Lock();

    virtual bool AddCryptedKey(const CPubKey &vchPubKey, const std::vector<unsigned char> &vchCryptedSecret);

    //! Refuses while the store is locked, and while it is unlocked for staking
    //! only unless an ElevationGrant for it is live on the calling thread.
    bool AddKeyPubKey(const CKey& key, const CPubKey &pubkey);
    bool HaveKey(const CKeyID &address) const
    {
        {
            LOCK(cs_KeyStore);
            if (!IsCrypted())
                return CBasicKeyStore::HaveKey(address);
            return mapCryptedKeys.count(address) > 0;
        }
        return false;
    }
    //! General key access. Refuses while the store is unlocked for staking only,
    //! unless an ElevationGrant for it is live on the calling thread; the
    //! staking paths use GetKeyForStaking() instead.
    bool GetKey(const CKeyID &address, CKey& keyOut) const;

    //! \brief Key access for the staking paths.
    //!
    //! Decrypts under StakingOnly as well as Full, and never while the store is
    //! locked. An unencrypted store returns its plain key. \p access is the proof
    //! that the caller is a staking path; see StakingKeyAccess.
    bool GetKeyForStaking(const CKeyID& id, CKey& key_out, const StakingKeyAccess& access) const;

    bool GetPubKey(const CKeyID &address, CPubKey& vchPubKeyOut) const;
    void GetKeys(std::set<CKeyID> &setAddress) const
    {
        // The lock covers the IsCrypted() test as well as the walk below, so the
        // branch and the container it selects cannot disagree. cs_KeyStore is
        // recursive, so delegating to the base -- which takes it again -- is fine.
        // This mirrors HaveKey above.
        LOCK(cs_KeyStore);
        if (!IsCrypted())
        {
            CBasicKeyStore::GetKeys(setAddress);
            return;
        }
        setAddress.clear();
        CryptedKeyMap::const_iterator mi = mapCryptedKeys.begin();
        while (mi != mapCryptedKeys.end())
        {
            setAddress.insert(mi->first);
            mi++;
        }
    }

    /* Wallet status (encrypted, locked) changed.
     * Note: Called without locks held.
     */
    boost::signals2::signal<void (CCryptoKeyStore* wallet)> NotifyStatusChanged;
};

/** Checks if a CKey is in the given SigningProvider compressed or otherwise*/
bool HaveKey(const SigningProvider& store, const CKey& key);

#endif

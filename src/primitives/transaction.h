// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_PRIMITIVES_TRANSACTION_H
#define BITCOIN_PRIMITIVES_TRANSACTION_H

#include "amount.h"
#include "fwd.h"
#include "gridcoin/contract/contract.h"
#include "primitives/sigsection.h"
#include "script/script.h"
#include "serialize.h"

#include <ios>
#include <optional>
#include <stdexcept>

struct CMutableTransaction;

/** An inpoint - a combination of a transaction and an index n into its vin */
class CInPoint
{
public:
    const CTransaction* ptx;
    unsigned int n;

    CInPoint() { SetNull(); }
    CInPoint(const CTransaction* ptxIn, unsigned int nIn) { ptx = ptxIn; n = nIn; }
    void SetNull() { ptx = nullptr; n = (unsigned int)-1; }
    bool IsNull() const { return (ptx == nullptr && n == (unsigned int)-1); }
};



/** An outpoint - a combination of a transaction hash and an index n into its vout */
class COutPoint
{
public:
    uint256 hash;
    unsigned int n;

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(hash);
        READWRITE(n);
    }

    COutPoint() { SetNull(); }
    COutPoint(uint256 hashIn, unsigned int nIn) { hash = hashIn; n = nIn; }
    void SetNull() { hash.SetNull(); n = (unsigned int) -1; }
    bool IsNull() const { return (hash.IsNull() && n == (unsigned int) -1); }

    friend bool operator<(const COutPoint& a, const COutPoint& b)
    {
        return (a.hash < b.hash || (a.hash == b.hash && a.n < b.n));
    }

    friend bool operator==(const COutPoint& a, const COutPoint& b)
    {
        return (a.hash == b.hash && a.n == b.n);
    }

    friend bool operator!=(const COutPoint& a, const COutPoint& b)
    {
        return !(a == b);
    }

    std::string ToString() const;
};




/** An input of a transaction.  It contains the location of the previous
 * transaction's output that it claims and a signature that matches the
 * output's public key.
 */
class CTxIn
{
public:
    COutPoint prevout;
    CScript scriptSig;
    unsigned int nSequence;

    CTxIn()
    {
        nSequence = std::numeric_limits<unsigned int>::max();
    }

    explicit CTxIn(COutPoint prevoutIn, CScript scriptSigIn=CScript(), unsigned int nSequenceIn=std::numeric_limits<unsigned int>::max())
    {
        prevout = prevoutIn;
        scriptSig = scriptSigIn;
        nSequence = nSequenceIn;
    }

    CTxIn(uint256 hashPrevTx, unsigned int nOut, CScript scriptSigIn=CScript(), unsigned int nSequenceIn=std::numeric_limits<unsigned int>::max())
    {
        prevout = COutPoint(hashPrevTx, nOut);
        scriptSig = scriptSigIn;
        nSequence = nSequenceIn;
    }

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(prevout);
        READWRITE(scriptSig);
        READWRITE(nSequence);
    }

    bool IsFinal() const
    {
        return (nSequence == std::numeric_limits<unsigned int>::max());
    }

    friend bool operator==(const CTxIn& a, const CTxIn& b)
    {
        return (a.prevout   == b.prevout &&
                a.scriptSig == b.scriptSig &&
                a.nSequence == b.nSequence);
    }

    friend bool operator!=(const CTxIn& a, const CTxIn& b)
    {
        return !(a == b);
    }

    std::string ToStringShort() const;
    std::string ToString() const;
};

/* BIP68 — Relative lock-time using consensus-enforced sequence numbers.
 *
 * These constants define the meaning of the nSequence field when
 * CTransaction::nVersion >= 2.
 */

/** Setting nSequence to this value for every input in a transaction
 *  disables nLockTime. */
static const uint32_t SEQUENCE_FINAL = 0xffffffff;

/** If this flag is set, the input's nSequence is NOT interpreted as a
 *  relative lock-time. */
static const uint32_t SEQUENCE_LOCKTIME_DISABLE_FLAG = (1U << 31);

/** If nSequence encodes a relative lock-time and this flag is set, the
 *  relative lock-time has units of 512 seconds, otherwise it specifies
 *  blocks. */
static const uint32_t SEQUENCE_LOCKTIME_TYPE_FLAG = (1U << 22);

/** If nSequence encodes a relative lock-time, this mask is applied to
 *  extract that lock-time from the sequence field. */
static const uint32_t SEQUENCE_LOCKTIME_MASK = 0x0000ffff;

/** In order to use the same number of bits to encode roughly the same
 *  wall-clock duration, and target a granularity of 512 seconds, time-based
 *  relative lock-times are measured in units of 2^SEQUENCE_LOCKTIME_GRANULARITY
 *  seconds. */
static const int SEQUENCE_LOCKTIME_GRANULARITY = 9; // 512-second units

/** An output of a transaction.  It contains the public key that the next input
 * must be able to sign with to claim it.
 */
class CTxOut
{
public:
    CAmount nValue;
    CScript scriptPubKey;

    CTxOut()
    {
        SetNull();
    }

    CTxOut(CAmount nValueIn, CScript scriptPubKeyIn)
    {
        nValue = nValueIn;
        scriptPubKey = scriptPubKeyIn;
    }

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(nValue);
        READWRITE(scriptPubKey);
    }

    void SetNull()
    {
        nValue = -1;
        scriptPubKey.clear();
    }

    bool IsNull()
    {
        return (nValue == -1);
    }

    void SetEmpty()
    {
        nValue = 0;
        scriptPubKey.clear();
    }

    bool IsEmpty() const
    {
        return (nValue == 0 && scriptPubKey.empty());
    }

    uint256 GetHash() const
    {
        return SerializeHash(*this);
    }

    friend bool operator==(const CTxOut& a, const CTxOut& b)
    {
        return (a.nValue       == b.nValue &&
                a.scriptPubKey == b.scriptPubKey);
    }

    friend bool operator!=(const CTxOut& a, const CTxOut& b)
    {
        return !(a == b);
    }

    std::string ToStringShort() const;
    std::string ToString() const;
};

/** The version of a transaction that may be written with a signature section. */
static constexpr int TX_SIGSECTION_VERSION = 3;

/** The two bytes that stand where the count of inputs would be in a transaction written with a
 * signature section. The first reads as a count of no inputs, which no valid transaction of the
 * earlier form has, and the second is the flag that says a section follows.
 */
static constexpr uint8_t TX_SIGSECTION_MARKER = 0x00;
static constexpr uint8_t TX_SIGSECTION_FLAG = 0x01;

/** Write a transaction: the one writer of CTransaction and CMutableTransaction.
 *
 * A transaction that holds a signature section is written with the marker and the flag before its
 * inputs and with the section after its contracts. Every other transaction is written as it always
 * was. Under SER_SKIPSIGSECTION a transaction that holds a section is written without the marker, the
 * flag and the section: that is its base part, the bytes a block's body is measured by.
 *
 * Only a version 3 transaction is read with a section, so a section held by a transaction of another
 * version cannot be written.
 *
 * One form is written that is not read back as it was written: a version 3 transaction with no section, no
 * inputs and exactly one output, whose bytes are those of a transaction written with the marker. It is not
 * a valid transaction in either reading. What writes an unfinished version 3 transaction writes its base
 * part, under SER_SKIPSIGSECTION, where the reader looks for no marker.
 */
template <typename Stream, typename TxType>
inline void SerializeTransaction(const TxType& tx, Stream& s)
{
    if (tx.sig_section.has_value() && tx.nVersion != TX_SIGSECTION_VERSION) {
        throw std::ios_base::failure("transaction: a signature section in a transaction that is not version 3");
    }

    const bool with_section = tx.sig_section.has_value() && !(s.GetType() & SER_SKIPSIGSECTION);

    ::Serialize(s, tx.nVersion);
    ::Serialize(s, tx.nTime);

    if (with_section) {
        ::Serialize(s, TX_SIGSECTION_MARKER);
        ::Serialize(s, TX_SIGSECTION_FLAG);
    }

    ::Serialize(s, tx.vin);
    ::Serialize(s, tx.vout);
    ::Serialize(s, tx.nLockTime);

    if (tx.nVersion >= 2) {
        ::Serialize(s, tx.vContracts);
    } else {
        ::Serialize(s, tx.hashBoinc);
    }

    if (with_section) {
        ::Serialize(s, *tx.sig_section);
    }
}

/** Read a transaction: the one reader of CTransaction and CMutableTransaction.
 *
 * The bytes say whether a signature section follows, so a transaction is read without a height and
 * without the coins it spends. A version 3 transaction whose count of inputs reads as none, followed
 * by the flag, was written with a section. A valid transaction has an input, so no transaction that
 * is valid without a section has those bytes there.
 *
 * The marker is looked for in a version 3 transaction alone. In a transaction of any other version
 * the same bytes are what they always were, no inputs and one output, so every transaction made
 * before version 3 had a meaning is read byte for byte as before, the invalid ones included. Under
 * SER_SKIPSIGSECTION the bytes are a base part, and no marker is looked for in any version.
 *
 * Whether a transaction may hold a section at a height, and whether the section is valid, is judged
 * where transactions are checked.
 */
template <typename Stream, typename TxType>
inline void UnserializeTransaction(TxType& tx, Stream& s)
{
    ::Unserialize(s, tx.nVersion);
    ::Unserialize(s, tx.nTime);

    const bool look_for_marker = tx.nVersion == TX_SIGSECTION_VERSION && !(s.GetType() & SER_SKIPSIGSECTION);
    bool with_section = false;

    tx.sig_section.reset();

    ::Unserialize(s, tx.vin);

    if (tx.vin.empty() && look_for_marker) {
        // The marker, or a version 3 transaction with no inputs. In the second case what was read
        // here is the count of outputs, and the outputs follow as they do in any transaction.
        const uint64_t flag_or_count = ReadCompactSize(s);

        if (flag_or_count == TX_SIGSECTION_FLAG) {
            with_section = true;
            ::Unserialize(s, tx.vin);
            ::Unserialize(s, tx.vout);
        } else {
            tx.vout.clear();

            // No room is set aside for a count that is not trusted: each output read is bytes of the
            // stream, so the list grows only as far as the bytes at hand allow.
            for (uint64_t i = 0; i < flag_or_count; ++i) {
                tx.vout.emplace_back();
                ::Unserialize(s, tx.vout.back());
            }
        }
    } else {
        ::Unserialize(s, tx.vout);
    }

    ::Unserialize(s, tx.nLockTime);

    if (tx.nVersion >= 2) {
        ::Unserialize(s, tx.vContracts);
    } else {
        ::Unserialize(s, tx.hashBoinc);
    }

    if (with_section) {
        tx.sig_section.emplace();
        ::Unserialize(s, *tx.sig_section);
    }
}

/** The basic transaction that is broadcasted on the network and contained in
 * blocks.  A transaction can contain multiple inputs and outputs.
 *
 * All serialized fields are const to enable reliable hash caching. Use
 * CMutableTransaction to build a transaction, then convert to CTransaction.
 */
class CTransaction
{
public:
    static const int CURRENT_VERSION = 2;
    const int nVersion;
    const unsigned int nTime;
    const std::vector<CTxIn> vin;
    const std::vector<CTxOut> vout;
    const unsigned int nLockTime;
    const std::string hashBoinc;
    const std::vector<GRC::Contract> vContracts;

    /** The signature section, held by a transaction that was written with the marker. A version 3
     * transaction holds one exactly when its bytes have the marker, whatever the section contains. A
     * transaction of another version never holds one.
     */
    const std::optional<TxSignatureSection> sig_section;

private:
    /** Lazy cache for parsed legacy v1 contracts (from hashBoinc). */
    mutable std::vector<GRC::Contract> m_legacy_parsed_contracts;

    /** Cached transaction hash, computed once at construction.
     * Declared after serialized fields to ensure correct initialization order.
     */
    const uint256 hash;

    /** Compute the hash from serialized data. */
    uint256 ComputeHash() const;

public:

    /** Default constructor: empty transaction with current version/time. */
    CTransaction();

    /** Copy and move constructors. */
    CTransaction(const CTransaction& tx);
    CTransaction(CTransaction&& tx) noexcept;

    /** Convert from a CMutableTransaction. */
    CTransaction(const CMutableTransaction& tx);
    CTransaction(CMutableTransaction&& tx);

    /** Assignment via placement-new (needed for vector/map element assignment). */
    CTransaction& operator=(const CTransaction& other)
    {
        this->~CTransaction();
        ::new (this) CTransaction(other);
        return *this;
    }

    CTransaction& operator=(CTransaction&& other) noexcept
    {
        this->~CTransaction();
        ::new (this) CTransaction(std::move(other));
        return *this;
    }

    template<typename Stream>
    void Serialize(Stream& s) const
    {
        SerializeTransaction(*this, s);
    }

    template<typename Stream>
    void Unserialize(Stream& s);

    bool IsNull() const
    {
        return (vin.empty() && vout.empty());
    }

    const uint256& GetHash() const { return hash; }

    bool IsCoinBase() const
    {
        return (vin.size() == 1 && vin[0].prevout.IsNull() && vout.size() >= 1);
    }

    bool IsCoinStake() const
    {
        // ppcoin: the coin stake transaction is marked with the first output empty
        return (vin.size() > 0 && (!vin[0].prevout.IsNull()) && vout.size() >= 2 && vout[0].IsEmpty());
    }

    /** Amount of bitcoins spent by this transaction.
        @return sum of all outputs (note: does not include fees)
     */
    CAmount GetValueOut() const
    {
        CAmount nValueOut = 0;
        for (auto const& txout : vout)
        {
            nValueOut += txout.nValue;
            if (!MoneyRange(txout.nValue) || !MoneyRange(nValueOut))
                throw std::runtime_error("CTransaction::GetValueOut() : value out of range");
        }
        return nValueOut;
    }

    friend bool operator==(const CTransaction& a, const CTransaction& b)
    {
        return a.GetHash() == b.GetHash();
    }

    friend bool operator!=(const CTransaction& a, const CTransaction& b)
    {
        return !(a == b);
    }

    bool IsNewerThan(const CTransaction& old) const;

    std::string ToStringShort() const;
    std::string ToString() const;
    void print() const;

    //!
    //! \brief Get the contracts contained in the transaction.
    //!
    //! \return The set of contracts contained in the transaction. Version 1
    //! transactions can only store one contract.
    //!
    const std::vector<GRC::Contract>& GetContracts() const
    {
        if (nVersion == 1 && vContracts.empty() && GRC::Contract::Detect(hashBoinc)) {
            if (m_legacy_parsed_contracts.empty()) {
                m_legacy_parsed_contracts.emplace_back(GRC::Contract::Parse(hashBoinc));
            }
            return m_legacy_parsed_contracts;
        }

        return vContracts;
    }

    //!
    //! \brief Get the contracts contained in the transaction (by copy).
    //!
    //! \return The set of contracts contained in the transaction.
    //!
    std::vector<GRC::Contract> PullContracts() const
    {
        if (nVersion == 1 && vContracts.empty() && GRC::Contract::Detect(hashBoinc)) {
            return {GRC::Contract::Parse(hashBoinc)};
        }

        return vContracts;
    }

};

/** A mutable version of CTransaction.
 *
 * Use CMutableTransaction to build a transaction, then convert to an immutable
 * CTransaction when done. CTransaction fields are const, so all mutation must
 * happen through CMutableTransaction.
 */
struct CMutableTransaction
{
    static const int CURRENT_VERSION = 2;
    int nVersion;
    unsigned int nTime;
    std::vector<CTxIn> vin;
    std::vector<CTxOut> vout;
    unsigned int nLockTime;
    std::string hashBoinc;
    std::vector<GRC::Contract> vContracts;
    std::optional<TxSignatureSection> sig_section; //!< As CTransaction::sig_section.

    CMutableTransaction();
    explicit CMutableTransaction(const CTransaction& tx);

    //! A copy of a transaction's base part: every field but its signature section. What signs or hashes a
    //! base part starts from this, so that the section is not copied to be dropped.
    static CMutableTransaction BasePartOf(const CTransaction& tx);

    template <typename Stream>
    void Serialize(Stream& s) const
    {
        SerializeTransaction(*this, s);
    }

    template <typename Stream>
    void Unserialize(Stream& s)
    {
        UnserializeTransaction(*this, s);
    }

    /** Compute the hash of this CMutableTransaction. This is computed on the
     * fly, as opposed to GetHash() in CTransaction, which will use a cached
     * result once CTransaction fields become const.
     */
    uint256 GetHash() const;

private:
    //! The one list of the fields a copy takes from a transaction, with its signature section or without.
    CMutableTransaction(const CTransaction& tx, bool with_section);
};

template<typename Stream>
void CTransaction::Unserialize(Stream& s)
{
    CMutableTransaction mtx;
    s >> mtx;
    *this = CTransaction(std::move(mtx));
}

/** The bytes a transaction's signature section takes as the transaction is written for the network: its
 * whole size less its base part's, so the marker and the flag are counted. Zero for a transaction that
 * holds no section. A block's sections are bounded by the sum of this over its transactions, relay
 * bounds it for one transaction, and it is the part of a transaction's size that no test of a block's
 * body reads.
 */
unsigned int GetSigSectionSize(const CTransaction& tx);

/** Helper function to create a shared transaction reference */
inline CTransactionRef MakeTransactionRef(const CTransaction& tx)
{
    return std::make_shared<const CTransaction>(tx);
}

#endif // BITCOIN_PRIMITIVES_TRANSACTION_H

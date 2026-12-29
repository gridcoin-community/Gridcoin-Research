// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_PRIMITIVES_SIGSECTION_H
#define GRIDCOIN_PRIMITIVES_SIGSECTION_H

#include <script/script.h>
#include <serialize.h>
#include <sigscheme.h>
#include <span.h>
#include <uint256.h>

#include <cstdint>
#include <ios>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

//! The signature section of a version 3 transaction: what such a transaction carries in place of
//! input scripts for the coins it spends at addresses of the two post-quantum forms.
//!
//! A section has two lists. The first shows each such address once, as the parts its hash is made
//! from. The second holds one entry for each key that signs: the key, the inputs it signs for and one
//! signature over the whole transaction.
//!
//! These classes hold and carry the bytes. A reader refuses only what it cannot delimit: a kind of
//! address or an algorithm tag it does not know, since each fixes the lengths that follow. Whether a
//! section is the one valid form for its transaction is judged where transactions are checked.

//! A two-part address as a section shows it: the two values its hash is made from.
struct TxShownTwoPartAddress
{
    uint256 owner_key_id; //!< The identifier of the owner's key.
    uint256 staker_part;  //!< The identifier of the staking key, or zero where the address has no staker.

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(owner_key_id);
        READWRITE(staker_part);
    }
};

//! A script address as a section shows it: the script its hash is made from, and the arguments the
//! script is run with for every input of the transaction at that address.
struct TxShownScriptAddress
{
    CScript script;
    std::vector<std::vector<unsigned char>> arguments;

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(script);
        READWRITE(arguments);
    }
};

//! One address of a section's first list. It is written as one byte for the kind, 01 for a two-part
//! address and 02 for a script address, followed by the address shown.
class TxShownAddress
{
public:
    static constexpr uint8_t KIND_TWO_PART = 1;
    static constexpr uint8_t KIND_SCRIPT = 2;

    TxShownAddress() = default;
    explicit TxShownAddress(TxShownTwoPartAddress two_part) : m_address(std::move(two_part)) {}
    explicit TxShownAddress(TxShownScriptAddress script) : m_address(std::move(script)) {}

    //! The byte that is written for the kind of this address.
    uint8_t Kind() const
    {
        return std::holds_alternative<TxShownTwoPartAddress>(m_address) ? KIND_TWO_PART : KIND_SCRIPT;
    }

    //! The two-part address shown, or nullptr where a script address is shown.
    const TxShownTwoPartAddress* TwoPart() const { return std::get_if<TxShownTwoPartAddress>(&m_address); }

    //! The script address shown, or nullptr where a two-part address is shown.
    const TxShownScriptAddress* Script() const { return std::get_if<TxShownScriptAddress>(&m_address); }

    template <typename Stream>
    void Serialize(Stream& s) const
    {
        ::Serialize(s, Kind());

        if (const TxShownTwoPartAddress* two_part = TwoPart()) {
            ::Serialize(s, *two_part);
        } else {
            ::Serialize(s, std::get<TxShownScriptAddress>(m_address));
        }
    }

    template <typename Stream>
    void Unserialize(Stream& s)
    {
        uint8_t kind;
        ::Unserialize(s, kind);

        if (kind == KIND_TWO_PART) {
            TxShownTwoPartAddress two_part;
            ::Unserialize(s, two_part);
            m_address = std::move(two_part);
        } else if (kind == KIND_SCRIPT) {
            TxShownScriptAddress script;
            ::Unserialize(s, script);
            m_address = std::move(script);
        } else {
            throw std::ios_base::failure("signature section: unknown kind of address");
        }
    }

private:
    std::variant<TxShownTwoPartAddress, TxShownScriptAddress> m_address;
};

//! One entry of a section's second list: a key, the positions of the inputs it signs for and its
//! signature. The algorithm's tag fixes the length of the key and of the signature, so neither is
//! written with a length.
struct TxSignatureEntry
{
    sigscheme::Algorithm algorithm{sigscheme::Algorithm::SLH_DSA_SHA2_128S};
    std::vector<unsigned char> public_key;
    std::vector<uint32_t> inputs; //!< Positions in the transaction's list of inputs.
    std::vector<unsigned char> signature;

    //! Whether keys of the algorithm sign an entry at all: the algorithm is one whose tag fixes one
    //! length for a key and one for a signature. The elliptic-curve scheme's does not, and its
    //! signatures stay in input scripts. A value that names no algorithm has no entry form either.
    static bool HasEntryForm(sigscheme::Algorithm algorithm)
    {
        if (!sigscheme::AlgorithmFromTag(static_cast<uint8_t>(algorithm)).has_value()) {
            return false;
        }

        const sigscheme::Form& form = sigscheme::GetForm(algorithm);

        return form.public_key_size != 0 && form.signature_size != 0;
    }

    template <typename Stream>
    void Serialize(Stream& s) const
    {
        // With no length written, an entry whose key or signature is not of its tag's length would be
        // read back as other bytes than were written.
        if (!HasEntryForm(algorithm)
            || !sigscheme::CheckPublicKeySize(algorithm, public_key.size())
            || !sigscheme::CheckSignatureSize(algorithm, signature.size()))
        {
            throw std::ios_base::failure("signature entry: a key or signature not of its algorithm's length");
        }

        ::Serialize(s, static_cast<uint8_t>(algorithm));
        s.write(MakeByteSpan(public_key));
        WriteCompactSize(s, inputs.size());

        for (const uint32_t position : inputs) {
            WriteCompactSize(s, position);
        }

        s.write(MakeByteSpan(signature));
    }

    template <typename Stream>
    void Unserialize(Stream& s)
    {
        uint8_t tag;
        ::Unserialize(s, tag);

        const std::optional<sigscheme::Algorithm> named = sigscheme::AlgorithmFromTag(tag);

        if (!named || !HasEntryForm(*named)) {
            throw std::ios_base::failure("signature entry: unknown algorithm tag");
        }

        algorithm = *named;

        public_key.resize(sigscheme::GetForm(algorithm).public_key_size);
        s.read(MakeWritableByteSpan(public_key));

        // The count is not trusted for an allocation: each position read is at least one byte of the
        // stream, so the list grows only as far as the bytes at hand allow.
        const uint64_t count = ReadCompactSize(s);
        inputs.clear();

        for (uint64_t i = 0; i < count; ++i) {
            // ReadCompactSize() refuses a value above MAX_SIZE, which fits.
            inputs.push_back(static_cast<uint32_t>(ReadCompactSize(s)));
        }

        signature.resize(sigscheme::GetForm(algorithm).signature_size);
        s.read(MakeWritableByteSpan(signature));
    }
};

//! The signature section: the addresses shown, then the entries.
struct TxSignatureSection
{
    std::vector<TxShownAddress> addresses;
    std::vector<TxSignatureEntry> entries;

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action)
    {
        READWRITE(addresses);
        READWRITE(entries);
    }
};

#endif // GRIDCOIN_PRIMITIVES_SIGSECTION_H

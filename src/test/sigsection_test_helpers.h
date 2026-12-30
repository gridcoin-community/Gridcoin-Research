// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_TEST_SIGSECTION_TEST_HELPERS_H
#define GRIDCOIN_TEST_SIGSECTION_TEST_HELPERS_H

#include <chainparams.h>
#include <consensus/sigsection.h>
#include <primitives/sigsection.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <sigscheme.h>
#include <sigscheme_node.h>
#include <span.h>
#include <uint256.h>

#include <boost/test/unit_test.hpp>

#include <optional>
#include <utility>
#include <vector>

//! Shared builders for the unit tests of the signature section (sigsection_tests, consensus_sigsection_tests,
//! script_standard_tests, connectinputs_tests, miner_block_assembly_tests). A signature made here is a real
//! hash-based one, which takes the better part of a second: a case makes as few as it needs.
namespace sigsection_test {

using Bytes = std::vector<unsigned char>;

//! Bytes that count up from a first value: filler that differs from place to place.
inline Bytes Filled(const size_t size, const unsigned char first)
{
    Bytes bytes(size);

    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<unsigned char>(first + i);
    }

    return bytes;
}

//! The 32 bytes of a key identifier, as a script pushes them.
inline Bytes IdBytes(const uint256& key_id)
{
    return Bytes(key_id.begin(), key_id.end());
}

//! A key pair of an algorithm, made from a seed of one repeated byte, with its identifier on a network.
struct TestKey
{
    sigscheme::Algorithm algorithm;
    sigscheme::SecretBytes secret;
    Bytes pub;
    uint256 id;

    TestKey(const sigscheme::Algorithm algorithm_in, const unsigned char seed_byte, const sigscheme::NetworkName& network)
        : algorithm(algorithm_in)
    {
        const Bytes seed(sigscheme::GetForm(algorithm).seed_size, seed_byte);

        BOOST_REQUIRE(sigscheme::MakeKey(algorithm, seed, secret, pub));

        const std::optional<uint256> key_id = sigscheme::KeyIdentifier(network, algorithm, pub);

        BOOST_REQUIRE(key_id.has_value());

        id = *key_id;
    }
};

//! A hash-based key with its identifier on the selected chain.
struct OwnerKey : TestKey
{
    explicit OwnerKey(const unsigned char seed_byte)
        : TestKey(sigscheme::Algorithm::SLH_DSA_SHA2_128S, seed_byte, SignatureSchemes().Network())
    {
    }
};

//! The script "m <id>...<id> n OP_CHECKMULTISIG" over key identifiers. A number above 16 has no opcode and is
//! pushed as one byte.
inline CScript KeyIdMultisigScript(const int required, const std::vector<uint256>& key_ids)
{
    const auto number = [](CScript& script, const int n) {
        if (n >= 0 && n <= 16) {
            script << CScript::EncodeOP_N(n);
        } else {
            script << Bytes{static_cast<unsigned char>(n)};
        }
    };

    CScript script;
    number(script, required);

    for (const uint256& key_id : key_ids) {
        script << IdBytes(key_id);
    }

    number(script, static_cast<int>(key_ids.size()));
    script << OP_CHECKMULTISIG;

    return script;
}

//! A two-part address as a section shows it.
inline TxShownAddress ShowTwoPart(const uint256& owner_key_id, const uint256& staker_part = uint256())
{
    TxShownTwoPartAddress shown;
    shown.owner_key_id = owner_key_id;
    shown.staker_part = staker_part;

    return TxShownAddress(shown);
}

//! A script address as a section shows it.
inline TxShownAddress ShowScript(const CScript& script, std::vector<Bytes> arguments = {})
{
    TxShownScriptAddress shown;
    shown.script = script;
    shown.arguments = std::move(arguments);

    return TxShownAddress(shown);
}

//! An entry for the positions given whose signature is bytes of the right length that are no signature: for
//! what judges everything but the signatures.
inline TxSignatureEntry UnsignedEntry(const sigscheme::Algorithm algorithm, Bytes public_key, std::vector<uint32_t> inputs,
                                      const unsigned char signature_byte = 0x5a)
{
    TxSignatureEntry entry;
    entry.algorithm = algorithm;
    entry.public_key = std::move(public_key);
    entry.inputs = std::move(inputs);
    entry.signature.assign(sigscheme::GetForm(algorithm).signature_size, signature_byte);

    return entry;
}

inline TxSignatureEntry UnsignedEntry(const TestKey& key, std::vector<uint32_t> inputs)
{
    return UnsignedEntry(key.algorithm, key.pub, std::move(inputs));
}

//! The script of the two-part address of an owner's key with no staker, on the selected chain.
inline CScript TwoPartScript(const OwnerKey& owner)
{
    const TwoPartAddressHash hash(SignatureSchemes().Network(), owner.id, uint256());

    return CScript() << OP_1 << Bytes(hash.begin(), hash.end());
}

//! The script of the script address of a script, on the selected chain.
inline CScript ScriptAddressScript(const CScript& script)
{
    const ScriptAddressHash hash(SignatureSchemes().Network(), script);

    return CScript() << OP_2 << Bytes(hash.begin(), hash.end());
}

//! Add the owner's entry for the positions given to the spender's section, signed for the height given over the
//! coins given. What the section shows is under the signature, so it is complete before this is called.
inline void AddSignedEntry(CMutableTransaction& spender, const std::vector<CTxOut>& coins, const OwnerKey& owner,
                           std::vector<uint32_t> positions, const int height)
{
    spender.sig_section->entries.push_back(UnsignedEntry(owner, std::move(positions)));

    TxSignatureEntry& entry = spender.sig_section->entries.back();
    const uint256 payload = sigsection::EntryPayload(sigsection::ComputeTxDigests(CTransaction(spender), coins),
                                                     entry.inputs);

    BOOST_REQUIRE(SignatureSchemes().Sign(owner.algorithm, sigscheme::Role::OWN, height, sigscheme::SignedKind::TRANSACTION,
                                          Span<const unsigned char>(payload.begin(), payload.size()), owner.secret,
                                          owner.pub, entry.signature)
                  == sigscheme::SignResult::OK);
}

//! Make `spender` a version 3 transaction whose section shows the owner's address and holds the
//! owner's entry for the positions given, signed for the height given over the coins given.
inline void SignSection(CMutableTransaction& spender, const std::vector<CTxOut>& coins, const OwnerKey& owner,
                        std::vector<uint32_t> positions, const int height)
{
    spender.nVersion = 3;
    spender.sig_section.emplace();
    spender.sig_section->addresses.push_back(ShowTwoPart(owner.id));

    AddSignedEntry(spender, coins, owner, std::move(positions), height);
}

} // namespace sigsection_test

#endif // GRIDCOIN_TEST_SIGSECTION_TEST_HELPERS_H

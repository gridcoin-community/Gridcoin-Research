// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_TEST_SIGSECTION_TEST_HELPERS_H
#define GRIDCOIN_TEST_SIGSECTION_TEST_HELPERS_H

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

//! Shared builders for the unit tests that spend a coin at a two-part address with a signature section
//! (connectinputs_tests, miner_block_assembly_tests). Each signature made here is a real hash-based one,
//! which takes the better part of a second: a case makes as few as it needs.
namespace sigsection_test {

//! A hash-based key made from a seed of one repeated byte, with its identifier on the selected chain.
struct OwnerKey
{
    sigscheme::SecretBytes secret;
    std::vector<unsigned char> pub;
    uint256 id;

    explicit OwnerKey(const unsigned char seed_byte)
    {
        const sigscheme::Algorithm algorithm = sigscheme::Algorithm::SLH_DSA_SHA2_128S;
        const std::vector<unsigned char> seed(sigscheme::GetForm(algorithm).seed_size, seed_byte);

        BOOST_REQUIRE(sigscheme::MakeKey(algorithm, seed, secret, pub));

        const std::optional<uint256> key_id = sigscheme::KeyIdentifier(SignatureSchemes().Network(), algorithm, pub);

        BOOST_REQUIRE(key_id.has_value());

        id = *key_id;
    }
};

//! The script of the two-part address of an owner's key with no staker, on the selected chain.
inline CScript TwoPartScript(const OwnerKey& owner)
{
    const TwoPartAddressHash hash(SignatureSchemes().Network(), owner.id, uint256());

    return CScript() << OP_1 << std::vector<unsigned char>(hash.begin(), hash.end());
}

//! Make `spender` a version 3 transaction whose section shows the owner's address and holds the
//! owner's entry for the positions given, signed for the height given over the coins given.
inline void SignSection(CMutableTransaction& spender, const std::vector<CTxOut>& coins, const OwnerKey& owner,
                        std::vector<uint32_t> positions, const int height)
{
    const sigscheme::Algorithm algorithm = sigscheme::Algorithm::SLH_DSA_SHA2_128S;

    TxShownTwoPartAddress shown;
    shown.owner_key_id = owner.id;

    TxSignatureEntry entry;
    entry.algorithm = algorithm;
    entry.public_key = owner.pub;
    entry.inputs = std::move(positions);
    entry.signature.assign(sigscheme::GetForm(algorithm).signature_size, 0);

    spender.nVersion = 3;
    spender.sig_section.emplace();
    spender.sig_section->addresses.emplace_back(shown);
    spender.sig_section->entries.push_back(entry);

    const uint256 payload = sigsection::EntryPayload(sigsection::ComputeTxDigests(CTransaction(spender), coins),
                                                     entry.inputs);

    BOOST_REQUIRE(SignatureSchemes().Sign(algorithm, sigscheme::Role::OWN, height, sigscheme::SignedKind::TRANSACTION,
                                          Span<const unsigned char>(payload.begin(), payload.size()), owner.secret,
                                          owner.pub, spender.sig_section->entries[0].signature)
                  == sigscheme::SignResult::OK);
}

} // namespace sigsection_test

#endif // GRIDCOIN_TEST_SIGSECTION_TEST_HELPERS_H

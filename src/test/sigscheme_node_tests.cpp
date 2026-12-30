// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <sigscheme_node.h>

#include <chain.h>
#include <gridcoin/beacon.h>
#include <gridcoin/claim.h>
#include <gridcoin/contract/contract.h>
#include <gridcoin/cpid.h>
#include <gridcoin/mrc.h>
#include <gridcoin/voting/claims.h>
#include <key.h>
#include <primitives/transaction.h>
#include <pubkey.h>
#include <test/state_guard.h>
#include <test/test_gridcoin.h>
#include <uint256.h>

#include <boost/test/unit_test.hpp>

#include <vector>

BOOST_AUTO_TEST_SUITE(sigscheme_node_tests)

BOOST_AUTO_TEST_CASE(the_heights_follow_the_tip)
{
    // The guard puts the tip's height and its copy back.
    grc_test::StateGuard guard;

    g_tip_height.store(-1);
    BOOST_CHECK_EQUAL(sigscheme::TipHeight(), 0);
    BOOST_CHECK_EQUAL(sigscheme::NextBlockHeight(), 0);

    g_tip_height.store(0);
    BOOST_CHECK_EQUAL(sigscheme::TipHeight(), 0);
    BOOST_CHECK_EQUAL(sigscheme::NextBlockHeight(), 1);

    g_tip_height.store(3000000);
    BOOST_CHECK_EQUAL(sigscheme::TipHeight(), 3000000);
    BOOST_CHECK_EQUAL(sigscheme::NextBlockHeight(), 3000001);
}

BOOST_AUTO_TEST_CASE(a_digest_is_signed_as_the_key_class_signs_it)
{
    for (const bool compressed : {true, false}) {
        CKey key;
        key.MakeNewKey(compressed);
        const uint256 digest = InsecureRand256();

        std::vector<unsigned char> expected;
        BOOST_REQUIRE(key.Sign(digest, expected));

        for (const sigscheme::Role role : {sigscheme::Role::OWN, sigscheme::Role::STAKE, sigscheme::Role::SCRAPER}) {
            std::vector<unsigned char> sig;

            BOOST_REQUIRE(sigscheme::SignDigest(key, key.GetPubKey(), role, sigscheme::SignedKind::TRANSACTION,
                                                0, digest, sig));
            BOOST_CHECK(sig == expected);
            BOOST_CHECK(key.GetPubKey().Verify(digest, sig));
        }
    }
}

BOOST_AUTO_TEST_CASE(a_digest_is_not_signed_for_another_key_than_the_one_held)
{
    CKey key;
    key.MakeNewKey(true);
    CKey other;
    other.MakeNewKey(true);
    const uint256 digest = InsecureRand256();

    std::vector<unsigned char> sig{0x01};

    BOOST_CHECK(!sigscheme::SignDigest(key, other.GetPubKey(), sigscheme::Role::OWN,
                                       sigscheme::SignedKind::TRANSACTION, 0, digest, sig));
    BOOST_CHECK(sig.empty());

    // A held key that is no key at all.
    sig = {0x01};
    BOOST_CHECK(!sigscheme::SignDigest(key, CPubKey(), sigscheme::Role::OWN,
                                       sigscheme::SignedKind::TRANSACTION, 0, digest, sig));
    BOOST_CHECK(sig.empty());
}

BOOST_AUTO_TEST_CASE(a_digest_is_not_signed_with_an_invalid_key_or_below_the_first_block)
{
    CKey key;
    key.MakeNewKey(true);
    const uint256 digest = InsecureRand256();

    std::vector<unsigned char> sig{0x01};

    BOOST_CHECK(!sigscheme::SignDigest(CKey(), key.GetPubKey(), sigscheme::Role::OWN,
                                       sigscheme::SignedKind::TRANSACTION, 0, digest, sig));
    BOOST_CHECK(sig.empty());

    sig = {0x01};
    BOOST_CHECK(!sigscheme::SignDigest(key, key.GetPubKey(), sigscheme::Role::OWN,
                                       sigscheme::SignedKind::TRANSACTION, -1, digest, sig));
    BOOST_CHECK(sig.empty());
}

BOOST_AUTO_TEST_CASE(a_signed_message_is_not_a_kind_of_digest)
{
    // The compact form of a signed message is made by SignMessageDigestCompact.
    CKey key;
    key.MakeNewKey(true);
    const uint256 digest = InsecureRand256();

    std::vector<unsigned char> sig{0x01};

    BOOST_CHECK(!sigscheme::SignDigest(key, key.GetPubKey(), sigscheme::Role::OWN,
                                       sigscheme::SignedKind::SIGNED_MESSAGE, 0, digest, sig));
    BOOST_CHECK(sig.empty());
}

BOOST_AUTO_TEST_CASE(a_message_digest_is_signed_as_the_key_class_signs_it)
{
    for (const bool compressed : {true, false}) {
        CKey key;
        key.MakeNewKey(compressed);
        const uint256 digest = InsecureRand256();

        std::vector<unsigned char> expected;
        BOOST_REQUIRE(key.SignCompact(digest, expected));

        std::vector<unsigned char> sig;

        BOOST_REQUIRE(sigscheme::SignMessageDigestCompact(key, key.GetPubKey(), 0, digest, sig));
        BOOST_CHECK(sig == expected);

        CPubKey recovered;

        BOOST_REQUIRE(recovered.RecoverCompact(digest, sig));
        BOOST_CHECK(recovered == key.GetPubKey());
    }
}

BOOST_AUTO_TEST_CASE(a_message_digest_is_not_signed_for_another_key_or_below_the_first_block)
{
    CKey key;
    key.MakeNewKey(true);
    CKey other;
    other.MakeNewKey(true);
    const uint256 digest = InsecureRand256();

    std::vector<unsigned char> sig{0x01};

    BOOST_CHECK(!sigscheme::SignMessageDigestCompact(key, other.GetPubKey(), 0, digest, sig));
    BOOST_CHECK(sig.empty());

    sig = {0x01};
    BOOST_CHECK(!sigscheme::SignMessageDigestCompact(key, key.GetPubKey(), -1, digest, sig));
    BOOST_CHECK(sig.empty());
}

// What the node signs with a beacon's key or an address's key is signed only
// for the public key the beacon or the claim holds.
BOOST_AUTO_TEST_CASE(a_payload_is_signed_only_for_the_key_it_is_judged_against)
{
    CKey key;
    key.MakeNewKey(true);
    CKey other;
    other.MakeNewKey(true);

    const GRC::Cpid cpid = GRC::Cpid::Parse("00010203040506070809101112131415");
    const uint256 last_block_hash = InsecureRand256();
    const CTransaction coinstake;
    const GRC::ClaimMessage message{0x01, 0x02, 0x03};

    GRC::Claim claim;
    claim.m_mining_id = cpid;
    BOOST_CHECK(!claim.Sign(key, other.GetPubKey(), last_block_hash, coinstake, 0));
    BOOST_CHECK(claim.m_signature.empty());
    BOOST_CHECK(claim.Sign(key, key.GetPubKey(), last_block_hash, coinstake, 0));
    BOOST_CHECK(claim.VerifySignature(key.GetPubKey(), last_block_hash, coinstake));

    GRC::MRC mrc;
    mrc.m_mining_id = cpid;
    mrc.m_last_block_hash = last_block_hash;
    BOOST_CHECK(!mrc.Sign(key, other.GetPubKey()));
    BOOST_CHECK(mrc.m_signature.empty());
    BOOST_CHECK(mrc.Sign(key, key.GetPubKey()));
    BOOST_CHECK(mrc.VerifySignature(key.GetPubKey(), last_block_hash));

    GRC::MagnitudeClaim magnitude_claim;
    magnitude_claim.m_mining_id = cpid;
    BOOST_CHECK(!magnitude_claim.Sign(key, other.GetPubKey(), message));
    BOOST_CHECK(magnitude_claim.m_signature.empty());
    BOOST_CHECK(magnitude_claim.Sign(key, key.GetPubKey(), message));
    BOOST_CHECK(magnitude_claim.VerifySignature(key.GetPubKey(), message));

    GRC::AddressClaim address_claim;
    address_claim.m_public_key = other.GetPubKey();
    BOOST_CHECK(!address_claim.Sign(key, message));
    BOOST_CHECK(address_claim.m_signature.empty());
    address_claim.m_public_key = key.GetPubKey();
    BOOST_CHECK(address_claim.Sign(key, message));
    BOOST_CHECK(address_claim.VerifySignature(message));

    GRC::BeaconPayload not_its_key(cpid, GRC::Beacon(other.GetPubKey()));
    BOOST_CHECK(!not_its_key.Sign(key));
    BOOST_CHECK(not_its_key.m_signature.empty());
    BOOST_CHECK(!not_its_key.Sign(key, GRC::ContractAction::ADD, uint256()));
    BOOST_CHECK(not_its_key.m_signature.empty());

    GRC::BeaconPayload its_key(cpid, GRC::Beacon(key.GetPubKey()));
    BOOST_CHECK(its_key.Sign(key));
    BOOST_CHECK(its_key.VerifySignature());
    BOOST_CHECK(its_key.Sign(key, GRC::ContractAction::ADD, uint256()));
    BOOST_CHECK(its_key.VerifySignature(GRC::ContractAction::ADD, uint256()));
}

BOOST_AUTO_TEST_SUITE_END()

// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <sigscheme_node.h>

#include <chain.h>
#include <chainparams.h>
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
#include <tinyformat.h>
#include <uint256.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <limits>
#include <string>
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

// Each chain's own schedule: the elliptic-curve scheme from the first block for
// every role, and no post-quantum scheme at any height a block can have, since
// no network has a v16 height. The network's name is the chain's message start.
BOOST_AUTO_TEST_CASE(no_chain_schedules_a_post_quantum_scheme_yet)
{
    using sigscheme::Algorithm;
    using sigscheme::Role;

    for (const std::string& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET, CBaseChainParams::REGTEST}) {
        const auto params = CreateChainParams(network);
        const sigscheme::Dispatcher& schemes = params->OwnSignatureSchemes();

        BOOST_CHECK_MESSAGE(std::equal(schemes.Network().begin(), schemes.Network().end(), params->MessageStart()),
                            network);

        for (const int height : {0, 1, 4000000, std::numeric_limits<int>::max() - 1}) {
            for (const Role role : {Role::OWN, Role::STAKE, Role::SCRAPER}) {
                BOOST_CHECK_MESSAGE(schemes.MayServe(Algorithm::ECDSA_SECP256K1, role, height), network);
                BOOST_CHECK_MESSAGE(!schemes.MayServe(Algorithm::SLH_DSA_SHA2_128S, role, height), network);
                BOOST_CHECK_MESSAGE(!schemes.MayServe(Algorithm::ML_DSA_44, role, height), network);
            }

            BOOST_CHECK_MESSAGE(!schemes.IsActive(Algorithm::SLH_DSA_SHA2_128S, height), network);
            BOOST_CHECK_MESSAGE(!schemes.IsActive(Algorithm::ML_DSA_44, height), network);
        }
    }

    // With no override, what signs and judges is the selected chain's own.
    BOOST_CHECK_EQUAL(GetBlockV16Height(), std::numeric_limits<int>::max());
    BOOST_CHECK(&SignatureSchemes() == &Params().OwnSignatureSchemes());
}

// With the gate at a height, each post-quantum scheme is refused one block
// below it and accepted at it, for each role it has, and refused for each role
// it has not. The elliptic-curve scheme keeps every role on both sides.
BOOST_AUTO_TEST_CASE(the_post_quantum_schemes_begin_at_the_v16_gate)
{
    using sigscheme::Algorithm;
    using sigscheme::Role;
    using sigscheme::SignedKind;
    using sigscheme::SignResult;

    const int gate = 5000000;
    const sigscheme::Dispatcher* at_gate = nullptr;

    {
        const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", gate));
        BOOST_REQUIRE_EQUAL(GetBlockV16Height(), gate);

        const sigscheme::Dispatcher& schemes = SignatureSchemes();
        at_gate = &schemes;

        BOOST_CHECK(&schemes != &Params().OwnSignatureSchemes());
        BOOST_CHECK(&SignatureSchemes() == &schemes);
        BOOST_CHECK(schemes.Network() == Params().OwnSignatureSchemes().Network());

        for (const int height : {gate - 1, gate, gate + 1}) {
            const bool open = height >= gate;

            BOOST_CHECK_EQUAL(schemes.IsActive(Algorithm::SLH_DSA_SHA2_128S, height), open);
            BOOST_CHECK_EQUAL(schemes.IsActive(Algorithm::ML_DSA_44, height), open);

            BOOST_CHECK_EQUAL(schemes.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, height), open);
            BOOST_CHECK(!schemes.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::STAKE, height));
            BOOST_CHECK(!schemes.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::SCRAPER, height));

            BOOST_CHECK(!schemes.MayServe(Algorithm::ML_DSA_44, Role::OWN, height));
            BOOST_CHECK_EQUAL(schemes.MayServe(Algorithm::ML_DSA_44, Role::STAKE, height), open);
            BOOST_CHECK_EQUAL(schemes.MayServe(Algorithm::ML_DSA_44, Role::SCRAPER, height), open);

            for (const Role role : {Role::OWN, Role::STAKE, Role::SCRAPER}) {
                BOOST_CHECK(schemes.MayServe(Algorithm::ECDSA_SECP256K1, role, height));
            }
        }

        // The same for a signature, with the lattice scheme: made and accepted
        // at the gate, neither one block below it, and never for owning.
        const std::vector<unsigned char> payload(40, 0x6b);
        const std::vector<unsigned char> seed(sigscheme::GetForm(Algorithm::ML_DSA_44).seed_size, 0x01);

        sigscheme::SecretBytes secret;
        std::vector<unsigned char> pub;
        BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ML_DSA_44, seed, secret, pub));

        std::vector<unsigned char> sig;
        BOOST_CHECK(schemes.Sign(Algorithm::ML_DSA_44, Role::STAKE, gate - 1, SignedKind::BLOCK, payload, secret, pub, sig)
                    == SignResult::NOT_ACTIVE);
        BOOST_CHECK(sig.empty());
        BOOST_CHECK(schemes.Sign(Algorithm::ML_DSA_44, Role::OWN, gate, SignedKind::TRANSACTION, payload, secret, pub, sig)
                    == SignResult::NOT_PERMITTED);
        BOOST_CHECK(sig.empty());
        BOOST_REQUIRE(schemes.Sign(Algorithm::ML_DSA_44, Role::STAKE, gate, SignedKind::BLOCK, payload, secret, pub, sig)
                      == SignResult::OK);

        BOOST_CHECK(schemes.Verify(Algorithm::ML_DSA_44, Role::STAKE, gate, SignedKind::BLOCK, payload, pub, sig));
        BOOST_CHECK(!schemes.Verify(Algorithm::ML_DSA_44, Role::STAKE, gate - 1, SignedKind::BLOCK, payload, pub, sig));
        BOOST_CHECK(!schemes.Verify(Algorithm::ML_DSA_44, Role::OWN, gate, SignedKind::BLOCK, payload, pub, sig));

        // The chain's own schedule, which has no gate, accepts it at no height.
        BOOST_CHECK(!Params().OwnSignatureSchemes().Verify(Algorithm::ML_DSA_44, Role::STAKE, gate, SignedKind::BLOCK, payload,
                                                        pub, sig));
    }

    // With the override gone the chain's own schedule is in force again, and
    // the one made for the override is still there for whoever holds it.
    BOOST_CHECK(&SignatureSchemes() == &Params().OwnSignatureSchemes());
    BOOST_REQUIRE(at_gate != nullptr);
    BOOST_CHECK(at_gate->IsActive(sigscheme::Algorithm::ML_DSA_44, gate));
}

BOOST_AUTO_TEST_SUITE_END()

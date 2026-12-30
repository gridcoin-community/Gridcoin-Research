// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <crypto/pqsig.h>
#include <crypto/sha256.h>
#include <crypto/slhdsa_sha256.h>
#include <random.h>
#include <span.h>
#include <tinyformat.h>
#include <util/strencodings.h>
#include <util/time.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {
const std::string KNOWN_ANSWER_MESSAGE = "Gridcoin post-quantum known answer";

const unsigned char* MessageData()
{
    return UCharCast(KNOWN_ANSWER_MESSAGE.data());
}

std::string Sha256Hex(const std::vector<unsigned char>& data)
{
    unsigned char hash[CSHA256::OUTPUT_SIZE];
    CSHA256().Write(data.data(), data.size()).Finalize(hash);
    return HexStr(hash);
}

//! One SHA-256 block buffer of the vendored library: 32 bytes of state, then the 64-byte block.
struct BlockBuffer
{
    alignas(uint32_t) unsigned char bytes[96];
};

//! The node's block function against the library's own plain C one: fixed
//! cases, random cases, and a chain in which each output state feeds the next
//! call, so that one wrong bit anywhere shows at the end.
void CheckBlockFunctionsAgree(const int random_cases, const int chain_length)
{
    // Deterministic, so that a failure names a reproducible case.
    FastRandomContext rng{/* fDeterministic */ true};
    BlockBuffer node, reference;
    int mismatches = 0;

    for (int i = 0; i < random_cases + 2; ++i) {
        if (i == 0) {
            std::memset(node.bytes, 0x00, sizeof(node.bytes));
        } else if (i == 1) {
            std::memset(node.bytes, 0xff, sizeof(node.bytes));
        } else {
            for (size_t offset = 0; offset < sizeof(node.bytes); offset += 8) {
                const uint64_t word = rng.rand64();
                std::memcpy(node.bytes + offset, &word, 8);
            }
        }

        std::memcpy(reference.bytes, node.bytes, sizeof(node.bytes));
        SlhDsaSha256BlockNode(node.bytes);
        SlhDsaSha256BlockReference(reference.bytes);

        if (std::memcmp(node.bytes, reference.bytes, sizeof(node.bytes)) != 0) {
            ++mismatches;
        }
    }

    BOOST_CHECK_EQUAL(mismatches, 0);

    std::memset(node.bytes, 0x33, sizeof(node.bytes));
    std::memcpy(reference.bytes, node.bytes, sizeof(node.bytes));

    for (int i = 0; i < chain_length; ++i) {
        SlhDsaSha256BlockNode(node.bytes);
        SlhDsaSha256BlockReference(reference.bytes);
    }

    BOOST_CHECK(std::memcmp(node.bytes, reference.bytes, sizeof(node.bytes)) == 0);
}

//! Makes the library use its own plain C SHA-256 for the life of the object.
class ScopedReferenceSha256
{
public:
    ScopedReferenceSha256() { SlhDsaUseReferenceSha256(true); }
    ~ScopedReferenceSha256() { SlhDsaUseReferenceSha256(false); }
};

struct SlhDsaCase
{
    pqsig::KeyPair key;
    std::vector<unsigned char> sig_randomized;
    std::vector<unsigned char> sig_deterministic;
};

//! A key from seeds filled with seed_byte, +1 and +2, and two signatures of the known answer message.
SlhDsaCase MakeSlhDsaCase(const unsigned char seed_byte)
{
    unsigned char sk_seed[pqsig::SLH_DSA_SEED_SIZE], sk_prf[pqsig::SLH_DSA_SEED_SIZE];
    unsigned char pk_seed[pqsig::SLH_DSA_SEED_SIZE], randomizer[pqsig::SLH_DSA_RANDOMIZER_SIZE];

    std::memset(sk_seed, seed_byte, sizeof(sk_seed));
    std::memset(sk_prf, seed_byte + 1, sizeof(sk_prf));
    std::memset(pk_seed, seed_byte + 2, sizeof(pk_seed));
    std::memset(randomizer, seed_byte + 3, sizeof(randomizer));

    SlhDsaCase out;

    BOOST_REQUIRE(pqsig::SlhDsaKeyGen(sk_seed, sk_prf, pk_seed, out.key));
    BOOST_REQUIRE(pqsig::SlhDsaSign(out.key.secret, MessageData(), KNOWN_ANSWER_MESSAGE.size(), randomizer,
                                    out.sig_randomized));
    BOOST_REQUIRE(pqsig::SlhDsaSign(out.key.secret, MessageData(), KNOWN_ANSWER_MESSAGE.size(), nullptr,
                                    out.sig_deterministic));

    return out;
}

struct SlhDsaTimes
{
    double keygen_ms = 0;
    double sign_ms = 0;
    double verify_ms = 0;
};

SlhDsaTimes TimeSlhDsa(const int rounds)
{
    SlhDsaTimes times;

    for (int i = 0; i < rounds; ++i) {
        unsigned char seed[pqsig::SLH_DSA_SEED_SIZE];
        std::memset(seed, i + 1, sizeof(seed));

        pqsig::KeyPair key;
        std::vector<unsigned char> sig;

        int64_t start = GetTimeMicros();
        BOOST_REQUIRE(pqsig::SlhDsaKeyGen(seed, seed, seed, key));
        times.keygen_ms += (GetTimeMicros() - start) / 1000.0;

        start = GetTimeMicros();
        BOOST_REQUIRE(pqsig::SlhDsaSign(key.secret, MessageData(), KNOWN_ANSWER_MESSAGE.size(), seed, sig));
        times.sign_ms += (GetTimeMicros() - start) / 1000.0;

        start = GetTimeMicros();
        BOOST_REQUIRE(pqsig::SlhDsaVerify(key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(), sig));
        times.verify_ms += (GetTimeMicros() - start) / 1000.0;
    }

    times.keygen_ms /= rounds;
    times.sign_ms /= rounds;
    times.verify_ms /= rounds;

    return times;
}
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(pqsig_tests)

// The unit test binary does not run SHA256AutoDetect(), so on entry the node's
// block function is the portable one.
BOOST_AUTO_TEST_CASE(slhdsa_sha256_block_portable_matches_reference)
{
    CheckBlockFunctionsAgree(200000, 200000);
}

// From here on the binary uses whatever SHA256AutoDetect() selects for this
// processor, as the node does after startup. The selection stays for the rest
// of the run: there is no way back to the portable function, and the two give
// the same results.
BOOST_AUTO_TEST_CASE(slhdsa_sha256_block_autodetected_matches_reference)
{
    const std::string implementation = SHA256AutoDetect();
    BOOST_TEST_MESSAGE("SHA-256 implementation selected: " << implementation);

    CheckBlockFunctionsAgree(200000, 200000);
}

// Answers computed from the unmodified slhdsa-c source (plain C), outside this tree.
BOOST_AUTO_TEST_CASE(slhdsa_known_answer)
{
    SHA256AutoDetect();

    const SlhDsaCase c = MakeSlhDsaCase(0x01);

    BOOST_CHECK_EQUAL(c.key.pub.size(), pqsig::SLH_DSA_PUBLIC_KEY_SIZE);
    BOOST_CHECK_EQUAL(c.key.secret.size(), pqsig::SLH_DSA_SECRET_KEY_SIZE);
    BOOST_CHECK_EQUAL(c.sig_randomized.size(), pqsig::SLH_DSA_SIGNATURE_SIZE);

    BOOST_CHECK_EQUAL(HexStr(c.key.pub), "03030303030303030303030303030303d627c8bad26269965d3ad40ca4457a26");
    BOOST_CHECK_EQUAL(Sha256Hex(c.sig_randomized), "5d29f8d16fc6c06d618061e63721085a6a3bcd9a3b4ae62353172503e4f0f61c");
    BOOST_CHECK_EQUAL(Sha256Hex(c.sig_deterministic),
                      "ee536db7b17fc40162aa5ae54583f6c51d949d3b81641e7d231f8fa95e8dd32a");

    BOOST_CHECK(pqsig::SlhDsaVerify(c.key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(), c.sig_randomized));
    BOOST_CHECK(pqsig::SlhDsaVerify(c.key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(), c.sig_deterministic));
}

// The whole scheme with the library's own SHA-256 against the whole scheme with
// the node's: the same keys and signatures, byte for byte, and each verifies
// what the other signed.
BOOST_AUTO_TEST_CASE(slhdsa_reference_and_node_sha256_agree)
{
    SHA256AutoDetect();

    for (const unsigned char seed_byte : {0x01, 0x7e}) {
        SlhDsaCase with_reference;
        {
            ScopedReferenceSha256 reference;
            with_reference = MakeSlhDsaCase(seed_byte);
        }

        const SlhDsaCase with_node = MakeSlhDsaCase(seed_byte);

        BOOST_CHECK(with_reference.key.pub == with_node.key.pub);
        BOOST_CHECK(with_reference.key.secret == with_node.key.secret);
        BOOST_CHECK(with_reference.sig_randomized == with_node.sig_randomized);
        BOOST_CHECK(with_reference.sig_deterministic == with_node.sig_deterministic);

        BOOST_CHECK(pqsig::SlhDsaVerify(with_node.key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(),
                                        with_reference.sig_randomized));
        {
            ScopedReferenceSha256 reference;
            BOOST_CHECK(pqsig::SlhDsaVerify(with_reference.key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(),
                                            with_node.sig_randomized));
        }
    }
}

BOOST_AUTO_TEST_CASE(slhdsa_rejects_what_is_not_the_signature)
{
    SHA256AutoDetect();

    const SlhDsaCase c = MakeSlhDsaCase(0x01);
    const size_t size = KNOWN_ANSWER_MESSAGE.size();

    // One bit changed at the start, in the middle and at the end of the signature.
    for (const size_t position : {size_t{0}, c.sig_randomized.size() / 2, c.sig_randomized.size() - 1}) {
        std::vector<unsigned char> sig = c.sig_randomized;
        sig[position] ^= 0x01;
        BOOST_CHECK(!pqsig::SlhDsaVerify(c.key.pub, MessageData(), size, sig));
    }

    // Another message, and another key.
    std::string other_message = KNOWN_ANSWER_MESSAGE;
    other_message[0] ^= 0x01;
    BOOST_CHECK(!pqsig::SlhDsaVerify(c.key.pub, UCharCast(other_message.data()), size,
                                     c.sig_randomized));

    std::vector<unsigned char> other_key = c.key.pub;
    other_key.back() ^= 0x01;
    BOOST_CHECK(!pqsig::SlhDsaVerify(other_key, MessageData(), size, c.sig_randomized));

    // Wrong lengths never reach the library.
    std::vector<unsigned char> short_sig(c.sig_randomized.begin(), c.sig_randomized.end() - 1);
    BOOST_CHECK(!pqsig::SlhDsaVerify(c.key.pub, MessageData(), size, short_sig));

    std::vector<unsigned char> long_sig = c.sig_randomized;
    long_sig.push_back(0);
    BOOST_CHECK(!pqsig::SlhDsaVerify(c.key.pub, MessageData(), size, long_sig));

    std::vector<unsigned char> short_key(c.key.pub.begin(), c.key.pub.end() - 1);
    BOOST_CHECK(!pqsig::SlhDsaVerify(short_key, MessageData(), size, c.sig_randomized));

    std::vector<unsigned char> sig;
    std::vector<unsigned char> short_secret(c.key.secret.begin(), c.key.secret.end() - 1);
    BOOST_CHECK(!pqsig::SlhDsaSign(short_secret, MessageData(), size, nullptr, sig));
}

// Answers computed from the unmodified mldsa-native source (portable C), outside this tree.
BOOST_AUTO_TEST_CASE(mldsa_known_answer)
{
    unsigned char seed[pqsig::ML_DSA_SEED_SIZE], randomizer[pqsig::ML_DSA_RANDOMIZER_SIZE];
    std::memset(seed, 0x01, sizeof(seed));
    std::memset(randomizer, 0x00, sizeof(randomizer));

    pqsig::KeyPair key;
    std::vector<unsigned char> sig;

    BOOST_REQUIRE(pqsig::MlDsaKeyGen(seed, key));
    BOOST_REQUIRE(pqsig::MlDsaSign(key.secret, MessageData(), KNOWN_ANSWER_MESSAGE.size(), randomizer, sig));

    BOOST_CHECK_EQUAL(key.pub.size(), pqsig::ML_DSA_PUBLIC_KEY_SIZE);
    BOOST_CHECK_EQUAL(key.secret.size(), pqsig::ML_DSA_SECRET_KEY_SIZE);
    BOOST_CHECK_EQUAL(sig.size(), pqsig::ML_DSA_SIGNATURE_SIZE);

    BOOST_CHECK_EQUAL(Sha256Hex(key.pub), "bc7f72c940225e3998067ebef1d7cd2cad938de8f70b34c515a81d9efacac204");
    BOOST_CHECK_EQUAL(Sha256Hex(sig), "078c76fdd243e07e9061806322af24fb8d96584043c41bfb402e687f8a432968");

    BOOST_CHECK(pqsig::MlDsaVerify(key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(), sig));
}

BOOST_AUTO_TEST_CASE(mldsa_rejects_what_is_not_the_signature)
{
    unsigned char seed[pqsig::ML_DSA_SEED_SIZE], randomizer[pqsig::ML_DSA_RANDOMIZER_SIZE];
    std::memset(seed, 0x01, sizeof(seed));
    std::memset(randomizer, 0x00, sizeof(randomizer));

    pqsig::KeyPair key;
    std::vector<unsigned char> good;
    const size_t size = KNOWN_ANSWER_MESSAGE.size();

    BOOST_REQUIRE(pqsig::MlDsaKeyGen(seed, key));
    BOOST_REQUIRE(pqsig::MlDsaSign(key.secret, MessageData(), size, randomizer, good));

    for (const size_t position : {size_t{0}, good.size() / 2}) {
        std::vector<unsigned char> sig = good;
        sig[position] ^= 0x01;
        BOOST_CHECK(!pqsig::MlDsaVerify(key.pub, MessageData(), size, sig));
    }

    std::string other_message = KNOWN_ANSWER_MESSAGE;
    other_message[0] ^= 0x01;
    BOOST_CHECK(!pqsig::MlDsaVerify(key.pub, UCharCast(other_message.data()), size, good));

    std::vector<unsigned char> other_key = key.pub;
    other_key[0] ^= 0x01;
    BOOST_CHECK(!pqsig::MlDsaVerify(other_key, MessageData(), size, good));

    std::vector<unsigned char> short_sig(good.begin(), good.end() - 1);
    BOOST_CHECK(!pqsig::MlDsaVerify(key.pub, MessageData(), size, short_sig));

    std::vector<unsigned char> short_key(key.pub.begin(), key.pub.end() - 1);
    BOOST_CHECK(!pqsig::MlDsaVerify(short_key, MessageData(), size, good));
}

BOOST_AUTO_TEST_CASE(signing_writes_to_a_span_of_the_right_length_only)
{
    SHA256AutoDetect();

    const size_t size = KNOWN_ANSWER_MESSAGE.size();

    // The hash-based scheme, with the randomizer of the case's randomized signature.
    const SlhDsaCase c = MakeSlhDsaCase(0x01);
    unsigned char slh_randomizer[pqsig::SLH_DSA_RANDOMIZER_SIZE];
    std::memset(slh_randomizer, 0x04, sizeof(slh_randomizer));

    std::vector<unsigned char> slh_sig(pqsig::SLH_DSA_SIGNATURE_SIZE, 0xEE);
    BOOST_REQUIRE(pqsig::SlhDsaSign(c.key.secret, MessageData(), size, slh_randomizer, Span<unsigned char>(slh_sig)));
    BOOST_CHECK(slh_sig == c.sig_randomized);

    for (const size_t wrong : {pqsig::SLH_DSA_SIGNATURE_SIZE - 1, pqsig::SLH_DSA_SIGNATURE_SIZE + 1}) {
        std::vector<unsigned char> untouched(wrong, 0xEE);
        BOOST_CHECK(!pqsig::SlhDsaSign(c.key.secret, MessageData(), size, slh_randomizer, Span<unsigned char>(untouched)));
        BOOST_CHECK(untouched == std::vector<unsigned char>(wrong, 0xEE));
    }

    // A secret of the wrong length: a span is not written to, and a vector is
    // left empty.
    const std::vector<unsigned char> slh_short_secret(c.key.secret.begin(), c.key.secret.end() - 1);
    std::vector<unsigned char> slh_untouched(pqsig::SLH_DSA_SIGNATURE_SIZE, 0xEE);
    BOOST_CHECK(!pqsig::SlhDsaSign(slh_short_secret, MessageData(), size, slh_randomizer, Span<unsigned char>(slh_untouched)));
    BOOST_CHECK(slh_untouched == std::vector<unsigned char>(pqsig::SLH_DSA_SIGNATURE_SIZE, 0xEE));

    std::vector<unsigned char> emptied(3, 0xEE);
    BOOST_CHECK(!pqsig::SlhDsaSign(slh_short_secret, MessageData(), size, slh_randomizer, emptied));
    BOOST_CHECK(emptied.empty());

    // The lattice scheme.
    unsigned char seed[pqsig::ML_DSA_SEED_SIZE], ml_randomizer[pqsig::ML_DSA_RANDOMIZER_SIZE];
    std::memset(seed, 0x01, sizeof(seed));
    std::memset(ml_randomizer, 0x00, sizeof(ml_randomizer));

    pqsig::KeyPair key;
    std::vector<unsigned char> of_vector;
    BOOST_REQUIRE(pqsig::MlDsaKeyGen(seed, key));
    BOOST_REQUIRE(pqsig::MlDsaSign(key.secret, MessageData(), size, ml_randomizer, of_vector));

    std::vector<unsigned char> ml_sig(pqsig::ML_DSA_SIGNATURE_SIZE, 0xEE);
    BOOST_REQUIRE(pqsig::MlDsaSign(key.secret, MessageData(), size, ml_randomizer, Span<unsigned char>(ml_sig)));
    BOOST_CHECK(ml_sig == of_vector);

    for (const size_t wrong : {pqsig::ML_DSA_SIGNATURE_SIZE - 1, pqsig::ML_DSA_SIGNATURE_SIZE + 1}) {
        std::vector<unsigned char> untouched(wrong, 0xEE);
        BOOST_CHECK(!pqsig::MlDsaSign(key.secret, MessageData(), size, ml_randomizer, Span<unsigned char>(untouched)));
        BOOST_CHECK(untouched == std::vector<unsigned char>(wrong, 0xEE));
    }

    const std::vector<unsigned char> ml_short_secret(key.secret.begin(), key.secret.end() - 1);
    std::vector<unsigned char> ml_untouched(pqsig::ML_DSA_SIGNATURE_SIZE, 0xEE);
    BOOST_CHECK(!pqsig::MlDsaSign(ml_short_secret, MessageData(), size, ml_randomizer, Span<unsigned char>(ml_untouched)));
    BOOST_CHECK(ml_untouched == std::vector<unsigned char>(pqsig::ML_DSA_SIGNATURE_SIZE, 0xEE));

    emptied.assign(3, 0xEE);
    BOOST_CHECK(!pqsig::MlDsaSign(ml_short_secret, MessageData(), size, ml_randomizer, emptied));
    BOOST_CHECK(emptied.empty());
}

// Timing, not a check. Off by default; run it by name with messages shown:
//   test_gridcoin --run_test=pqsig_tests/timing --log_level=message
BOOST_AUTO_TEST_CASE(timing, *boost::unit_test::disabled())
{
    const std::string implementation = SHA256AutoDetect();
    const int slh_rounds = 5;
    const int ml_rounds = 200;

    SlhDsaTimes reference;
    {
        ScopedReferenceSha256 scope;
        reference = TimeSlhDsa(slh_rounds);
    }

    const SlhDsaTimes node = TimeSlhDsa(slh_rounds);

    BOOST_TEST_MESSAGE("SLH-DSA-SHA2-128s, one thread, mean of " << slh_rounds << " rounds");
    BOOST_TEST_MESSAGE("  node SHA-256 implementation: " << implementation);
    BOOST_TEST_MESSAGE(strprintf("  make a key: library plain C %.1f ms, node %.1f ms, factor %.1f", reference.keygen_ms,
                                 node.keygen_ms, reference.keygen_ms / node.keygen_ms));
    BOOST_TEST_MESSAGE(strprintf("  sign:       library plain C %.1f ms, node %.1f ms, factor %.1f", reference.sign_ms,
                                 node.sign_ms, reference.sign_ms / node.sign_ms));
    BOOST_TEST_MESSAGE(strprintf("  verify:     library plain C %.3f ms, node %.3f ms, factor %.1f", reference.verify_ms,
                                 node.verify_ms, reference.verify_ms / node.verify_ms));

    double keygen_ms = 0, sign_ms = 0, verify_ms = 0;

    for (int i = 0; i < ml_rounds; ++i) {
        unsigned char seed[pqsig::ML_DSA_SEED_SIZE];
        std::memset(seed, i + 1, sizeof(seed));

        pqsig::KeyPair key;
        std::vector<unsigned char> sig;

        int64_t start = GetTimeMicros();
        BOOST_REQUIRE(pqsig::MlDsaKeyGen(seed, key));
        keygen_ms += (GetTimeMicros() - start) / 1000.0;

        start = GetTimeMicros();
        BOOST_REQUIRE(pqsig::MlDsaSign(key.secret, MessageData(), KNOWN_ANSWER_MESSAGE.size(), seed, sig));
        sign_ms += (GetTimeMicros() - start) / 1000.0;

        start = GetTimeMicros();
        BOOST_REQUIRE(pqsig::MlDsaVerify(key.pub, MessageData(), KNOWN_ANSWER_MESSAGE.size(), sig));
        verify_ms += (GetTimeMicros() - start) / 1000.0;
    }

    BOOST_TEST_MESSAGE("ML-DSA-44, one thread, mean of " << ml_rounds << " rounds (the library's portable C)");
    BOOST_TEST_MESSAGE(strprintf("  make a key %.3f ms, sign %.3f ms, verify %.3f ms", keygen_ms / ml_rounds,
                                 sign_ms / ml_rounds, verify_ms / ml_rounds));
}

BOOST_AUTO_TEST_SUITE_END()

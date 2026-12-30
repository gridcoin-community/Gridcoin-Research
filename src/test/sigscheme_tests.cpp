// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <sigscheme.h>

#include <crypto/pqsig.h>
#include <crypto/sha256.h>
#include <key.h>
#include <pubkey.h>
#include <sync.h>
#include <tinyformat.h>
#include <uint256.h>
#include <util/strencodings.h>
#include <util/time.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <new>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using sigscheme::Algorithm;
using sigscheme::Dispatcher;
using sigscheme::Revision;
using sigscheme::Role;
using sigscheme::RoleSet;
using sigscheme::SecretBytes;
using sigscheme::SignedKind;
using sigscheme::SignResult;
using sigscheme::UnreleasedBytes;

namespace {
std::vector<unsigned char> Bytes(const std::string& text)
{
    return std::vector<unsigned char>(text.begin(), text.end());
}

std::vector<unsigned char> Filled(const size_t size, const unsigned char value)
{
    return std::vector<unsigned char>(size, value);
}

//! The same bytes in a plain vector, to compare with one.
template <typename Allocator>
std::vector<unsigned char> Plain(const std::vector<unsigned char, Allocator>& bytes)
{
    return std::vector<unsigned char>(bytes.begin(), bytes.end());
}

//! The seed 0x01.., 0x02.., 0x03.. of the known answer in pqsig_tests.
std::vector<unsigned char> SlhDsaSeed()
{
    std::vector<unsigned char> seed;

    for (unsigned char part = 1; part <= 3; ++part) {
        seed.insert(seed.end(), pqsig::SLH_DSA_SEED_SIZE, part);
    }

    return seed;
}

//! The network most cases sign and judge on, and another one. They are
//! regtest's and testnet's message starts.
const sigscheme::NetworkName NETWORK = {0xfa, 0xbf, 0xb5, 0xda};
const sigscheme::NetworkName OTHER_NETWORK = {0xcd, 0xf2, 0xc0, 0xef};

//! The tag each kind is expected to have on a network, written out here and not
//! read from the code under test: "Gridcoin", the network's four bytes, and the
//! kind's byte. No bytes for the kinds the elliptic-curve scheme alone signs,
//! which have no tag.
std::vector<unsigned char> ExpectedTag(const sigscheme::NetworkName& network, const SignedKind kind)
{
    unsigned char kind_byte = 0;

    switch (kind) {
        case SignedKind::TRANSACTION:      kind_byte = 0x01; break;
        case SignedKind::SIGNED_MESSAGE:   kind_byte = 0x03; break;
        case SignedKind::SCRAPER_MANIFEST: kind_byte = 0x04; break;
        case SignedKind::BLOCK:            kind_byte = 0x05; break;

        case SignedKind::BEACON:
        case SignedKind::RESEARCH_CLAIM:
        case SignedKind::MANUAL_CLAIM:
        case SignedKind::MAGNITUDE_CLAIM:
        case SignedKind::BALANCE_CLAIM:
        case SignedKind::POOL_REGISTRATION:
            return {};
    }

    BOOST_REQUIRE(kind_byte != 0);

    std::vector<unsigned char> tag = Bytes("Gridcoin");
    tag.insert(tag.end(), network.begin(), network.end());
    tag.push_back(kind_byte);

    return tag;
}

//! The bytes a post-quantum key signs for a payload of a kind on NETWORK.
std::vector<unsigned char> Tagged(const SignedKind kind, const std::vector<unsigned char>& payload)
{
    std::vector<unsigned char> message = ExpectedTag(NETWORK, kind);
    message.insert(message.end(), payload.begin(), payload.end());

    return message;
}

//! The tag the code under test gives, as a vector, empty where it gives none.
std::vector<unsigned char> TagOf(const sigscheme::NetworkName& network, const SignedKind kind)
{
    const std::optional<sigscheme::Tag> tag = sigscheme::TagBytes(network, kind);

    return tag ? std::vector<unsigned char>(tag->begin(), tag->end()) : std::vector<unsigned char>();
}

//! A value that is none of the kinds, as a cast from a byte off the wire could
//! make. 10 is the first such value.
const SignedKind NO_KIND = static_cast<SignedKind>(10);
const SignedKind NO_KIND_FAR = static_cast<SignedKind>(200);

const Algorithm NO_ALGORITHM = static_cast<Algorithm>(200);

Dispatcher MakeDispatcher(std::vector<Revision> schedule, const sigscheme::NetworkName& network = NETWORK)
{
    std::optional<Dispatcher> dispatcher = Dispatcher::Create(network, std::move(schedule));
    BOOST_REQUIRE(dispatcher.has_value());

    return *dispatcher;
}

//! What one call of a fake handler's Sign was given. The addresses are kept as
//! numbers, because the memory they name is gone when a test looks at them.
struct SignCall
{
    std::thread::id thread;
    SignedKind kind;
    sigscheme::NetworkName network;
    uintptr_t payload_at;
    uintptr_t secret_at;
    uintptr_t random_at;
    std::vector<unsigned char> payload;
    std::vector<unsigned char> secret;
    std::vector<unsigned char> random;
};

struct VerifyCall
{
    SignedKind kind;
    sigscheme::NetworkName network;
    std::vector<unsigned char> payload;
    std::vector<unsigned char> pub;
    std::vector<unsigned char> sig;
};

//! Called by a fake handler's Sign after it has filled sig, with the number of
//! the call, from 1. It may change sig, return false or throw, as a faulty or
//! failing computation would.
using SignHook = std::function<bool(size_t call_number, UnreleasedBytes& sig)>;

//! A handler that does no arithmetic. Its signature is a run of one byte, and
//! it accepts a signature that ends in that byte.
class FakeHandler final : public sigscheme::IHandler
{
public:
    FakeHandler(const Algorithm algorithm, const unsigned char id, const size_t signature_size, SignHook hook = {},
                const bool verifies = true)
        : m_algorithm(algorithm)
        , m_id(id)
        , m_signature_size(signature_size)
        , m_hook(std::move(hook))
        , m_verifies(verifies)
    {
    }

    Algorithm GetAlgorithm() const noexcept override { return m_algorithm; }

    bool Sign(SignedKind kind,
              const sigscheme::NetworkName& network,
              Span<const unsigned char> payload,
              Span<const unsigned char> secret,
              Span<const unsigned char> random,
              UnreleasedBytes& sig) const override
    {
        size_t call_number;
        {
            LOCK(m_mutex);
            m_sign_calls.push_back({std::this_thread::get_id(),
                                    kind,
                                    network,
                                    reinterpret_cast<uintptr_t>(payload.data()),
                                    reinterpret_cast<uintptr_t>(secret.data()),
                                    reinterpret_cast<uintptr_t>(random.data()),
                                    {payload.begin(), payload.end()},
                                    {secret.begin(), secret.end()},
                                    {random.begin(), random.end()}});
            call_number = m_sign_calls.size();
        }

        sig.assign(m_signature_size, m_id);

        return m_hook ? m_hook(call_number, sig) : true;
    }

    bool Verify(SignedKind kind,
                const sigscheme::NetworkName& network,
                Span<const unsigned char> payload,
                Span<const unsigned char> pub,
                Span<const unsigned char> sig) const override
    {
        LOCK(m_mutex);
        m_verify_calls.push_back(
            {kind, network, {payload.begin(), payload.end()}, {pub.begin(), pub.end()}, {sig.begin(), sig.end()}});

        return m_verifies && !sig.empty() && sig[sig.size() - 1] == m_id;
    }

    std::vector<SignCall> SignCalls() const
    {
        LOCK(m_mutex);
        return m_sign_calls;
    }

    std::vector<VerifyCall> VerifyCalls() const
    {
        LOCK(m_mutex);
        return m_verify_calls;
    }

private:
    const Algorithm m_algorithm;
    const unsigned char m_id;
    const size_t m_signature_size;
    const SignHook m_hook;
    const bool m_verifies;
    mutable Mutex m_mutex;
    mutable std::vector<SignCall> m_sign_calls GUARDED_BY(m_mutex);
    mutable std::vector<VerifyCall> m_verify_calls GUARDED_BY(m_mutex);
};

const std::vector<unsigned char> PAYLOAD = Bytes("Gridcoin signature scheme dispatcher");

const sigscheme::Form& SLH_FORM = sigscheme::GetForm(Algorithm::SLH_DSA_SHA2_128S);
const sigscheme::Form& ML_FORM = sigscheme::GetForm(Algorithm::ML_DSA_44);
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(sigscheme_tests)

BOOST_AUTO_TEST_CASE(no_tag_is_another_or_the_beginning_of_another)
{
    // Every tag of every network, with the network and the kind it belongs to.
    struct Made
    {
        std::vector<unsigned char> bytes;
        const sigscheme::NetworkName* network;
        SignedKind kind;
    };

    std::vector<Made> tags;

    for (const sigscheme::NetworkName* network : {&NETWORK, &OTHER_NETWORK}) {
        for (const SignedKind kind : sigscheme::ALL_SIGNED_KINDS) {
            const std::vector<unsigned char> bytes = TagOf(*network, kind);

            if (!bytes.empty()) {
                tags.push_back({bytes, network, kind});
            }
        }
    }

    BOOST_CHECK_EQUAL(tags.size(), 8U);

    for (const Made& a : tags) {
        // What keeps one tag from beginning another: every tag has one length.
        BOOST_CHECK_EQUAL(a.bytes.size(), sigscheme::TAG_SIZE);

        for (const Made& b : tags) {
            if (a.network == b.network && a.kind == b.kind) {
                continue;
            }

            BOOST_CHECK_MESSAGE(a.bytes != b.bytes,
                                "kind " << static_cast<int>(a.kind) << " and kind " << static_cast<int>(b.kind));
        }
    }
}

BOOST_AUTO_TEST_CASE(a_tag_is_gridcoin_the_network_and_the_kinds_byte)
{
    BOOST_CHECK_EQUAL(std::size(sigscheme::ALL_SIGNED_KINDS), 10U);
    BOOST_CHECK_EQUAL(sigscheme::TAG_SIZE, 13U);

    for (const sigscheme::NetworkName& network : {NETWORK, OTHER_NETWORK}) {
        size_t with_a_tag = 0;

        for (const SignedKind kind : sigscheme::ALL_SIGNED_KINDS) {
            const std::vector<unsigned char> bytes = TagOf(network, kind);

            BOOST_CHECK_MESSAGE(bytes == ExpectedTag(network, kind), "tag of kind " << static_cast<int>(kind));

            if (!bytes.empty()) {
                ++with_a_tag;
            }
        }

        BOOST_CHECK_EQUAL(with_a_tag, 4U);
    }

    // The bytes themselves, for each network's message start. These are the
    // vectors an integrator checks against.
    struct Vector
    {
        sigscheme::NetworkName network;
        SignedKind kind;
        const char* tag;
    };

    const sigscheme::NetworkName mainnet = {0x70, 0x35, 0x22, 0x05};
    const sigscheme::NetworkName testnet = {0xcd, 0xf2, 0xc0, 0xef};
    const sigscheme::NetworkName regtest = {0xfa, 0xbf, 0xb5, 0xda};

    const Vector vectors[] = {
        {mainnet, SignedKind::TRANSACTION, "47726964636f696e7035220501"},
        {mainnet, SignedKind::SIGNED_MESSAGE, "47726964636f696e7035220503"},
        {mainnet, SignedKind::SCRAPER_MANIFEST, "47726964636f696e7035220504"},
        {mainnet, SignedKind::BLOCK, "47726964636f696e7035220505"},
        {testnet, SignedKind::TRANSACTION, "47726964636f696ecdf2c0ef01"},
        {testnet, SignedKind::SIGNED_MESSAGE, "47726964636f696ecdf2c0ef03"},
        {testnet, SignedKind::SCRAPER_MANIFEST, "47726964636f696ecdf2c0ef04"},
        {testnet, SignedKind::BLOCK, "47726964636f696ecdf2c0ef05"},
        {regtest, SignedKind::TRANSACTION, "47726964636f696efabfb5da01"},
        {regtest, SignedKind::SIGNED_MESSAGE, "47726964636f696efabfb5da03"},
        {regtest, SignedKind::SCRAPER_MANIFEST, "47726964636f696efabfb5da04"},
        {regtest, SignedKind::BLOCK, "47726964636f696efabfb5da05"},
    };

    for (const Vector& vector : vectors) {
        BOOST_CHECK_MESSAGE(TagOf(vector.network, vector.kind) == ParseHex(vector.tag), vector.tag);
    }
}

BOOST_AUTO_TEST_CASE(a_key_identifier_commits_to_the_network_the_algorithm_and_the_key)
{
    const std::vector<unsigned char> slh_pub = Filled(SLH_FORM.public_key_size, 0x11);
    const std::vector<unsigned char> ml_pub = Filled(ML_FORM.public_key_size, 0x22);

    const auto identifier = [](const sigscheme::NetworkName& network, const Algorithm algorithm,
                               const std::vector<unsigned char>& pub) {
        const std::optional<uint256> id = sigscheme::KeyIdentifier(network, algorithm, pub);

        return id ? std::vector<unsigned char>(id->begin(), id->end()) : std::vector<unsigned char>();
    };

    // Computed apart from the code under test: SHA-256 over the SHA-256 of
    // "Gridcoin/key" twice, the network's four bytes, the algorithm's byte and
    // the key. The 32 bytes are in the order the hash gives them.
    struct Vector
    {
        sigscheme::NetworkName network;
        const char* slh;
        const char* ml;
    };

    const Vector vectors[] = {
        {{0x70, 0x35, 0x22, 0x05},
         "ee3a17f34a3aaa1f046c79fc621ac3ddb3a3b1e2c59933dfb394fe7434a467bd",
         "2e14ce1f1a358cbe6d91759c56660f1efcd8ac418f9611d45befa56cfc698a3f"},
        {{0xcd, 0xf2, 0xc0, 0xef},
         "de6fe982c675bed0e2b53db23430d5e7628bf5cf591806ca3b1f0a80e958170a",
         "31792b5e96ed3ec0cd8da21b70db4236faa91d5229a6b61b1a2285fe7f1d3f44"},
        {{0xfa, 0xbf, 0xb5, 0xda},
         "03e6af4da3e8aa887cf127be9a19add89de61f2a09fe9186bf58589b3a108ab6",
         "7160f60f350531e6accae765145f63b0898edc03ea17ce8b256b168db3c115a4"},
    };

    std::set<std::vector<unsigned char>> seen;

    for (const Vector& vector : vectors) {
        BOOST_CHECK_MESSAGE(identifier(vector.network, Algorithm::SLH_DSA_SHA2_128S, slh_pub) == ParseHex(vector.slh),
                            vector.slh);
        BOOST_CHECK_MESSAGE(identifier(vector.network, Algorithm::ML_DSA_44, ml_pub) == ParseHex(vector.ml), vector.ml);

        seen.insert(ParseHex(vector.slh));
        seen.insert(ParseHex(vector.ml));
    }

    // The same key has a different identifier on each network.
    BOOST_CHECK_EQUAL(seen.size(), 6U);

    // One changed byte of the key changes the identifier.
    std::vector<unsigned char> changed = slh_pub;
    changed.back() ^= 0x01;
    BOOST_CHECK(identifier(NETWORK, Algorithm::SLH_DSA_SHA2_128S, changed)
                != identifier(NETWORK, Algorithm::SLH_DSA_SHA2_128S, slh_pub));
    BOOST_CHECK_EQUAL(identifier(NETWORK, Algorithm::SLH_DSA_SHA2_128S, changed).size(), 32U);

    // A key that is not of the algorithm's length has no identifier, so the
    // algorithm's byte cannot be read as the first byte of a longer key.
    BOOST_CHECK(identifier(NETWORK, Algorithm::SLH_DSA_SHA2_128S, ml_pub).empty());
    BOOST_CHECK(identifier(NETWORK, Algorithm::ML_DSA_44, slh_pub).empty());
    BOOST_CHECK(identifier(NETWORK, Algorithm::SLH_DSA_SHA2_128S, Filled(SLH_FORM.public_key_size - 1, 0x11)).empty());
    BOOST_CHECK(identifier(NETWORK, Algorithm::ML_DSA_44, Filled(ML_FORM.public_key_size + 1, 0x22)).empty());
    BOOST_CHECK(identifier(NETWORK, Algorithm::ML_DSA_44, {}).empty());

    // An elliptic-curve key keeps the identifier it has today, which is not
    // made here. A value that names no algorithm has none.
    BOOST_CHECK(identifier(NETWORK, Algorithm::ECDSA_SECP256K1, Filled(33, 0x02)).empty());
    BOOST_CHECK(identifier(NETWORK, Algorithm::ECDSA_SECP256K1, Filled(65, 0x04)).empty());
    BOOST_CHECK(identifier(NETWORK, NO_ALGORITHM, slh_pub).empty());
}

BOOST_AUTO_TEST_CASE(a_signature_of_one_network_is_none_on_another)
{
    // Through two dispatchers that differ in the network alone. Each handler is
    // asked directly in its own case below (slhdsa_signs_the_tag_then_the_payload,
    // mldsa_signs_the_tag_then_the_payload).
    const std::vector<Revision> schedule = {{Algorithm::ML_DSA_44, 0, Role::STAKE, &sigscheme::MlDsa44Handler()}};
    const Dispatcher here = MakeDispatcher(schedule, NETWORK);
    const Dispatcher there = MakeDispatcher(schedule, OTHER_NETWORK);

    BOOST_CHECK(here.Network() == NETWORK);
    BOOST_CHECK(there.Network() == OTHER_NETWORK);

    SecretBytes secret;
    std::vector<unsigned char> pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ML_DSA_44, Filled(32, 0x01), secret, pub));

    std::vector<unsigned char> sig;
    BOOST_REQUIRE(here.Sign(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, secret, pub, sig)
                  == SignResult::OK);

    BOOST_CHECK(here.Verify(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, pub, sig));
    BOOST_CHECK(!there.Verify(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, pub, sig));

    // A handler is given the network of the dispatcher that asks it, to sign
    // and to judge, the elliptic-curve handler too, which leaves it out.
    const FakeHandler ec(Algorithm::ECDSA_SECP256K1, 0xA1, 1);
    const Dispatcher asking = MakeDispatcher({{Algorithm::ECDSA_SECP256K1, 0, Role::OWN, &ec}}, OTHER_NETWORK);

    std::vector<unsigned char> fake_sig;
    BOOST_REQUIRE(asking.Sign(Algorithm::ECDSA_SECP256K1, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD,
                              SecretBytes(32, 0x5a), Filled(33, 2), fake_sig)
                  == SignResult::OK);

    BOOST_REQUIRE_EQUAL(ec.SignCalls().size(), 1U);
    BOOST_REQUIRE_EQUAL(ec.VerifyCalls().size(), 1U);
    BOOST_CHECK(ec.SignCalls()[0].network == OTHER_NETWORK);
    BOOST_CHECK(ec.VerifyCalls()[0].network == OTHER_NETWORK);
}

BOOST_AUTO_TEST_CASE(a_kind_is_signed_by_the_schemes_it_belongs_to)
{
    // Written out here, and not read from the code under test.
    struct Row
    {
        SignedKind kind;
        bool elliptic_curve;
        bool post_quantum;
    };

    const Row rows[] = {
        {SignedKind::TRANSACTION, true, true},
        {SignedKind::SIGNED_MESSAGE, false, true},
        {SignedKind::SCRAPER_MANIFEST, true, true},
        {SignedKind::BLOCK, true, true},
        {SignedKind::BEACON, true, false},
        {SignedKind::RESEARCH_CLAIM, true, false},
        {SignedKind::MANUAL_CLAIM, true, false},
        {SignedKind::MAGNITUDE_CLAIM, true, false},
        {SignedKind::BALANCE_CLAIM, true, false},
        {SignedKind::POOL_REGISTRATION, true, false},
        {NO_KIND, false, false},
        {NO_KIND_FAR, false, false},
    };

    BOOST_CHECK_EQUAL(std::size(rows), std::size(sigscheme::ALL_SIGNED_KINDS) + 2);

    for (const Row& row : rows) {
        const int n = static_cast<int>(row.kind);

        BOOST_CHECK_MESSAGE(sigscheme::SignsKind(Algorithm::ECDSA_SECP256K1, row.kind) == row.elliptic_curve, "kind " << n);
        BOOST_CHECK_MESSAGE(sigscheme::SignsKind(Algorithm::SLH_DSA_SHA2_128S, row.kind) == row.post_quantum, "kind " << n);
        BOOST_CHECK_MESSAGE(sigscheme::SignsKind(Algorithm::ML_DSA_44, row.kind) == row.post_quantum, "kind " << n);
        BOOST_CHECK_MESSAGE(!sigscheme::SignsKind(NO_ALGORITHM, row.kind), "kind " << n);

        // A post-quantum scheme signs exactly the kinds that have a tag.
        BOOST_CHECK_MESSAGE(sigscheme::TagBytes(NETWORK, row.kind).has_value() == row.post_quantum, "kind " << n);
    }

    // The dispatcher refuses a kind a scheme does not sign before a handler is
    // asked, to sign and to judge.
    const FakeHandler ec(Algorithm::ECDSA_SECP256K1, 0xA1, 1);
    const FakeHandler ml(Algorithm::ML_DSA_44, 0xB2, ML_FORM.signature_size);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::ECDSA_SECP256K1, 0, Role::OWN, &ec},
                                                  {Algorithm::ML_DSA_44, 0, Role::OWN, &ml}});

    const std::vector<unsigned char> ec_pub = Filled(33, 2);
    const std::vector<unsigned char> ml_pub = Filled(ML_FORM.public_key_size, 7);
    const std::vector<unsigned char> ec_sig = Filled(1, 0xA1);
    const std::vector<unsigned char> ml_sig = Filled(ML_FORM.signature_size, 0xB2);
    const SecretBytes ec_secret(32, 0x5a);
    const SecretBytes ml_secret(ML_FORM.secret_key_size, 0x5a);

    for (const Row& row : rows) {
        const int n = static_cast<int>(row.kind);
        const size_t ec_signed = ec.SignCalls().size();
        const size_t ec_judged = ec.VerifyCalls().size();
        const size_t ml_signed = ml.SignCalls().size();
        const size_t ml_judged = ml.VerifyCalls().size();

        std::vector<unsigned char> sig = Filled(3, 0xEE);

        BOOST_CHECK_MESSAGE(dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 0, row.kind, PAYLOAD, ec_pub, ec_sig)
                                == row.elliptic_curve,
                            "kind " << n);
        BOOST_CHECK_MESSAGE(dispatcher.Sign(Algorithm::ECDSA_SECP256K1, Role::OWN, 0, row.kind, PAYLOAD, ec_secret, ec_pub, sig)
                                == (row.elliptic_curve ? SignResult::OK : SignResult::BAD_INPUT),
                            "kind " << n);
        BOOST_CHECK_MESSAGE(sig.empty() == !row.elliptic_curve, "kind " << n);

        if (!row.elliptic_curve) {
            BOOST_CHECK_EQUAL(ec.SignCalls().size(), ec_signed);
            BOOST_CHECK_EQUAL(ec.VerifyCalls().size(), ec_judged);
        }

        sig = Filled(3, 0xEE);

        BOOST_CHECK_MESSAGE(dispatcher.Verify(Algorithm::ML_DSA_44, Role::OWN, 0, row.kind, PAYLOAD, ml_pub, ml_sig)
                                == row.post_quantum,
                            "kind " << n);
        BOOST_CHECK_MESSAGE(dispatcher.Sign(Algorithm::ML_DSA_44, Role::OWN, 0, row.kind, PAYLOAD, ml_secret, ml_pub, sig)
                                == (row.post_quantum ? SignResult::OK : SignResult::BAD_INPUT),
                            "kind " << n);
        BOOST_CHECK_MESSAGE(sig.empty() == !row.post_quantum, "kind " << n);

        if (!row.post_quantum) {
            BOOST_CHECK_EQUAL(ml.SignCalls().size(), ml_signed);
            BOOST_CHECK_EQUAL(ml.VerifyCalls().size(), ml_judged);
        }
    }
}

BOOST_AUTO_TEST_CASE(a_kind_that_names_nothing_is_refused)
{
    BOOST_CHECK(!sigscheme::TagBytes(NETWORK, NO_KIND).has_value());
    BOOST_CHECK(!sigscheme::TagBytes(NETWORK, NO_KIND_FAR).has_value());

    // With no tag the bytes signed would be the payload alone, and a payload
    // can begin with any tag. So the lattice handler refuses the kind, where
    // the library by itself accepts a signature over the payload alone.
    const sigscheme::IHandler& handler = sigscheme::MlDsa44Handler();
    const std::vector<unsigned char> random = Filled(pqsig::ML_DSA_RANDOMIZER_SIZE, 0x04);

    SecretBytes secret;
    std::vector<unsigned char> pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ML_DSA_44, Filled(32, 0x01), secret, pub));

    std::vector<unsigned char> bare;
    BOOST_REQUIRE(pqsig::MlDsaSign(secret, PAYLOAD.data(), PAYLOAD.size(), random.data(), bare));
    BOOST_REQUIRE(pqsig::MlDsaVerify(pub, PAYLOAD.data(), PAYLOAD.size(), bare));

    for (const SignedKind kind : {NO_KIND, NO_KIND_FAR}) {
        BOOST_CHECK(!handler.Verify(kind, NETWORK, PAYLOAD, pub, bare));

        UnreleasedBytes unused(3, 0xEE);
        BOOST_CHECK(!handler.Sign(kind, NETWORK, PAYLOAD, secret, random, unused));
        BOOST_CHECK(unused.empty());
    }

    // The dispatcher refuses it for every scheme before a handler is asked,
    // the elliptic-curve one included, whose handler does not sign the kind.
    const FakeHandler ec(Algorithm::ECDSA_SECP256K1, 0xA1, 1);
    const FakeHandler ml(Algorithm::ML_DSA_44, 0xB2, ML_FORM.signature_size);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::ECDSA_SECP256K1, 0, Role::OWN, &ec},
                                                  {Algorithm::ML_DSA_44, 0, Role::STAKE, &ml}});

    const std::vector<unsigned char> ec_pub = Filled(33, 2);
    const std::vector<unsigned char> ml_pub = Filled(ML_FORM.public_key_size, 7);

    BOOST_REQUIRE(dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD, ec_pub,
                                    Filled(1, 0xA1)));
    BOOST_REQUIRE(dispatcher.Verify(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, ml_pub,
                                    Filled(ML_FORM.signature_size, 0xB2)));

    const size_t ec_asked = ec.VerifyCalls().size();
    const size_t ml_asked = ml.VerifyCalls().size();

    BOOST_CHECK(!dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 0, NO_KIND, PAYLOAD, ec_pub, Filled(1, 0xA1)));
    BOOST_CHECK(!dispatcher.Verify(Algorithm::ML_DSA_44, Role::STAKE, 0, NO_KIND, PAYLOAD, ml_pub,
                                   Filled(ML_FORM.signature_size, 0xB2)));

    std::vector<unsigned char> sig = Filled(3, 0xEE);
    BOOST_CHECK(dispatcher.Sign(Algorithm::ECDSA_SECP256K1, Role::OWN, 0, NO_KIND, PAYLOAD, SecretBytes(32, 0x5a), ec_pub,
                                sig)
                == SignResult::BAD_INPUT);
    BOOST_CHECK(sig.empty());
    BOOST_CHECK(dispatcher.Sign(Algorithm::ML_DSA_44, Role::STAKE, 0, NO_KIND_FAR, PAYLOAD,
                                SecretBytes(ML_FORM.secret_key_size, 0x5a), ml_pub, sig)
                == SignResult::BAD_INPUT);

    BOOST_CHECK_EQUAL(ec.VerifyCalls().size(), ec_asked);
    BOOST_CHECK_EQUAL(ml.VerifyCalls().size(), ml_asked);
    BOOST_CHECK(ec.SignCalls().empty());
    BOOST_CHECK(ml.SignCalls().empty());
}

BOOST_AUTO_TEST_CASE(a_tag_byte_names_an_algorithm_or_nothing)
{
    BOOST_CHECK(sigscheme::AlgorithmFromTag(0) == Algorithm::ECDSA_SECP256K1);
    BOOST_CHECK(sigscheme::AlgorithmFromTag(1) == Algorithm::SLH_DSA_SHA2_128S);
    BOOST_CHECK(sigscheme::AlgorithmFromTag(2) == Algorithm::ML_DSA_44);

    for (int tag = 3; tag <= 255; ++tag) {
        BOOST_CHECK(!sigscheme::AlgorithmFromTag(static_cast<uint8_t>(tag)).has_value());
    }

    // A value made by a cast from a byte that names nothing fits no length.
    for (const size_t size :
         {size_t{0}, size_t{32}, size_t{33}, size_t{65}, size_t{1312}, size_t{2420}, size_t{7856}, SIZE_MAX}) {
        BOOST_CHECK(!sigscheme::CheckPublicKeySize(NO_ALGORITHM, size));
        BOOST_CHECK(!sigscheme::CheckSignatureSize(NO_ALGORITHM, size));
    }
}

BOOST_AUTO_TEST_CASE(lengths_are_checked_from_the_algorithm_alone)
{
    BOOST_CHECK(sigscheme::CheckPublicKeySize(Algorithm::SLH_DSA_SHA2_128S, 32));
    BOOST_CHECK(!sigscheme::CheckPublicKeySize(Algorithm::SLH_DSA_SHA2_128S, 31));
    BOOST_CHECK(!sigscheme::CheckPublicKeySize(Algorithm::SLH_DSA_SHA2_128S, 33));
    BOOST_CHECK(sigscheme::CheckSignatureSize(Algorithm::SLH_DSA_SHA2_128S, 7856));
    BOOST_CHECK(!sigscheme::CheckSignatureSize(Algorithm::SLH_DSA_SHA2_128S, 7855));
    BOOST_CHECK(!sigscheme::CheckSignatureSize(Algorithm::SLH_DSA_SHA2_128S, 7857));

    BOOST_CHECK(sigscheme::CheckPublicKeySize(Algorithm::ML_DSA_44, 1312));
    BOOST_CHECK(!sigscheme::CheckPublicKeySize(Algorithm::ML_DSA_44, 1311));
    BOOST_CHECK(!sigscheme::CheckPublicKeySize(Algorithm::ML_DSA_44, 1313));
    BOOST_CHECK(sigscheme::CheckSignatureSize(Algorithm::ML_DSA_44, 2420));
    BOOST_CHECK(!sigscheme::CheckSignatureSize(Algorithm::ML_DSA_44, 2419));
    BOOST_CHECK(!sigscheme::CheckSignatureSize(Algorithm::ML_DSA_44, 2421));

    BOOST_CHECK(sigscheme::CheckPublicKeySize(Algorithm::ECDSA_SECP256K1, 33));
    BOOST_CHECK(sigscheme::CheckPublicKeySize(Algorithm::ECDSA_SECP256K1, 65));
    BOOST_CHECK(!sigscheme::CheckPublicKeySize(Algorithm::ECDSA_SECP256K1, 32));
    BOOST_CHECK(!sigscheme::CheckPublicKeySize(Algorithm::ECDSA_SECP256K1, 64));
    BOOST_CHECK(!sigscheme::CheckSignatureSize(Algorithm::ECDSA_SECP256K1, 0));
    BOOST_CHECK(sigscheme::CheckSignatureSize(Algorithm::ECDSA_SECP256K1, 1));
    BOOST_CHECK(sigscheme::CheckSignatureSize(Algorithm::ECDSA_SECP256K1, 72));

    BOOST_CHECK(sigscheme::GetForm(Algorithm::SLH_DSA_SHA2_128S).guarded_signing);
    BOOST_CHECK(!sigscheme::GetForm(Algorithm::ML_DSA_44).guarded_signing);
    BOOST_CHECK(!sigscheme::GetForm(Algorithm::ECDSA_SECP256K1).guarded_signing);
}

BOOST_AUTO_TEST_CASE(a_schedule_must_be_well_formed)
{
    const FakeHandler ec(Algorithm::ECDSA_SECP256K1, 0xA1, 1);
    const FakeHandler slh(Algorithm::SLH_DSA_SHA2_128S, 0xA1, 1);
    const FakeHandler ml(Algorithm::ML_DSA_44, 0xA1, 1);
    const FakeHandler of_no_algorithm(NO_ALGORITHM, 0xA1, 1);

    BOOST_CHECK(Dispatcher::Create(NETWORK, {}).has_value());
    BOOST_CHECK(Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, Role::STAKE, &ml}}).has_value());
    BOOST_CHECK(Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 200, Role::STAKE, &ml},
                                    {Algorithm::ML_DSA_44, 100, Role::STAKE, &ml},
                                    {Algorithm::ECDSA_SECP256K1, 100, Role::OWN, &ec}})
                    .has_value());
    BOOST_CHECK(Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, INT_MAX, Role::OWN | Role::STAKE, &ml}}).has_value());
    BOOST_CHECK(Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, RoleSet{}, &ml}}).has_value());

    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, Role::STAKE, nullptr}}).has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, -1, Role::STAKE, &ml}}).has_value());

    // Two rows of one algorithm at one height, wherever they fall in the order.
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 100, Role::STAKE, &ml},
                                     {Algorithm::ECDSA_SECP256K1, 100, Role::OWN, &ec},
                                     {Algorithm::ML_DSA_44, 100, RoleSet{}, &ml}})
                     .has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, Role::STAKE, &ml}, {Algorithm::ML_DSA_44, 0, Role::STAKE, &ml}})
                     .has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 5, Role::STAKE, &ml},
                                     {Algorithm::ML_DSA_44, 5, Role::STAKE, &ml},
                                     {Algorithm::ML_DSA_44, 9, Role::STAKE, &ml}})
                     .has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 5, Role::STAKE, &ml},
                                     {Algorithm::ML_DSA_44, 9, Role::STAKE, &ml},
                                     {Algorithm::ML_DSA_44, 9, Role::STAKE, &ml}})
                     .has_value());

    // A handler of another algorithm.
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, Role::STAKE, &slh}}).has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, Role::STAKE, &sigscheme::EcdsaSecp256k1Handler()}}).has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &sigscheme::MlDsa44Handler()}}).has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ECDSA_SECP256K1, 0, Role::OWN, &sigscheme::SlhDsaSha2_128sHandler()}})
                     .has_value());

    // An algorithm that is none, even with a handler that says it is that one.
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{NO_ALGORITHM, 0, Role::OWN, &of_no_algorithm}}).has_value());

    // A role that is none.
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, static_cast<Role>(8), &ml}}).has_value());
    BOOST_CHECK(!Dispatcher::Create(NETWORK, {{Algorithm::ML_DSA_44, 0, Role::STAKE | static_cast<Role>(0x80), &ml}}).has_value());

    // The real handlers, each under its own algorithm.
    BOOST_CHECK(Dispatcher::Create(NETWORK, {{Algorithm::ECDSA_SECP256K1, 0, Role::OWN | Role::STAKE, &sigscheme::EcdsaSecp256k1Handler()},
                                    {Algorithm::SLH_DSA_SHA2_128S, 100, Role::OWN, &sigscheme::SlhDsaSha2_128sHandler()},
                                    {Algorithm::ML_DSA_44, 100, Role::STAKE, &sigscheme::MlDsa44Handler()}})
                    .has_value());
}

BOOST_AUTO_TEST_CASE(the_height_selects_the_revision)
{
    const FakeHandler first(Algorithm::ECDSA_SECP256K1, 0xA1, 1);
    const FakeHandler second(Algorithm::ECDSA_SECP256K1, 0xB2, 1);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::ECDSA_SECP256K1, 200, Role::OWN, &second},
                                                  {Algorithm::ECDSA_SECP256K1, 100, Role::OWN, &first}});

    const std::vector<unsigned char> pub = Filled(33, 2);
    const std::vector<unsigned char> made_by_first = Filled(1, 0xA1);
    const std::vector<unsigned char> made_by_second = Filled(1, 0xB2);

    const auto verify = [&](const int height, const std::vector<unsigned char>& sig) {
        return dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, height, SignedKind::TRANSACTION, PAYLOAD, pub, sig);
    };

    // Below its first row an algorithm is not active and nothing of it is valid.
    BOOST_CHECK(!dispatcher.IsActive(Algorithm::ECDSA_SECP256K1, 99));
    BOOST_CHECK(!verify(99, made_by_first));
    BOOST_CHECK(!verify(99, made_by_second));
    BOOST_CHECK(!dispatcher.IsActive(Algorithm::ECDSA_SECP256K1, 0));
    BOOST_CHECK(!dispatcher.IsActive(Algorithm::ECDSA_SECP256K1, -1));
    BOOST_CHECK(!dispatcher.IsActive(Algorithm::ECDSA_SECP256K1, INT_MIN));
    BOOST_CHECK(!verify(-1, made_by_first));

    BOOST_CHECK(dispatcher.IsActive(Algorithm::ECDSA_SECP256K1, 100));
    BOOST_CHECK(verify(100, made_by_first));
    BOOST_CHECK(!verify(100, made_by_second));
    BOOST_CHECK(verify(199, made_by_first));
    BOOST_CHECK(!verify(199, made_by_second));

    // From the second row's height the first handler judges nothing new, and
    // it still judges a block below that height.
    BOOST_CHECK(!verify(200, made_by_first));
    BOOST_CHECK(verify(200, made_by_second));
    BOOST_CHECK(verify(1000000, made_by_second));
    BOOST_CHECK(verify(INT_MAX, made_by_second));
    BOOST_CHECK(verify(150, made_by_first));

    // The height a revision holds from is its row's, at every height the row judges, and an algorithm
    // that is not active has none.
    BOOST_CHECK(!dispatcher.RevisionHeight(Algorithm::ECDSA_SECP256K1, 99).has_value());
    BOOST_CHECK(!dispatcher.RevisionHeight(Algorithm::ECDSA_SECP256K1, INT_MIN).has_value());
    BOOST_CHECK(dispatcher.RevisionHeight(Algorithm::ECDSA_SECP256K1, 100) == 100);
    BOOST_CHECK(dispatcher.RevisionHeight(Algorithm::ECDSA_SECP256K1, 199) == 100);
    BOOST_CHECK(dispatcher.RevisionHeight(Algorithm::ECDSA_SECP256K1, 200) == 200);
    BOOST_CHECK(dispatcher.RevisionHeight(Algorithm::ECDSA_SECP256K1, INT_MAX) == 200);
    BOOST_CHECK(!dispatcher.RevisionHeight(Algorithm::ML_DSA_44, 1000000).has_value());

    // An algorithm with no row is never active.
    BOOST_CHECK(!dispatcher.IsActive(Algorithm::ML_DSA_44, 1000000));
    BOOST_CHECK(!dispatcher.Verify(Algorithm::ML_DSA_44, Role::OWN, 1000000, SignedKind::BLOCK, PAYLOAD, Filled(1312, 0),
                                   Filled(2420, 0xB2)));

    // A row at the largest height is in force there and nowhere below.
    const Dispatcher late = MakeDispatcher({{Algorithm::ECDSA_SECP256K1, INT_MAX, Role::OWN, &first}});
    BOOST_CHECK(!late.IsActive(Algorithm::ECDSA_SECP256K1, INT_MAX - 1));
    BOOST_CHECK(late.IsActive(Algorithm::ECDSA_SECP256K1, INT_MAX));

    // A wrong length is refused before a handler is asked.
    const size_t asked = first.VerifyCalls().size();
    BOOST_CHECK(!dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 150, SignedKind::TRANSACTION, PAYLOAD,
                                   Filled(34, 2), made_by_first));
    BOOST_CHECK(!dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 150, SignedKind::TRANSACTION, PAYLOAD, pub, {}));
    BOOST_CHECK_EQUAL(first.VerifyCalls().size(), asked);

    // The same for a scheme with one length, which the dispatcher itself
    // checks: the fake checks no length.
    const FakeHandler slh(Algorithm::SLH_DSA_SHA2_128S, 0xC3, SLH_FORM.signature_size);
    const Dispatcher hash_based = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &slh}});
    const std::vector<unsigned char> slh_pub = Filled(SLH_FORM.public_key_size, 7);
    const std::vector<unsigned char> slh_sig = Filled(SLH_FORM.signature_size, 0xC3);

    const auto verify_slh = [&](const std::vector<unsigned char>& key, const std::vector<unsigned char>& sig) {
        return hash_based.Verify(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD, key, sig);
    };

    BOOST_CHECK(verify_slh(slh_pub, slh_sig));
    BOOST_CHECK_EQUAL(slh.VerifyCalls().size(), 1U);
    BOOST_CHECK(!verify_slh(Filled(SLH_FORM.public_key_size + 1, 7), slh_sig));
    BOOST_CHECK(!verify_slh(Filled(SLH_FORM.public_key_size - 1, 7), slh_sig));
    BOOST_CHECK(!verify_slh(slh_pub, Filled(SLH_FORM.signature_size + 1, 0xC3)));
    BOOST_CHECK(!verify_slh(slh_pub, Filled(SLH_FORM.signature_size - 1, 0xC3)));
    BOOST_CHECK_EQUAL(slh.VerifyCalls().size(), 1U);
}

BOOST_AUTO_TEST_CASE(roles_follow_the_schedule)
{
    const FakeHandler ec(Algorithm::ECDSA_SECP256K1, 0xA1, 1);
    const FakeHandler slh(Algorithm::SLH_DSA_SHA2_128S, 0xA1, 1);
    const FakeHandler ml(Algorithm::ML_DSA_44, 0xA1, 1);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::ECDSA_SECP256K1, 0, Role::OWN | Role::STAKE, &ec},
                                                  {Algorithm::SLH_DSA_SHA2_128S, 100, Role::OWN, &slh},
                                                  {Algorithm::ML_DSA_44, 100, Role::STAKE | Role::SCRAPER, &ml},
                                                  {Algorithm::ML_DSA_44, 300, RoleSet{}, &ml}});

    BOOST_CHECK(dispatcher.MayServe(Algorithm::ECDSA_SECP256K1, Role::OWN, 0));
    BOOST_CHECK(dispatcher.MayServe(Algorithm::ECDSA_SECP256K1, Role::STAKE, 0));
    BOOST_CHECK(dispatcher.MayServe(Algorithm::ECDSA_SECP256K1, Role::STAKE, 1000000));

    BOOST_CHECK(!dispatcher.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 99));
    BOOST_CHECK(dispatcher.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 100));
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::STAKE, 100));

    BOOST_CHECK(!dispatcher.MayServe(Algorithm::ML_DSA_44, Role::STAKE, 99));
    BOOST_CHECK(dispatcher.MayServe(Algorithm::ML_DSA_44, Role::STAKE, 100));
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::ML_DSA_44, Role::OWN, 100));
    BOOST_CHECK(dispatcher.MayServe(Algorithm::ML_DSA_44, Role::STAKE, 299));

    // A scraper's key is of the algorithm the schedule gives that role, and of no other.
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::ML_DSA_44, Role::SCRAPER, 99));
    BOOST_CHECK(dispatcher.MayServe(Algorithm::ML_DSA_44, Role::SCRAPER, 100));
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::ML_DSA_44, Role::SCRAPER, 300));
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::SLH_DSA_SHA2_128S, Role::SCRAPER, 100));
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::ECDSA_SECP256K1, Role::SCRAPER, 100));

    // A row with no role takes the role away from that height. The algorithm
    // is still active there, under that row's handler.
    BOOST_CHECK(!dispatcher.MayServe(Algorithm::ML_DSA_44, Role::STAKE, 300));
    BOOST_CHECK(dispatcher.IsActive(Algorithm::ML_DSA_44, 300));

    // A value that is not one role is in no set: nothing, two roles at once,
    // a bit that names none.
    for (const int value : {0, 3, 5, 6, 7, 8, 0x80, 0xFF}) {
        BOOST_CHECK(!dispatcher.MayServe(Algorithm::ECDSA_SECP256K1, static_cast<Role>(value), 0));
    }

    BOOST_CHECK(RoleSet(Role::OWN).Has(Role::OWN));
    BOOST_CHECK(!RoleSet(Role::OWN).Has(Role::STAKE));
    BOOST_CHECK((Role::OWN | Role::STAKE).Has(Role::STAKE));
    BOOST_CHECK(!(Role::OWN | Role::STAKE).Has(Role::SCRAPER));
    BOOST_CHECK((Role::STAKE | Role::SCRAPER).Has(Role::SCRAPER));
    BOOST_CHECK(!RoleSet{}.Has(Role::OWN));
    BOOST_CHECK(RoleSet{}.IsValid());
    BOOST_CHECK((Role::OWN | Role::STAKE).IsValid());
    BOOST_CHECK((Role::OWN | Role::STAKE | Role::SCRAPER).IsValid());
    BOOST_CHECK(!RoleSet(static_cast<Role>(8)).IsValid());
}

BOOST_AUTO_TEST_CASE(a_signature_is_judged_and_made_for_a_role)
{
    const FakeHandler ml(Algorithm::ML_DSA_44, 0xB2, ML_FORM.signature_size);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::ML_DSA_44, 100, Role::STAKE, &ml},
                                                  {Algorithm::ML_DSA_44, 300, RoleSet{}, &ml}});

    const std::vector<unsigned char> pub = Filled(ML_FORM.public_key_size, 7);
    const std::vector<unsigned char> good = Filled(ML_FORM.signature_size, 0xB2);

    const auto verify = [&](const Role role, const int height) {
        return dispatcher.Verify(Algorithm::ML_DSA_44, role, height, SignedKind::BLOCK, PAYLOAD, pub, good);
    };

    BOOST_CHECK(verify(Role::STAKE, 100));
    BOOST_CHECK(verify(Role::STAKE, 299));
    BOOST_CHECK_EQUAL(ml.VerifyCalls().size(), 2U);

    // A staking key owns nothing, and from the height where the role is taken
    // away a new signature of the key is not accepted. Neither reaches the
    // handler. A block below that height is still judged at its own height.
    BOOST_CHECK(!verify(Role::OWN, 100));
    BOOST_CHECK(!verify(Role::STAKE, 300));
    BOOST_CHECK(!verify(Role::STAKE, 1000000));
    BOOST_CHECK(!verify(static_cast<Role>(0), 100));
    BOOST_CHECK(!verify(static_cast<Role>(3), 100));
    BOOST_CHECK_EQUAL(ml.VerifyCalls().size(), 2U);
    BOOST_CHECK(verify(Role::STAKE, 299));

    const SecretBytes secret(ML_FORM.secret_key_size, 0x5a);
    const SecretBytes short_secret(ML_FORM.secret_key_size - 1, 0x5a);

    const auto sign = [&](const Role role, const int height, const SecretBytes& key) {
        std::vector<unsigned char> sig = Filled(3, 0xEE);
        const SignResult result = dispatcher.Sign(Algorithm::ML_DSA_44, role, height, SignedKind::BLOCK, PAYLOAD, key, pub, sig);
        BOOST_CHECK_EQUAL(sig.empty(), result != SignResult::OK);
        return result;
    };

    BOOST_CHECK(sign(Role::OWN, 100, secret) == SignResult::NOT_PERMITTED);
    BOOST_CHECK(sign(Role::STAKE, 300, secret) == SignResult::NOT_PERMITTED);
    BOOST_CHECK(sign(static_cast<Role>(3), 100, secret) == SignResult::NOT_PERMITTED);
    BOOST_CHECK(sign(Role::STAKE, 99, secret) == SignResult::NOT_ACTIVE);

    // Which refusal comes first: not active, then not permitted, then a bad
    // input.
    BOOST_CHECK(sign(Role::OWN, 99, short_secret) == SignResult::NOT_ACTIVE);
    BOOST_CHECK(sign(Role::OWN, 100, short_secret) == SignResult::NOT_PERMITTED);
    BOOST_CHECK(sign(Role::STAKE, 100, short_secret) == SignResult::BAD_INPUT);

    BOOST_CHECK(ml.SignCalls().empty());
    BOOST_CHECK(sign(Role::STAKE, 100, secret) == SignResult::OK);
    BOOST_CHECK_EQUAL(ml.SignCalls().size(), 1U);

    // A scraper's manifest is judged and signed for the scraper's role, which
    // this schedule gives no algorithm and the next one gives the lattice one.
    BOOST_CHECK(!dispatcher.Verify(Algorithm::ML_DSA_44, Role::SCRAPER, 100, SignedKind::SCRAPER_MANIFEST, PAYLOAD, pub, good));

    const Dispatcher with_scrapers = MakeDispatcher({{Algorithm::ML_DSA_44, 100, Role::STAKE | Role::SCRAPER, &ml}});
    std::vector<unsigned char> manifest_sig;

    BOOST_CHECK(with_scrapers.Verify(Algorithm::ML_DSA_44, Role::SCRAPER, 100, SignedKind::SCRAPER_MANIFEST, PAYLOAD, pub, good));
    BOOST_CHECK(with_scrapers.Sign(Algorithm::ML_DSA_44, Role::SCRAPER, 100, SignedKind::SCRAPER_MANIFEST, PAYLOAD, secret, pub,
                                   manifest_sig)
                == SignResult::OK);
    BOOST_CHECK(ml.SignCalls().back().kind == SignedKind::SCRAPER_MANIFEST);
    BOOST_CHECK(ml.VerifyCalls().back().kind == SignedKind::SCRAPER_MANIFEST);
}

BOOST_AUTO_TEST_CASE(a_seed_makes_a_key_pair_of_the_algorithms_form)
{
    // No schedule is needed, and the same seed makes the same key pair.
    for (const Algorithm algorithm : {Algorithm::ECDSA_SECP256K1, Algorithm::SLH_DSA_SHA2_128S, Algorithm::ML_DSA_44}) {
        const sigscheme::Form& form = sigscheme::GetForm(algorithm);

        SecretBytes secret, again;
        std::vector<unsigned char> pub, pub_again;
        BOOST_REQUIRE(sigscheme::MakeKey(algorithm, Filled(form.seed_size, 0x11), secret, pub));
        BOOST_REQUIRE(sigscheme::MakeKey(algorithm, Filled(form.seed_size, 0x11), again, pub_again));

        BOOST_CHECK_EQUAL(secret.size(), form.secret_key_size);
        BOOST_CHECK(sigscheme::CheckPublicKeySize(algorithm, pub.size()));
        BOOST_CHECK(secret == again);
        BOOST_CHECK(pub == pub_again);

        SecretBytes other;
        std::vector<unsigned char> other_pub;
        BOOST_REQUIRE(sigscheme::MakeKey(algorithm, Filled(form.seed_size, 0x12), other, other_pub));
        BOOST_CHECK(pub != other_pub);

        // A seed of another length makes nothing and leaves nothing behind.
        for (const size_t size : {size_t{0}, form.seed_size - 1, form.seed_size + 1}) {
            BOOST_CHECK(!sigscheme::MakeKey(algorithm, Filled(size, 0x11), other, other_pub));
            BOOST_CHECK(other.empty());
            BOOST_CHECK(other_pub.empty());

            other.assign(5, 0xEE);
            other_pub.assign(5, 0xEE);
        }
    }

    SecretBytes secret(5, 0xEE);
    std::vector<unsigned char> pub(5, 0xEE);
    BOOST_CHECK(!sigscheme::MakeKey(NO_ALGORITHM, Filled(32, 0x11), secret, pub));
    BOOST_CHECK(secret.empty());
    BOOST_CHECK(pub.empty());

    // The elliptic-curve seed is the private key, so it must be one: not zero
    // and below the order of the curve.
    const std::string order = "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141";
    const std::string order_less_one = "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364140";

    BOOST_CHECK(!sigscheme::MakeKey(Algorithm::ECDSA_SECP256K1, Filled(32, 0x00), secret, pub));
    BOOST_CHECK(!sigscheme::MakeKey(Algorithm::ECDSA_SECP256K1, Filled(32, 0xFF), secret, pub));
    BOOST_CHECK(!sigscheme::MakeKey(Algorithm::ECDSA_SECP256K1, ParseHex(order), secret, pub));
    BOOST_CHECK(secret.empty());
    BOOST_CHECK(pub.empty());
    BOOST_CHECK(sigscheme::MakeKey(Algorithm::ECDSA_SECP256K1, ParseHex(order_less_one), secret, pub));
    BOOST_CHECK(Plain(secret) == ParseHex(order_less_one));
    BOOST_CHECK_EQUAL(pub.size(), 33U);
}

BOOST_AUTO_TEST_CASE(ecdsa_is_the_key_class_unchanged)
{
    const Dispatcher dispatcher = MakeDispatcher(
        {{Algorithm::ECDSA_SECP256K1, 0, Role::OWN | Role::STAKE, &sigscheme::EcdsaSecp256k1Handler()}});

    const std::vector<unsigned char> seed = Filled(32, 0x11);
    const uint256 digest = uint256S("0x4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b");
    const std::vector<unsigned char> payload(digest.begin(), digest.end());

    CKey key, key_uncompressed, other_key;
    key.Set(seed.begin(), seed.end(), true);
    key_uncompressed.Set(seed.begin(), seed.end(), false);
    other_key.MakeNewKey(true);
    BOOST_REQUIRE(key.IsValid());
    BOOST_REQUIRE(key_uncompressed.IsValid());
    const CPubKey pubkey = key.GetPubKey();
    const CPubKey pubkey_uncompressed = key_uncompressed.GetPubKey();
    const CPubKey other_pubkey = other_key.GetPubKey();

    SecretBytes secret;
    std::vector<unsigned char> pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ECDSA_SECP256K1, seed, secret, pub));
    BOOST_CHECK(pub == std::vector<unsigned char>(pubkey.begin(), pubkey.end()));
    BOOST_CHECK(Plain(secret) == seed);

    const auto sign = [&](const std::vector<unsigned char>& what, const SecretBytes& with,
                          const std::vector<unsigned char>& held, std::vector<unsigned char>& sig) {
        return dispatcher.Sign(Algorithm::ECDSA_SECP256K1, Role::OWN, 1, SignedKind::TRANSACTION, what, with, held, sig);
    };

    const auto verify = [&](const std::vector<unsigned char>& what, const std::vector<unsigned char>& with,
                            const std::vector<unsigned char>& sig) {
        return dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 1, SignedKind::TRANSACTION, what, with, sig);
    };

    // The dispatcher's signature is one the key class accepts, and the key
    // class's own signature is one the dispatcher accepts.
    std::vector<unsigned char> sig = Filled(100, 0xEE);
    BOOST_REQUIRE(sign(payload, secret, pub, sig) == SignResult::OK);
    BOOST_CHECK(pubkey.Verify(digest, sig));

    std::vector<unsigned char> sig_of_key_class;
    BOOST_REQUIRE(key.Sign(digest, sig_of_key_class));
    BOOST_CHECK(sig == sig_of_key_class);
    BOOST_CHECK(verify(payload, pub, sig_of_key_class));

    // The handler signs the digest it is given and adds no tag, so the kind changes nothing here.
    BOOST_CHECK(dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::STAKE, 1, SignedKind::BLOCK, payload, pub, sig));
    BOOST_CHECK(dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 1, SignedKind::BEACON, payload, pub, sig));

    // But not a signed message, which this scheme makes compact and
    // recoverable, in the key class alone.
    BOOST_CHECK(!dispatcher.Verify(Algorithm::ECDSA_SECP256K1, Role::OWN, 1, SignedKind::SIGNED_MESSAGE, payload, pub, sig));

    std::vector<unsigned char> other_payload = payload;
    other_payload[0] ^= 1;
    BOOST_CHECK(!verify(other_payload, pub, sig));

    // What is signed is a 32-byte digest and nothing else. The signed digest
    // with a byte after it, or with its last byte gone, is not the digest.
    std::vector<unsigned char> longer(payload.size() + 1, 0);
    std::copy(payload.begin(), payload.end(), longer.begin());
    const std::vector<unsigned char> shorter(payload.begin(), payload.end() - 1);

    BOOST_CHECK(!verify(longer, pub, sig));
    BOOST_CHECK(!verify(shorter, pub, sig));
    BOOST_CHECK(!verify({}, pub, sig));

    std::vector<unsigned char> unused = Filled(3, 0xEE);
    BOOST_CHECK(sign(longer, secret, pub, unused) == SignResult::SIGN_FAILED);
    BOOST_CHECK(unused.empty());
    BOOST_CHECK(sign(shorter, secret, pub, unused) == SignResult::SIGN_FAILED);
    BOOST_CHECK(sign(PAYLOAD, secret, pub, unused) == SignResult::SIGN_FAILED);
    BOOST_CHECK(unused.empty());

    // Either encoding of the public key is a key of this scheme, as today.
    const std::vector<unsigned char> pub_uncompressed(pubkey_uncompressed.begin(), pubkey_uncompressed.end());
    BOOST_REQUIRE_EQUAL(pub_uncompressed.size(), 65U);
    BOOST_CHECK(verify(payload, pub_uncompressed, sig));
    BOOST_CHECK(sign(payload, secret, pub_uncompressed, unused) == SignResult::OK);
    BOOST_CHECK(unused == sig);

    // Bytes of a key's length that are no key.
    BOOST_CHECK(!verify(payload, Filled(33, 0x05), sig));
    BOOST_CHECK(!verify(payload, Filled(65, 0x05), sig));
    BOOST_CHECK(sign(payload, secret, Filled(33, 0x05), unused) == SignResult::DOES_NOT_VERIFY);
    BOOST_CHECK(unused.empty());

    // Another key in hand: nothing is released.
    const std::vector<unsigned char> other_pub(other_pubkey.begin(), other_pubkey.end());
    BOOST_CHECK(!verify(payload, other_pub, sig));
    BOOST_CHECK(sign(payload, secret, other_pub, unused) == SignResult::DOES_NOT_VERIFY);
    BOOST_CHECK(unused.empty());

    // A secret of the wrong length, and bytes of the right length that are no
    // private key.
    BOOST_CHECK(sign(payload, SecretBytes(31, 0x11), pub, unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(sign(payload, SecretBytes(33, 0x11), pub, unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(sign(payload, secret, Filled(34, 2), unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(sign(payload, SecretBytes(32, 0x00), pub, unused) == SignResult::SIGN_FAILED);
    BOOST_CHECK(sign(payload, SecretBytes(32, 0xFF), pub, unused) == SignResult::SIGN_FAILED);
    BOOST_CHECK(unused.empty());

    // The handler asked directly: what its output held before is gone
    // whenever nothing is signed.
    const sigscheme::IHandler& handler = sigscheme::EcdsaSecp256k1Handler();

    UnreleasedBytes of_handler(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::TRANSACTION, NETWORK, longer, secret, {}, of_handler));
    BOOST_CHECK(of_handler.empty());

    of_handler.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::TRANSACTION, NETWORK, payload, secret, Filled(1, 0x04), of_handler));
    BOOST_CHECK(of_handler.empty());

    of_handler.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::TRANSACTION, NETWORK, payload, SecretBytes(32, 0x00), {}, of_handler));
    BOOST_CHECK(of_handler.empty());

    of_handler.assign(3, 0xEE);
    BOOST_REQUIRE(handler.Sign(SignedKind::TRANSACTION, NETWORK, payload, secret, {}, of_handler));
    BOOST_CHECK(Plain(of_handler) == sig);
}

BOOST_AUTO_TEST_CASE(slhdsa_signs_the_tag_then_the_payload)
{
    const sigscheme::IHandler& handler = sigscheme::SlhDsaSha2_128sHandler();
    const std::vector<unsigned char> seed = SlhDsaSeed();
    const std::vector<unsigned char> random = Filled(pqsig::SLH_DSA_RANDOMIZER_SIZE, 0x04);

    BOOST_CHECK(handler.GetAlgorithm() == Algorithm::SLH_DSA_SHA2_128S);

    SecretBytes secret;
    std::vector<unsigned char> pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::SLH_DSA_SHA2_128S, seed, secret, pub));

    // The same key pair as the library makes from the three seeds.
    pqsig::KeyPair of_library;
    BOOST_REQUIRE(pqsig::SlhDsaKeyGen(seed.data(), seed.data() + 16, seed.data() + 32, of_library));
    BOOST_CHECK(pub == of_library.pub);
    BOOST_CHECK(Plain(secret) == of_library.secret);

    // The handler's signature is the standard's own signature, with an empty
    // context string, over the tag followed by the payload.
    UnreleasedBytes sig;
    std::vector<unsigned char> of_library_sig;
    BOOST_REQUIRE(handler.Sign(SignedKind::TRANSACTION, NETWORK, PAYLOAD, secret, random, sig));

    const std::vector<unsigned char> message = Tagged(SignedKind::TRANSACTION, PAYLOAD);
    BOOST_REQUIRE(pqsig::SlhDsaSign(of_library.secret, message.data(), message.size(), random.data(), of_library_sig));
    BOOST_CHECK(Plain(sig) == of_library_sig);
    BOOST_CHECK(pqsig::SlhDsaVerify(pub, message.data(), message.size(), sig));

    BOOST_CHECK(handler.Verify(SignedKind::TRANSACTION, NETWORK, PAYLOAD, pub, sig));
    BOOST_CHECK(!handler.Verify(SignedKind::TRANSACTION, OTHER_NETWORK, PAYLOAD, pub, sig));

    // A signature over one kind of thing is not a signature over another, and
    // not one over the tag and the payload as a payload of no kind.
    for (const SignedKind kind : sigscheme::ALL_SIGNED_KINDS) {
        if (kind != SignedKind::TRANSACTION) {
            BOOST_CHECK(!handler.Verify(kind, NETWORK, PAYLOAD, pub, sig));
        }
    }

    BOOST_CHECK(!handler.Verify(NO_KIND, NETWORK, message, pub, sig));

    // A random value of the wrong length is refused. What the output held
    // before is gone whenever nothing is signed.
    UnreleasedBytes unused(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::TRANSACTION, NETWORK, PAYLOAD, secret, Filled(15, 0x04), unused));
    BOOST_CHECK(unused.empty());

    unused.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::TRANSACTION, NETWORK, PAYLOAD, secret, {}, unused));
    BOOST_CHECK(unused.empty());

    unused.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(NO_KIND, NETWORK, PAYLOAD, secret, random, unused));
    BOOST_CHECK(unused.empty());

    // A secret of the wrong length signs nothing.
    unused.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::TRANSACTION, NETWORK, PAYLOAD, Filled(secret.size() - 1, 0x5a), random, unused));
    BOOST_CHECK(unused.empty());

    // A payload of no bytes is a payload: the tag alone is signed.
    UnreleasedBytes of_nothing;
    BOOST_REQUIRE(handler.Sign(SignedKind::SIGNED_MESSAGE, NETWORK, {}, secret, random, of_nothing));
    BOOST_CHECK(handler.Verify(SignedKind::SIGNED_MESSAGE, NETWORK, {}, pub, of_nothing));
    BOOST_CHECK(!handler.Verify(SignedKind::BLOCK, NETWORK, {}, pub, of_nothing));

    const std::vector<unsigned char> tag_alone = ExpectedTag(NETWORK, SignedKind::SIGNED_MESSAGE);
    BOOST_CHECK(pqsig::SlhDsaVerify(pub, tag_alone.data(), tag_alone.size(), of_nothing));
}

BOOST_AUTO_TEST_CASE(mldsa_signs_the_tag_then_the_payload)
{
    const sigscheme::IHandler& handler = sigscheme::MlDsa44Handler();
    const std::vector<unsigned char> seed = Filled(pqsig::ML_DSA_SEED_SIZE, 0x01);
    const std::vector<unsigned char> random = Filled(pqsig::ML_DSA_RANDOMIZER_SIZE, 0x04);

    BOOST_CHECK(handler.GetAlgorithm() == Algorithm::ML_DSA_44);
    BOOST_CHECK(sigscheme::EcdsaSecp256k1Handler().GetAlgorithm() == Algorithm::ECDSA_SECP256K1);

    SecretBytes secret;
    std::vector<unsigned char> pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ML_DSA_44, seed, secret, pub));

    pqsig::KeyPair of_library;
    BOOST_REQUIRE(pqsig::MlDsaKeyGen(seed.data(), of_library));
    BOOST_CHECK(pub == of_library.pub);
    BOOST_CHECK(Plain(secret) == of_library.secret);

    UnreleasedBytes sig;
    std::vector<unsigned char> of_library_sig;
    BOOST_REQUIRE(handler.Sign(SignedKind::BLOCK, NETWORK, PAYLOAD, secret, random, sig));

    const std::vector<unsigned char> message = Tagged(SignedKind::BLOCK, PAYLOAD);
    BOOST_REQUIRE(pqsig::MlDsaSign(of_library.secret, message.data(), message.size(), random.data(), of_library_sig));
    BOOST_CHECK(Plain(sig) == of_library_sig);
    BOOST_CHECK(pqsig::MlDsaVerify(pub, message.data(), message.size(), sig));

    BOOST_CHECK(handler.Verify(SignedKind::BLOCK, NETWORK, PAYLOAD, pub, sig));
    BOOST_CHECK(!handler.Verify(SignedKind::BLOCK, OTHER_NETWORK, PAYLOAD, pub, sig));

    for (const SignedKind kind : sigscheme::ALL_SIGNED_KINDS) {
        if (kind != SignedKind::BLOCK) {
            BOOST_CHECK(!handler.Verify(kind, NETWORK, PAYLOAD, pub, sig));
        }
    }

    BOOST_CHECK(!handler.Verify(NO_KIND, NETWORK, message, pub, sig));

    UnreleasedBytes unused(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::BLOCK, NETWORK, PAYLOAD, secret, Filled(31, 0x04), unused));
    BOOST_CHECK(unused.empty());

    unused.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::BLOCK, NETWORK, PAYLOAD, secret, Filled(33, 0x04), unused));
    BOOST_CHECK(unused.empty());

    unused.assign(3, 0xEE);
    BOOST_CHECK(!handler.Sign(SignedKind::BLOCK, NETWORK, PAYLOAD, Filled(secret.size() - 1, 0x5a), random, unused));
    BOOST_CHECK(unused.empty());

    UnreleasedBytes of_nothing;
    BOOST_REQUIRE(handler.Sign(SignedKind::SIGNED_MESSAGE, NETWORK, {}, secret, random, of_nothing));
    BOOST_CHECK(handler.Verify(SignedKind::SIGNED_MESSAGE, NETWORK, {}, pub, of_nothing));
    BOOST_CHECK(!handler.Verify(SignedKind::BLOCK, NETWORK, {}, pub, of_nothing));
}

BOOST_AUTO_TEST_CASE(a_guarded_signing_releases_what_verifies)
{
    const Dispatcher dispatcher = MakeDispatcher(
        {{Algorithm::SLH_DSA_SHA2_128S, 100, Role::OWN, &sigscheme::SlhDsaSha2_128sHandler()}});

    SecretBytes secret, other_secret;
    std::vector<unsigned char> pub, other_pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::SLH_DSA_SHA2_128S, SlhDsaSeed(), secret, pub));
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::SLH_DSA_SHA2_128S, Filled(48, 0x55), other_secret, other_pub));

    const auto sign = [&](const int height, const SignedKind kind, const SecretBytes& with,
                          const std::vector<unsigned char>& held, std::vector<unsigned char>& sig) {
        return dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, height, kind, PAYLOAD, with, held, sig);
    };

    const auto verify = [&](const SignedKind kind, const std::vector<unsigned char>& sig) {
        return dispatcher.Verify(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 100, kind, PAYLOAD, pub, sig);
    };

    // What was in the output before is replaced, not added to.
    std::vector<unsigned char> first = Filled(9000, 0xEE);
    std::vector<unsigned char> second = Filled(3, 0xEE);
    BOOST_REQUIRE(sign(100, SignedKind::TRANSACTION, secret, pub, first) == SignResult::OK);
    BOOST_REQUIRE(sign(100, SignedKind::SIGNED_MESSAGE, secret, pub, second) == SignResult::OK);
    BOOST_CHECK_EQUAL(first.size(), SLH_FORM.signature_size);
    BOOST_CHECK_EQUAL(second.size(), SLH_FORM.signature_size);

    // Each verifies as the kind it was signed for and as no other: the kind
    // given to the dispatcher is the kind both workers signed.
    BOOST_CHECK(verify(SignedKind::TRANSACTION, first));
    BOOST_CHECK(verify(SignedKind::SIGNED_MESSAGE, second));
    BOOST_CHECK(!verify(SignedKind::SIGNED_MESSAGE, first));
    BOOST_CHECK(!verify(SignedKind::TRANSACTION, second));

    // The signature is checked against the public key the caller holds. With
    // the key of another address in hand nothing is released, and what the
    // output held before is gone.
    std::vector<unsigned char> unused = Filled(3, 0xEE);
    BOOST_CHECK(sign(100, SignedKind::TRANSACTION, secret, other_pub, unused) == SignResult::DOES_NOT_VERIFY);
    BOOST_CHECK(unused.empty());

    unused = Filled(3, 0xEE);
    BOOST_CHECK(sign(99, SignedKind::TRANSACTION, secret, pub, unused) == SignResult::NOT_ACTIVE);
    BOOST_CHECK(unused.empty());

    // A secret key one byte short and one byte long, and a public key of the
    // wrong length.
    unused = Filled(3, 0xEE);
    BOOST_CHECK(sign(100, SignedKind::TRANSACTION, SecretBytes(secret.begin(), secret.end() - 1), pub, unused)
                == SignResult::BAD_INPUT);
    BOOST_CHECK(unused.empty());

    SecretBytes longer = secret;
    longer.push_back(0);
    BOOST_CHECK(sign(100, SignedKind::TRANSACTION, longer, pub, unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(sign(100, SignedKind::TRANSACTION, secret, Filled(31, 0), unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(sign(100, SignedKind::TRANSACTION, secret, Filled(33, 0), unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(unused.empty());
}

BOOST_AUTO_TEST_CASE(the_guard_gives_each_worker_its_own_copies)
{
    const FakeHandler fake(Algorithm::SLH_DSA_SHA2_128S, 0xA1, SLH_FORM.signature_size);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &fake}});

    const SecretBytes secret(SLH_FORM.secret_key_size, 0x5a);
    const std::vector<unsigned char> pub = Filled(SLH_FORM.public_key_size, 0x33);

    std::vector<unsigned char> sig = Filled(3, 0xEE);
    BOOST_REQUIRE(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::SIGNED_MESSAGE, PAYLOAD, secret,
                                  pub, sig)
                  == SignResult::OK);
    BOOST_CHECK(sig == Filled(SLH_FORM.signature_size, 0xA1));

    const std::vector<SignCall> calls = fake.SignCalls();
    BOOST_REQUIRE_EQUAL(calls.size(), 2U);

    // Two workers, neither of them the caller. (If the system cannot start a
    // thread the worker runs on the caller's, and these three fail.)
    BOOST_CHECK(calls[0].thread != calls[1].thread);
    BOOST_CHECK(calls[0].thread != std::this_thread::get_id());
    BOOST_CHECK(calls[1].thread != std::this_thread::get_id());

    // Each was given the same bytes and the caller's kind, in memory of its
    // own.
    for (const SignCall& call : calls) {
        BOOST_CHECK(call.kind == SignedKind::SIGNED_MESSAGE);
        BOOST_CHECK(call.payload == PAYLOAD);
        BOOST_CHECK(call.secret == Plain(secret));
        BOOST_CHECK_EQUAL(call.random.size(), SLH_FORM.random_size);
        BOOST_CHECK(call.payload_at != reinterpret_cast<uintptr_t>(PAYLOAD.data()));
        BOOST_CHECK(call.secret_at != reinterpret_cast<uintptr_t>(secret.data()));
    }

    BOOST_CHECK(calls[0].payload_at != calls[1].payload_at);
    BOOST_CHECK(calls[0].secret_at != calls[1].secret_at);
    BOOST_CHECK(calls[0].random_at != calls[1].random_at);

    // One random value for both.
    BOOST_CHECK(calls[0].random == calls[1].random);

    // Verified once, with the caller's kind, payload and public key.
    const std::vector<VerifyCall> verified = fake.VerifyCalls();
    BOOST_REQUIRE_EQUAL(verified.size(), 1U);
    BOOST_CHECK(verified[0].kind == SignedKind::SIGNED_MESSAGE);
    BOOST_CHECK(verified[0].payload == PAYLOAD);
    BOOST_CHECK(verified[0].pub == pub);
    BOOST_CHECK(verified[0].sig == sig);

    // The random value was drawn: a second signing has another.
    BOOST_REQUIRE(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::SIGNED_MESSAGE, PAYLOAD, secret,
                                  pub, sig)
                  == SignResult::OK);
    const std::vector<SignCall> later = fake.SignCalls();
    BOOST_REQUIRE_EQUAL(later.size(), 4U);
    BOOST_CHECK(later[2].random == later[3].random);
    BOOST_CHECK(later[2].random != later[0].random);
    BOOST_CHECK_EQUAL(fake.VerifyCalls().size(), 2U);
}

BOOST_AUTO_TEST_CASE(the_guard_runs_its_workers_at_the_same_time)
{
    // Each worker waits inside Sign until the other is inside it too. If one
    // ran only after the other had finished, the first would wait out its
    // time and fail. (So would both if the system could start no thread at
    // all, where the two do run one after the other.)
    std::atomic<int> inside{0};

    const SignHook wait_for_the_other = [&inside](size_t, UnreleasedBytes&) {
        ++inside;

        const int64_t give_up = GetTimeMillis() + 20 * 1000;

        while (inside.load() < 2 && GetTimeMillis() < give_up) {
            UninterruptibleSleep(std::chrono::milliseconds{1});
        }

        return inside.load() >= 2;
    };

    const FakeHandler fake(Algorithm::SLH_DSA_SHA2_128S, 0xA1, SLH_FORM.signature_size, wait_for_the_other);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &fake}});

    std::vector<unsigned char> sig;
    BOOST_CHECK(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD,
                                SecretBytes(SLH_FORM.secret_key_size, 0x5a), Filled(SLH_FORM.public_key_size, 0x33), sig)
                == SignResult::OK);
    BOOST_CHECK_EQUAL(inside.load(), 2);
}

BOOST_AUTO_TEST_CASE(the_guard_releases_nothing_when_the_workers_disagree)
{
    const size_t size = SLH_FORM.signature_size;

    // One of the two computations gives other bytes: at the start, in the
    // middle, at the end, or one byte fewer or more. Which worker makes the
    // first call does not matter.
    const std::vector<SignHook> faults = {
        [](size_t call, UnreleasedBytes& sig) { if (call == 1) { sig[0] ^= 1; } return true; },
        [size](size_t call, UnreleasedBytes& sig) { if (call == 2) { sig[size / 2] ^= 0x80; } return true; },
        [size](size_t call, UnreleasedBytes& sig) { if (call == 1) { sig[size - 1] ^= 1; } return true; },
        [](size_t call, UnreleasedBytes& sig) { if (call == 2) { sig.pop_back(); } return true; },
        [](size_t call, UnreleasedBytes& sig) { if (call == 1) { sig.push_back(0xA1); } return true; },
    };

    for (size_t i = 0; i < faults.size(); ++i) {
        const FakeHandler faulty(Algorithm::SLH_DSA_SHA2_128S, 0xA1, size, faults[i]);
        const Dispatcher dispatcher = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &faulty}});

        std::vector<unsigned char> sig = Filled(3, 0xEE);
        BOOST_CHECK_MESSAGE(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD,
                                            SecretBytes(SLH_FORM.secret_key_size, 0x5a),
                                            Filled(SLH_FORM.public_key_size, 0x33), sig)
                                == SignResult::WORKERS_DISAGREE,
                            "fault " << i);
        BOOST_CHECK(sig.empty());
        BOOST_CHECK_EQUAL(faulty.SignCalls().size(), 2U);

        // The comparison comes first. A result that is not released is not
        // verified either.
        BOOST_CHECK(faulty.VerifyCalls().empty());
    }
}

BOOST_AUTO_TEST_CASE(the_guard_releases_nothing_when_a_worker_fails)
{
    // Both computations fail, only one fails, or one throws. The other's
    // output, good or not, is not released and not verified.
    const std::vector<SignHook> failures = {
        [](size_t, UnreleasedBytes&) { return false; },
        [](size_t call, UnreleasedBytes&) { return call != 1; },
        [](size_t call, UnreleasedBytes&) { return call != 2; },
        [](size_t call, UnreleasedBytes&) -> bool {
            if (call == 1) {
                throw std::runtime_error("a worker's computation threw");
            }
            return true;
        },
        [](size_t, UnreleasedBytes&) -> bool { throw std::bad_alloc(); },
    };

    for (size_t i = 0; i < failures.size(); ++i) {
        const FakeHandler failing(Algorithm::SLH_DSA_SHA2_128S, 0xA1, SLH_FORM.signature_size, failures[i]);
        const Dispatcher dispatcher = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &failing}});

        std::vector<unsigned char> sig = Filled(3, 0xEE);
        BOOST_CHECK_MESSAGE(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD,
                                            SecretBytes(SLH_FORM.secret_key_size, 0x5a),
                                            Filled(SLH_FORM.public_key_size, 0x33), sig)
                                == SignResult::SIGN_FAILED,
                            "failure " << i);
        BOOST_CHECK(sig.empty());
        BOOST_CHECK_EQUAL(failing.SignCalls().size(), 2U);
        BOOST_CHECK(failing.VerifyCalls().empty());
    }
}

BOOST_AUTO_TEST_CASE(the_guard_releases_nothing_that_does_not_verify)
{
    const FakeHandler unverifiable(Algorithm::SLH_DSA_SHA2_128S, 0xA1, SLH_FORM.signature_size, {}, /* verifies */ false);
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &unverifiable}});

    std::vector<unsigned char> sig = Filled(3, 0xEE);
    BOOST_CHECK(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD,
                                SecretBytes(SLH_FORM.secret_key_size, 0x5a), Filled(SLH_FORM.public_key_size, 0x33), sig)
                == SignResult::DOES_NOT_VERIFY);
    BOOST_CHECK(sig.empty());
    BOOST_CHECK_EQUAL(unverifiable.VerifyCalls().size(), 1U);

    // A signature of the wrong length is refused without asking the handler.
    for (const size_t size : {SLH_FORM.signature_size - 1, SLH_FORM.signature_size + 1, size_t{0}}) {
        const FakeHandler wrong_length(Algorithm::SLH_DSA_SHA2_128S, 0xA1, size);
        const Dispatcher other = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &wrong_length}});

        sig = Filled(3, 0xEE);
        BOOST_CHECK(other.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD,
                               SecretBytes(SLH_FORM.secret_key_size, 0x5a), Filled(SLH_FORM.public_key_size, 0x33), sig)
                    == SignResult::DOES_NOT_VERIFY);
        BOOST_CHECK(sig.empty());
        BOOST_CHECK(wrong_length.VerifyCalls().empty());
    }
}

BOOST_AUTO_TEST_CASE(a_scheme_without_the_guard_signs_once)
{
    const FakeHandler fake(Algorithm::ML_DSA_44, 0xA1, ML_FORM.signature_size);
    const Dispatcher counting = MakeDispatcher({{Algorithm::ML_DSA_44, 0, Role::STAKE, &fake}});

    const SecretBytes fake_secret(ML_FORM.secret_key_size, 0x5a);
    const std::vector<unsigned char> fake_pub = Filled(ML_FORM.public_key_size, 0x33);

    std::vector<unsigned char> sig = Filled(3, 0xEE);
    BOOST_REQUIRE(counting.Sign(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, fake_secret, fake_pub, sig)
                  == SignResult::OK);
    BOOST_CHECK(sig == Filled(ML_FORM.signature_size, 0xA1));

    std::vector<SignCall> calls = fake.SignCalls();
    BOOST_REQUIRE_EQUAL(calls.size(), 1U);
    BOOST_CHECK(calls[0].thread == std::this_thread::get_id());
    BOOST_CHECK(calls[0].kind == SignedKind::BLOCK);
    BOOST_CHECK(calls[0].payload == PAYLOAD);
    BOOST_CHECK(calls[0].secret == Plain(fake_secret));
    BOOST_CHECK_EQUAL(calls[0].random.size(), ML_FORM.random_size);
    BOOST_CHECK_EQUAL(fake.VerifyCalls().size(), 1U);

    // The whole random value is drawn each time: over eight signings every
    // one of its bytes takes more than one value.
    for (int i = 0; i < 7; ++i) {
        BOOST_REQUIRE(counting.Sign(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, fake_secret, fake_pub, sig)
                      == SignResult::OK);
    }

    calls = fake.SignCalls();
    BOOST_REQUIRE_EQUAL(calls.size(), 8U);

    for (size_t position = 0; position < ML_FORM.random_size; ++position) {
        std::set<unsigned char> seen;

        for (const SignCall& call : calls) {
            seen.insert(call.random[position]);
        }

        BOOST_CHECK_MESSAGE(seen.size() > 1, "byte " << position << " of the random value never changed");
    }

    // A handler that fails, and a signature that does not verify.
    const FakeHandler failing(Algorithm::ML_DSA_44, 0xA1, ML_FORM.signature_size,
                              [](size_t, UnreleasedBytes&) { return false; });
    const Dispatcher failing_dispatcher = MakeDispatcher({{Algorithm::ML_DSA_44, 0, Role::STAKE, &failing}});

    sig = Filled(3, 0xEE);
    BOOST_CHECK(failing_dispatcher.Sign(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, fake_secret,
                                        fake_pub, sig)
                == SignResult::SIGN_FAILED);
    BOOST_CHECK(sig.empty());
    BOOST_CHECK(failing.VerifyCalls().empty());

    // And with the real handler.
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::ML_DSA_44, 0, Role::STAKE, &sigscheme::MlDsa44Handler()}});

    SecretBytes secret, other_secret;
    std::vector<unsigned char> pub, other_pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ML_DSA_44, Filled(32, 0x01), secret, pub));
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::ML_DSA_44, Filled(32, 0x02), other_secret, other_pub));

    const auto sign = [&](const SecretBytes& with, const std::vector<unsigned char>& held, std::vector<unsigned char>& out) {
        return dispatcher.Sign(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, with, held, out);
    };

    const auto verify = [&](const std::vector<unsigned char>& with, const std::vector<unsigned char>& what) {
        return dispatcher.Verify(Algorithm::ML_DSA_44, Role::STAKE, 0, SignedKind::BLOCK, PAYLOAD, with, what);
    };

    std::vector<unsigned char> first, second, unused = Filled(3, 0xEE);
    BOOST_REQUIRE(sign(secret, pub, first) == SignResult::OK);
    BOOST_REQUIRE(sign(secret, pub, second) == SignResult::OK);
    BOOST_CHECK(verify(pub, first));
    BOOST_CHECK(verify(pub, second));

    // Signing is hedged: a new random value each time, so two signatures of
    // one payload differ.
    BOOST_CHECK(first != second);

    BOOST_CHECK(!verify(other_pub, first));
    BOOST_CHECK(sign(secret, other_pub, unused) == SignResult::DOES_NOT_VERIFY);
    BOOST_CHECK(unused.empty());

    SecretBytes longer = secret;
    longer.push_back(0);
    BOOST_CHECK(sign(longer, pub, unused) == SignResult::BAD_INPUT);
    BOOST_CHECK(sign(SecretBytes(secret.begin(), secret.end() - 1), pub, unused) == SignResult::BAD_INPUT);
}

// Timing, not a check. Off by default; run it by name with messages shown:
//   test_gridcoin --run_test=sigscheme_tests/timing --log_level=message
BOOST_AUTO_TEST_CASE(timing, *boost::unit_test::disabled())
{
    const std::string implementation = SHA256AutoDetect();
    const int rounds = 5;

    const sigscheme::IHandler& handler = sigscheme::SlhDsaSha2_128sHandler();
    const Dispatcher dispatcher = MakeDispatcher({{Algorithm::SLH_DSA_SHA2_128S, 0, Role::OWN, &handler}});

    SecretBytes secret;
    std::vector<unsigned char> pub;
    BOOST_REQUIRE(sigscheme::MakeKey(Algorithm::SLH_DSA_SHA2_128S, SlhDsaSeed(), secret, pub));

    const std::vector<unsigned char> random = Filled(pqsig::SLH_DSA_RANDOMIZER_SIZE, 0x04);
    double one_ms = 0, guarded_ms = 0, verify_ms = 0;

    for (int i = 0; i < rounds; ++i) {
        UnreleasedBytes one;
        std::vector<unsigned char> sig;

        int64_t start = GetTimeMicros();
        BOOST_REQUIRE(handler.Sign(SignedKind::TRANSACTION, NETWORK, PAYLOAD, secret, random, one));
        one_ms += (GetTimeMicros() - start) / 1000.0;

        start = GetTimeMicros();
        BOOST_REQUIRE(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD, secret,
                                      pub, sig)
                      == SignResult::OK);
        guarded_ms += (GetTimeMicros() - start) / 1000.0;

        start = GetTimeMicros();
        BOOST_REQUIRE(dispatcher.Verify(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, 0, SignedKind::TRANSACTION, PAYLOAD, pub, sig));
        verify_ms += (GetTimeMicros() - start) / 1000.0;
    }

    BOOST_TEST_MESSAGE("SLH-DSA-SHA2-128s through the dispatcher, mean of " << rounds << " rounds");
    BOOST_TEST_MESSAGE("  node SHA-256 implementation: " << implementation);
    BOOST_TEST_MESSAGE(strprintf("  one computation on one thread:              %.1f ms", one_ms / rounds));
    BOOST_TEST_MESSAGE(strprintf("  guarded signing (two workers, then verify): %.1f ms, factor %.2f", guarded_ms / rounds,
                                 guarded_ms / one_ms));
    BOOST_TEST_MESSAGE(strprintf("  verify:                                     %.3f ms", verify_ms / rounds));
}

BOOST_AUTO_TEST_SUITE_END()

// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <sigscheme.h>

#include <crypto/pqsig.h>
#include <hash.h>
#include <key.h>
#include <logging.h>
#include <pubkey.h>
#include <random.h>
#include <support/cleanse.h>
#include <uint256.h>
#include <util/threadnames.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <tuple>
#include <utility>

namespace sigscheme {
namespace {

// What every tag begins with.
constexpr unsigned char TAG_PREFIX[] = {'G', 'r', 'i', 'd', 'c', 'o', 'i', 'n'};

static_assert(sizeof(TAG_PREFIX) + std::tuple_size<NetworkName>::value + 1 == TAG_SIZE,
              "a tag is the prefix, the network's name and the kind's byte");

// The tag string of a key identifier.
const char KEY_IDENTIFIER_TAG[] = "Gridcoin/key";

//! The byte a kind has in its tag, or zero for a kind that has no tag and for a
//! value that names no kind. 0x02 was a balance claim's, which no post-quantum
//! key signs. It is left empty.
constexpr unsigned char TagKindByte(const SignedKind kind) noexcept
{
    switch (kind) {
        case SignedKind::TRANSACTION:      return 0x01;
        case SignedKind::SIGNED_MESSAGE:   return 0x03;
        case SignedKind::SCRAPER_MANIFEST: return 0x04;
        case SignedKind::BLOCK:            return 0x05;

        // What the elliptic-curve scheme alone signs has no tag.
        case SignedKind::BEACON:
        case SignedKind::RESEARCH_CLAIM:
        case SignedKind::MANUAL_CLAIM:
        case SignedKind::MAGNITUDE_CLAIM:
        case SignedKind::BALANCE_CLAIM:
        case SignedKind::POOL_REGISTRATION:
            break;
    }

    return 0;
}

constexpr bool EveryKindIsListed() noexcept
{
    if (std::size(ALL_SIGNED_KINDS) != static_cast<size_t>(SignedKind::POOL_REGISTRATION) + 1) {
        return false;
    }

    for (size_t i = 0; i < std::size(ALL_SIGNED_KINDS); ++i) {
        if (static_cast<size_t>(ALL_SIGNED_KINDS[i]) != i) {
            return false;
        }
    }

    return true;
}

static_assert(EveryKindIsListed(), "ALL_SIGNED_KINDS names every kind once, in the enum's order");

//! The bytes a post-quantum handler signs, or nothing for a kind with no tag.
std::optional<std::vector<unsigned char>> TaggedMessage(const SignedKind kind,
                                                        const NetworkName& network,
                                                        const Span<const unsigned char> payload)
{
    const std::optional<Tag> tag = TagBytes(network, kind);

    if (!tag) {
        return std::nullopt;
    }

    std::vector<unsigned char> message;
    message.reserve(tag->size() + payload.size());
    message.insert(message.end(), tag->begin(), tag->end());
    message.insert(message.end(), payload.begin(), payload.end());

    return message;
}

static constexpr size_t ECDSA_SECRET_KEY_SIZE = 32;
static constexpr size_t ECDSA_DIGEST_SIZE = 32;

// The three seeds of FIPS 205's key generation, one after the other.
static constexpr size_t SLH_DSA_KEYGEN_SEED_SIZE = 3 * pqsig::SLH_DSA_SEED_SIZE;

constexpr Form FORM_ECDSA_SECP256K1 = {0, 0, ECDSA_SECRET_KEY_SIZE, ECDSA_SECRET_KEY_SIZE, 0, false};
constexpr Form FORM_SLH_DSA_SHA2_128S = {
    pqsig::SLH_DSA_PUBLIC_KEY_SIZE, pqsig::SLH_DSA_SIGNATURE_SIZE, pqsig::SLH_DSA_SECRET_KEY_SIZE,
    SLH_DSA_KEYGEN_SEED_SIZE,       pqsig::SLH_DSA_RANDOMIZER_SIZE, true,
};
constexpr Form FORM_ML_DSA_44 = {
    pqsig::ML_DSA_PUBLIC_KEY_SIZE, pqsig::ML_DSA_SIGNATURE_SIZE, pqsig::ML_DSA_SECRET_KEY_SIZE,
    pqsig::ML_DSA_SEED_SIZE,       pqsig::ML_DSA_RANDOMIZER_SIZE, false,
};

// GetStrongRandBytes gives no more than this in one call and stops the program
// if asked for more.
static constexpr size_t MAX_STRONG_RANDOM_BYTES = 32;

static_assert(FORM_ECDSA_SECP256K1.random_size <= MAX_STRONG_RANDOM_BYTES
                  && FORM_SLH_DSA_SHA2_128S.random_size <= MAX_STRONG_RANDOM_BYTES
                  && FORM_ML_DSA_44.random_size <= MAX_STRONG_RANDOM_BYTES,
              "a signing's random value is drawn in one call of GetStrongRandBytes");

void WipeAndClear(SecretBytes& bytes) noexcept
{
    if (!bytes.empty()) {
        memory_cleanse(bytes.data(), bytes.size());
    }

    bytes.clear();
}

bool MakeEcdsaSecp256k1Key(const Span<const unsigned char> seed, SecretBytes& secret, std::vector<unsigned char>& pub)
{
    CKey key;
    key.Set(seed.begin(), seed.end(), true);

    if (!key.IsValid()) {
        return false;
    }

    const CPubKey pubkey = key.GetPubKey();

    secret.assign(key.begin(), key.end());
    pub.assign(pubkey.begin(), pubkey.end());

    return true;
}

//! Today's scheme: a signature over a 32-byte digest, made and checked by the
//! key class. The handler adds no tag to the digest. Recoverable compact
//! signatures are not here. No other scheme can recover a key from a signature,
//! so they stay a path of this scheme alone.
class EcdsaSecp256k1 final : public IHandler
{
public:
    Algorithm GetAlgorithm() const noexcept override { return Algorithm::ECDSA_SECP256K1; }

    bool Sign(SignedKind,
              const NetworkName&,
              Span<const unsigned char> payload,
              Span<const unsigned char> secret,
              Span<const unsigned char> random,
              UnreleasedBytes& sig) const override
    {
        sig.clear();

        if (payload.size() != ECDSA_DIGEST_SIZE || !random.empty()) {
            return false;
        }

        CKey key;
        key.Set(secret.begin(), secret.end(), true);

        if (!key.IsValid()) {
            return false;
        }

        uint256 digest;
        std::memcpy(digest.begin(), payload.data(), ECDSA_DIGEST_SIZE);

        // The key class takes a plain vector. This handler wipes its own copy.
        // Room is made in sig first, so that copying the bytes cannot fail and
        // leave them unwiped.
        sig.reserve(CPubKey::SIGNATURE_SIZE);

        std::vector<unsigned char> made;
        const bool ok = key.Sign(digest, made);

        if (ok) {
            sig.assign(made.begin(), made.end());
        }

        if (!made.empty()) {
            memory_cleanse(made.data(), made.size());
        }

        return ok;
    }

    bool Verify(SignedKind,
                const NetworkName&,
                Span<const unsigned char> payload,
                Span<const unsigned char> pub,
                Span<const unsigned char> sig) const override
    {
        if (payload.size() != ECDSA_DIGEST_SIZE) {
            return false;
        }

        const CPubKey pubkey(pub);

        uint256 digest;
        std::memcpy(digest.begin(), payload.data(), ECDSA_DIGEST_SIZE);

        // The key class takes a plain vector. The signature may not be released
        // yet, so this handler wipes its copy.
        std::vector<unsigned char> copy(sig.begin(), sig.end());
        const bool ok = pubkey.Verify(digest, copy);

        if (!copy.empty()) {
            memory_cleanse(copy.data(), copy.size());
        }

        return ok;
    }
};

class SlhDsaSha2_128s final : public IHandler
{
public:
    Algorithm GetAlgorithm() const noexcept override { return Algorithm::SLH_DSA_SHA2_128S; }

    bool Sign(SignedKind kind,
              const NetworkName& network,
              Span<const unsigned char> payload,
              Span<const unsigned char> secret,
              Span<const unsigned char> random,
              UnreleasedBytes& sig) const override
    {
        sig.clear();

        if (random.size() != pqsig::SLH_DSA_RANDOMIZER_SIZE) {
            return false;
        }

        const std::optional<std::vector<unsigned char>> message = TaggedMessage(kind, network, payload);

        if (!message) {
            return false;
        }

        sig.assign(pqsig::SLH_DSA_SIGNATURE_SIZE, 0);

        if (!pqsig::SlhDsaSign(secret, message->data(), message->size(), random.data(), Span<unsigned char>(sig))) {
            sig.clear();
            return false;
        }

        return true;
    }

    bool Verify(SignedKind kind,
                const NetworkName& network,
                Span<const unsigned char> payload,
                Span<const unsigned char> pub,
                Span<const unsigned char> sig) const override
    {
        const std::optional<std::vector<unsigned char>> message = TaggedMessage(kind, network, payload);

        if (!message) {
            return false;
        }

        return pqsig::SlhDsaVerify(pub, message->data(), message->size(), sig);
    }
};

class MlDsa44 final : public IHandler
{
public:
    Algorithm GetAlgorithm() const noexcept override { return Algorithm::ML_DSA_44; }

    bool Sign(SignedKind kind,
              const NetworkName& network,
              Span<const unsigned char> payload,
              Span<const unsigned char> secret,
              Span<const unsigned char> random,
              UnreleasedBytes& sig) const override
    {
        sig.clear();

        if (random.size() != pqsig::ML_DSA_RANDOMIZER_SIZE) {
            return false;
        }

        const std::optional<std::vector<unsigned char>> message = TaggedMessage(kind, network, payload);

        if (!message) {
            return false;
        }

        sig.assign(pqsig::ML_DSA_SIGNATURE_SIZE, 0);

        if (!pqsig::MlDsaSign(secret, message->data(), message->size(), random.data(), Span<unsigned char>(sig))) {
            sig.clear();
            return false;
        }

        return true;
    }

    bool Verify(SignedKind kind,
                const NetworkName& network,
                Span<const unsigned char> payload,
                Span<const unsigned char> pub,
                Span<const unsigned char> sig) const override
    {
        const std::optional<std::vector<unsigned char>> message = TaggedMessage(kind, network, payload);

        if (!message) {
            return false;
        }

        return pqsig::MlDsaVerify(pub, message->data(), message->size(), sig);
    }
};

//! One of the guard's two computations, with its own copy of every input and
//! its own output. The copies are made by the constructor, on the calling
//! thread, before either worker starts.
struct Worker
{
    const std::vector<unsigned char> payload;
    SecretBytes secret;
    SecretBytes random;
    UnreleasedBytes output;
    bool ok = false;

    Worker(const Span<const unsigned char> payload_in, const SecretBytes& secret_in, const SecretBytes& random_in)
        : payload(payload_in.begin(), payload_in.end())
        , secret(secret_in)
        , random(random_in)
    {
    }

    void Run(const IHandler& handler, const SignedKind kind, const NetworkName& network) noexcept
    {
        try {
            ok = handler.Sign(kind, network, payload, secret, random, output);
        } catch (...) {
            ok = false;
        }

        memory_cleanse(secret.data(), secret.size());
        memory_cleanse(random.data(), random.size());
    }
};

//! Run the two workers at the same time and return when both have finished. A
//! worker whose thread cannot be started runs on the calling thread instead,
//! which costs time and changes no result. Returns how many ran that way.
int RunBoth(const IHandler& handler,
            const SignedKind kind,
            const NetworkName& network,
            Worker& first,
            Worker& second) noexcept
{
    std::thread threads[2];
    Worker* const workers[2] = {&first, &second};
    int ran_here = 0;

    for (int i = 0; i < 2; ++i) {
        try {
            threads[i] = std::thread([&handler, kind, &network, worker = workers[i]]() noexcept {
                try {
                    util::ThreadRename("sigworker");
                } catch (...) {
                    // A thread without a name signs as well as one with.
                }

                worker->Run(handler, kind, network);
            });
        } catch (...) {
            // The thread did not start. The loop below runs its worker here.
        }
    }

    for (int i = 0; i < 2; ++i) {
        if (!threads[i].joinable()) {
            workers[i]->Run(handler, kind, network);
            ++ran_here;
        }
    }

    for (std::thread& thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }

    return ran_here;
}

} // anonymous namespace

std::optional<Algorithm> AlgorithmFromTag(const uint8_t tag) noexcept
{
    switch (static_cast<Algorithm>(tag)) {
        case Algorithm::ECDSA_SECP256K1:
        case Algorithm::SLH_DSA_SHA2_128S:
        case Algorithm::ML_DSA_44:
            return static_cast<Algorithm>(tag);
    }

    return std::nullopt;
}

std::optional<Tag> TagBytes(const NetworkName& network, const SignedKind kind) noexcept
{
    const unsigned char kind_byte = TagKindByte(kind);

    if (kind_byte == 0) {
        return std::nullopt;
    }

    Tag tag;
    auto at = std::copy(std::begin(TAG_PREFIX), std::end(TAG_PREFIX), tag.begin());
    at = std::copy(network.begin(), network.end(), at);
    *at = kind_byte;

    return tag;
}

std::optional<uint256> KeyIdentifier(const NetworkName& network,
                                     const Algorithm algorithm,
                                     const Span<const unsigned char> pub)
{
    switch (algorithm) {
        case Algorithm::SLH_DSA_SHA2_128S:
        case Algorithm::ML_DSA_44: {
            if (!CheckPublicKeySize(algorithm, pub.size())) {
                return std::nullopt;
            }

            const unsigned char algorithm_tag = static_cast<unsigned char>(algorithm);

            CHashWriter writer = TaggedHash(KEY_IDENTIFIER_TAG);
            writer.write(MakeByteSpan(network));
            writer.write(AsBytes(Span<const unsigned char>(&algorithm_tag, 1)));
            writer.write(AsBytes(pub));

            return writer.GetSHA256();
        }

        // Its keys keep the identifiers they have today.
        case Algorithm::ECDSA_SECP256K1:
            break;
    }

    return std::nullopt;
}

const Form& GetForm(const Algorithm algorithm) noexcept
{
    switch (algorithm) {
        case Algorithm::ECDSA_SECP256K1:   return FORM_ECDSA_SECP256K1;
        case Algorithm::SLH_DSA_SHA2_128S: return FORM_SLH_DSA_SHA2_128S;
        case Algorithm::ML_DSA_44:         return FORM_ML_DSA_44;
    }

    // A value that names no algorithm. No key, seed or signature is as long as
    // the largest size_t, so nothing fits this form.
    static constexpr Form FORM_OF_NO_ALGORITHM = {SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX, 0, false};

    return FORM_OF_NO_ALGORITHM;
}

bool CheckPublicKeySize(const Algorithm algorithm, const size_t size) noexcept
{
    switch (algorithm) {
        case Algorithm::ECDSA_SECP256K1:
            return size == CPubKey::COMPRESSED_SIZE || size == CPubKey::SIZE;
        case Algorithm::SLH_DSA_SHA2_128S:
        case Algorithm::ML_DSA_44:
            return size == GetForm(algorithm).public_key_size;
    }

    return false;
}

bool CheckSignatureSize(const Algorithm algorithm, const size_t size) noexcept
{
    switch (algorithm) {
        case Algorithm::ECDSA_SECP256K1:
            return size > 0;
        case Algorithm::SLH_DSA_SHA2_128S:
        case Algorithm::ML_DSA_44:
            return size == GetForm(algorithm).signature_size;
    }

    return false;
}

bool SignsKind(const Algorithm algorithm, const SignedKind kind) noexcept
{
    if (!AlgorithmFromTag(static_cast<uint8_t>(algorithm)).has_value()) {
        return false;
    }

    const bool elliptic_curve = algorithm == Algorithm::ECDSA_SECP256K1;

    switch (kind) {
        case SignedKind::TRANSACTION:
        case SignedKind::SCRAPER_MANIFEST:
        case SignedKind::BLOCK:
            return true;

        case SignedKind::SIGNED_MESSAGE:
            return !elliptic_curve;

        case SignedKind::BEACON:
        case SignedKind::RESEARCH_CLAIM:
        case SignedKind::MANUAL_CLAIM:
        case SignedKind::MAGNITUDE_CLAIM:
        case SignedKind::BALANCE_CLAIM:
        case SignedKind::POOL_REGISTRATION:
            return elliptic_curve;
    }

    return false;
}

bool MakeKey(const Algorithm algorithm,
             const Span<const unsigned char> seed,
             SecretBytes& secret,
             std::vector<unsigned char>& pub)
{
    const Form& form = GetForm(algorithm);
    bool made = false;

    if (seed.size() == form.seed_size) {
        switch (algorithm) {
            case Algorithm::ECDSA_SECP256K1:
                made = MakeEcdsaSecp256k1Key(seed, secret, pub);
                break;
            case Algorithm::SLH_DSA_SHA2_128S:
                secret.assign(form.secret_key_size, 0);
                pub.assign(form.public_key_size, 0);
                made = pqsig::SlhDsaKeyGen(seed.data(), seed.data() + pqsig::SLH_DSA_SEED_SIZE,
                                           seed.data() + 2 * pqsig::SLH_DSA_SEED_SIZE, secret, pub);
                break;
            case Algorithm::ML_DSA_44:
                secret.assign(form.secret_key_size, 0);
                pub.assign(form.public_key_size, 0);
                made = pqsig::MlDsaKeyGen(seed.data(), secret, pub);
                break;
        }
    }

    // A key pair leaves here with the lengths of its algorithm's form or not at
    // all.
    if (!made || secret.size() != form.secret_key_size || !CheckPublicKeySize(algorithm, pub.size())) {
        WipeAndClear(secret);
        pub.clear();

        return false;
    }

    return true;
}

const char* SignResultName(const SignResult result) noexcept
{
    switch (result) {
        case SignResult::OK:               return "signed";
        case SignResult::NOT_ACTIVE:       return "the algorithm is not active at the height";
        case SignResult::NOT_PERMITTED:    return "the key does not serve the role at the height";
        case SignResult::BAD_INPUT:        return "a key of the wrong length, or a kind the algorithm does not sign";
        case SignResult::SIGN_FAILED:      return "the signing failed";
        case SignResult::WORKERS_DISAGREE: return "the two computations disagree";
        case SignResult::DOES_NOT_VERIFY:  return "the signature does not verify against the public key held";
    }

    return "an unknown result";
}

const IHandler& EcdsaSecp256k1Handler() noexcept
{
    static const EcdsaSecp256k1 handler;
    return handler;
}

const IHandler& SlhDsaSha2_128sHandler() noexcept
{
    static const SlhDsaSha2_128s handler;
    return handler;
}

const IHandler& MlDsa44Handler() noexcept
{
    static const MlDsa44 handler;
    return handler;
}

Dispatcher::Dispatcher(const NetworkName& network, std::vector<Revision> schedule)
    : m_network(network)
    , m_schedule(std::move(schedule))
{
}

std::optional<Dispatcher> Dispatcher::Create(const NetworkName& network, std::vector<Revision> schedule)
{
    const auto order = [](const Revision& a, const Revision& b) {
        return std::tie(a.algorithm, a.from_height) < std::tie(b.algorithm, b.from_height);
    };

    std::sort(schedule.begin(), schedule.end(), order);

    for (size_t i = 0; i < schedule.size(); ++i) {
        const Revision& row = schedule[i];

        if (row.handler == nullptr || row.from_height < 0 || !row.roles.IsValid()) {
            return std::nullopt;
        }

        if (!AlgorithmFromTag(static_cast<uint8_t>(row.algorithm)).has_value()
            || row.handler->GetAlgorithm() != row.algorithm) {
            return std::nullopt;
        }

        if (i > 0 && !order(schedule[i - 1], row)) {
            return std::nullopt;
        }
    }

    return Dispatcher(network, std::move(schedule));
}

const Revision* Dispatcher::Find(const Algorithm algorithm, const int height) const noexcept
{
    const Revision* found = nullptr;

    for (const Revision& row : m_schedule) {
        if (row.algorithm == algorithm && row.from_height <= height) {
            found = &row;
        }
    }

    return found;
}

bool Dispatcher::IsActive(const Algorithm algorithm, const int height) const noexcept
{
    return Find(algorithm, height) != nullptr;
}

bool Dispatcher::MayServe(const Algorithm algorithm, const Role role, const int height) const noexcept
{
    const Revision* const row = Find(algorithm, height);

    return row != nullptr && row->roles.Has(role);
}

std::optional<int> Dispatcher::RevisionHeight(const Algorithm algorithm, const int height) const noexcept
{
    const Revision* const row = Find(algorithm, height);

    if (row == nullptr) {
        return std::nullopt;
    }

    return row->from_height;
}

bool Dispatcher::Verify(const Algorithm algorithm,
                        const Role role,
                        const int height,
                        const SignedKind kind,
                        const Span<const unsigned char> payload,
                        const Span<const unsigned char> pub,
                        const Span<const unsigned char> sig) const
{
    const Revision* const row = Find(algorithm, height);

    if (row == nullptr || !row->roles.Has(role)) {
        return false;
    }

    if (!SignsKind(algorithm, kind)) {
        return false;
    }

    if (!CheckPublicKeySize(algorithm, pub.size()) || !CheckSignatureSize(algorithm, sig.size())) {
        return false;
    }

    return row->handler->Verify(kind, m_network, payload, pub, sig);
}

SignResult Dispatcher::Sign(const Algorithm algorithm,
                            const Role role,
                            const int height,
                            const SignedKind kind,
                            const Span<const unsigned char> payload,
                            const SecretBytes& secret,
                            const Span<const unsigned char> held_public_key,
                            std::vector<unsigned char>& sig) const
{
    sig.clear();

    const Revision* const row = Find(algorithm, height);

    if (row == nullptr) {
        return SignResult::NOT_ACTIVE;
    }

    if (!row->roles.Has(role)) {
        return SignResult::NOT_PERMITTED;
    }

    const Form& form = GetForm(algorithm);

    if (!SignsKind(algorithm, kind) || secret.size() != form.secret_key_size
        || !CheckPublicKeySize(algorithm, held_public_key.size())) {
        return SignResult::BAD_INPUT;
    }

    SecretBytes random(form.random_size);

    if (!random.empty()) {
        GetStrongRandBytes(random);
    }

    UnreleasedBytes result;

    if (form.guarded_signing) {
        Worker first(payload, secret, random);
        Worker second(payload, secret, random);

        const int ran_here = RunBoth(*row->handler, kind, m_network, first, second);

        if (ran_here > 0) {
            LogPrintf("WARNING: %s: %d of the two signing workers ran on the calling thread, because a thread "
                      "could not be started", __func__, ran_here);
        }

        if (!first.ok || !second.ok) {
            return SignResult::SIGN_FAILED;
        }

        // Different bytes mean a fault in one computation.
        if (first.output != second.output) {
            return SignResult::WORKERS_DISAGREE;
        }

        result.swap(first.output);
    } else if (!row->handler->Sign(kind, m_network, payload, secret, random, result)) {
        return SignResult::SIGN_FAILED;
    }

    // Judged from the caller's payload and the public key the caller holds,
    // neither of which a worker touched. The design asks this of the
    // hash-based scheme. Doing it for the other two as well is this code's own
    // choice.
    if (!CheckSignatureSize(algorithm, result.size())
        || !row->handler->Verify(kind, m_network, payload, held_public_key, result)) {
        return SignResult::DOES_NOT_VERIFY;
    }

    // Released: the caller's copy is plain bytes. This one is wiped when it goes.
    sig.assign(result.begin(), result.end());

    return SignResult::OK;
}

} // namespace sigscheme

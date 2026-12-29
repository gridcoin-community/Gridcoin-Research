// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_SIGSCHEME_H
#define GRIDCOIN_SIGSCHEME_H

#include <span.h>
#include <support/allocators/secure.h>
#include <support/allocators/zeroafterfree.h>
#include <uint256.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

//! EXPERIMENTAL. One entry point for every signature scheme, the elliptic-curve
//! one included, shaped after the contract dispatcher: an algorithm and a block
//! height select the handler that judges or makes a signature. The node signs
//! through it (sigscheme_node.h) and does not yet judge through it.
//!
//! Two things are kept apart.
//!
//! The form of an algorithm is what its tag fixes: the lengths of its keys and
//! signatures, and the key pair a seed makes. It never depends on a height, so
//! a deserializer can check lengths with no chain at hand, a wallet restored
//! from a seed has the same keys under any rules, and a key's identifier, which
//! commits to the tag, never moves.
//!
//! The rules of an algorithm are a revision. A revision takes effect at a block
//! height and is never chosen by a field on the wire. The handler of an older
//! revision stays in the program, because the blocks below its successor's
//! height are judged by it for ever. A change of form is not a revision. It
//! takes a new tag.
//!
//! Verify and Sign may throw std::bad_alloc. Nothing is released then.
namespace sigscheme {

//! The algorithm tag, one byte. A value names its algorithm for ever. The
//! post-quantum values appear on the wire and in the bytes a key identifier is
//! made from. The elliptic-curve scheme's value appears in neither: it names
//! the scheme inside the program only.
enum class Algorithm : uint8_t
{
    ECDSA_SECP256K1 = 0,   //!< today's scheme, under today's rules
    SLH_DSA_SHA2_128S = 1, //!< FIPS 205, hash-based
    ML_DSA_44 = 2,         //!< FIPS 204, lattice-based
};

//! The algorithm a tag byte names, or nothing for a byte that names none.
[[nodiscard]] std::optional<Algorithm> AlgorithmFromTag(uint8_t tag) noexcept;

//! A network's name: the four message-start bytes of its chain. It is part of
//! every tag a post-quantum key signs under and of every key identifier, so
//! that nothing made with such a key on one network means anything on another.
using NetworkName = std::array<unsigned char, 4>;

//! What a key is used for. Every signature is judged, and made, for one role.
enum class Role : uint8_t
{
    OWN = 1 << 0,     //!< own a coin or an identity
    STAKE = 1 << 1,   //!< sign a block and what else a staking key signs
    SCRAPER = 1 << 2, //!< sign what a scraper publishes
};

//! The roles a revision gives an algorithm's keys. It is a type of its own so
//! that a role and a height, both small numbers, cannot change places in a
//! call without the compiler's notice.
class RoleSet
{
public:
    constexpr RoleSet() noexcept = default;
    //! Not explicit, so that a row of the schedule can name one role.
    constexpr RoleSet(Role role) noexcept : m_bits(static_cast<uint8_t>(role)) {}

    //! Whether the set holds the role. A value that is not one of the roles
    //! above is in no set.
    constexpr bool Has(Role role) const noexcept
    {
        switch (role) {
            case Role::OWN:
            case Role::STAKE:
            case Role::SCRAPER:
                return (m_bits & static_cast<uint8_t>(role)) != 0;
        }

        return false;
    }

    //! Whether the set holds nothing but the roles above.
    constexpr bool IsValid() const noexcept { return (m_bits & ~ALL_BITS) == 0; }

    friend constexpr RoleSet operator|(RoleSet a, RoleSet b) noexcept
    {
        RoleSet both;
        both.m_bits = a.m_bits | b.m_bits;
        return both;
    }

private:
    static constexpr uint8_t ALL_BITS =
        static_cast<uint8_t>(Role::OWN) | static_cast<uint8_t>(Role::STAKE) | static_cast<uint8_t>(Role::SCRAPER);

    uint8_t m_bits{0};
};

constexpr RoleSet operator|(Role a, Role b) noexcept
{
    return RoleSet(a) | RoleSet(b);
}

//! The kind of thing a signature is over.
//!
//! The first four have a tag of bytes. Every post-quantum scheme signs them.
//! The elliptic-curve scheme signs three of them: not a signed message
//! (SignsKind).
//!
//! The rest are what the elliptic-curve scheme alone signs, under today's
//! rules: the signatures that today's contracts and messages carry in
//! themselves. None has a tag, because that scheme signs a digest its caller
//! builds and puts no tag in it. No other scheme signs or accepts one.
//!
//! The values are the program's own. None is stored or sent: what a tag
//! carries for a kind is the byte TagBytes gives it.
//!
//! POOL_REGISTRATION stays the last one: the list below is checked against it.
enum class SignedKind : uint8_t
{
    TRANSACTION,
    SIGNED_MESSAGE,   //!< text signed with an address's key outside any transaction; not the message contract
    SCRAPER_MANIFEST, //!< what a scraper signs and publishes to other nodes
    BLOCK,

    BEACON,            //!< a beacon's own signature
    RESEARCH_CLAIM,    //!< the beacon key's signature on a block's research claim
    MANUAL_CLAIM,      //!< the beacon key's signature on a manual research claim
    MAGNITUDE_CLAIM,   //!< the beacon key's signature on a vote's claim of magnitude
    BALANCE_CLAIM,     //!< an address key's signature on a vote's claim of balance
    POOL_REGISTRATION, //!< a pool operator's signature on a pool's entry
};

inline constexpr SignedKind ALL_SIGNED_KINDS[] = {
    SignedKind::TRANSACTION,
    SignedKind::SIGNED_MESSAGE,
    SignedKind::SCRAPER_MANIFEST,
    SignedKind::BLOCK,
    SignedKind::BEACON,
    SignedKind::RESEARCH_CLAIM,
    SignedKind::MANUAL_CLAIM,
    SignedKind::MAGNITUDE_CLAIM,
    SignedKind::BALANCE_CLAIM,
    SignedKind::POOL_REGISTRATION,
};

//! A tag is thirteen bytes: "Gridcoin", the network's name and one byte for
//! the kind. Every tag has that length, so no tag is the beginning of another.
inline constexpr size_t TAG_SIZE = 13;
using Tag = std::array<unsigned char, TAG_SIZE>;

//! The tag of a kind on a network, or nothing for a kind that has none and for
//! a value that names no kind. The kind's byte is 0x01 for a transaction, 0x03
//! for a signed message, 0x04 for a scraper's manifest and 0x05 for a block.
//! 0x02 is not assigned.
[[nodiscard]] std::optional<Tag> TagBytes(const NetworkName& network, SignedKind kind) noexcept;

//! Bytes of a secret, wiped when freed, in memory that is locked where the
//! system allows it.
using SecretBytes = std::vector<unsigned char, secure_allocator<unsigned char>>;

//! What a signing made, until it is released. Bytes that failed a check, or
//! were never checked, may be the faulty signature a forger needs. So they are
//! wiped whenever they are freed, on every path out of a signing.
using UnreleasedBytes = std::vector<unsigned char, zero_after_free_allocator<unsigned char>>;

//! The lengths an algorithm's tag fixes. A length of zero means the algorithm
//! has no single length there; CheckPublicKeySize and CheckSignatureSize know
//! what it permits instead.
struct Form
{
    size_t public_key_size{0};
    size_t signature_size{0};
    size_t secret_key_size{0};
    size_t seed_size{0};         //!< bytes key generation takes
    size_t random_size{0};       //!< random bytes one signing takes
    bool guarded_signing{false}; //!< the wallet signs twice at once and compares
};

//! The form of an algorithm. For a value that names no algorithm it is a form
//! no key, seed or signature fits.
[[nodiscard]] const Form& GetForm(Algorithm algorithm) noexcept;

//! Length checks that need no height. An elliptic-curve signature has no
//! single length, and its check here is that it is not empty.
[[nodiscard]] bool CheckPublicKeySize(Algorithm algorithm, size_t size) noexcept;
[[nodiscard]] bool CheckSignatureSize(Algorithm algorithm, size_t size) noexcept;

//! Whether keys of the algorithm sign the kind at all. Like the form, this
//! needs no height. Nothing is signed or accepted where it is false.
//!
//! A post-quantum scheme signs the kinds that have a tag. The elliptic-curve
//! scheme signs every kind but one. Its signed message is a compact recoverable
//! signature, which only the key class makes and judges, so a signed message is
//! not a kind of that scheme here: a signature made for it here would be one
//! that no verifier of today accepts.
[[nodiscard]] bool SignsKind(Algorithm algorithm, SignedKind kind) noexcept;

//! The identifier of a post-quantum public key on a network: 32 bytes that
//! commit to the network, to the algorithm and to the key. It is the tagged
//! hash "Gridcoin/key" over the network's name, the algorithm's tag and the
//! key, in that order. An address names a key by it. Like the form it needs no
//! height.
//!
//! Nothing for the elliptic-curve scheme, whose keys keep today's identifiers,
//! for a value that names no algorithm, and for a key that is not of the
//! algorithm's length.
[[nodiscard]] std::optional<uint256> KeyIdentifier(const NetworkName& network,
                                                   Algorithm algorithm,
                                                   Span<const unsigned char> pub);

//! Make a key pair from a seed of the form's seed_size bytes. What a seed makes
//! is part of the form: it depends on the algorithm alone, never on a height or
//! a revision, and needs no schedule. So a wallet can make keys before an
//! algorithm's first height; whether a key may be used is asked of the
//! dispatcher when an address is given out and when something is signed.
//!
//! A seed is for one algorithm. For the elliptic-curve scheme the seed is the
//! private key itself, so a seed given to two algorithms would hand the second
//! one's key to whoever is shown the first.
//!
//! On failure secret and pub are left empty.
[[nodiscard]] bool MakeKey(Algorithm algorithm,
                           Span<const unsigned char> seed,
                           SecretBytes& secret,
                           std::vector<unsigned char>& pub);

//! One revision of one algorithm's rules. Every function computes from its
//! arguments alone: it draws no randomness, takes no lock and keeps no state,
//! so two calls with the same arguments give the same bytes, on any thread.
//!
//! A handler decides how the kind and the network enter what is signed. The
//! two post-quantum handlers sign the kind's tag on the network followed by the
//! payload, with the standard's context string empty, so the result is an
//! ordinary signature of the standard over those bytes. The elliptic-curve
//! handler signs a 32-byte digest as the node does today, and neither the kind
//! nor the network is in what it signs.
class IHandler
{
public:
    virtual ~IHandler() = default;

    //! The algorithm whose rules these are. A schedule may name a handler only
    //! in a row of this algorithm.
    [[nodiscard]] virtual Algorithm GetAlgorithm() const noexcept = 0;

    //! random holds the form's random_size bytes. sig counts only when true is
    //! returned. The handlers of this file leave it empty otherwise.
    [[nodiscard]] virtual bool Sign(SignedKind kind,
                                    const NetworkName& network,
                                    Span<const unsigned char> payload,
                                    Span<const unsigned char> secret,
                                    Span<const unsigned char> random,
                                    UnreleasedBytes& sig) const = 0;

    [[nodiscard]] virtual bool Verify(SignedKind kind,
                                      const NetworkName& network,
                                      Span<const unsigned char> payload,
                                      Span<const unsigned char> pub,
                                      Span<const unsigned char> sig) const = 0;
};

//! The handlers this program holds. Each is the first revision of its
//! algorithm.
const IHandler& EcdsaSecp256k1Handler() noexcept;
const IHandler& SlhDsaSha2_128sHandler() noexcept;
const IHandler& MlDsa44Handler() noexcept;

//! One row of the schedule: from this height on, this handler judges the
//! algorithm and its keys may serve these roles. An algorithm with no row at or
//! below a height is not active there, and nothing of it is valid. A later row
//! with fewer roles takes a role away from its height on.
struct Revision
{
    Algorithm algorithm{Algorithm::ECDSA_SECP256K1};
    int from_height{0};
    RoleSet roles{};
    const IHandler* handler{nullptr};
};

enum class SignResult
{
    OK,
    NOT_ACTIVE,       //!< the algorithm has no revision at that height
    NOT_PERMITTED,    //!< its keys do not serve that role at that height
    BAD_INPUT,        //!< a key of the wrong length, or a kind the algorithm's keys do not sign
    SIGN_FAILED,      //!< the handler could not sign
    WORKERS_DISAGREE, //!< the two computations gave different bytes: a fault
    DOES_NOT_VERIFY,  //!< the result does not verify against the public key held
};

//! A result in words, for a log line.
[[nodiscard]] const char* SignResultName(SignResult result) noexcept;

//! Selects the revision in force at a height. The schedule is a chain's own
//! (its heights are consensus parameters), and so is the network's name, so a
//! dispatcher is built from them instead of reading a global. A dispatcher
//! never changes after Create and may be used from any number of threads at
//! once. Every handler it names must outlive it.
//!
//! Every call that judges or signs takes its role and its height as arguments
//! with no default. For a block being connected the height is the block's. For
//! the pool and for a wallet signing a transaction it is the height of the next
//! block. For a signature that is in no block it is the height of the tip, so
//! such a signature stops verifying at the height where a later row takes its
//! key's role away.
//!
//! The elliptic-curve scheme is here under today's rules, and two of them
//! differ from the other schemes behind the same call. Its payload is a 32-byte
//! digest that the caller builds, and the handler adds no tag to it. And a
//! signed message of that scheme is a compact recoverable signature, which is
//! not made or judged here (SignsKind).
class Dispatcher
{
public:
    //! A dispatcher over the schedule of the network, or nothing if the
    //! schedule is not well formed: a row without a handler, with a handler of
    //! another algorithm, with an algorithm or a role that is none of those
    //! above, or with a negative height; or two rows of one algorithm at one
    //! height.
    [[nodiscard]] static std::optional<Dispatcher> Create(const NetworkName& network, std::vector<Revision> schedule);

    //! The network whose name is in every tag signed and judged here.
    [[nodiscard]] const NetworkName& Network() const noexcept { return m_network; }

    [[nodiscard]] bool IsActive(Algorithm algorithm, int height) const noexcept;

    //! Whether a key of the algorithm may serve the role at the height. Verify
    //! and Sign ask this themselves. It is for a caller that has nothing to
    //! sign or judge yet, such as a wallet about to give out an address.
    [[nodiscard]] bool MayServe(Algorithm algorithm, Role role, int height) const noexcept;

    //! The height from which the revision that judges the algorithm at the height holds, or nothing where the
    //! algorithm is not active. A verdict on a signature holds within one revision and no further: a later row
    //! may bring another handler or other roles. A caller that remembers verdicts keeps this with each.
    [[nodiscard]] std::optional<int> RevisionHeight(Algorithm algorithm, int height) const noexcept;

    //! Whether sig is the signature of a key that serves the role at the
    //! height. The role, the kind and the lengths are checked before any
    //! signature arithmetic runs.
    [[nodiscard]] bool Verify(Algorithm algorithm,
                              Role role,
                              int height,
                              SignedKind kind,
                              Span<const unsigned char> payload,
                              Span<const unsigned char> pub,
                              Span<const unsigned char> sig) const;

    //! Sign for a block at the height, and release the signature only if it
    //! verifies against held_public_key. That is the public key the wallet
    //! holds for the key's identifier, read from where the wallet keeps it. It
    //! must not be taken from the secret key, which for the hash-based scheme
    //! ends in a copy of it: the check would then prove nothing about the key
    //! the network will judge the signature against.
    //!
    //! sig is emptied first and holds a signature only when the result is OK.
    //!
    //! The random value a scheme takes is drawn here, once, so signing is the
    //! hedged variant of each standard.
    //!
    //! Where the form says guarded_signing, two workers run at the same time,
    //! each on its own copy of the payload, the secret key and the random
    //! value, each writing its own output; the outputs are compared directly,
    //! and each worker wipes its copy of the key when it finishes. A worker
    //! whose thread cannot be started runs on the calling thread, which is
    //! logged: if neither can be started the two run one after the other.
    //!
    //! The verification before release is done for every scheme. The design
    //! asks it of the hash-based scheme; for the others it costs little and
    //! proves the same thing about the key. For the elliptic-curve scheme the
    //! key class verifies each signature it makes against the secret key's
    //! own public key and stops the program if it does not verify, as it does
    //! today, so DOES_NOT_VERIFY there means the held key is not the secret
    //! key's.
    //!
    //! For a scheme whose form says guarded_signing, the caller holds no lock
    //! that others wait on: a guarded signing takes from a tenth of a second
    //! to several seconds. The wallet's present transaction builder signs each
    //! input while it holds cs_main and cs_wallet, so it cannot sign with such
    //! a scheme as it stands. The post-quantum signature lengths are fixed, so
    //! a transaction can be sized before it is signed, and signed outside
    //! those locks.
    //!
    //! The elliptic-curve scheme is signed with under those locks today
    //! (sigscheme_node.h), as it was before the node signed through here: it
    //! starts no thread, draws no random value and takes neither of those
    //! locks itself.
    [[nodiscard]] SignResult Sign(Algorithm algorithm,
                                  Role role,
                                  int height,
                                  SignedKind kind,
                                  Span<const unsigned char> payload,
                                  const SecretBytes& secret,
                                  Span<const unsigned char> held_public_key,
                                  std::vector<unsigned char>& sig) const;

private:
    Dispatcher(const NetworkName& network, std::vector<Revision> schedule);

    //! The row in force for the algorithm at the height, or nullptr.
    const Revision* Find(Algorithm algorithm, int height) const noexcept;

    NetworkName m_network;

    //! Sorted by algorithm, then by height.
    std::vector<Revision> m_schedule;
};

} // namespace sigscheme

#endif // GRIDCOIN_SIGSCHEME_H

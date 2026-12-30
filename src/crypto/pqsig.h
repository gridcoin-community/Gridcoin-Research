// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_CRYPTO_PQSIG_H
#define GRIDCOIN_CRYPTO_PQSIG_H

#include <span.h>

#include <cstddef>
#include <vector>

//! EXPERIMENTAL. A thin C++ face over the two vendored post-quantum signature
//! libraries. It checks lengths and calls the library, and that is all: it has
//! no algorithm table, takes no randomness of its own, adds no tag to a
//! message and does not wipe secrets. Those belong to sigscheme.h, which is
//! built on it. The node signs through sigscheme.h, but no chain's schedule
//! has a row for a post-quantum scheme, so nothing in the node reaches this
//! file's functions.
namespace pqsig {

//! SLH-DSA-SHA2-128s (FIPS 205), from slhdsa-c.
static constexpr size_t SLH_DSA_SEED_SIZE = 16;       //!< each of the three key generation seeds
static constexpr size_t SLH_DSA_PUBLIC_KEY_SIZE = 32;
static constexpr size_t SLH_DSA_SECRET_KEY_SIZE = 64;
static constexpr size_t SLH_DSA_SIGNATURE_SIZE = 7856;
static constexpr size_t SLH_DSA_RANDOMIZER_SIZE = 16;

//! ML-DSA-44 (FIPS 204), from mldsa-native.
static constexpr size_t ML_DSA_SEED_SIZE = 32;
static constexpr size_t ML_DSA_PUBLIC_KEY_SIZE = 1312;
static constexpr size_t ML_DSA_SECRET_KEY_SIZE = 2560;
static constexpr size_t ML_DSA_SIGNATURE_SIZE = 2420;
static constexpr size_t ML_DSA_RANDOMIZER_SIZE = 32;

struct KeyPair
{
    std::vector<unsigned char> secret;
    std::vector<unsigned char> pub;
};

//! Make a key pair from the standard's three seeds, each SLH_DSA_SEED_SIZE bytes.
//! secret is SLH_DSA_SECRET_KEY_SIZE bytes and pub SLH_DSA_PUBLIC_KEY_SIZE, or
//! nothing is written.
bool SlhDsaKeyGen(const unsigned char* sk_seed, const unsigned char* sk_prf, const unsigned char* pk_seed,
                  Span<unsigned char> secret, Span<unsigned char> pub);
bool SlhDsaKeyGen(const unsigned char* sk_seed, const unsigned char* sk_prf, const unsigned char* pk_seed, KeyPair& out);

//! Sign as the standard's external function does, with an empty context
//! string, but with the random value given by the caller: randomizer is
//! SLH_DSA_RANDOMIZER_SIZE bytes, or nullptr for the standard's deterministic
//! variant. A span for sig that is not SLH_DSA_SIGNATURE_SIZE bytes is refused
//! and not written to. A vector is left empty unless a signature was made.
bool SlhDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
                const unsigned char* randomizer, Span<unsigned char> sig);
bool SlhDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
                const unsigned char* randomizer, std::vector<unsigned char>& sig);

bool SlhDsaVerify(Span<const unsigned char> pub, const unsigned char* msg, size_t msg_size,
                  Span<const unsigned char> sig);

//! Make a key pair from a seed of ML_DSA_SEED_SIZE bytes. secret is
//! ML_DSA_SECRET_KEY_SIZE bytes and pub ML_DSA_PUBLIC_KEY_SIZE, or nothing is
//! written.
bool MlDsaKeyGen(const unsigned char* seed, Span<unsigned char> secret, Span<unsigned char> pub);
bool MlDsaKeyGen(const unsigned char* seed, KeyPair& out);

//! Sign as the standard's external function does with an empty context string.
//! randomizer is ML_DSA_RANDOMIZER_SIZE bytes; all zero is the standard's
//! deterministic variant. A span for sig that is not ML_DSA_SIGNATURE_SIZE
//! bytes is refused and not written to. A vector is left empty unless a
//! signature was made.
bool MlDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
               const unsigned char* randomizer, Span<unsigned char> sig);
bool MlDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
               const unsigned char* randomizer, std::vector<unsigned char>& sig);

bool MlDsaVerify(Span<const unsigned char> pub, const unsigned char* msg, size_t msg_size,
                 Span<const unsigned char> sig);

} // namespace pqsig

#endif // GRIDCOIN_CRYPTO_PQSIG_H

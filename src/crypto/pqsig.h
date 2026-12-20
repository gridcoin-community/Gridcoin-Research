// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_CRYPTO_PQSIG_H
#define GRIDCOIN_CRYPTO_PQSIG_H

#include <cstddef>
#include <vector>

//! TEMPORARY. A thin C++ face over the two vendored post-quantum signature
//! libraries, enough for unit tests and timing. Nothing in the node calls it,
//! and it is not the consensus wrapper: it has no algorithm table, takes no
//! randomness of its own and does not wipe secrets.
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
bool SlhDsaKeyGen(const unsigned char* sk_seed, const unsigned char* sk_prf, const unsigned char* pk_seed, KeyPair& out);

//! Sign as the standard's external function does, with an empty context
//! string, but with the random value given by the caller: randomizer is
//! SLH_DSA_RANDOMIZER_SIZE bytes, or nullptr for the standard's deterministic
//! variant.
bool SlhDsaSign(const std::vector<unsigned char>& secret, const unsigned char* msg, size_t msg_size,
                const unsigned char* randomizer, std::vector<unsigned char>& sig);

bool SlhDsaVerify(const std::vector<unsigned char>& pub, const unsigned char* msg, size_t msg_size,
                  const std::vector<unsigned char>& sig);

//! Make a key pair from a seed of ML_DSA_SEED_SIZE bytes.
bool MlDsaKeyGen(const unsigned char* seed, KeyPair& out);

//! Sign as the standard's external function does with an empty context string.
//! randomizer is ML_DSA_RANDOMIZER_SIZE bytes; all zero is the standard's
//! deterministic variant.
bool MlDsaSign(const std::vector<unsigned char>& secret, const unsigned char* msg, size_t msg_size,
               const unsigned char* randomizer, std::vector<unsigned char>& sig);

bool MlDsaVerify(const std::vector<unsigned char>& pub, const unsigned char* msg, size_t msg_size,
                 const std::vector<unsigned char>& sig);

} // namespace pqsig

#endif // GRIDCOIN_CRYPTO_PQSIG_H

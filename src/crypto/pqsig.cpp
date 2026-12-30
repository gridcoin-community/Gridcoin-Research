// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <crypto/pqsig.h>

#include <mldsa_native.h>
#include <slh_dsa.h>

#include <cstdint>

namespace pqsig {
namespace {
//! FIPS 204's external function signs (0, context length, context, message).
//! With an empty context that prefix is two zero bytes.
const uint8_t ML_DSA_EMPTY_CONTEXT_PREFIX[2] = {0, 0};

// The lengths in pqsig.h are the library's own for the parameter set it is
// built with. A build with another set stops here instead of writing past a
// buffer. The SLH-DSA lengths are checked against the library when it runs.
static_assert(ML_DSA_PUBLIC_KEY_SIZE == MLDSA_PUBLICKEYBYTES(MLD_CONFIG_PARAMETER_SET), "ML-DSA public key length");
static_assert(ML_DSA_SECRET_KEY_SIZE == MLDSA_SECRETKEYBYTES(MLD_CONFIG_PARAMETER_SET), "ML-DSA secret key length");
static_assert(ML_DSA_SIGNATURE_SIZE == MLDSA_BYTES(MLD_CONFIG_PARAMETER_SET), "ML-DSA signature length");
static_assert(ML_DSA_SEED_SIZE == MLDSA_SEEDBYTES, "ML-DSA seed length");
static_assert(ML_DSA_RANDOMIZER_SIZE == MLDSA_RNDBYTES, "ML-DSA randomizer length");
} // anonymous namespace

bool SlhDsaKeyGen(const unsigned char* sk_seed, const unsigned char* sk_prf, const unsigned char* pk_seed,
                  Span<unsigned char> secret, Span<unsigned char> pub)
{
    const slh_param_t* const prm = &slh_dsa_sha2_128s;

    if (slh_pk_sz(prm) != SLH_DSA_PUBLIC_KEY_SIZE || slh_sk_sz(prm) != SLH_DSA_SECRET_KEY_SIZE) {
        return false;
    }

    if (secret.size() != SLH_DSA_SECRET_KEY_SIZE || pub.size() != SLH_DSA_PUBLIC_KEY_SIZE) {
        return false;
    }

    return slh_keygen_internal(secret.data(), pub.data(), sk_seed, sk_prf, pk_seed, prm) == 0;
}

bool SlhDsaKeyGen(const unsigned char* sk_seed, const unsigned char* sk_prf, const unsigned char* pk_seed, KeyPair& out)
{
    out.secret.assign(SLH_DSA_SECRET_KEY_SIZE, 0);
    out.pub.assign(SLH_DSA_PUBLIC_KEY_SIZE, 0);

    return SlhDsaKeyGen(sk_seed, sk_prf, pk_seed, Span<unsigned char>(out.secret), Span<unsigned char>(out.pub));
}

bool SlhDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
                const unsigned char* randomizer, Span<unsigned char> sig)
{
    const slh_param_t* const prm = &slh_dsa_sha2_128s;

    if (secret.size() != SLH_DSA_SECRET_KEY_SIZE || sig.size() != SLH_DSA_SIGNATURE_SIZE
        || slh_sig_sz(prm) != SLH_DSA_SIGNATURE_SIZE) {
        return false;
    }

    return slh_sign(sig.data(), msg, msg_size, nullptr, 0, secret.data(), randomizer, prm) == SLH_DSA_SIGNATURE_SIZE;
}

bool SlhDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
                const unsigned char* randomizer, std::vector<unsigned char>& sig)
{
    sig.assign(SLH_DSA_SIGNATURE_SIZE, 0);

    if (!SlhDsaSign(secret, msg, msg_size, randomizer, Span<unsigned char>(sig))) {
        sig.clear();
        return false;
    }

    return true;
}

bool SlhDsaVerify(Span<const unsigned char> pub, const unsigned char* msg, size_t msg_size,
                  Span<const unsigned char> sig)
{
    if (pub.size() != SLH_DSA_PUBLIC_KEY_SIZE || sig.size() != SLH_DSA_SIGNATURE_SIZE) {
        return false;
    }

    // slh_verify returns 1 for a valid signature and 0 otherwise.
    return slh_verify(msg, msg_size, sig.data(), sig.size(), nullptr, 0, pub.data(), &slh_dsa_sha2_128s) == 1;
}

bool MlDsaKeyGen(const unsigned char* seed, Span<unsigned char> secret, Span<unsigned char> pub)
{
    if (secret.size() != ML_DSA_SECRET_KEY_SIZE || pub.size() != ML_DSA_PUBLIC_KEY_SIZE) {
        return false;
    }

    return mldsa_keypair_internal(pub.data(), secret.data(), seed) == 0;
}

bool MlDsaKeyGen(const unsigned char* seed, KeyPair& out)
{
    out.secret.assign(ML_DSA_SECRET_KEY_SIZE, 0);
    out.pub.assign(ML_DSA_PUBLIC_KEY_SIZE, 0);

    return MlDsaKeyGen(seed, Span<unsigned char>(out.secret), Span<unsigned char>(out.pub));
}

bool MlDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
               const unsigned char* randomizer, Span<unsigned char> sig)
{
    if (secret.size() != ML_DSA_SECRET_KEY_SIZE || sig.size() != ML_DSA_SIGNATURE_SIZE) {
        return false;
    }

    return mldsa_signature_internal(sig.data(), msg, msg_size, ML_DSA_EMPTY_CONTEXT_PREFIX,
                                    sizeof(ML_DSA_EMPTY_CONTEXT_PREFIX), randomizer, secret.data(), 0) == 0;
}

bool MlDsaSign(Span<const unsigned char> secret, const unsigned char* msg, size_t msg_size,
               const unsigned char* randomizer, std::vector<unsigned char>& sig)
{
    sig.assign(ML_DSA_SIGNATURE_SIZE, 0);

    if (!MlDsaSign(secret, msg, msg_size, randomizer, Span<unsigned char>(sig))) {
        sig.clear();
        return false;
    }

    return true;
}

bool MlDsaVerify(Span<const unsigned char> pub, const unsigned char* msg, size_t msg_size,
                 Span<const unsigned char> sig)
{
    if (pub.size() != ML_DSA_PUBLIC_KEY_SIZE || sig.size() != ML_DSA_SIGNATURE_SIZE) {
        return false;
    }

    // mldsa_verify_internal returns 0 for a valid signature and a negative code otherwise.
    return mldsa_verify_internal(sig.data(), msg, msg_size, ML_DSA_EMPTY_CONTEXT_PREFIX,
                                 sizeof(ML_DSA_EMPTY_CONTEXT_PREFIX), pub.data(), 0) == 0;
}

} // namespace pqsig

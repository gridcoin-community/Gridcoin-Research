// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <sigscheme_node.h>

#include <chain.h>
#include <chainparams.h>
#include <key.h>
#include <logging.h>
#include <pubkey.h>
#include <span.h>
#include <support/cleanse.h>
#include <uint256.h>

#include <algorithm>
#include <utility>

namespace sigscheme {
int TipHeight() noexcept
{
    // The tip's height is -1 while no block is loaded, which is not a height.
    return std::max(g_tip_height.load(), 0);
}

int NextBlockHeight() noexcept
{
    return g_tip_height.load() + 1;
}

bool SignDigest(const CKey& key,
                const CPubKey& held_public_key,
                const Role role,
                const SignedKind kind,
                const int height,
                const uint256& digest,
                std::vector<unsigned char>& sig)
{
    const SecretBytes secret(key.begin(), key.end());

    const SignResult result = Params().SignatureSchemes().Sign(
        Algorithm::ECDSA_SECP256K1, role, height, kind, MakeUCharSpan(digest), secret,
        MakeUCharSpan(held_public_key), sig);

    if (result != SignResult::OK) {
        LogPrintf("WARNING: %s: not signed (role %d, kind %d, height %d): %s", __func__,
                  static_cast<int>(role), static_cast<int>(kind), height, SignResultName(result));
        return false;
    }

    return true;
}

bool SignMessageDigestCompact(const CKey& key,
                              const CPubKey& held_public_key,
                              const int height,
                              const uint256& digest,
                              std::vector<unsigned char>& sig)
{
    sig.clear();

    const auto refused = [height, func = __func__](const SignResult result) {
        LogPrintf("WARNING: %s: not signed (role %d, kind %d, height %d): %s", func,
                  static_cast<int>(Role::OWN), static_cast<int>(SignedKind::SIGNED_MESSAGE), height,
                  SignResultName(result));
        return false;
    };

    if (!Params().SignatureSchemes().MayServe(Algorithm::ECDSA_SECP256K1, Role::OWN, height)) {
        return refused(SignResult::NOT_PERMITTED);
    }

    std::vector<unsigned char> made;

    if (!key.SignCompact(digest, made)) {
        memory_cleanse(made.data(), made.size());
        return refused(SignResult::SIGN_FAILED);
    }

    CPubKey recovered;

    if (!recovered.RecoverCompact(digest, made) || recovered != held_public_key) {
        // What is not released is wiped, as the dispatcher wipes it.
        memory_cleanse(made.data(), made.size());
        return refused(SignResult::DOES_NOT_VERIFY);
    }

    sig = std::move(made);

    return true;
}

} // namespace sigscheme

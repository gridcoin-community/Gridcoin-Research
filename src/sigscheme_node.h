// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_SIGSCHEME_NODE_H
#define GRIDCOIN_SIGSCHEME_NODE_H

#include <sigscheme.h>

#include <vector>

class CKey;
class CPubKey;
class uint256;

//! EXPERIMENTAL. How the node signs with a key of the key class: through the
//! dispatcher of the selected chain (SignatureSchemes() in chainparams.h). Every
//! signature the node makes goes through one of the two functions here.
//! SignDigest signs through the dispatcher. SignMessageDigestCompact asks the
//! dispatcher whether the key may sign and has the key class make the
//! signature, which is of a form the dispatcher does not make.
//!
//! Both take the height whose rules apply, with no default, and SignDigest
//! takes the role the key serves; a signed message is always an owner's. The
//! caller names the height in the argument: the block's own height for a block
//! and the claim it carries, NextBlockHeight() for a transaction and what a
//! transaction carries, and TipHeight() for what is in no block.
//!
//! held_public_key is the public key the caller holds for the key, read from
//! where it is kept: the wallet's entry, the script or the record that names
//! it. A signature is released only if it verifies against that key, so a
//! secret key that is not the held key's signs nothing.
//!
//! Some callers have only the public key that the secret key itself gives, so
//! the check there proves only that the signing did not fail. A scraper's
//! manifest names its key from the key it is signed with
//! (CScraperManifest::addManifest). Which operator key a pool's entry is judged
//! against, the registry's or the entry's own, is decided in validation and is
//! not known to PoolRegisterPayload::Sign. And a key store whose keys are not
//! encrypted derives the public key from the secret key when it is asked for it
//! (CKeyStore::GetPubKey), which a transaction input and a signed message use.
//!
//! A refusal is logged with its reason, and sig is left empty.
namespace sigscheme {

//! The height whose rules are in force now, for what is in no block: the
//! height of the node's tip, or of the first block while no block is loaded.
//! The tip is read without cs_main (g_tip_height), so a signer that does not
//! hold cs_main gets the height of a recent tip. That is enough to choose the
//! rules to sign under: the node that judges the signature decides.
[[nodiscard]] int TipHeight() noexcept;

//! The height of the block after the tip, the first that can carry what is
//! signed now. It is the first block's height while no block is loaded.
[[nodiscard]] int NextBlockHeight() noexcept;

//! Sign a 32-byte digest with an elliptic-curve key. The signature is the one
//! the key class makes for the digest, byte for byte.
[[nodiscard]] bool SignDigest(const CKey& key,
                              const CPubKey& held_public_key,
                              Role role,
                              SignedKind kind,
                              int height,
                              const uint256& digest,
                              std::vector<unsigned char>& sig);

//! Sign a signed message's digest with an address's elliptic-curve key. Such a
//! signature is compact and recoverable, and the key class makes it: the
//! dispatcher has no such kind for this scheme (SignsKind). The dispatcher is
//! asked whether the key may own at the height, and the signature is released
//! only if held_public_key is the key it recovers.
[[nodiscard]] bool SignMessageDigestCompact(const CKey& key,
                                            const CPubKey& held_public_key,
                                            int height,
                                            const uint256& digest,
                                            std::vector<unsigned char>& sig);

} // namespace sigscheme

#endif // GRIDCOIN_SIGSCHEME_NODE_H

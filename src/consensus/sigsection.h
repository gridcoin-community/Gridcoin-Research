// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_CONSENSUS_SIGSECTION_H
#define GRIDCOIN_CONSENSUS_SIGSECTION_H

#include <primitives/transaction.h>
#include <sigscheme.h>
#include <uint256.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

//! How a transaction's signature section is judged against the coins the transaction spends, from
//! block version 16. The rules read no chain: a transaction, its coins, a height, the block's script
//! flags and a schedule give one answer. VerifyEntry() alone keeps anything, a verdict in the
//! process's signature cache, under that cache's own lock.
namespace sigsection {

//! The three hashes that every entry of one transaction signs over, each a single SHA-256. They are
//! the same for every entry, so they are computed once for a transaction.
struct TxDigests
{
    uint256 base_part; //!< The base part, with every input's script written as empty.
    uint256 coins;     //!< The coins spent: for each input in order, the coin as an output is written.
    uint256 addresses; //!< The section's list of addresses, as the section writes it.
};

//! The three hashes of a transaction that holds a section.
//!
//! \param coins The outputs the transaction's inputs spend, one for each input, in the inputs' order.
TxDigests ComputeTxDigests(const CTransaction& tx, const std::vector<CTxOut>& coins);

//! The 32 bytes the key of an entry signs, as the payload of the kind "transaction": the tagged hash
//! "Gridcoin/sighash" over the three hashes and the entry's list of inputs as the section writes it,
//! its count and then each position. A handler signs the kind's tag, which names the network,
//! followed by these bytes.
uint256 EntryPayload(const TxDigests& digests, const std::vector<uint32_t>& inputs);

//! One signature that remains to be verified once a section has passed CheckInputs().
struct EntryCheck
{
    sigscheme::Algorithm algorithm;
    sigscheme::Role role;
    uint256 payload;
    const TxSignatureEntry* entry; //!< In the transaction given to CheckInputs(), which must outlive this.
};

//! What CheckInputs() found.
struct InputsResult
{
    //! For each input, whether it spends a coin of one of the two post-quantum shapes. Such an input
    //! is satisfied by the section, and its script is not run as an input script is.
    std::vector<bool> new_form;

    //! One for each entry of the section. The transaction is valid only if each verifies.
    std::vector<EntryCheck> to_verify;
};

//! Judge a transaction against the coins it spends, in everything about its section but the
//! signatures themselves:
//!
//! - an input that spends a coin of a new shape has an empty script, and the transaction holds a
//!   section exactly when it has such an input;
//! - the addresses shown are the distinct new addresses the inputs spend, each once, in the order of
//!   the first input that spends each, and each hashes to the 32 bytes of its coins;
//! - a script shown is no more than 10,000 bytes, and has no more than 1,000 arguments of no more
//!   than 520 bytes each;
//! - the entries are in ascending order of algorithm tag and then key, none twice, each of an
//!   algorithm whose keys may own at the height;
//! - an entry's positions are in ascending order, none twice, at least one, each an input of a new
//!   shape;
//! - an input at a two-part address is listed by exactly one entry, whose key has the identifier that
//!   is the address's owner part;
//! - an input at a script address runs the script shown with the arguments shown, and the script ends
//!   with exactly one value, a true one;
//! - every position an entry lists was used by that entry's key.
//!
//! A coinstake that spends a coin of a new shape is refused here until a block can be signed by the
//! staking key of such a coin.
//!
//! \param coins        The outputs the inputs spend, one for each input, in the inputs' order.
//! \param height       The height of the block the transaction is judged for.
//! \param script_flags The script verification flags of that height.
//! \param dispatcher   The chain's signature schedule, which also names the network.
//! \param[out] result  Filled when true is returned.
//! \param[out] reason  A short word for the rule that failed, when false is returned.
bool CheckInputs(const CTransaction& tx,
                 const std::vector<CTxOut>& coins,
                 int height,
                 unsigned int script_flags,
                 const sigscheme::Dispatcher& dispatcher,
                 InputsResult& result,
                 std::string& reason);

//! The hash under which the verdict on an entry is remembered: over everything the verdict depends
//! on. That is the network, whose name is in what a key signs; the algorithm's tag and the role the
//! key serves; the height from which the revision that judges the algorithm holds, since a later
//! revision may judge by other rules; the payload; the key; and the signature. Nothing where the
//! algorithm has no revision at the height, and then no verdict is remembered. It is a name for a
//! cache and no part of any rule.
std::optional<uint256> EntryCacheKey(const EntryCheck& check, int height, const sigscheme::Dispatcher& dispatcher);

//! Whether the signature of an entry verifies: the costly step, a function of the entry's bytes, the
//! payload, the height and the schedule. A verification that succeeded is remembered in the signature cache under
//! EntryCacheKey(), so that an entry verified when its transaction entered the pool is not verified
//! again in its block.
bool VerifyEntry(const EntryCheck& check, int height, const sigscheme::Dispatcher& dispatcher);

} // namespace sigsection

#endif // GRIDCOIN_CONSENSUS_SIGSECTION_H

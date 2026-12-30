// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_POLICY_POLICY_H
#define BITCOIN_POLICY_POLICY_H

#include "script.h"
#include "validation.h"

/**
 * Mandatory script verification flags: the base that STANDARD_SCRIPT_VERIFY_FLAGS
 * is built on, which feeds wallet signing, PSGT and raw-transaction checks.
 *
 * Note that this does not affect consensus validity; see GetBlockScriptFlags()
 * for that.
 */
static constexpr unsigned int MANDATORY_SCRIPT_VERIFY_FLAGS{SCRIPT_VERIFY_P2SH |
                                                            SCRIPT_VERIFY_DERSIG |
                                                            SCRIPT_VERIFY_NULLDUMMY};

/**
 * Standard script verification flags that standard transactions will comply
 * with. However we do not ban/disconnect nodes that forward txs violating
 * the additional (non-mandatory) rules here, to improve forwards and
 * backwards compatibility.
 */
static constexpr unsigned int STANDARD_SCRIPT_VERIFY_FLAGS{MANDATORY_SCRIPT_VERIFY_FLAGS |
                                                             SCRIPT_VERIFY_STRICTENC |
                                                             SCRIPT_VERIFY_MINIMALDATA |
                                                             SCRIPT_VERIFY_DISCOURAGE_UPGRADABLE_NOPS |
                                                             SCRIPT_VERIFY_CLEANSTACK |
                                                             SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY |
                                                             SCRIPT_VERIFY_CHECKSEQUENCEVERIFY |
                                                             SCRIPT_VERIFY_LOW_S};

/**
 * Script verification flags that close signature malleability, activated as
 * CONSENSUS at block version 15 by GetBlockScriptFlags().
 *
 * Named for what they are rather than where they are applied: v15 turns them on
 * for relay and for block validity at the same height, so there is no window in
 * which a staker assembles a block from its own mempool that its peers reject.
 *
 * These close what the crypto layer leaves open by design -- pubkey.cpp
 * normalizes high-S on verification and documents that enforcement belongs to
 * SCRIPT_VERIFY_LOW_S, which nothing was setting. Safe to require because
 * CKey::Sign() produces low-S, canonical-DER signatures by construction, so no
 * transaction this wallet has ever produced is affected.
 */
static constexpr unsigned int V15_SCRIPT_VERIFY_FLAGS{SCRIPT_VERIFY_LOW_S |
                                                      SCRIPT_VERIFY_DERSIG |
                                                      SCRIPT_VERIFY_STRICTENC |
                                                      SCRIPT_VERIFY_NULLDUMMY |
                                                      SCRIPT_VERIFY_MINIMALDATA |
                                                      SCRIPT_VERIFY_CLEANSTACK};

/** For convenience, standard but not mandatory verify flags. These feed wallet
 *  signing, PSGT, and raw-transaction sanity checks only. The mempool's
 *  policy-tier script flags for input connection live in
 *  POLICY_SCRIPT_VERIFY_FLAGS (validation.cpp) -- extend that set, not this
 *  one, to add a relay-policy script rule. */
static constexpr unsigned int STANDARD_NOT_MANDATORY_VERIFY_FLAGS{STANDARD_SCRIPT_VERIFY_FLAGS & ~MANDATORY_SCRIPT_VERIFY_FLAGS};

/** The largest signature section relay passes with one transaction, in bytes, the two bytes of its marker
 *  included. A transaction's base part is held to MAX_STANDARD_TX_SIZE, as a whole transaction always was. */
static constexpr unsigned int MAX_STANDARD_TX_SIGSECTION_SIZE = 160000;

bool IsStandard(const CScript& scriptPubKey, txnouttype& whichType);

/** Whether relay passes what a signature section shows for its script addresses: each script is a known
 *  template, the multisignature over key identifiers or the hash time-locked contract over them, with the
 *  arguments that template takes and no others. Any other script is valid where the rules allow it and
 *  waits for a staker's own block, as a script that is not standard always did.
 */
bool AreShownScriptsStandard(const TxSignatureSection& section);

/** Check for standard transaction types
    @return True if all outputs (scriptPubKeys) use only standard transaction forms
*/
bool IsStandardTx(const CTransaction& tx) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

/** Check for standard transaction types
    @param[in] tx   Transaction to check
    @param[in] mapInputs	Map of previous transactions that have outputs tx is spending
    @param[in] v16_rules  The caller's determination that the next block, the first that can hold tx, is
                         version 16 or more. An input that spends a coin at an address of a post-quantum
                         form is standard only then. Defaults to false, so a caller with no chain at hand
                         is unaffected.
    @return True if all inputs (scriptSigs) use only standard transaction forms
    @see FetchInputs
*/
bool AreInputsStandard(const CTransaction& tx, const MapPrevTx& mapInputs, bool v16_rules = false);

//!
//! \brief Gets the minimum number of connections required for a wallet to stake.
//!
//! \return unsigned int minimum number of connections to stake
//!
unsigned int GetMinimumConnectionsRequiredForStaking();

//!
//! \brief Gets the maximum number of inputs supported for a UTXO consolidation transaction to ensure
//! the transaction does not exceed the maximum size and fail as a result.
//!
//! \return unsigned int maximum number of consolidation inputs.
//!
unsigned int GetMaxInputsForConsolidationTxn();

#endif // BITCOIN_POLICY_POLICY_H

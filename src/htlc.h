// Copyright (c) 2024-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_HTLC_H
#define GRIDCOIN_HTLC_H

#include "script.h"

#include <vector>

class CPubKey;

/**
 * The size in bytes of the preimage that the claim branch of an HTLC redeem script in the SECRET_32 form takes.
 */
constexpr size_t HTLC_PREIMAGE_SIZE = 32;

/**
 * The form of an HTLC redeem script.
 */
enum class HTLCForm
{
    //! The claim branch takes a preimage of any size the script rules take. createhtlc wrote this form before it
    //! wrote SECRET_32, and claimhtlc and refundhtlc spend an output that pays to it as before.
    ANY_SECRET_SIZE,
    //! The claim branch takes a preimage of HTLC_PREIMAGE_SIZE bytes and no other size. createhtlc writes this form.
    SECRET_32,
};

/**
 * Create an HTLC (Hash Time-Locked Contract) redeem script.
 *
 * The script template in the SECRET_32 form is:
 *   OP_IF
 *     OP_SIZE <32> OP_EQUALVERIFY OP_SHA256 <hash> OP_EQUALVERIFY <receiver_pubkey> OP_CHECKSIG
 *   OP_ELSE
 *     <timeout> OP_CHECKLOCKTIMEVERIFY OP_DROP <sender_pubkey> OP_CHECKSIG
 *   OP_ENDIF
 *
 * The ANY_SECRET_SIZE form is the same script without OP_SIZE <32> OP_EQUALVERIFY.
 *
 * @param hash              SHA256 hash of the preimage (32 bytes)
 * @param receiver_pubkey   Public key of the receiver (claim path)
 * @param sender_pubkey     Public key of the sender (refund path)
 * @param timeout           Absolute locktime for the refund path
 * @param form              The form of the script
 * @return The constructed HTLC redeem script
 */
CScript CreateHTLCScript(
    const std::vector<unsigned char>& hash,
    const CPubKey& receiver_pubkey,
    const CPubKey& sender_pubkey,
    int64_t timeout,
    HTLCForm form);

/**
 * Create the scriptSig to claim an HTLC output (preimage + signature path).
 *
 * @param sig            Signature from the receiver
 * @param preimage       The preimage whose SHA256 matches the hash in the script
 * @param redeemScript   The full HTLC redeem script
 * @return The scriptSig for the claim spending transaction
 */
CScript CreateHTLCClaimScript(
    const std::vector<unsigned char>& sig,
    const std::vector<unsigned char>& preimage,
    const CScript& redeemScript);

/**
 * Create the scriptSig to refund an HTLC output (timeout path).
 *
 * @param sig            Signature from the sender
 * @param redeemScript   The full HTLC redeem script
 * @return The scriptSig for the refund spending transaction
 */
CScript CreateHTLCRefundScript(
    const std::vector<unsigned char>& sig,
    const CScript& redeemScript);

/**
 * Parse an HTLC redeem script to extract its components.
 *
 * @param script        The script to parse
 * @param hash_out      Receives the SHA256 hash (32 bytes)
 * @param receiver_out  Receives the receiver's public key
 * @param sender_out    Receives the sender's public key
 * @param timeout_out   Receives the absolute locktime
 * @param form_out      Receives the form of the script
 * @return true if the script matches the HTLC template in one of its two forms
 */
bool ParseHTLCScript(
    const CScript& script,
    std::vector<unsigned char>& hash_out,
    CPubKey& receiver_out,
    CPubKey& sender_out,
    int64_t& timeout_out,
    HTLCForm& form_out);

/**
 * Get the number of items that the scriptSig of a spend of an HTLC output carries besides the redeem script.
 *
 * A claim carries a signature, the preimage and the selector of the claim branch (OP_TRUE). A refund carries a
 * signature and the selector of the refund branch (OP_FALSE). The memory pool takes a spend of an HTLC output as
 * standard in these two forms and no other (AreInputsStandard), whichever form the redeem script has.
 *
 * @param redeem_script  The redeem script of the output the input spends.
 * @param stack          The items the scriptSig pushes, in order, the redeem script last.
 * @return 3 for a claim and 2 for a refund; -1 if the redeem script is not the script CreateHTLCScript() writes for
 * the fields and the form ParseHTLCScript() reads from it, or the item before the redeem script is neither selector.
 */
int HTLCScriptSigArgsExpected(
    const CScript& redeem_script,
    const std::vector<std::vector<unsigned char>>& stack);

/**
 * Create the script of an HTLC at a script address (block version 16). It is the template of the SECRET_32 form with
 * each party named by the 32-byte identifier of its key where a redeem script has the key: inside the script of a
 * script address a check names a key by its identifier, and the key's signature is in the transaction's signature
 * section.
 *
 * A spend shows the script with its arguments. A claim's arguments are the preimage and then the selector of the
 * claim branch, the one byte 0x01. A refund's argument is the selector of the refund branch alone, an empty item.
 *
 * The timeout is written as pushed bytes. For a timeout of 1 to 16 the block's script rules ask for the number's
 * own opcode, so the refund branch of such a script fails. Every such time is long past; a caller that takes a
 * timeout from a user refuses those values.
 */
CScript CreateHTLCKeyIdScript(
    const std::vector<unsigned char>& hash,
    const uint256& receiver_key_id,
    const uint256& sender_key_id,
    int64_t timeout);

/**
 * Parse the script of an HTLC at a script address.
 *
 * @return true if the script matches the HTLC template in the SECRET_32 form with two 32-byte items for the parties
 */
bool ParseHTLCKeyIdScript(
    const CScript& script,
    std::vector<unsigned char>& hash_out,
    uint256& receiver_out,
    uint256& sender_out,
    int64_t& timeout_out);

/**
 * Get the number of arguments that a spend of an HTLC at a script address shows with the script. The memory pool
 * takes such a spend as standard in these two forms and no other.
 *
 * @param script     The script shown.
 * @param arguments  The arguments shown, in order, the selector last.
 * @return 2 for a claim and 1 for a refund; -1 if the script is not the script CreateHTLCKeyIdScript() writes for
 * the fields ParseHTLCKeyIdScript() reads from it, or the last argument is neither selector.
 */
int HTLCKeyIdArgsExpected(
    const CScript& script,
    const std::vector<std::vector<unsigned char>>& arguments);

#endif // GRIDCOIN_HTLC_H

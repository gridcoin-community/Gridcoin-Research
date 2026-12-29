// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

// NOTE: This file is intended to be customised by the end user, and includes only local node policy logic

#include <policy/policy.h>

#include "chain.h"
#include "consensus/consensus.h"
#include "consensus/tx_verify.h"
#include "htlc.h"

bool IsStandard(const CScript& scriptPubKey, txnouttype& whichType)
{
    std::vector<valtype> vSolutions;
    if (!Solver(scriptPubKey, whichType, vSolutions))
        return false;

    if (whichType == TX_MULTISIG)
    {
        unsigned char m = vSolutions.front()[0];
        unsigned char n = vSolutions.back()[0];
        // Support up to x-of-3 multisig txns as standard
        if (n < 1 || n > 3)
            return false;
        if (m < 1 || m > n)
            return false;
    }

    return whichType != TX_NONSTANDARD;
}

bool AreShownScriptsStandard(const TxSignatureSection& section)
{
    for (const TxShownAddress& shown : section.addresses) {
        const TxShownScriptAddress* const script = shown.Script();

        if (script == nullptr) {
            continue;
        }

        int required;
        std::vector<uint256> key_ids;

        // A multisignature takes no argument: its signers are entries of the section.
        if (MatchKeyIdMultisig(script->script, required, key_ids)) {
            if (!script->arguments.empty()) {
                return false;
            }

            continue;
        }

        const int expected = HTLCKeyIdArgsExpected(script->script, script->arguments);

        if (expected < 0 || script->arguments.size() != static_cast<size_t>(expected)) {
            return false;
        }
    }

    return true;
}

bool IsStandardTx(const CTransaction& tx) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    std::string reason = "";

    // The version relay passes follows the next block, the first that can hold this transaction: no
    // more than 2 while that block is below version 16, and 3 from it.
    const int highest_version = IsV16Enabled(nBestHeight + 1) ? TX_SIGSECTION_VERSION : CTransaction::CURRENT_VERSION;

    if (tx.nVersion > highest_version)
        return false;

    // Treat non-final transactions as non-standard to prevent a specific type
    // of double-spend attack, as well as DoS attacks. (if the transaction
    // can't be mined, the attacker isn't expending resources broadcasting it)
    // Basically we don't want to propagate transactions that can't included in
    // the next block.
    //
    // However, IsFinalTx() is confusing... Without arguments, it uses
    // chainActive.Height() to evaluate nLockTime; when a block is accepted, chainActive.Height()
    // is set to the value of nHeight in the block. However, when IsFinalTx()
    // is called within CBlock::AcceptBlock(), the height of the block *being*
    // evaluated is what is used. Thus if we want to know if a transaction can
    // be part of the *next* block, we need to call IsFinalTx() with one more
    // than chainActive.Height().
    //
    // Timestamps on the other hand don't get any special treatment, because we
    // can't know what timestamp the next block will have, and there aren't
    // timestamp applications where it matters.
    if (!IsFinalTx(tx, nBestHeight + 1)) {
        return false;
    }
    // nTime has different purpose from nLockTime but can be used in similar attacks
    if (tx.nTime > FutureDrift(GetAdjustedTime(), nBestHeight + 1)) {
        return false;
    }

    // Extremely large transactions with lots of inputs can cost the network
    // almost as much to process as they cost the sender in fees, because
    // computing signature hashes is O(ninputs*txsize). Limiting transactions
    // to MAX_STANDARD_TX_SIZE mitigates CPU exhaustion attacks.
    //
    // The base part is held to MAX_STANDARD_TX_SIZE. For a transaction with no signature section that is
    // the whole transaction, as before. A section has its own bound, and relay passes what it shows for a
    // script address only where that is a known template.
    unsigned int sz = GetSerializeSize(tx, SER_NETWORK | SER_SKIPSIGSECTION, CTransaction::CURRENT_VERSION);
    if (sz >= MAX_STANDARD_TX_SIZE)
        return false;

    if (tx.sig_section.has_value()) {
        if (GetSigSectionSize(tx) > MAX_STANDARD_TX_SIGSECTION_SIZE)
            return false;

        if (!AreShownScriptsStandard(*tx.sig_section))
            return false;
    }

    for (auto const& txin : tx.vin)
    {

        // Biggest 'standard' txin is a 15-of-15 P2SH multisig with compressed
        // keys. (remember the 520 byte limit on redeemScript size) That works
        // out to a (15*(33+1))+3=513 byte redeemScript, 513+1+15*(73+1)=1624
        // bytes of scriptSig, which we round off to 1650 bytes for some minor
        // future-proofing. That's also enough to spend a 20-of-20
        // CHECKMULTISIG scriptPubKey, though such a scriptPubKey is not
        // considered standard)

        if (txin.scriptSig.size() > 1650)
            return false;
        if (!txin.scriptSig.IsPushOnly())
            return false;
        if (fEnforceCanonical && !txin.scriptSig.HasCanonicalPushes()) {
            return false;
        }
    }

    unsigned int nDataOut = 0;
    txnouttype whichType;
    for (auto const& txout : tx.vout) {
        if (!::IsStandard(txout.scriptPubKey, whichType))
            return false;
        // An output to an address of a post-quantum form is standard from block version 16, by the rules of
        // the next block, which is the first that can hold this transaction.
        if (IsPostQuantumOutputType(whichType) && !IsV16Enabled(nBestHeight + 1))
            return false;
        if (whichType == TX_NULL_DATA)
            nDataOut++;
        if (txout.nValue == 0)
            return false;
        if (fEnforceCanonical && !txout.scriptPubKey.HasCanonicalPushes()) {
            return false;
        }
    }

    // not more than one data txout per non-data txout is permitted
    // only one data txout is permitted too
    if (nDataOut > 1 && nDataOut > tx.vout.size()/2)
    {
        reason = "multi-op-return";
        return false;
    }

    return true;
}

// Check transaction inputs, and make sure any
// pay-to-script-hash transactions are evaluating IsStandard scripts
//
// Why bother? To avoid denial-of-service attacks; an attacker
// can submit a standard HASH... OP_EQUAL transaction,
// which will get accepted into blocks. The redemption
// script can be anything; an attacker could use a very
// expensive-to-check-upon-redemption script like:
//   DUP CHECKSIG DROP ... repeated 100 times... OP_1
//
bool AreInputsStandard(const CTransaction& tx, const MapPrevTx& mapInputs, const bool v16_rules)
{
    if (tx.IsCoinBase())
        return true; // Coinbases don't use vin normally

    for (unsigned int i = 0; i < tx.vin.size(); i++)
    {
        const CTxOut& prev = GetOutputFor(tx.vin[i], mapInputs);

        std::vector<std::vector<unsigned char>> vSolutions;
        txnouttype whichType;
        // get the scriptPubKey corresponding to this input:
        const CScript& prevScript = prev.scriptPubKey;
        if (!Solver(prevScript, whichType, vSolutions))
            return false;

        // A coin at an address of a post-quantum form is spent from block version 16 by an input with
        // an empty script, and the signature section satisfies it. ConnectInputs() judges the section,
        // and IsStandardTx() what it shows. Below that version a spend of such a coin is not standard,
        // as before.
        if (IsPostQuantumOutputType(whichType))
        {
            if (!v16_rules || !tx.vin[i].scriptSig.empty())
                return false;

            continue;
        }

        int nArgsExpected = ScriptSigArgsExpected(whichType, vSolutions);
        if (nArgsExpected < 0)
            return false;

        // Transactions with extra stuff in their scriptSigs are
        // non-standard. Note that this EvalScript() call will
        // be quick, because if there are any operations
        // beside "push data" in the scriptSig the
        // IsStandard() call returns false
        std::vector<std::vector<unsigned char>> stack;
        if (!EvalScript(stack, tx.vin[i].scriptSig, SCRIPT_VERIFY_NONE, tx, i))            return false;

        if (whichType == TX_SCRIPTHASH)
        {
            if (stack.empty())
                return false;
            CScript subscript(stack.back().begin(), stack.back().end());
            std::vector<std::vector<unsigned char>> vSolutions2;
            txnouttype whichType2;
            int tmpExpected;

            if (Solver(subscript, whichType2, vSolutions2)) {
                if (whichType2 == TX_SCRIPTHASH)
                    return false;

                tmpExpected = ScriptSigArgsExpected(whichType2, vSolutions2);
            } else {
                // The redeem script of a hash time-locked contract is not one of Solver's templates. A spend of
                // the script createhtlc writes, or of the one it wrote before the script checked the size of the
                // preimage, is standard in the two forms claimhtlc and refundhtlc write, each of which runs one
                // signature check, and in no other form.
                tmpExpected = HTLCScriptSigArgsExpected(subscript, stack);
            }

            if (tmpExpected < 0)
                return false;
            nArgsExpected += tmpExpected;
        }

        if (stack.size() != (unsigned int)nArgsExpected)
            return false;
    }

    return true;
}

unsigned int GetMinimumConnectionsRequiredForStaking()
{
    return OnTestnet() ? 1 : 3;
}

unsigned int GetMaxInputsForConsolidationTxn()
{
    return (unsigned int) 600;
}


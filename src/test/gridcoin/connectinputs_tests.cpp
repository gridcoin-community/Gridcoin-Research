// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <validation.h>
#include <chainparams.h>
#include <clientversion.h>
#include <consensus/sigsection.h>
#include <sigscheme.h>
#include <policy/policy.h>
#include <gridcoin/superblock.h>
#include <gridcoin/contract/contract.h>
#include <gridcoin/claim.h>
#include <gridcoin/tx_message.h>
#include <consensus/consensus.h>
#include <algorithm>
#include <limits>
#include <string>
#include <vector>
#include <tinyformat.h>
#include <util/system.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <txdb.h>
#include <primitives/transaction.h>
#include <key.h>
#include <pubkey.h>

#include <boost/test/unit_test.hpp>

#include "test/sigsection_test_helpers.h"
#include "test/state_guard.h"


BOOST_AUTO_TEST_SUITE(connectinputs_tests)

//!
//! A transaction carrying an already-spent outpoint costs no signature
//! verifications, whatever position that outpoint occupies.
//!
//! This is the ordering guarantee, and it is invisible to a test that only
//! checks the return value: the transaction is rejected either way. What the
//! conflict pre-scan changes is the COST of rejecting it. With the conflict
//! check interleaved in the signature loop, every input ahead of the
//! conflicting one is verified first -- at MAX_STANDARD_TX_SIZE roughly 675
//! ECDSA operations under cs_main, for a transaction that was never going to be
//! accepted, and which earns the sender no misbehaviour score.
//!
//! The signatures here are deliberately junk. They are never reached, which is
//! the entire assertion; if a regression reaches them the count moves and this
//! fails regardless of whether they would have verified.
//!
BOOST_AUTO_TEST_CASE(a_conflicting_input_costs_no_signature_verifications)
{
    LOCK(cs_main);

    CBlockIndex index;
    index.nHeight = nGrandfather + 1;   // past the grandfathered accept path

    CMutableTransaction spender;
    MapPrevTx inputs;

    // Three inputs; the LAST one is already spent. Ahead of it sit two that a
    // pre-scan must stop us from verifying.
    for (int i = 0; i < 3; ++i) {
        CMutableTransaction prev;
        prev.vout.resize(1);

        // Distinct values so the three hash differently. Identical prevs
        // collapse to ONE entry in the map, every input then references the
        // same already-spent outpoint, and the conflict is found at index 0 --
        // where the old code bails before verifying anything too, so the test
        // would pass with or without the pre-scan and guard nothing.
        prev.vout[0].nValue = (i + 1) * COIN;

        const CTransaction prev_tx(prev);
        const uint256 prev_hash = prev_tx.GetHash();

        CTxIndex txindex;
        txindex.vSpent.resize(1);
        if (i == 2) txindex.vSpent[0] = CDiskTxPos(1, 1, 1);

        inputs[prev_hash] = {txindex, prev_tx};

        spender.vin.emplace_back();
        spender.vin.back().prevout = COutPoint(prev_hash, 0);
        spender.vin.back().scriptSig = CScript() << OP_1;   // junk, never reached
    }

    spender.vout.resize(1);
    spender.vout[0].nValue = 1 * COIN;

    BOOST_REQUIRE_EQUAL(inputs.size(), 3u);   // three DISTINCT prevouts

    CTransaction tx(spender);
    CValidationState state;
    CTxDB txdb("r");
    std::map<uint256, CTxIndex> test_pool;

    const uint64_t before = g_connectinputs_signature_checks.load();

    const bool accepted = ConnectInputs(tx, state, txdb, inputs, test_pool,
                                        CDiskTxPos(1, 1, 1), &index,
                                        /*fBlock=*/false, /*fMiner=*/false);

    const uint64_t verifications = g_connectinputs_signature_checks.load() - before;

    BOOST_CHECK(!accepted);
    BOOST_CHECK_EQUAL(verifications, 0u);
}

//!
//! The converse, so the test above cannot pass by never reaching the loop at
//! all: with no conflict, the signature loop IS entered and does verify.
//!
BOOST_AUTO_TEST_CASE(a_clean_input_set_reaches_the_signature_loop)
{
    LOCK(cs_main);

    CBlockIndex index;
    index.nHeight = nGrandfather + 1;

    CMutableTransaction spender;
    MapPrevTx inputs;

    CMutableTransaction prev;
    prev.vout.resize(1);
    prev.vout[0].nValue = 1 * COIN;

    const CTransaction prev_tx(prev);
    const uint256 prev_hash = prev_tx.GetHash();

    CTxIndex txindex;
    txindex.vSpent.resize(1);          // unspent
    inputs[prev_hash] = {txindex, prev_tx};

    spender.vin.emplace_back();
    spender.vin.back().prevout = COutPoint(prev_hash, 0);
    spender.vin.back().scriptSig = CScript() << OP_1;

    spender.vout.resize(1);
    spender.vout[0].nValue = 1 * COIN;

    CTransaction tx(spender);
    CValidationState state;
    CTxDB txdb("r");
    std::map<uint256, CTxIndex> test_pool;

    const uint64_t before = g_connectinputs_signature_checks.load();

    (void)ConnectInputs(tx, state, txdb, inputs, test_pool,
                        CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false);

    BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - before, 1u);
}


//!
//! Script flags are evaluated at the height the transaction will be validated
//! IN, which is not always the height of the index the caller happens to hold.
//!
//! Connecting a block, that index IS the block. On the mempool and miner paths
//! it is the PREVIOUS block, and the transaction is bound for the next one --
//! so both were a height low. Harmless while no activation boundary is nearby,
//! and a lost stake at the next one: a staker computing pre-fork flags builds a
//! block that validators, computing post-fork flags, reject.
//!
BOOST_AUTO_TEST_CASE(script_flags_follow_the_height_a_transaction_lands_at)
{
    const int v14 = Params().GetConsensus().BlockV14Height;

    // Straddling the activation, the flag set differs by exactly one height.
    const unsigned int before = GetBlockScriptFlags(v14 - 1);
    const unsigned int at     = GetBlockScriptFlags(v14);

    BOOST_CHECK((before & SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY) == 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_CHECKSEQUENCEVERIFY) != 0);

    // P2SH is unconditional on both sides.
    BOOST_CHECK((before & SCRIPT_VERIFY_P2SH) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_P2SH) != 0);

    // The distinction the fix turns on: a miner or mempool holding the index at
    // v14 - 1 is building for v14, and must use v14's flags, not that index's.
    BOOST_CHECK(before != at);
}


//!
//! The v15 malleability flags are gated, and inert until v15 is scheduled.
//!
//! Landing them early is only safe if they genuinely do nothing at present.
//! BlockV15Height is numeric_limits<int>::max() until a release schedules it,
//! so every reachable height must produce the pre-v15 flag set.
//!
BOOST_AUTO_TEST_CASE(v15_script_flags_are_inert_until_v15_is_scheduled)
{
    // Unscheduled today. If this ever fails, v15 has been given a height and
    // the assertions below need revisiting rather than deleting.
    grc_test::RequireV15Unscheduled();

    for (const int h : {0, 1, 1000000, 3989999, 3990000, 4000000, 100000000}) {
        const unsigned int flags = GetBlockScriptFlags(h);
        BOOST_CHECK_MESSAGE((flags & V15_SCRIPT_VERIFY_FLAGS) == 0,
                            "v15 flags leaked at height " << h);
    }
}

//!
//! And that they are the right flags once it is.
//!
BOOST_AUTO_TEST_CASE(v15_script_flags_close_malleability_at_activation)
{
    // Below the gate: none of them. At and above: all of them, and the v14 set
    // is still present, since v15 adds rather than replaces.
    //
    // Each flag but MINIMALDATA is named on its own. A check against
    // V15_SCRIPT_VERIFY_FLAGS alone holds whatever the constant contains, so
    // it stays green when a flag is deleted from the constant.
    const unsigned int below = GetBlockScriptFlags(std::numeric_limits<int>::max() - 1);
    BOOST_CHECK((below & SCRIPT_VERIFY_LOW_S) == 0);
    BOOST_CHECK((below & SCRIPT_VERIFY_DERSIG) == 0);
    BOOST_CHECK((below & SCRIPT_VERIFY_STRICTENC) == 0);
    BOOST_CHECK((below & SCRIPT_VERIFY_NULLDUMMY) == 0);
    BOOST_CHECK((below & SCRIPT_VERIFY_CLEANSTACK) == 0);

    const unsigned int at = GetBlockScriptFlags(std::numeric_limits<int>::max());

    // This line pins that the gate applies the whole constant, whatever it
    // holds. The named checks below pin which flags it holds. MINIMALDATA is
    // not named, so in this file this line is its only check at v15.
    BOOST_CHECK((at & V15_SCRIPT_VERIFY_FLAGS) == V15_SCRIPT_VERIFY_FLAGS);
    BOOST_CHECK((at & SCRIPT_VERIFY_LOW_S) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_DERSIG) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_STRICTENC) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_NULLDUMMY) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_CLEANSTACK) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_P2SH) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY) != 0);
    BOOST_CHECK((at & SCRIPT_VERIFY_CHECKSEQUENCEVERIFY) != 0);
}


namespace {
//! A key from a fixed 32-byte secret. With MakeSpend's fixed nTime, a failing
//! signature case replays byte for byte. CKey::MakeNewKey draws from
//! GetStrongRandBytes, which no test seed reaches.
CKey FixedKey()
{
    std::vector<unsigned char> secret(32);
    for (size_t i = 0; i < secret.size(); ++i) {
        secret[i] = static_cast<unsigned char>(i + 1);
    }

    CKey key;
    key.Set(secret.begin(), secret.end(), /*fCompressedIn=*/true);
    BOOST_REQUIRE(key.IsValid());

    return key;
}

//! Replace S in a DER signature (without its hashtype byte) by its complement
//! modulo the curve order. The result is the high-S twin of the signature: it
//! verifies against the same key and hash, and anyone can make it from the
//! original. Ported from Bitcoin Core's script_tests as of v24.0, with
//! BOOST_REQUIRE in place of its assert, and a check of the DER layout it
//! slices.
void NegateSignatureS(std::vector<unsigned char>& sig)
{
    BOOST_REQUIRE(sig.size() >= 8 && sig[0] == 0x30 && sig[2] == 0x02);
    BOOST_REQUIRE(static_cast<size_t>(sig[3]) + 6 <= sig.size() && sig[4 + sig[3]] == 0x02);
    BOOST_REQUIRE(static_cast<size_t>(sig[3]) + 6 + sig[5 + sig[3]] == sig.size());

    const std::vector<unsigned char> r(sig.begin() + 4, sig.begin() + 4 + sig[3]);
    std::vector<unsigned char> s(sig.begin() + 6 + sig[3], sig.begin() + 6 + sig[3] + sig[5 + sig[3]]);

    static const unsigned char order[33] = {
        0x00,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFE,
        0xBA, 0xAE, 0xDC, 0xE6, 0xAF, 0x48, 0xA0, 0x3B,
        0xBF, 0xD2, 0x5E, 0x8C, 0xD0, 0x36, 0x41, 0x41
    };
    while (s.size() < 33) {
        s.insert(s.begin(), static_cast<unsigned char>(0x00));
    }
    int carry = 0;
    for (int p = 32; p >= 1; p--) {
        const int n = static_cast<int>(order[p]) - s[p] - carry;
        s[p] = static_cast<unsigned char>((n + 256) & 0xFF);
        carry = (n < 0);
    }
    BOOST_REQUIRE(carry == 0);
    if (s.size() > 1 && s[0] == 0 && s[1] < 0x80) {
        s.erase(s.begin());
    }

    sig.clear();
    sig.push_back(0x30);
    sig.push_back(static_cast<unsigned char>(4 + r.size() + s.size()));
    sig.push_back(0x02);
    sig.push_back(static_cast<unsigned char>(r.size()));
    sig.insert(sig.end(), r.begin(), r.end());
    sig.push_back(0x02);
    sig.push_back(static_cast<unsigned char>(s.size()));
    sig.insert(sig.end(), s.begin(), s.end());
}

//! One coin paying `script_pubkey`, and a spend of it with an empty scriptSig.
//! The spend leaves half a coin as fee: ConnectInputs refuses a spend below
//! GetMinFee() after its script checks, with no score, so a zero-fee spend
//! could never be accepted in the control half. Both transactions carry a
//! fixed nTime, which SignatureHash commits to (the default is the clock).
void MakeSpend(const CScript& script_pubkey, CMutableTransaction& prev, CMutableTransaction& spender)
{
    prev.nTime = 1000;
    prev.vout.resize(1);
    prev.vout[0].nValue = 1 * COIN;
    prev.vout[0].scriptPubKey = script_pubkey;

    spender.nTime = 1000;   // not before prev's, which ConnectInputs refuses
    spender.vin.emplace_back();
    spender.vin.back().prevout = COutPoint(CTransaction(prev).GetHash(), 0);
    spender.vout.resize(1);
    spender.vout[0].nValue = COIN / 2;
}

//! Connect `tx`, which spends output 0 of `prev_tx`, twice: with v15
//! unscheduled, where it must be accepted with no score, and at
//! -blockv15height=0, where it must be refused and the relayer scored 100.
//!
//! ConnectInputs scores every script failure 100, whichever flag refused, so
//! the score cannot say which flag refused. The three VerifyScript checks at
//! the end name it: the flags ConnectInputs applies with v15 unscheduled
//! accept the spend, the same flags with `target` added refuse it, and the
//! activated flags with `target` removed accept it again. So `target` is the
//! cause, and no other flag of the v15 set refuses the spend. Every spend
//! passed here pushes minimally and leaves exactly one item on the stack,
//! which the last check confirms for MINIMALDATA and CLEANSTACK.
//!
//! The caller holds a V15HeightGuard, which puts the argument back.
void CheckRefusedOnlyUnderV15(const CTransaction& prev_tx, const CTransaction& tx, const unsigned int target)
    EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CBlockIndex index;
    index.nHeight = nGrandfather + 1;   // past the grandfathered accept path

    CTxIndex txindex;
    txindex.vSpent.resize(1);          // unspent
    MapPrevTx inputs;
    inputs[prev_tx.GetHash()] = {txindex, prev_tx};

    CTxDB txdb("r");

    // The flags ConnectInputs applies on the mempool path: those of the height
    // after the index.
    unsigned int unscheduled_flags = 0;
    unsigned int activated_flags = 0;

    {
        gArgs.ForceSetArg("-blockv15height", strprintf("%d", std::numeric_limits<int>::max()));
        BOOST_REQUIRE_EQUAL(GetBlockV15Height(), std::numeric_limits<int>::max());
        unscheduled_flags = GetBlockScriptFlags(index.nHeight + 1);

        CValidationState state;
        std::map<uint256, CTxIndex> test_pool;

        BOOST_CHECK(ConnectInputs(tx, state, txdb, inputs, test_pool,
                                  CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false));
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
    }

    {
        gArgs.ForceSetArg("-blockv15height", "0");
        BOOST_REQUIRE_EQUAL(GetBlockV15Height(), 0);
        activated_flags = GetBlockScriptFlags(index.nHeight + 1);

        CValidationState state;
        std::map<uint256, CTxIndex> test_pool;

        BOOST_CHECK(!ConnectInputs(tx, state, txdb, inputs, test_pool,
                                   CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    const CScript& script_sig = tx.vin[0].scriptSig;
    const CScript& script_pubkey = prev_tx.vout[0].scriptPubKey;

    BOOST_CHECK(VerifyScript(script_sig, script_pubkey, unscheduled_flags, tx, 0));
    BOOST_CHECK(!VerifyScript(script_sig, script_pubkey, unscheduled_flags | target, tx, 0));
    BOOST_CHECK(VerifyScript(script_sig, script_pubkey, activated_flags & ~target, tx, 0));
}
} // namespace

//!
//! A high-S signature is accepted while v15 is unscheduled, and refused under
//! v15 with the relayer scored 100. LOW_S is what refuses it.
//!
//! Negating S gives a second signature that verifies against the same key and
//! hash, and anyone can make it from the first without the key. The case signs
//! with CKey::Sign, requires the result to be low-S, and negates it.
//!
BOOST_AUTO_TEST_CASE(a_high_s_signature_scores_the_relayer_under_v15)
{
    LOCK(cs_main);

    // Restored before leaving: other suites in this binary assert that v15 is
    // unscheduled.
    grc_test::V15HeightGuard guard(std::numeric_limits<int>::max());

    const CKey key = FixedKey();
    const CScript script_pubkey = CScript() << key.GetPubKey() << OP_CHECKSIG;

    CMutableTransaction prev;
    CMutableTransaction spender;
    MakeSpend(script_pubkey, prev, spender);

    std::vector<unsigned char> sig;
    BOOST_REQUIRE(key.Sign(SignatureHash(script_pubkey, CTransaction(spender), 0, SIGHASH_ALL), sig));
    BOOST_REQUIRE(CPubKey::CheckLowS(sig));
    NegateSignatureS(sig);
    BOOST_REQUIRE(!CPubKey::CheckLowS(sig));
    sig.push_back(static_cast<unsigned char>(SIGHASH_ALL));
    spender.vin[0].scriptSig = CScript() << sig;

    CheckRefusedOnlyUnderV15(CTransaction(prev), CTransaction(spender), SCRIPT_VERIFY_LOW_S);
}

//!
//! A signature whose R carries a superfluous leading zero byte is accepted
//! while v15 is unscheduled, and refused under v15 with the relayer scored 100.
//!
//! The verifier parses DER laxly and ignores the extra byte, so the padded
//! signature verifies. Each of DERSIG, LOW_S and STRICTENC turns on the strict
//! encoding check that refuses it, so the three are the target together, and
//! this case cannot tell DERSIG apart from the other two. That DERSIG is in the
//! v15 set is pinned by v15_script_flags_close_malleability_at_activation.
//!
BOOST_AUTO_TEST_CASE(a_padded_der_signature_scores_the_relayer_under_v15)
{
    LOCK(cs_main);

    // Restored before leaving: other suites in this binary assert that v15 is
    // unscheduled.
    grc_test::V15HeightGuard guard(std::numeric_limits<int>::max());

    const CKey key = FixedKey();
    const CScript script_pubkey = CScript() << key.GetPubKey() << OP_CHECKSIG;

    CMutableTransaction prev;
    CMutableTransaction spender;
    MakeSpend(script_pubkey, prev, spender);

    std::vector<unsigned char> sig;
    BOOST_REQUIRE(key.Sign(SignatureHash(script_pubkey, CTransaction(spender), 0, SIGHASH_ALL), sig));

    // A zero byte in front of R, with the R length and the sequence length each
    // raised by one, so every length still matches and the leading-zero rule
    // is what the strict check refuses.
    sig.insert(sig.begin() + 4, static_cast<unsigned char>(0x00));
    ++sig[3];
    ++sig[1];
    BOOST_REQUIRE(static_cast<size_t>(sig[1]) == sig.size() - 2);
    sig.push_back(static_cast<unsigned char>(SIGHASH_ALL));
    spender.vin[0].scriptSig = CScript() << sig;

    CheckRefusedOnlyUnderV15(CTransaction(prev), CTransaction(spender),
                             SCRIPT_VERIFY_DERSIG | SCRIPT_VERIFY_LOW_S | SCRIPT_VERIFY_STRICTENC);
}

//!
//! A signature with an undefined hashtype byte is accepted while v15 is
//! unscheduled, and refused under v15 with the relayer scored 100. STRICTENC is
//! what refuses it.
//!
//! The byte is 0x00, which no SIGHASH_ type defines. SignatureHash commits to
//! the raw byte, so a signature made over hashtype 0x00 verifies.
//!
BOOST_AUTO_TEST_CASE(an_undefined_sighash_type_scores_the_relayer_under_v15)
{
    LOCK(cs_main);

    // Restored before leaving: other suites in this binary assert that v15 is
    // unscheduled.
    grc_test::V15HeightGuard guard(std::numeric_limits<int>::max());

    const CKey key = FixedKey();
    const CScript script_pubkey = CScript() << key.GetPubKey() << OP_CHECKSIG;

    CMutableTransaction prev;
    CMutableTransaction spender;
    MakeSpend(script_pubkey, prev, spender);

    std::vector<unsigned char> sig;
    BOOST_REQUIRE(key.Sign(SignatureHash(script_pubkey, CTransaction(spender), 0, 0x00), sig));
    sig.push_back(static_cast<unsigned char>(0x00));
    spender.vin[0].scriptSig = CScript() << sig;

    CheckRefusedOnlyUnderV15(CTransaction(prev), CTransaction(spender), SCRIPT_VERIFY_STRICTENC);
}

//!
//! A CHECKMULTISIG whose dummy argument is not empty is accepted while v15 is
//! unscheduled, and refused under v15 with the relayer scored 100. NULLDUMMY is
//! what refuses it.
//!
//! The output is a 0-of-0 multisig, OP_0 OP_0 OP_CHECKMULTISIG, so no
//! signature is involved, and the spend pushes the dummy as the opcode OP_1.
//! A push of the single byte 0x01 would not do: OP_1 is the minimal encoding
//! of that value, so MINIMALDATA, also in the v15 set, would refuse the spend
//! too, and the case could not show that NULLDUMMY is the flag that refuses it.
//!
BOOST_AUTO_TEST_CASE(a_non_null_multisig_dummy_scores_the_relayer_under_v15)
{
    LOCK(cs_main);

    // Restored before leaving: other suites in this binary assert that v15 is
    // unscheduled.
    grc_test::V15HeightGuard guard(std::numeric_limits<int>::max());

    const CScript script_pubkey = CScript() << OP_0 << OP_0 << OP_CHECKMULTISIG;

    CMutableTransaction prev;
    CMutableTransaction spender;
    MakeSpend(script_pubkey, prev, spender);
    spender.vin[0].scriptSig = CScript() << OP_1;

    CheckRefusedOnlyUnderV15(CTransaction(prev), CTransaction(spender), SCRIPT_VERIFY_NULLDUMMY);
}


//!
//! A CONSENSUS script failure scores the relayer 100. This is the half of the
//! policy/consensus split that is writable today, and it is the half that has to
//! keep working: the point of the split is that policy failures stop scoring
//! peers, not that consensus failures stop doing so.
//!
//! CLEANSTACK is the cheapest v15 flag to violate deliberately and needs no
//! signature at all. `OP_1` as the output script, spent by `OP_1`, leaves two
//! items on the stack: the top is true, so the spend is valid under the pre-v15
//! flags, and invalid once CLEANSTACK is in the consensus set. Same transaction,
//! same inputs -- only the activation height moves, which is what makes the DoS
//! score attributable to the flag rather than to anything else about the input.
//!
//! The policy tier in ConnectInputs() (validation.cpp) is still empty, so the
//! nDoS == 0 half cannot be written yet: nothing can fail policy without also
//! failing consensus. That needs a seam in the flag set first, and is the other
//! half of this row.
//!
BOOST_AUTO_TEST_CASE(a_consensus_script_failure_scores_the_relayer)
{
    LOCK(cs_main);

    // Restored before leaving: three suites in this binary assert that v15 is
    // unscheduled, and pool_tests forces this same argument in the other
    // direction. The guard puts the argument back exactly as it found it,
    // presence included; writing the INT_MAX sentinel would leave the key
    // present where it was absent.
    grc_test::V15HeightGuard guard(std::numeric_limits<int>::max());

    CBlockIndex index;
    index.nHeight = nGrandfather + 1;

    CMutableTransaction prev;
    prev.vout.resize(1);
    prev.vout[0].nValue = 1 * COIN;
    prev.vout[0].scriptPubKey = CScript() << OP_1;   // anyone-can-spend, leaves one item

    const CTransaction prev_tx(prev);
    const uint256 prev_hash = prev_tx.GetHash();

    CTxIndex txindex;
    txindex.vSpent.resize(1);          // unspent
    MapPrevTx inputs;
    inputs[prev_hash] = {txindex, prev_tx};

    CMutableTransaction spender;
    spender.vin.emplace_back();
    spender.vin.back().prevout = COutPoint(prev_hash, 0);
    spender.vin.back().scriptSig = CScript() << OP_1;  // one item too many at the end
    spender.vout.resize(1);
    // Leaves half a coin as fee. A zero-fee spend fails ConnectInputs' own
    // GetMinFee() check first -- and on the !fBlock path that returns false with
    // NO DoS score, which would make the control below pass for the wrong reason.
    spender.vout[0].nValue = COIN / 2;

    const CTransaction tx(spender);
    CTxDB txdb("r");

    // Control: v15 inert. CLEANSTACK is not in the flag set, the top of the stack
    // is true, and the spend is accepted. Without this the assertion below would
    // pass for a transaction that was invalid for some unrelated reason.
    {
        gArgs.ForceSetArg("-blockv15height", strprintf("%d", std::numeric_limits<int>::max()));
        BOOST_REQUIRE_EQUAL(GetBlockV15Height(), std::numeric_limits<int>::max());

        CValidationState state;
        std::map<uint256, CTxIndex> test_pool;

        BOOST_CHECK(ConnectInputs(tx, state, txdb, inputs, test_pool,
                                  CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false));
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
    }

    // Activated: the same transaction now fails a consensus rule, and the peer
    // that relayed it is scored the full 100.
    {
        gArgs.ForceSetArg("-blockv15height", "0");
        BOOST_REQUIRE_EQUAL(GetBlockV15Height(), 0);

        CValidationState state;
        std::map<uint256, CTxIndex> test_pool;

        BOOST_CHECK(!ConnectInputs(tx, state, txdb, inputs, test_pool,
                                   CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }
}


//!
//! The same score, reached through a P2SH output.
//!
//! CLEANSTACK only means something for P2SH if VerifyScript judges the stack
//! the REDEEM script leaves. The redeem script is OP_1 (anyone-can-spend) and
//! the spend pushes one item too many beneath it, so the redeem-script stack
//! ends with two items while the outer evaluation looks like any ordinary
//! P2SH spend. Accepted while v15 is inert, rejected with the consensus score
//! once CLEANSTACK is in the set. Everything else mirrors the bare-output case
//! above, including the fee that keeps GetMinFee() out of the verdict.
//!
BOOST_AUTO_TEST_CASE(a_p2sh_cleanstack_failure_scores_the_relayer)
{
    LOCK(cs_main);

    grc_test::V15HeightGuard guard(std::numeric_limits<int>::max());

    CBlockIndex index;
    index.nHeight = nGrandfather + 1;

    CScript redeem;
    redeem << OP_1;

    CMutableTransaction prev;
    prev.vout.resize(1);
    prev.vout[0].nValue = 1 * COIN;
    prev.vout[0].scriptPubKey.SetDestination(redeem.GetID());   // P2SH(OP_1)

    const CTransaction prev_tx(prev);
    const uint256 prev_hash = prev_tx.GetHash();

    CTxIndex txindex;
    txindex.vSpent.resize(1);          // unspent
    MapPrevTx inputs;
    inputs[prev_hash] = {txindex, prev_tx};

    CMutableTransaction spender;
    spender.vin.emplace_back();
    spender.vin.back().prevout = COutPoint(prev_hash, 0);
    spender.vin.back().scriptSig = CScript()
        << OP_1                                                    // one item too many
        << std::vector<unsigned char>(redeem.begin(), redeem.end());
    spender.vout.resize(1);
    spender.vout[0].nValue = COIN / 2;

    const CTransaction tx(spender);
    CTxDB txdb("r");

    // Control: v15 inert, the redeem script's verdict is true, accepted.
    {
        gArgs.ForceSetArg("-blockv15height", strprintf("%d", std::numeric_limits<int>::max()));
        BOOST_REQUIRE_EQUAL(GetBlockV15Height(), std::numeric_limits<int>::max());

        CValidationState state;
        std::map<uint256, CTxIndex> test_pool;

        BOOST_CHECK(ConnectInputs(tx, state, txdb, inputs, test_pool,
                                  CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false));
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
    }

    // Activated: the redeem script leaves two items, and the relayer is scored.
    {
        gArgs.ForceSetArg("-blockv15height", "0");
        BOOST_REQUIRE_EQUAL(GetBlockV15Height(), 0);

        CValidationState state;
        std::map<uint256, CTxIndex> test_pool;

        BOOST_CHECK(!ConnectInputs(tx, state, txdb, inputs, test_pool,
                                   CDiskTxPos(1, 1, 1), &index, /*fBlock=*/false, /*fMiner=*/false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }
}

namespace {
//! A superblock whose serialized size is at least `target` bytes.
GRC::Superblock SuperblockOfAtLeast(const size_t target)
{
    GRC::Superblock superblock;
    superblock.m_version = GRC::Superblock::CURRENT_VERSION;
    superblock.m_projects.Add("project", GRC::Superblock::ProjectStats());

    std::vector<unsigned char> bytes(16, 0);

    for (uint32_t i = 0; ; i++) {
        // Distinct CPIDs; duplicates would collapse in the index and loop forever.
        bytes[0] = i         & 0xff;
        bytes[1] = (i >>  8) & 0xff;
        bytes[2] = (i >> 16) & 0xff;
        bytes[3] = (i >> 24) & 0xff;

        superblock.m_cpids.Add(GRC::Cpid(bytes), GRC::Magnitude::RoundFrom(1));

        // Checking every entry would dominate the runtime of this file.
        if ((i & 0x3ff) == 0
            && ::GetSerializeSize(superblock, SER_NETWORK, PROTOCOL_VERSION) >= target)
        {
            break;
        }
    }

    return superblock;
}

//! A coinbase carrying a claim, optionally with a superblock attached.
CTransaction CoinbaseWithClaim(const GRC::Superblock* const superblock)
{
    GRC::Claim claim;
    claim.m_version = GRC::Claim::CURRENT_VERSION;
    claim.m_client_version = "test";

    // Enough for WellFormed(): a valid mining id and a subsidy. Noncruncher
    // deliberately, so the claim needs no research subsidy or signature -- the
    // rules under test are about size and position, not about rewards.
    claim.m_mining_id = GRC::MiningId::ForNoncruncher();
    claim.m_block_subsidy = 1;

    if (superblock != nullptr) {
        claim.m_superblock.Replace(GRC::Superblock(*superblock));
        claim.m_quorum_hash = claim.m_superblock->GetHash();
    }

    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.nTime = 1000;  // before the block time set in BlockOf()
    tx.vin.resize(1);
    tx.vin[0].prevout.SetNull();
    tx.vin[0].scriptSig = CScript() << OP_11 << OP_11;  // within the 2..100 coinbase bound
    tx.vout.resize(1);
    tx.vout[0].nValue = 1;
    tx.vContracts.emplace_back(GRC::MakeContract<GRC::Claim>(GRC::ContractAction::ADD, claim));

    return CTransaction(tx);
}

//! An ordinary transaction, optionally carrying a claim of its own.
CTransaction OrdinaryTx(const uint32_t nonce, const GRC::Superblock* const superblock)
{
    CMutableTransaction tx;
    tx.nVersion = 2;
    tx.nTime = 1000;  // before the block time set in BlockOf()
    tx.vin.resize(1);
    tx.vin[0].prevout = COutPoint(uint256(nonce + 1), 0);
    tx.vout.resize(1);
    tx.vout[0].nValue = 1;

    if (superblock != nullptr) {
        GRC::Claim claim;
        claim.m_version = GRC::Claim::CURRENT_VERSION;
        claim.m_client_version = "test";
        claim.m_mining_id = GRC::MiningId::ForNoncruncher();
        claim.m_block_subsidy = 1;
        claim.m_superblock.Replace(GRC::Superblock(*superblock));
        claim.m_quorum_hash = claim.m_superblock->GetHash();

        tx.vContracts.emplace_back(GRC::MakeContract<GRC::Claim>(GRC::ContractAction::ADD, claim));
    }

    return CTransaction(tx);
}

CBlock BlockOf(const int32_t version, std::vector<CTransaction> vtx)
{
    CBlock block;
    block.nVersion = version;
    block.nTime = 2000;  // at or after every transaction's nTime
    block.hashPrevBlock = uint256{1};  // not the genesis short-circuit
    block.vtx = std::move(vtx);

    return block;
}

//! What CheckBlock() says of a block with the expensive contextual checks off: an empty string where it
//! passes, the reject reason where it gives one, and "refused" where it gives none. Those checks are not
//! what any of this is about, and leaving them on would mean forging a proof and a merkle root to reach the
//! size accounting.
std::string BlockRefusal(CBlock& block)
{
    CValidationState state;

    // CheckBlock is annotated EXCLUSIVE_LOCKS_REQUIRED(cs_main). Taking it here
    // rather than at each call site keeps the BOOST_CHECKs below reading as the
    // assertions they are.
    LOCK(cs_main);

    // Height below nGrandfather, so the difficulty check does not fire; the
    // rules under test key on the block's version, not on this.
    if (CheckBlock(block, state, 1000, false, false, false)) {
        return "";
    }

    return state.GetRejectReason().empty() ? "refused" : state.GetRejectReason();
}

bool CheckBlockSizeOnly(CBlock& block)
{
    return BlockRefusal(block).empty();
}
} // namespace

//!
//! Under v15 rules the block size bounds are additive and independent:
//! block-excluding-superblock <= MAX_BLOCK_SIZE, and superblock <=
//! Superblock::MAX_SIZE.
//!
//! Independent on purpose. A single combined ceiling would make each side's
//! headroom depend on the other -- a large superblock eating the room for
//! ordinary transactions, a full block capping the superblock -- and it also
//! means the superblock's own limit finally binds.
//!
//! The pair below differs only in the block's version, which is what selects
//! the rule, so it fails if the envelope is removed, keyed on the wrong
//! version, or serialized with the wrong flags.
//!
BOOST_AUTO_TEST_CASE(the_superblock_leaves_the_block_bound_only_under_v15_rules)
{
    LOCK(cs_main);

    // Inert until v15 is scheduled.
    grc_test::RequireV15Unscheduled();

    // Over the block bound on its own, but inside its own bound.
    const GRC::Superblock superblock = SuperblockOfAtLeast(MAX_BLOCK_SIZE + 1);
    BOOST_REQUIRE_GT(::GetSerializeSize(superblock, SER_NETWORK, PROTOCOL_VERSION), MAX_BLOCK_SIZE);
    BOOST_REQUIRE_LT(::GetSerializeSize(superblock, SER_NETWORK, PROTOCOL_VERSION), GRC::Superblock::MAX_SIZE);

    // v15: measured without the superblock, so the block is small and passes.
    CBlock v15 = BlockOf(15, {CoinbaseWithClaim(&superblock), OrdinaryTx(1, nullptr)});
    BOOST_CHECK(CheckBlockSizeOnly(v15));

    // The same block one version earlier: the superblock counts against the
    // block bound, and it alone is over.
    CBlock v14 = BlockOf(14, {CoinbaseWithClaim(&superblock), OrdinaryTx(1, nullptr)});
    BOOST_CHECK(!CheckBlockSizeOnly(v14));
}

//!
//! The superblock's own bound still binds under v15 -- excluding it from the
//! block measurement is not the same as leaving it unmeasured.
//!
BOOST_AUTO_TEST_CASE(a_superblock_over_its_own_bound_is_refused_under_v15_rules)
{
    LOCK(cs_main);

    const GRC::Superblock oversize = SuperblockOfAtLeast(GRC::Superblock::MAX_SIZE + 1);
    BOOST_REQUIRE_GT(::GetSerializeSize(oversize, SER_NETWORK, PROTOCOL_VERSION), GRC::Superblock::MAX_SIZE);

    CBlock block = BlockOf(15, {CoinbaseWithClaim(&oversize), OrdinaryTx(1, nullptr)});
    BOOST_CHECK(!CheckBlockSizeOnly(block));
}

//!
//! A claim belongs in the coinbase and nowhere else.
//!
//! The accounting takes that as given: the block is measured with
//! SER_SKIPSUPERBLOCK, which drops the superblock from every claim the
//! serializer walks, while the separate superblock measurement resolves through
//! CBlock::GetClaim() and reads vtx[0]. A claim carried anywhere else is
//! subtracted by the first and invisible to the second, so nothing bounds it.
//!
//! Reaching that gap needs BOTH halves. The coinbase has to carry a well-formed
//! superblock of its own, since that is what turns the skip flag on; without it
//! the block is measured whole and refused on plain size, which would make this
//! pass for a reason that has nothing to do with the rule under test.
//!
BOOST_AUTO_TEST_CASE(a_claim_outside_the_coinbase_is_refused_under_v15_rules)
{
    LOCK(cs_main);

    const GRC::Superblock small = SuperblockOfAtLeast(1);
    const GRC::Superblock large = SuperblockOfAtLeast(MAX_BLOCK_SIZE + 1);

    CBlock stray = BlockOf(15, {CoinbaseWithClaim(&small), OrdinaryTx(1, &large)});

    // Measured whole, the block is over the bound.
    BOOST_CHECK_GT(::GetSerializeSize(stray, SER_NETWORK, PROTOCOL_VERSION), MAX_BLOCK_SIZE);

    // Measured the way the v15 rule measures it, the bytes are gone.
    BOOST_CHECK_LT(::GetSerializeSize(stray, SER_NETWORK | SER_SKIPSUPERBLOCK, PROTOCOL_VERSION),
                   MAX_BLOCK_SIZE);

    // And the superblock bound cannot see them either: GetSuperblock() reads
    // vtx[0], which carries only the small one.
    BOOST_CHECK_LT(::GetSerializeSize(stray.GetSuperblock(), SER_NETWORK, PROTOCOL_VERSION),
                   GRC::Superblock::MAX_SIZE);

    // Both bounds satisfied, so nothing but the position of the claim refuses it.
    BOOST_CHECK(!CheckBlockSizeOnly(stray));

    // The same block with the stray claim removed is accepted, which is what
    // makes the case above discriminating rather than a block that fails anyway.
    CBlock clean = BlockOf(15, {CoinbaseWithClaim(&small), OrdinaryTx(1, nullptr)});
    BOOST_CHECK(CheckBlockSizeOnly(clean));
}

//!
//! A coinbase carrying no contracts at all.
//!
//! CBlock::GetClaim() indexes vtx[0].vContracts[0] on the strength of the block
//! version alone, and the size accounting reaches it through GetSuperblock()
//! before anything has established that the vector holds a claim. Blocks are
//! deserialized from untrusted input, so an empty vContracts is a shape that has
//! to be handled rather than assumed away.
//!
//! Note this case does not fail by returning the wrong answer if the guard is
//! removed -- it fails by faulting.
//!
BOOST_AUTO_TEST_CASE(a_coinbase_with_no_contracts_is_refused_before_the_claim_is_read)
{
    LOCK(cs_main);

    CMutableTransaction cb;
    cb.nVersion = 2;
    cb.nTime = 1000;
    cb.vin.resize(1);
    cb.vin[0].prevout.SetNull();
    cb.vin[0].scriptSig = CScript() << OP_11 << OP_11;
    cb.vout.resize(1);
    cb.vout[0].nValue = 1;
    // vContracts deliberately left empty.

    CBlock block = BlockOf(14, {CTransaction(cb)});
    BOOST_REQUIRE(block.vtx[0].vContracts.empty());
    BOOST_REQUIRE(block.nVersion >= 11);

    BOOST_CHECK(!CheckBlockSizeOnly(block));
}

//!
//! A coinbase whose first contract is not a claim.
//!
//! The same read as the case above, reached a different way. GetClaim() used to
//! decide on the block version alone, so a coinbase carrying some other kind of
//! contract took the claim branch and handed a payload of one type to a cast
//! expecting another. The message payload here is genuinely not a Claim, which
//! is what makes this discriminating: a version-keyed accessor casts it, a
//! shape-keyed one does not.
//!
BOOST_AUTO_TEST_CASE(a_coinbase_carrying_another_contract_type_is_refused)
{
    LOCK(cs_main);

    CMutableTransaction cb;
    cb.nVersion = 2;
    cb.nTime = 1000;
    cb.vin.resize(1);
    cb.vin[0].prevout.SetNull();
    cb.vin[0].scriptSig = CScript() << OP_11 << OP_11;
    cb.vout.resize(1);
    cb.vout[0].nValue = 1;
    cb.vContracts.emplace_back(
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "not a claim"));

    CBlock block = BlockOf(14, {CTransaction(cb)});
    BOOST_REQUIRE(block.vtx[0].vContracts[0].m_type != GRC::ContractType::CLAIM);

    BOOST_CHECK(!CheckBlockSizeOnly(block));
}

//!
//! The same shape below version 11, where the coinbase contract checks do not
//! run at all.
//!
//! Nothing rejects this on the contract, so the block is measured and the claim
//! is read. The accessor has to stay defined without a check in front of it --
//! reaching the fallback and reporting no superblock, rather than casting.
//!
//! No verdict is asserted here. Whether a block this old is acceptable is not
//! what is under test, and pinning it would invent a rule; what is under test is
//! that asking the question is safe.
//!
BOOST_AUTO_TEST_CASE(a_pre_v11_coinbase_contract_is_read_without_casting_it)
{
    LOCK(cs_main);

    CMutableTransaction cb;
    cb.nVersion = 2;
    cb.nTime = 1000;
    cb.vin.resize(1);
    cb.vin[0].prevout.SetNull();
    cb.vin[0].scriptSig = CScript() << OP_11 << OP_11;
    cb.vout.resize(1);
    cb.vout[0].nValue = 1;
    cb.vContracts.emplace_back(
        GRC::MakeContract<GRC::TxMessage>(GRC::ContractAction::ADD, "not a claim"));

    CBlock block = BlockOf(10, {CTransaction(cb)});
    BOOST_REQUIRE(block.nVersion < 11);
    BOOST_REQUIRE(!block.vtx[0].vContracts.empty());

    // The read itself, which is the part that used to be undefined.
    BOOST_CHECK(!block.GetSuperblock()->WellFormed());

    CValidationState state;
    (void)CheckBlock(block, state, 1000, false, false, false);
}

BOOST_AUTO_TEST_CASE(an_empty_block_is_refused_before_vtx_is_read)
{
    LOCK(cs_main);

    CBlock block;
    block.nVersion = 11;
    BOOST_REQUIRE(block.vtx.empty());

    CValidationState state;

    // Must return false rather than crash. Before the guard was hoisted this
    // dereferenced vtx[0] on an empty vector.
    BOOST_CHECK(!CheckBlock(block, state, 1, false, false, false, false));
}

namespace {
using sigsection_test::AddSignedEntry;
using sigsection_test::IdBytes;
using sigsection_test::OwnerKey;
using sigsection_test::ScriptAddressScript;
using sigsection_test::ShowScript;
using sigsection_test::SignSection;
using sigsection_test::TwoPartScript;
using sigsection_test::UnsignedEntry;

//! Connect `tx` at an index of the height given. On the path the pool takes the transaction is judged for
//! the height after the index's; on the path a block takes, for the index's own. Each previous
//! transaction's first output is unspent.
bool ConnectForPool(const std::vector<CTransaction>& previous, const CTransaction& tx, const int index_height,
                    CValidationState& state, const bool as_block = false) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    CBlockIndex index;
    index.nHeight = index_height;

    MapPrevTx inputs;

    for (const CTransaction& prev : previous) {
        CTxIndex txindex;
        txindex.vSpent.resize(prev.vout.size());
        inputs[prev.GetHash()] = {txindex, prev};
    }

    CTxDB txdb("r");
    std::map<uint256, CTxIndex> test_pool;

    return ConnectInputs(tx, state, txdb, inputs, test_pool, CDiskTxPos(1, 1, 1), &index, /*fBlock=*/as_block,
                         /*fMiner=*/false);
}
} // namespace

//!
//! Below the version 16 gate a coin whose script has the shape of a two-part address is what it was:
//! spendable by anyone before version 15, whose pushes leave a true value on top, and by nobody from
//! version 15, which holds a spend to one value left on the stack. A signature section changes
//! neither: below the gate the input connection does not read one, and a transaction that holds one
//! is refused before it gets here.
//!
BOOST_AUTO_TEST_CASE(below_the_v16_gate_a_new_shape_coin_is_judged_by_scripts_as_before)
{
    LOCK(cs_main);

    const int index_height = nGrandfather + 1;
    const OwnerKey owner(0x61);

    CMutableTransaction prev;
    CMutableTransaction plain;
    MakeSpend(TwoPartScript(owner), prev, plain);

    // The gate is two blocks after the index, so the transaction is judged one block below it. The
    // schedule has the algorithm from the gate, which is the height the section is signed for.
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", index_height + 2));
    BOOST_REQUIRE(!IsV16Enabled(index_height + 1));
    BOOST_REQUIRE(IsV16Enabled(index_height + 2));

    CMutableTransaction with_section = plain;
    SignSection(with_section, {CTransaction(prev).vout[0]}, owner, {0}, index_height + 2);

    for (const CMutableTransaction& spender : {plain, with_section}) {
        {
            grc_test::V15HeightGuard v15_guard(std::numeric_limits<int>::max());
            CValidationState state;

            BOOST_CHECK(ConnectForPool({CTransaction(prev)}, CTransaction(spender), index_height, state));
            BOOST_CHECK_EQUAL(state.GetDoS(), 0);
        }

        {
            grc_test::V15HeightGuard v15_guard(0);
            CValidationState state;

            BOOST_CHECK(!ConnectForPool({CTransaction(prev)}, CTransaction(spender), index_height, state));
            BOOST_CHECK_EQUAL(state.GetDoS(), 100);
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "");
        }
    }
}

//!
//! From the version 16 gate such a coin is spent by the signature section and by nothing else: an
//! input with an empty script, the address shown, and the owner's entry, whose signature is verified.
//!
BOOST_AUTO_TEST_CASE(from_the_v16_gate_a_new_shape_coin_is_spent_by_its_signature_section)
{
    LOCK(cs_main);

    const int index_height = nGrandfather + 1;
    const int gate = index_height + 1;
    const OwnerKey owner(0x61);
    const OwnerKey other(0x62);

    grc_test::V15HeightGuard v15_guard(0);
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", gate));
    BOOST_REQUIRE(IsV16Enabled(gate));

    CMutableTransaction prev;
    CMutableTransaction plain;
    MakeSpend(TwoPartScript(owner), prev, plain);

    const std::vector<CTransaction> previous = {CTransaction(prev)};
    const std::vector<CTxOut> coins = {previous[0].vout[0]};

    // With no section: the scripts that judged it below the gate are not asked.
    {
        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(plain), index_height, state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-new-form-input-no-sigsection");
    }

    // With the owner's entry: accepted, at the cost of one verification.
    CMutableTransaction good = plain;
    SignSection(good, coins, owner, {0}, gate);

    {
        CValidationState state;
        const uint64_t checks_before = g_connectinputs_signature_checks.load();

        BOOST_CHECK(ConnectForPool(previous, CTransaction(good), index_height, state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
        BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - checks_before, 1U);
    }

    // One bit of the signature changed.
    {
        CMutableTransaction bad_signature = good;
        bad_signature.sig_section->entries[0].signature[1000] ^= 0x01;

        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(bad_signature), index_height, state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-signature");
    }

    // An output changed after signing.
    {
        CMutableTransaction other_output = good;
        other_output.vout[0].nValue -= 1;

        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(other_output), index_height, state));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-signature");
    }

    // An entry of a key that is not the owner's, with a signature of that key that verifies: the
    // section is refused before any signature is verified.
    {
        CMutableTransaction by_other = plain;
        SignSection(by_other, coins, other, {0}, gate);
        by_other.sig_section->addresses[0] = good.sig_section->addresses[0];

        CValidationState state;
        const uint64_t checks_before = g_connectinputs_signature_checks.load();

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(by_other), index_height, state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-two-part-input");
        BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - checks_before, 0U);
    }

    // A script on the input.
    {
        CMutableTransaction with_script = good;
        with_script.vin[0].scriptSig = CScript() << OP_TRUE;

        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(with_script), index_height, state));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-new-form-input-script");
    }
}

//!
//! An entry is verified once, however many inputs it signs for, and an input that spends a coin of an
//! earlier shape in the same transaction is judged by its script as before: its signature is over the
//! base part and stays good whatever the section holds.
//!
BOOST_AUTO_TEST_CASE(from_the_v16_gate_one_entry_serves_its_inputs_beside_an_input_with_a_script)
{
    LOCK(cs_main);

    const int index_height = nGrandfather + 1;
    const int gate = index_height + 1;
    const OwnerKey owner(0x61);
    const CKey old_key = FixedKey();
    const CScript old_script = CScript() << old_key.GetPubKey() << OP_CHECKSIG;

    grc_test::V15HeightGuard v15_guard(0);
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", gate));

    // Three coins, each the one output of its own transaction: two at the owner's address around one
    // paid to an elliptic-curve key.
    std::vector<CTransaction> previous;
    CMutableTransaction spender;
    spender.nTime = 1000;
    spender.vout.resize(1);
    spender.vout[0].nValue = COIN / 2;

    const std::vector<CScript> scripts = {TwoPartScript(owner), old_script, TwoPartScript(owner)};

    for (size_t i = 0; i < scripts.size(); ++i) {
        CMutableTransaction prev;
        prev.nTime = 1000 - static_cast<unsigned int>(i);   // distinct transactions
        prev.vout.resize(1);
        prev.vout[0].nValue = 1 * COIN;
        prev.vout[0].scriptPubKey = scripts[i];

        previous.emplace_back(prev);
        spender.vin.emplace_back();
        spender.vin.back().prevout = COutPoint(previous.back().GetHash(), 0);
    }

    const std::vector<CTxOut> coins = {previous[0].vout[0], previous[1].vout[0], previous[2].vout[0]};

    SignSection(spender, coins, owner, {0, 2}, gate);

    // The elliptic-curve signature is made after the section here, and would be the same before it.
    const uint256 old_hash = SignatureHash(old_script, CTransaction(spender), 1, SIGHASH_ALL);
    CMutableTransaction no_section = spender;
    no_section.nVersion = 3;
    no_section.sig_section->entries.clear();

    BOOST_CHECK(SignatureHash(old_script, CTransaction(no_section), 1, SIGHASH_ALL) == old_hash);

    std::vector<unsigned char> old_signature;
    BOOST_REQUIRE(old_key.Sign(old_hash, old_signature));
    old_signature.push_back(static_cast<unsigned char>(SIGHASH_ALL));
    spender.vin[1].scriptSig = CScript() << old_signature;

    {
        CValidationState state;
        const uint64_t checks_before = g_connectinputs_signature_checks.load();

        BOOST_CHECK(ConnectForPool(previous, CTransaction(spender), index_height, state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);

        // One for the entry and one for the input with a script.
        BOOST_CHECK_EQUAL(g_connectinputs_signature_checks.load() - checks_before, 2U);
    }

    // The elliptic-curve signature broken: the input's script refuses, as it always did.
    {
        CMutableTransaction bad_old = spender;
        std::vector<unsigned char> broken = old_signature;
        broken[10] ^= 0x01;
        bad_old.vin[1].scriptSig = CScript() << broken;

        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(bad_old), index_height, state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "");
    }

    // The entry signing for one of its two inputs only.
    {
        CMutableTransaction one_listed = spender;
        one_listed.sig_section.reset();
        SignSection(one_listed, coins, owner, {0}, gate);

        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(one_listed), index_height, state));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-two-part-input");
    }
}

//!
//! The script of a script address runs under the block's script flags, as an input's script does, in the
//! pool and in a block. A script that holds its coin until a lock time is refused while the transaction's
//! lock time is before it and taken from it. In a block the section is judged at the block's own height,
//! and an entry whose signature does not verify refuses the block's transaction.
//!
BOOST_AUTO_TEST_CASE(from_the_v16_gate_a_script_address_is_spent_under_the_blocks_flags_in_the_pool_and_in_a_block)
{
    LOCK(cs_main);

    // A height from which a block's flags hold the lock-time opcode to its meaning (block version 14).
    const int index_height = std::max(nGrandfather + 1, Params().GetConsensus().BlockV14Height);
    const int gate = index_height + 1;
    const OwnerKey owner(0x64);

    grc_test::V15HeightGuard v15_guard(0);
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", gate));

    // Below the last checkpoint a block's signatures are not verified. The tip is put at it, so that they are.
    grc_test::StateGuard state_guard;
    nBestHeight = Params().Checkpoints().GetHeight();

    BOOST_REQUIRE(GetBlockScriptFlags(gate) & SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY);

    const int64_t lock = 500;
    const CScript script = CScript() << lock << OP_CHECKLOCKTIMEVERIFY << OP_DROP << IdBytes(owner.id) << OP_CHECKSIG;

    CMutableTransaction prev;
    CMutableTransaction plain;
    MakeSpend(ScriptAddressScript(script), prev, plain);

    const std::vector<CTransaction> previous = {CTransaction(prev)};
    const std::vector<CTxOut> coins = {previous[0].vout[0]};

    // The spend with the lock time given. Where it is refused before any signature is verified, the entry
    // holds bytes that are no signature.
    const auto spend_at = [&](const uint32_t lock_time, const bool sign) {
        CMutableTransaction tx = plain;
        tx.nVersion = 3;
        tx.nLockTime = lock_time;
        tx.vin[0].nSequence = 0;
        tx.sig_section.emplace();
        tx.sig_section->addresses.push_back(ShowScript(script));

        if (sign) {
            AddSignedEntry(tx, coins, owner, {0}, gate);
        } else {
            tx.sig_section->entries.push_back(UnsignedEntry(owner, {0}));
        }

        return tx;
    };

    const CMutableTransaction early = spend_at(lock - 1, false);
    const CMutableTransaction in_time = spend_at(lock, true);

    CMutableTransaction bad_signature = in_time;
    bad_signature.sig_section->entries[0].signature[100] ^= 0x01;

    // The pool judges for the height after the index's, the gate; a block of the gate's height for its own.
    for (const bool as_block : {false, true}) {
        const int height = as_block ? gate : index_height;

        {
            CValidationState state;

            BOOST_CHECK_MESSAGE(!ConnectForPool(previous, CTransaction(early), height, state, as_block), as_block);
            BOOST_CHECK_EQUAL(state.GetDoS(), 100);
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-script-input");
        }

        {
            CValidationState state;

            BOOST_CHECK_MESSAGE(ConnectForPool(previous, CTransaction(in_time), height, state, as_block), as_block);
            BOOST_CHECK_EQUAL(state.GetDoS(), 0);
        }

        {
            CValidationState state;

            BOOST_CHECK_MESSAGE(!ConnectForPool(previous, CTransaction(bad_signature), height, state, as_block), as_block);
            BOOST_CHECK_EQUAL(state.GetDoS(), 100);
            BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-signature");
        }
    }

    // A block one below the gate is judged by the rules below it: the section is not read, and the coin's
    // script is one that version 15 lets nobody spend.
    {
        CValidationState state;

        BOOST_CHECK(!ConnectForPool(previous, CTransaction(in_time), gate - 1, state, /*as_block=*/true));
        BOOST_CHECK(state.GetRejectReason().find("sigsection") == std::string::npos);
    }
}

namespace {
//! A version 3 transaction whose signature section, with the two bytes of its marker, is exactly
//! \p section_size bytes: one script address shown with a script that fills it. The block and
//! transaction checks measure a section and do not judge it.
CTransaction TxWithSectionOf(const uint32_t nonce, const size_t section_size)
{
    // The marker's two bytes, the count of addresses, the kind, the script's length in five bytes, the
    // count of arguments and the count of entries.
    const size_t overhead = 2 + 1 + 1 + 5 + 1 + 1;

    BOOST_REQUIRE_GE(section_size, overhead + 65536);

    const std::vector<unsigned char> filler(section_size - overhead, 0x61);

    TxShownScriptAddress shown;
    shown.script = CScript(filler.begin(), filler.end());

    CMutableTransaction tx(OrdinaryTx(nonce, nullptr));
    tx.nVersion = 3;
    tx.sig_section.emplace();
    tx.sig_section->addresses.emplace_back(shown);

    BOOST_REQUIRE_EQUAL(::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION)
                            - ::GetSerializeSize(tx, SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION),
                        section_size);

    return CTransaction(tx);
}
} // namespace

//!
//! From version 16 a block has two measures beside its superblock's. Its body, the block without its
//! transactions' signature sections, is held to MAX_BLOCK_SIZE as a whole block always was. The
//! sections together, each with the two bytes of its marker, are held to MAX_BLOCK_SIGSECTION_SIZE.
//! Neither takes room from the other.
//!
BOOST_AUTO_TEST_CASE(a_blocks_sections_are_measured_apart_from_its_body_under_v16_rules)
{
    // One transaction's section at the bound, and two that reach it together.
    CBlock one = BlockOf(16, {CoinbaseWithClaim(nullptr), TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE)});
    CBlock two = BlockOf(16, {CoinbaseWithClaim(nullptr), TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE / 2),
                              TxWithSectionOf(2, MAX_BLOCK_SIGSECTION_SIZE / 2)});

    BOOST_CHECK_EQUAL(BlockRefusal(one), "");
    BOOST_CHECK_EQUAL(BlockRefusal(two), "");
    BOOST_CHECK_GT(::GetSerializeSize(one, SER_NETWORK, PROTOCOL_VERSION), 8 * MAX_BLOCK_SIZE);
    BOOST_CHECK_LT(::GetSerializeSize(one, SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION), 1000U);

    // One byte over, in one section and in two.
    CBlock one_over = BlockOf(16, {CoinbaseWithClaim(nullptr), TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE + 1)});
    CBlock two_over = BlockOf(16, {CoinbaseWithClaim(nullptr), TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE / 2),
                                   TxWithSectionOf(2, MAX_BLOCK_SIGSECTION_SIZE / 2 + 1)});

    BOOST_CHECK_EQUAL(BlockRefusal(one_over), "bad-blk-sigsection-size");
    BOOST_CHECK_EQUAL(BlockRefusal(two_over), "bad-blk-sigsection-size");

    // A superblock of more than a megabyte beside sections at their bound: the superblock has a measure
    // of its own and is no part of the sections'.
    {
        const GRC::Superblock superblock = SuperblockOfAtLeast(MAX_BLOCK_SIZE + 1);
        CBlock with_superblock = BlockOf(16, {CoinbaseWithClaim(&superblock),
                                              TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE)});

        BOOST_CHECK_EQUAL(BlockRefusal(with_superblock), "");
    }

    // The body at its bound beside sections at theirs: a transaction's output script fills the body.
    const auto body_size = [](const CBlock& block) {
        return ::GetSerializeSize(block, SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION);
    };

    const auto block_with_body_of = [&](const size_t target) {
        CMutableTransaction filler(OrdinaryTx(7, nullptr));
        size_t script_size = target;
        CBlock block;

        // The script's length is written in more bytes as it grows, so the size is approached.
        for (int round = 0; round < 8; ++round) {
            const std::vector<unsigned char> script_bytes(script_size, 0x61);

            filler.vout[0].scriptPubKey = CScript(script_bytes.begin(), script_bytes.end());
            block = BlockOf(16, {CoinbaseWithClaim(nullptr), CTransaction(filler),
                                 TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE)});

            const size_t size = body_size(block);

            if (size == target) {
                break;
            }

            script_size = script_size + target - size;
        }

        BOOST_REQUIRE_EQUAL(body_size(block), target);

        return block;
    };

    CBlock full = block_with_body_of(MAX_BLOCK_SIZE);
    CBlock body_over = block_with_body_of(MAX_BLOCK_SIZE + 1);

    BOOST_CHECK_EQUAL(BlockRefusal(full), "");
    BOOST_CHECK_EQUAL(::GetSerializeSize(full, SER_NETWORK, PROTOCOL_VERSION), MAX_BLOCK_SIZE + MAX_BLOCK_SIGSECTION_SIZE);
    BOOST_CHECK_EQUAL(BlockRefusal(body_over), "refused");

    // One version earlier no transaction may hold a section, whatever its size.
    CBlock v15 = BlockOf(15, {CoinbaseWithClaim(nullptr), TxWithSectionOf(1, 100000)});

    BOOST_CHECK_EQUAL(BlockRefusal(v15), "bad-txns-sigsection-early");

    // From version 16 the coinbase holds none: it spends no coin, so nothing would judge a section it held.
    CMutableTransaction coinbase(CoinbaseWithClaim(nullptr));
    coinbase.nVersion = 3;
    coinbase.sig_section.emplace();

    CBlock coinbase_with_section = BlockOf(16, {CTransaction(coinbase), OrdinaryTx(1, nullptr)});

    BOOST_CHECK_EQUAL(BlockRefusal(coinbase_with_section), "bad-cb-sigsection");
}

//!
//! A block's three measures are its whole: the body, the superblock and the signature sections leave no
//! byte uncounted and count none twice. So the largest block there can be is the three bounds together,
//! which is the size a reader with no height at hand takes a block up to.
//!
BOOST_AUTO_TEST_CASE(a_blocks_three_measures_are_its_whole_and_their_bounds_are_the_largest_block)
{
    BOOST_CHECK_EQUAL(MAX_BLOCK_SERIALIZED_SIZE, 13000000u);
    BOOST_CHECK_EQUAL(MAX_BLOCK_SERIALIZED_SIZE,
                      MAX_BLOCK_SIZE + GRC::Superblock::MAX_SIZE + MAX_BLOCK_SIGSECTION_SIZE);

    const GRC::Superblock superblock = SuperblockOfAtLeast(MAX_BLOCK_SIZE + 1);
    const CBlock block = BlockOf(16, {CoinbaseWithClaim(&superblock), TxWithSectionOf(1, 300000),
                                      OrdinaryTx(2, nullptr), TxWithSectionOf(3, 70000)});

    const size_t whole = ::GetSerializeSize(block, SER_NETWORK, PROTOCOL_VERSION);
    const size_t body = ::GetSerializeSize(block, SER_NETWORK | SER_SKIPSUPERBLOCK | SER_SKIPSIGSECTION,
                                           PROTOCOL_VERSION);
    const size_t superblock_size = ::GetSerializeSize(block.GetSuperblock(), SER_NETWORK, PROTOCOL_VERSION);

    BOOST_REQUIRE_GT(superblock_size, MAX_BLOCK_SIZE);
    BOOST_CHECK_EQUAL(whole, body + superblock_size + 300000 + 70000);

    // A block is written to a block data file in as many bytes as it is sent in, and that is the size its
    // record gives.
    BOOST_CHECK_EQUAL(::GetSerializeSize(block, SER_DISK, CLIENT_VERSION), whole);
}

//!
//! One transaction's section is held to the same bound by the check every transaction passes, and its
//! base part to the bound a whole transaction always had.
//!
BOOST_AUTO_TEST_CASE(a_transactions_section_is_measured_apart_from_its_base_part)
{
    {
        CValidationState state;

        BOOST_CHECK(CheckTransaction(TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE), state));
    }

    {
        CValidationState state;

        BOOST_CHECK(!CheckTransaction(TxWithSectionOf(1, MAX_BLOCK_SIGSECTION_SIZE + 1), state));
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-size");
    }

    // A base part over its bound, with a small section and with none.
    const std::vector<unsigned char> large_script(MAX_BLOCK_SIZE, 0x61);

    CMutableTransaction large(OrdinaryTx(1, nullptr));
    large.vout[0].scriptPubKey = CScript(large_script.begin(), large_script.end());

    {
        CValidationState state;

        BOOST_CHECK(!CheckTransaction(CTransaction(large), state));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "");
    }

    large.nVersion = 3;
    large.sig_section.emplace();

    {
        CValidationState state;

        BOOST_CHECK(!CheckTransaction(CTransaction(large), state));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "");
    }
}

BOOST_AUTO_TEST_SUITE_END()

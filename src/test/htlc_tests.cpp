// Copyright (c) 2024-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "primitives/transaction.h"
#include <boost/test/unit_test.hpp>

#include <crypto/sha256.h>
#include "htlc.h"
#include "key.h"
#include <policy/policy.h>
#include "script.h"
#include <validation.h>

using namespace std;

extern uint256 SignatureHash(CScript scriptCode, const CTransaction& txTo, unsigned int nIn, int nHashType);

namespace {
//!
//! \brief A funded HTLC output and what a spend of it needs.
//!
struct HtlcOutput
{
    CKey m_receiver_key;
    CKey m_sender_key;
    vector<unsigned char> m_preimage;
    vector<unsigned char> m_hash;
    CScript m_redeem_script;
    CTransaction m_tx_from;
    MapPrevTx m_inputs;

    //!
    //! \param timeout    The lock of the refund branch.
    //! \param compressed Whether the two public keys have 33 bytes. They have 65 bytes otherwise.
    //!
    explicit HtlcOutput(const int64_t timeout, const bool compressed = true)
        : m_preimage{'s', 'e', 'c', 'r', 'e', 't'}
        , m_hash(32)
    {
        m_receiver_key.MakeNewKey(compressed);
        m_sender_key.MakeNewKey(compressed);

        CSHA256().Write(m_preimage.data(), m_preimage.size()).Finalize(m_hash.data());

        Fund(CreateHTLCScript(m_hash, m_receiver_key.GetPubKey(), m_sender_key.GetPubKey(), timeout));
    }

    //!
    //! \brief Make the output pay to a redeem script.
    //!
    void Fund(const CScript& redeem_script)
    {
        m_redeem_script = redeem_script;

        CMutableTransaction tx_from;
        tx_from.vout.resize(1);
        tx_from.vout[0].nValue = 10 * COIN;
        tx_from.vout[0].scriptPubKey.SetDestination(m_redeem_script.GetID());

        m_tx_from = CTransaction(tx_from);
        m_inputs.clear();
        m_inputs[m_tx_from.GetHash()] = std::make_pair(CTxIndex(), m_tx_from);
    }

    //!
    //! \brief Whether a claim of the output, in the form claimhtlc writes, has standard inputs.
    //!
    bool ClaimIsStandard()
    {
        CMutableTransaction claim = Spend(0);
        claim.vin[0].scriptSig = CreateHTLCClaimScript(Sign(m_receiver_key, claim), m_preimage, m_redeem_script);

        return AreInputsStandard(CTransaction(claim), m_inputs);
    }

    //!
    //! \brief A transaction that spends the output, with an empty scriptSig.
    //!
    CMutableTransaction Spend(const int64_t lock_time) const
    {
        CMutableTransaction tx;
        tx.nVersion = 2;
        tx.nTime = GetAdjustedTime();
        tx.nLockTime = lock_time;
        tx.vin.resize(1);
        tx.vin[0].prevout.hash = m_tx_from.GetHash();
        tx.vin[0].prevout.n = 0;
        tx.vin[0].nSequence = 0xfffffffe;
        tx.vout.resize(1);
        tx.vout[0].nValue = 1 * COIN;

        return tx;
    }

    vector<unsigned char> Sign(const CKey& key, const CMutableTransaction& tx) const
    {
        vector<unsigned char> signature;

        BOOST_REQUIRE(key.Sign(SignatureHash(m_redeem_script, CTransaction(tx), 0, SIGHASH_ALL), signature));
        signature.push_back((unsigned char) SIGHASH_ALL);

        return signature;
    }

    vector<unsigned char> RedeemScriptBytes() const
    {
        return vector<unsigned char>(m_redeem_script.begin(), m_redeem_script.end());
    }
};

//!
//! \brief The script rules of a block of block version 15: those of block version 14 and V15_SCRIPT_VERIFY_FLAGS
//! (GetBlockScriptFlags).
//!
constexpr unsigned int V15_BLOCK_SCRIPT_FLAGS = SCRIPT_VERIFY_P2SH
                                                | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY
                                                | SCRIPT_VERIFY_CHECKSEQUENCEVERIFY
                                                | V15_SCRIPT_VERIFY_FLAGS;
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(htlc_tests)

BOOST_AUTO_TEST_CASE(htlc_script_roundtrip)
{
    // Test that CreateHTLCScript and ParseHTLCScript are inverses
    CKey receiver_key, sender_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);

    CPubKey receiver_pubkey = receiver_key.GetPubKey();
    CPubKey sender_pubkey = sender_key.GetPubKey();

    // Create a hash from some preimage
    unsigned char preimage[] = "test preimage data here!";
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage, sizeof(preimage) - 1).Finalize(hash.data());

    int64_t timeout = 1700000000; // example Unix timestamp (Nov 2023)

    CScript script = CreateHTLCScript(hash, receiver_pubkey, sender_pubkey, timeout);

    // Parse it back
    vector<unsigned char> parsed_hash;
    CPubKey parsed_receiver, parsed_sender;
    int64_t parsed_timeout;

    BOOST_CHECK(ParseHTLCScript(script, parsed_hash, parsed_receiver, parsed_sender, parsed_timeout));
    BOOST_CHECK(parsed_hash == hash);
    BOOST_CHECK(parsed_receiver == receiver_pubkey);
    BOOST_CHECK(parsed_sender == sender_pubkey);
    BOOST_CHECK_EQUAL(parsed_timeout, timeout);
}

BOOST_AUTO_TEST_CASE(htlc_claim_path_succeeds)
{
    CKey receiver_key, sender_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);

    // Create preimage and hash
    unsigned char preimage_data[] = "secret preimage";
    vector<unsigned char> preimage(preimage_data, preimage_data + sizeof(preimage_data) - 1);
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage.data(), preimage.size()).Finalize(hash.data());

    int64_t timeout = 1700000000;

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout);

    // Create P2SH scriptPubKey
    CScript scriptPubKey;
    scriptPubKey << OP_HASH160;
    CScriptID scriptID = redeemScript.GetID();
    scriptPubKey << vector<unsigned char>(scriptID.begin(), scriptID.end());
    scriptPubKey << OP_EQUAL;

    // Create spending transaction
    CMutableTransaction txSpend;
    txSpend.nVersion = 2;
    txSpend.nTime = GetAdjustedTime();
    txSpend.nLockTime = 0;
    txSpend.vin.resize(1);
    txSpend.vin[0].prevout.hash.SetHex("0000000000000000000000000000000000000000000000000000000000000001");
    txSpend.vin[0].prevout.n = 0;
    txSpend.vin[0].nSequence = 0xfffffffe;
    txSpend.vout.resize(1);
    txSpend.vout[0].nValue = 1 * COIN;

    // Sign with receiver's key
    uint256 sighash = SignatureHash(redeemScript, CTransaction(txSpend), 0, SIGHASH_ALL);
    vector<unsigned char> vchSig;
    receiver_key.Sign(sighash, vchSig);
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    // Build claim scriptSig
    txSpend.vin[0].scriptSig = CreateHTLCClaimScript(vchSig, preimage, redeemScript);

    // Verify
    unsigned int flags = SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    BOOST_CHECK(VerifyScript(txSpend.vin[0].scriptSig, scriptPubKey, flags, CTransaction(txSpend), 0));
}

BOOST_AUTO_TEST_CASE(htlc_refund_path_succeeds)
{
    CKey receiver_key, sender_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);

    unsigned char preimage_data[] = "secret preimage";
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage_data, sizeof(preimage_data) - 1).Finalize(hash.data());

    int64_t timeout = 500; // block height based (< LOCKTIME_THRESHOLD)

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout);

    // P2SH scriptPubKey
    CScript scriptPubKey;
    scriptPubKey << OP_HASH160;
    CScriptID scriptID = redeemScript.GetID();
    scriptPubKey << vector<unsigned char>(scriptID.begin(), scriptID.end());
    scriptPubKey << OP_EQUAL;

    // Create spending transaction with locktime at timeout
    CMutableTransaction txSpend;
    txSpend.nVersion = 2;
    txSpend.nTime = GetAdjustedTime();
    txSpend.nLockTime = timeout; // CLTV requires nLockTime >= script timeout
    txSpend.vin.resize(1);
    txSpend.vin[0].prevout.hash.SetHex("0000000000000000000000000000000000000000000000000000000000000001");
    txSpend.vin[0].prevout.n = 0;
    txSpend.vin[0].nSequence = 0xfffffffe; // non-final to enable nLockTime
    txSpend.vout.resize(1);
    txSpend.vout[0].nValue = 1 * COIN;

    // Sign with sender's key
    uint256 sighash = SignatureHash(redeemScript, CTransaction(txSpend), 0, SIGHASH_ALL);
    vector<unsigned char> vchSig;
    sender_key.Sign(sighash, vchSig);
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    // Build refund scriptSig
    txSpend.vin[0].scriptSig = CreateHTLCRefundScript(vchSig, redeemScript);

    // Verify
    unsigned int flags = SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    BOOST_CHECK(VerifyScript(txSpend.vin[0].scriptSig, scriptPubKey, flags, CTransaction(txSpend), 0));
}

BOOST_AUTO_TEST_CASE(htlc_wrong_preimage_fails)
{
    CKey receiver_key, sender_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);

    unsigned char preimage_data[] = "secret preimage";
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage_data, sizeof(preimage_data) - 1).Finalize(hash.data());

    int64_t timeout = 1700000000;

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout);

    CScript scriptPubKey;
    scriptPubKey << OP_HASH160;
    CScriptID scriptID = redeemScript.GetID();
    scriptPubKey << vector<unsigned char>(scriptID.begin(), scriptID.end());
    scriptPubKey << OP_EQUAL;

    CMutableTransaction txSpend;
    txSpend.nVersion = 2;
    txSpend.nTime = GetAdjustedTime();
    txSpend.nLockTime = 0;
    txSpend.vin.resize(1);
    txSpend.vin[0].prevout.hash.SetHex("0000000000000000000000000000000000000000000000000000000000000001");
    txSpend.vin[0].prevout.n = 0;
    txSpend.vin[0].nSequence = 0xfffffffe;
    txSpend.vout.resize(1);
    txSpend.vout[0].nValue = 1 * COIN;

    uint256 sighash = SignatureHash(redeemScript, CTransaction(txSpend), 0, SIGHASH_ALL);
    vector<unsigned char> vchSig;
    receiver_key.Sign(sighash, vchSig);
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    // Use WRONG preimage
    vector<unsigned char> wrong_preimage = {0x00, 0x01, 0x02, 0x03};
    txSpend.vin[0].scriptSig = CreateHTLCClaimScript(vchSig, wrong_preimage, redeemScript);

    unsigned int flags = SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    BOOST_CHECK(!VerifyScript(txSpend.vin[0].scriptSig, scriptPubKey, flags, CTransaction(txSpend), 0));
}

BOOST_AUTO_TEST_CASE(htlc_wrong_key_fails)
{
    CKey receiver_key, sender_key, wrong_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);
    wrong_key.MakeNewKey(true);

    unsigned char preimage_data[] = "secret preimage";
    vector<unsigned char> preimage(preimage_data, preimage_data + sizeof(preimage_data) - 1);
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage.data(), preimage.size()).Finalize(hash.data());

    int64_t timeout = 1700000000;

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout);

    CScript scriptPubKey;
    scriptPubKey << OP_HASH160;
    CScriptID scriptID = redeemScript.GetID();
    scriptPubKey << vector<unsigned char>(scriptID.begin(), scriptID.end());
    scriptPubKey << OP_EQUAL;

    CMutableTransaction txSpend;
    txSpend.nVersion = 2;
    txSpend.nTime = GetAdjustedTime();
    txSpend.nLockTime = 0;
    txSpend.vin.resize(1);
    txSpend.vin[0].prevout.hash.SetHex("0000000000000000000000000000000000000000000000000000000000000001");
    txSpend.vin[0].prevout.n = 0;
    txSpend.vin[0].nSequence = 0xfffffffe;
    txSpend.vout.resize(1);
    txSpend.vout[0].nValue = 1 * COIN;

    // Sign with WRONG key
    uint256 sighash = SignatureHash(redeemScript, CTransaction(txSpend), 0, SIGHASH_ALL);
    vector<unsigned char> vchSig;
    wrong_key.Sign(sighash, vchSig);
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    txSpend.vin[0].scriptSig = CreateHTLCClaimScript(vchSig, preimage, redeemScript);

    unsigned int flags = SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    BOOST_CHECK(!VerifyScript(txSpend.vin[0].scriptSig, scriptPubKey, flags, CTransaction(txSpend), 0));
}

BOOST_AUTO_TEST_CASE(htlc_early_refund_fails)
{
    CKey receiver_key, sender_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);

    unsigned char preimage_data[] = "secret preimage";
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage_data, sizeof(preimage_data) - 1).Finalize(hash.data());

    int64_t timeout = 500; // block height 500

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout);

    CScript scriptPubKey;
    scriptPubKey << OP_HASH160;
    CScriptID scriptID = redeemScript.GetID();
    scriptPubKey << vector<unsigned char>(scriptID.begin(), scriptID.end());
    scriptPubKey << OP_EQUAL;

    // Create spending tx with nLockTime BEFORE timeout
    CMutableTransaction txSpend;
    txSpend.nVersion = 2;
    txSpend.nTime = GetAdjustedTime();
    txSpend.nLockTime = 400; // before timeout of 500
    txSpend.vin.resize(1);
    txSpend.vin[0].prevout.hash.SetHex("0000000000000000000000000000000000000000000000000000000000000001");
    txSpend.vin[0].prevout.n = 0;
    txSpend.vin[0].nSequence = 0xfffffffe;
    txSpend.vout.resize(1);
    txSpend.vout[0].nValue = 1 * COIN;

    uint256 sighash = SignatureHash(redeemScript, CTransaction(txSpend), 0, SIGHASH_ALL);
    vector<unsigned char> vchSig;
    sender_key.Sign(sighash, vchSig);
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    txSpend.vin[0].scriptSig = CreateHTLCRefundScript(vchSig, redeemScript);

    // CLTV should fail because nLockTime (400) < timeout (500)
    unsigned int flags = SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
    BOOST_CHECK(!VerifyScript(txSpend.vin[0].scriptSig, scriptPubKey, flags, CTransaction(txSpend), 0));
}

BOOST_AUTO_TEST_CASE(htlc_parse_invalid_script)
{
    // Parsing a non-HTLC script should return false
    CScript notHTLC;
    notHTLC << OP_DUP << OP_HASH160;

    vector<unsigned char> hash;
    CPubKey receiver, sender;
    int64_t timeout;

    BOOST_CHECK(!ParseHTLCScript(notHTLC, hash, receiver, sender, timeout));
}

BOOST_AUTO_TEST_CASE(a_claim_and_a_refund_of_an_htlc_output_have_standard_inputs)
{
    HtlcOutput htlc(500);

    CMutableTransaction claim = htlc.Spend(0);
    claim.vin[0].scriptSig = CreateHTLCClaimScript(
        htlc.Sign(htlc.m_receiver_key, claim), htlc.m_preimage, htlc.m_redeem_script);

    BOOST_CHECK(AreInputsStandard(CTransaction(claim), htlc.m_inputs));

    CMutableTransaction refund = htlc.Spend(500);
    refund.vin[0].scriptSig = CreateHTLCRefundScript(htlc.Sign(htlc.m_sender_key, refund), htlc.m_redeem_script);

    BOOST_CHECK(AreInputsStandard(CTransaction(refund), htlc.m_inputs));
}

BOOST_AUTO_TEST_CASE(a_spend_of_an_htlc_output_in_another_form_has_no_standard_inputs)
{
    HtlcOutput htlc(500);

    CMutableTransaction tx = htlc.Spend(0);
    const vector<unsigned char> signature = htlc.Sign(htlc.m_receiver_key, tx);
    const vector<unsigned char> extra{0x2a};

    // A claim with one more item.
    tx.vin[0].scriptSig = CScript() << extra << signature << htlc.m_preimage << OP_TRUE << htlc.RedeemScriptBytes();
    BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));

    // A refund with one more item.
    tx.vin[0].scriptSig = CScript() << extra << signature << OP_FALSE << htlc.RedeemScriptBytes();
    BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));

    // The claim selector without a preimage.
    tx.vin[0].scriptSig = CScript() << signature << OP_TRUE << htlc.RedeemScriptBytes();
    BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));

    // A selector that the script takes as true but that is not OP_TRUE.
    tx.vin[0].scriptSig = CScript() << signature << htlc.m_preimage << vector<unsigned char>{0x02}
                                    << htlc.RedeemScriptBytes();
    BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));

    // Refund selectors that the script takes as false but that are not OP_FALSE.
    for (const unsigned char selector : {0x00, 0x80}) {
        tx.vin[0].scriptSig = CScript() << signature << vector<unsigned char>{selector} << htlc.RedeemScriptBytes();
        BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));
    }

    // The redeem script alone.
    tx.vin[0].scriptSig = CScript() << htlc.RedeemScriptBytes();
    BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));
}

BOOST_AUTO_TEST_CASE(a_spend_of_an_output_whose_redeem_script_createhtlc_does_not_write_has_no_standard_inputs)
{
    HtlcOutput htlc(500);
    const CScript written = htlc.m_redeem_script;
    const CPubKey receiver = htlc.m_receiver_key.GetPubKey();
    const CPubKey sender = htlc.m_sender_key.GetPubKey();

    vector<unsigned char> hash;
    CPubKey parsed_receiver;
    CPubKey parsed_sender;
    int64_t timeout;

    BOOST_CHECK(htlc.ClaimIsStandard());

    // The HTLC script with one more opcode, which ParseHTLCScript() refuses.
    htlc.Fund(CScript(written) << OP_NOP);
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, parsed_receiver, parsed_sender, timeout));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // An opcode in place of the timeout, which ParseHTLCScript() reads as a timeout of zero.
    htlc.Fund(CScript() << OP_IF << OP_SHA256 << htlc.m_hash << OP_EQUALVERIFY << receiver << OP_CHECKSIG
                        << OP_ELSE << OP_NOP << OP_CHECKLOCKTIMEVERIFY << OP_DROP << sender << OP_CHECKSIG
                        << OP_ENDIF);
    BOOST_CHECK(ParseHTLCScript(htlc.m_redeem_script, hash, parsed_receiver, parsed_sender, timeout));
    BOOST_CHECK_EQUAL(timeout, 0);
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // The timeout with a zero byte more than its number needs, which ParseHTLCScript() reads as the same timeout.
    htlc.Fund(CScript() << OP_IF << OP_SHA256 << htlc.m_hash << OP_EQUALVERIFY << receiver << OP_CHECKSIG
                        << OP_ELSE << vector<unsigned char>{0xf4, 0x01, 0x00} << OP_CHECKLOCKTIMEVERIFY << OP_DROP
                        << sender << OP_CHECKSIG << OP_ENDIF);
    BOOST_CHECK(ParseHTLCScript(htlc.m_redeem_script, hash, parsed_receiver, parsed_sender, timeout));
    BOOST_CHECK_EQUAL(timeout, 500);
    BOOST_CHECK(htlc.m_redeem_script != written);
    BOOST_CHECK(!htlc.ClaimIsStandard());

    htlc.Fund(written);
    BOOST_CHECK(htlc.ClaimIsStandard());
}

BOOST_AUTO_TEST_CASE(a_claim_and_a_refund_verify_under_the_script_rules_of_block_version_15)
{
    // 17 is the least timeout createhtlc takes.
    for (const int64_t timeout : {17, 500}) {
        HtlcOutput htlc(timeout);
        const CScript& script_pub_key = htlc.m_tx_from.vout[0].scriptPubKey;

        CMutableTransaction claim = htlc.Spend(0);
        claim.vin[0].scriptSig = CreateHTLCClaimScript(
            htlc.Sign(htlc.m_receiver_key, claim), htlc.m_preimage, htlc.m_redeem_script);

        BOOST_CHECK_MESSAGE(
            VerifyScript(claim.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(claim), 0),
            "claim, timeout " << timeout);

        CMutableTransaction refund = htlc.Spend(timeout);
        refund.vin[0].scriptSig = CreateHTLCRefundScript(
            htlc.Sign(htlc.m_sender_key, refund), htlc.m_redeem_script);

        BOOST_CHECK_MESSAGE(
            VerifyScript(refund.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(refund), 0),
            "refund, timeout " << timeout);
    }
}

BOOST_AUTO_TEST_CASE(a_claim_and_a_refund_with_65_byte_public_keys_verify_and_have_standard_inputs)
{
    const int64_t timeout = 500;
    HtlcOutput htlc(timeout, false);
    const CScript& script_pub_key = htlc.m_tx_from.vout[0].scriptPubKey;

    BOOST_REQUIRE_EQUAL(htlc.m_receiver_key.GetPubKey().size(), 65U);
    BOOST_REQUIRE_EQUAL(htlc.m_sender_key.GetPubKey().size(), 65U);

    CMutableTransaction claim = htlc.Spend(0);
    claim.vin[0].scriptSig = CreateHTLCClaimScript(
        htlc.Sign(htlc.m_receiver_key, claim), htlc.m_preimage, htlc.m_redeem_script);

    BOOST_CHECK(VerifyScript(claim.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(claim), 0));
    BOOST_CHECK(AreInputsStandard(CTransaction(claim), htlc.m_inputs));

    CMutableTransaction refund = htlc.Spend(timeout);
    refund.vin[0].scriptSig = CreateHTLCRefundScript(
        htlc.Sign(htlc.m_sender_key, refund), htlc.m_redeem_script);

    BOOST_CHECK(VerifyScript(refund.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(refund), 0));
    BOOST_CHECK(AreInputsStandard(CTransaction(refund), htlc.m_inputs));
}

BOOST_AUTO_TEST_SUITE_END()

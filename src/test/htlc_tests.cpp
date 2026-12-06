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
    int64_t m_timeout;
    vector<unsigned char> m_preimage;
    vector<unsigned char> m_hash;
    CScript m_redeem_script;
    CTransaction m_tx_from;
    MapPrevTx m_inputs;

    //!
    //! \param timeout    The lock of the refund branch.
    //! \param compressed Whether the two public keys have 33 bytes. They have 65 bytes otherwise.
    //! \param form       The form of the redeem script. The preimage has 32 bytes for the form that takes 32 bytes,
    //!                   and 6 bytes for the form that takes any size.
    //!
    explicit HtlcOutput(const int64_t timeout, const bool compressed = true,
                        const HTLCForm form = HTLCForm::SECRET_32)
        : m_timeout(timeout)
        , m_hash(32)
    {
        m_receiver_key.MakeNewKey(compressed);
        m_sender_key.MakeNewKey(compressed);

        Contract(form, form == HTLCForm::SECRET_32 ? HTLC_PREIMAGE_SIZE : 6);
    }

    //!
    //! \brief Make the output pay to the contract, in a form, for the hash of a preimage of a size.
    //!
    void Contract(const HTLCForm form, const size_t preimage_size)
    {
        m_preimage.assign(preimage_size, 0x2a);
        CSHA256().Write(m_preimage.data(), m_preimage.size()).Finalize(m_hash.data());

        Fund(CreateHTLCScript(m_hash, m_receiver_key.GetPubKey(), m_sender_key.GetPubKey(), m_timeout, form));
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
    //! \brief Whether a claim of the output, in the form claimhtlc writes, verifies under script rules.
    //!
    bool ClaimVerifies(const unsigned int flags)
    {
        CMutableTransaction claim = Spend(0);
        claim.vin[0].scriptSig = CreateHTLCClaimScript(Sign(m_receiver_key, claim), m_preimage, m_redeem_script);

        return VerifyScript(claim.vin[0].scriptSig, m_tx_from.vout[0].scriptPubKey, flags, CTransaction(claim), 0);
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
//! \brief The script rules of a block of block version 14 (GetBlockScriptFlags).
//!
constexpr unsigned int V14_BLOCK_SCRIPT_FLAGS = SCRIPT_VERIFY_P2SH
                                                | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY
                                                | SCRIPT_VERIFY_CHECKSEQUENCEVERIFY;

//!
//! \brief The script rules of a block of block version 15: those of block version 14 and V15_SCRIPT_VERIFY_FLAGS
//! (GetBlockScriptFlags).
//!
constexpr unsigned int V15_BLOCK_SCRIPT_FLAGS = V14_BLOCK_SCRIPT_FLAGS | V15_SCRIPT_VERIFY_FLAGS;

//!
//! \brief The two forms of the redeem script, the one createhtlc writes first.
//!
constexpr HTLCForm BOTH_FORMS[] = {HTLCForm::SECRET_32, HTLCForm::ANY_SECRET_SIZE};

//!
//! \brief The name of a form, for the context of a check.
//!
const char* Name(const HTLCForm form)
{
    return form == HTLCForm::SECRET_32 ? "SECRET_32" : "ANY_SECRET_SIZE";
}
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

    for (const HTLCForm form : BOTH_FORMS) {
        BOOST_TEST_CONTEXT(Name(form)) {
            CScript script = CreateHTLCScript(hash, receiver_pubkey, sender_pubkey, timeout, form);

            // Parse it back
            vector<unsigned char> parsed_hash;
            CPubKey parsed_receiver, parsed_sender;
            int64_t parsed_timeout;
            HTLCForm parsed_form;

            BOOST_CHECK(ParseHTLCScript(
                script, parsed_hash, parsed_receiver, parsed_sender, parsed_timeout, parsed_form));
            BOOST_CHECK(parsed_hash == hash);
            BOOST_CHECK(parsed_receiver == receiver_pubkey);
            BOOST_CHECK(parsed_sender == sender_pubkey);
            BOOST_CHECK_EQUAL(parsed_timeout, timeout);
            BOOST_CHECK(parsed_form == form);
        }
    }

    // The form that takes 32 bytes has OP_SIZE <32> OP_EQUALVERIFY after OP_IF, and is the other form without them.
    const CScript any_size = CreateHTLCScript(
        hash, receiver_pubkey, sender_pubkey, timeout, HTLCForm::ANY_SECRET_SIZE);
    const CScript secret_32 = CreateHTLCScript(hash, receiver_pubkey, sender_pubkey, timeout, HTLCForm::SECRET_32);

    vector<unsigned char> expected(any_size.begin(), any_size.end());
    const vector<unsigned char> size_check{OP_SIZE, 0x01, 0x20, OP_EQUALVERIFY};
    expected.insert(expected.begin() + 1, size_check.begin(), size_check.end());

    BOOST_CHECK(vector<unsigned char>(secret_32.begin(), secret_32.end()) == expected);
}

BOOST_AUTO_TEST_CASE(the_builder_writes_fixed_bytes_for_fixed_fields)
{
    // The scripts for fixed fields, written out by hand from the opcode table. An output that pays to a script an
    // earlier version wrote has standard inputs only while the builder writes the same bytes for its fields.
    const string hash = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    const string receiver = "0279be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
    const string sender = "02c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";

    // OP_SIZE <32> OP_EQUALVERIFY
    const string size_check = "82" "0120" "88";

    // OP_SHA256 <hash> OP_EQUALVERIFY <receiver> OP_CHECKSIG
    const string claim = "a8" "20" + hash + "88" "21" + receiver + "ac";

    // OP_CHECKLOCKTIMEVERIFY OP_DROP <sender> OP_CHECKSIG
    const string refund = "b1" "75" "21" + sender + "ac";

    // A lock that is a height and a lock that is a time, each as the push of its script number.
    const std::pair<int64_t, string> timeouts[] = {{500, "02" "f401"}, {1700000000, "04" "00f15365"}};

    for (const auto& [timeout, timeout_push] : timeouts) {
        BOOST_TEST_CONTEXT("timeout " << timeout) {
            // OP_IF ... OP_ELSE ... OP_ENDIF
            BOOST_CHECK_EQUAL(
                HexStr(CreateHTLCScript(
                    ParseHex(hash), CPubKey(ParseHex(receiver)), CPubKey(ParseHex(sender)), timeout,
                    HTLCForm::ANY_SECRET_SIZE)),
                "63" + claim + "67" + timeout_push + refund + "68");

            BOOST_CHECK_EQUAL(
                HexStr(CreateHTLCScript(
                    ParseHex(hash), CPubKey(ParseHex(receiver)), CPubKey(ParseHex(sender)), timeout,
                    HTLCForm::SECRET_32)),
                "63" + size_check + claim + "67" + timeout_push + refund + "68");
        }
    }
}

BOOST_AUTO_TEST_CASE(htlc_claim_path_succeeds)
{
    CKey receiver_key, sender_key;
    receiver_key.MakeNewKey(true);
    sender_key.MakeNewKey(true);

    // Create preimage and hash
    const vector<unsigned char> preimage(HTLC_PREIMAGE_SIZE, 0x2a);
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage.data(), preimage.size()).Finalize(hash.data());

    int64_t timeout = 1700000000;

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout, HTLCForm::SECRET_32);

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
                                            sender_key.GetPubKey(), timeout, HTLCForm::SECRET_32);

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
                                            sender_key.GetPubKey(), timeout, HTLCForm::SECRET_32);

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

    // Use WRONG preimage, of the size the contract takes
    vector<unsigned char> wrong_preimage(HTLC_PREIMAGE_SIZE, 0x01);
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

    const vector<unsigned char> preimage(HTLC_PREIMAGE_SIZE, 0x2a);
    vector<unsigned char> hash(32);
    CSHA256().Write(preimage.data(), preimage.size()).Finalize(hash.data());

    int64_t timeout = 1700000000;

    CScript redeemScript = CreateHTLCScript(hash, receiver_key.GetPubKey(),
                                            sender_key.GetPubKey(), timeout, HTLCForm::SECRET_32);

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
                                            sender_key.GetPubKey(), timeout, HTLCForm::SECRET_32);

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
    HTLCForm form;

    BOOST_CHECK(!ParseHTLCScript(notHTLC, hash, receiver, sender, timeout, form));
}

BOOST_AUTO_TEST_CASE(a_claim_and_a_refund_of_an_htlc_output_have_standard_inputs)
{
    for (const HTLCForm form : BOTH_FORMS) {
        BOOST_TEST_CONTEXT(Name(form)) {
            HtlcOutput htlc(500, true, form);

            CMutableTransaction claim = htlc.Spend(0);
            claim.vin[0].scriptSig = CreateHTLCClaimScript(
                htlc.Sign(htlc.m_receiver_key, claim), htlc.m_preimage, htlc.m_redeem_script);

            BOOST_CHECK(AreInputsStandard(CTransaction(claim), htlc.m_inputs));

            CMutableTransaction refund = htlc.Spend(500);
            refund.vin[0].scriptSig = CreateHTLCRefundScript(
                htlc.Sign(htlc.m_sender_key, refund), htlc.m_redeem_script);

            BOOST_CHECK(AreInputsStandard(CTransaction(refund), htlc.m_inputs));
        }
    }
}

BOOST_AUTO_TEST_CASE(a_spend_of_an_htlc_output_in_another_form_has_no_standard_inputs)
{
    for (const HTLCForm form : BOTH_FORMS) {
        BOOST_TEST_CONTEXT(Name(form)) {
            HtlcOutput htlc(500, true, form);

            CMutableTransaction tx = htlc.Spend(0);
            const vector<unsigned char> signature = htlc.Sign(htlc.m_receiver_key, tx);
            const vector<unsigned char> extra{0x2a};

            // A claim with one more item.
            tx.vin[0].scriptSig = CScript() << extra << signature << htlc.m_preimage << OP_TRUE
                                            << htlc.RedeemScriptBytes();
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
                tx.vin[0].scriptSig = CScript() << signature << vector<unsigned char>{selector}
                                                << htlc.RedeemScriptBytes();
                BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));
            }

            // The redeem script alone.
            tx.vin[0].scriptSig = CScript() << htlc.RedeemScriptBytes();
            BOOST_CHECK(!AreInputsStandard(CTransaction(tx), htlc.m_inputs));
        }
    }
}

BOOST_AUTO_TEST_CASE(a_spend_of_an_output_whose_redeem_script_createhtlc_does_not_write_has_no_standard_inputs)
{
    // The scripts below are written by hand without the size check, so the contract they are compared with is in
    // the form without it.
    HtlcOutput htlc(500, true, HTLCForm::ANY_SECRET_SIZE);
    const CScript written = htlc.m_redeem_script;
    const CPubKey receiver = htlc.m_receiver_key.GetPubKey();
    const CPubKey sender = htlc.m_sender_key.GetPubKey();

    vector<unsigned char> hash;
    CPubKey parsed_receiver;
    CPubKey parsed_sender;
    int64_t timeout;
    HTLCForm form;

    BOOST_CHECK(htlc.ClaimIsStandard());

    // The HTLC script with one more opcode, which ParseHTLCScript() refuses.
    htlc.Fund(CScript(written) << OP_NOP);
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, parsed_receiver, parsed_sender, timeout, form));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // An opcode in place of the timeout, which ParseHTLCScript() reads as a timeout of zero.
    htlc.Fund(CScript() << OP_IF << OP_SHA256 << htlc.m_hash << OP_EQUALVERIFY << receiver << OP_CHECKSIG
                        << OP_ELSE << OP_NOP << OP_CHECKLOCKTIMEVERIFY << OP_DROP << sender << OP_CHECKSIG
                        << OP_ENDIF);
    BOOST_CHECK(ParseHTLCScript(htlc.m_redeem_script, hash, parsed_receiver, parsed_sender, timeout, form));
    BOOST_CHECK_EQUAL(timeout, 0);
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // The timeout with a zero byte more than its number needs, which ParseHTLCScript() reads as the same timeout.
    htlc.Fund(CScript() << OP_IF << OP_SHA256 << htlc.m_hash << OP_EQUALVERIFY << receiver << OP_CHECKSIG
                        << OP_ELSE << vector<unsigned char>{0xf4, 0x01, 0x00} << OP_CHECKLOCKTIMEVERIFY << OP_DROP
                        << sender << OP_CHECKSIG << OP_ENDIF);
    BOOST_CHECK(ParseHTLCScript(htlc.m_redeem_script, hash, parsed_receiver, parsed_sender, timeout, form));
    BOOST_CHECK_EQUAL(timeout, 500);
    BOOST_CHECK(htlc.m_redeem_script != written);
    BOOST_CHECK(!htlc.ClaimIsStandard());

    htlc.Fund(written);
    BOOST_CHECK(htlc.ClaimIsStandard());
}

BOOST_AUTO_TEST_CASE(a_claim_and_a_refund_verify_under_the_script_rules_of_block_version_15)
{
    for (const HTLCForm form : BOTH_FORMS) {
        // 17 is the least timeout createhtlc takes.
        for (const int64_t timeout : {17, 500}) {
            HtlcOutput htlc(timeout, true, form);
            const CScript& script_pub_key = htlc.m_tx_from.vout[0].scriptPubKey;

            CMutableTransaction claim = htlc.Spend(0);
            claim.vin[0].scriptSig = CreateHTLCClaimScript(
                htlc.Sign(htlc.m_receiver_key, claim), htlc.m_preimage, htlc.m_redeem_script);

            BOOST_CHECK_MESSAGE(
                VerifyScript(claim.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(claim), 0),
                "claim, " << Name(form) << ", timeout " << timeout);

            CMutableTransaction refund = htlc.Spend(timeout);
            refund.vin[0].scriptSig = CreateHTLCRefundScript(
                htlc.Sign(htlc.m_sender_key, refund), htlc.m_redeem_script);

            BOOST_CHECK_MESSAGE(
                VerifyScript(
                    refund.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(refund), 0),
                "refund, " << Name(form) << ", timeout " << timeout);
        }
    }
}

BOOST_AUTO_TEST_CASE(a_claim_and_a_refund_with_65_byte_public_keys_verify_and_have_standard_inputs)
{
    const int64_t timeout = 500;

    for (const HTLCForm form : BOTH_FORMS) {
        BOOST_TEST_CONTEXT(Name(form)) {
            HtlcOutput htlc(timeout, false, form);
            const CScript& script_pub_key = htlc.m_tx_from.vout[0].scriptPubKey;

            BOOST_REQUIRE_EQUAL(htlc.m_receiver_key.GetPubKey().size(), 65U);
            BOOST_REQUIRE_EQUAL(htlc.m_sender_key.GetPubKey().size(), 65U);

            CMutableTransaction claim = htlc.Spend(0);
            claim.vin[0].scriptSig = CreateHTLCClaimScript(
                htlc.Sign(htlc.m_receiver_key, claim), htlc.m_preimage, htlc.m_redeem_script);

            BOOST_CHECK(VerifyScript(
                claim.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(claim), 0));
            BOOST_CHECK(AreInputsStandard(CTransaction(claim), htlc.m_inputs));

            CMutableTransaction refund = htlc.Spend(timeout);
            refund.vin[0].scriptSig = CreateHTLCRefundScript(
                htlc.Sign(htlc.m_sender_key, refund), htlc.m_redeem_script);

            BOOST_CHECK(VerifyScript(
                refund.vin[0].scriptSig, script_pub_key, V15_BLOCK_SCRIPT_FLAGS, CTransaction(refund), 0));
            BOOST_CHECK(AreInputsStandard(CTransaction(refund), htlc.m_inputs));
        }
    }
}

BOOST_AUTO_TEST_CASE(a_claim_of_a_contract_that_takes_32_bytes_verifies_with_a_preimage_of_32_bytes_and_no_other_size)
{
    for (const unsigned int flags : {V14_BLOCK_SCRIPT_FLAGS, V15_BLOCK_SCRIPT_FLAGS}) {
        HtlcOutput htlc(500);

        BOOST_REQUIRE_EQUAL(htlc.m_preimage.size(), HTLC_PREIMAGE_SIZE);
        BOOST_CHECK_MESSAGE(htlc.ClaimVerifies(flags), "32 bytes, flags " << flags);

        for (const size_t size : {6, 31, 33}) {
            // The hash in the contract is the hash of the preimage in the claim, so the size alone refuses the claim.
            htlc.Contract(HTLCForm::SECRET_32, size);
            BOOST_CHECK_MESSAGE(!htlc.ClaimVerifies(flags), size << " bytes, flags " << flags);

            // The contract in the form that takes any size, for the same hash, takes the same preimage.
            htlc.Contract(HTLCForm::ANY_SECRET_SIZE, size);
            BOOST_CHECK_MESSAGE(htlc.ClaimVerifies(flags), size << " bytes, any size, flags " << flags);
            BOOST_CHECK_MESSAGE(htlc.ClaimIsStandard(), size << " bytes, any size");
        }
    }
}

BOOST_AUTO_TEST_CASE(a_spend_of_an_output_whose_size_check_createhtlc_does_not_write_has_no_standard_inputs)
{
    HtlcOutput htlc(500);
    const CScript written = htlc.m_redeem_script;
    const vector<unsigned char> bytes = htlc.RedeemScriptBytes();

    vector<unsigned char> hash;
    CPubKey receiver;
    CPubKey sender;
    int64_t timeout;
    HTLCForm form;

    // The script createhtlc writes starts with these items, the size as one byte pushed by the opcode 0x01.
    const vector<unsigned char> start{OP_IF, OP_SIZE, 0x01, 0x20, OP_EQUALVERIFY, OP_SHA256};
    BOOST_REQUIRE(bytes.size() > start.size());
    BOOST_REQUIRE(vector<unsigned char>(bytes.begin(), bytes.begin() + start.size()) == start);

    BOOST_CHECK(ParseHTLCScript(written, hash, receiver, sender, timeout, form));
    BOOST_CHECK(form == HTLCForm::SECRET_32);
    BOOST_CHECK(htlc.ClaimIsStandard());

    // A size other than 32.
    vector<unsigned char> other = bytes;
    other[3] = 0x21;
    htlc.Fund(CScript(other.begin(), other.end()));
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, receiver, sender, timeout, form));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // The size 32 pushed by OP_PUSHDATA1.
    other = bytes;
    other.insert(other.begin() + 2, OP_PUSHDATA1);
    htlc.Fund(CScript(other.begin(), other.end()));
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, receiver, sender, timeout, form));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // The size 32 with a zero byte more than its number needs.
    other = bytes;
    other[2] = 0x02;
    other.insert(other.begin() + 4, 0x00);
    htlc.Fund(CScript(other.begin(), other.end()));
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, receiver, sender, timeout, form));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // The size without OP_EQUALVERIFY after it.
    other = bytes;
    other.erase(other.begin() + 4);
    htlc.Fund(CScript(other.begin(), other.end()));
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, receiver, sender, timeout, form));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    // OP_SIZE alone.
    other = bytes;
    other.erase(other.begin() + 2, other.begin() + 5);
    htlc.Fund(CScript(other.begin(), other.end()));
    BOOST_CHECK(!ParseHTLCScript(htlc.m_redeem_script, hash, receiver, sender, timeout, form));
    BOOST_CHECK(!htlc.ClaimIsStandard());

    htlc.Fund(written);
    BOOST_CHECK(htlc.ClaimIsStandard());
}

BOOST_AUTO_TEST_SUITE_END()

// Copyright (c) 2012-2017 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <vector>
#include <boost/test/unit_test.hpp>

#include <consensus/tx_verify.h>
#include <primitives/transaction.h>
#include <script.h>
#include <key.h>
#include <sigscheme.h>

// Helpers:
static std::vector<unsigned char>
Serialize(const CScript& s)
{
    std::vector<unsigned char> sSerialized(s.begin(), s.end());
    return sSerialized;
}

BOOST_AUTO_TEST_SUITE(sigopcount_tests)

BOOST_AUTO_TEST_CASE(GetSigOpCount)
{
    // Test CScript::GetSigOpCount()
    CScript s1;
    BOOST_CHECK_EQUAL(s1.GetSigOpCount(false), (unsigned int) 0);
    BOOST_CHECK_EQUAL(s1.GetSigOpCount(true), (unsigned int) 0);

    uint160 dummy;
    s1 << OP_1 << dummy << dummy << OP_2 << OP_CHECKMULTISIG;
    BOOST_CHECK_EQUAL(s1.GetSigOpCount(true), (unsigned int) 2);
    s1 << OP_IF << OP_CHECKSIG << OP_ENDIF;
    BOOST_CHECK_EQUAL(s1.GetSigOpCount(true), (unsigned int) 3);
    BOOST_CHECK_EQUAL(s1.GetSigOpCount(false), (unsigned int) 21);

    CScript p2sh;
    p2sh.SetDestination(s1.GetID());
    CScript scriptSig;
    scriptSig << OP_0 << Serialize(s1);
    BOOST_CHECK_EQUAL(p2sh.GetSigOpCount(scriptSig), (unsigned int) 3);

    std::vector<CPubKey> keys;
    for (int i = 0; i < 3; i++)
    {
        CKey k;
        k.MakeNewKey(true);
        keys.push_back(k.GetPubKey());
    }
    CScript s2;
    s2.SetMultisig(1, keys);
    BOOST_CHECK_EQUAL(s2.GetSigOpCount(true), (unsigned int) 3);
    BOOST_CHECK_EQUAL(s2.GetSigOpCount(false), (unsigned int) 20);

    p2sh.SetDestination(s2.GetID());
    BOOST_CHECK_EQUAL(p2sh.GetSigOpCount(true), (unsigned int) 0);
    BOOST_CHECK_EQUAL(p2sh.GetSigOpCount(false), (unsigned int) 0);
    CScript scriptSig2;
    scriptSig2 << OP_1 << dummy << dummy << Serialize(s2);
    BOOST_CHECK_EQUAL(p2sh.GetSigOpCount(scriptSig2), (unsigned int) 3);
}

// A signature entry counts as one signature operation, however many inputs it signs for. A check opcode
// inside a script that the section shows for a script address counts nothing, and a transaction with no
// section is counted as before.
BOOST_AUTO_TEST_CASE(a_signature_entry_counts_one_and_a_shown_script_counts_nothing)
{
    CMutableTransaction tx;
    tx.nVersion = 3;
    tx.vin.resize(3);
    tx.vout.emplace_back(COIN, CScript() << std::vector<unsigned char>(33, 0x02) << OP_CHECKSIG);
    tx.vout.emplace_back(COIN, CScript() << OP_1 << std::vector<unsigned char>(32, 0x07));

    BOOST_CHECK_EQUAL(GetLegacySigOpCount(CTransaction(tx)), 1U);

    tx.sig_section.emplace();

    BOOST_CHECK_EQUAL(GetLegacySigOpCount(CTransaction(tx)), 1U);

    // A script with twenty checks and a multisignature, shown for an address.
    TxShownScriptAddress shown;

    for (int i = 0; i < 20; ++i) {
        shown.script << std::vector<unsigned char>(32, 0x09) << OP_CHECKSIGVERIFY;
    }

    shown.script << OP_1 << std::vector<unsigned char>(32, 0x09) << OP_1 << OP_CHECKMULTISIG;
    tx.sig_section->addresses.emplace_back(shown);

    BOOST_CHECK_EQUAL(GetLegacySigOpCount(CTransaction(tx)), 1U);

    const sigscheme::Form& form = sigscheme::GetForm(sigscheme::Algorithm::SLH_DSA_SHA2_128S);

    for (unsigned char i = 1; i <= 3; ++i) {
        TxSignatureEntry entry;
        entry.algorithm = sigscheme::Algorithm::SLH_DSA_SHA2_128S;
        entry.public_key.assign(form.public_key_size, i);
        entry.inputs = {0, 1, 2};
        entry.signature.assign(form.signature_size, i);
        tx.sig_section->entries.push_back(entry);

        BOOST_CHECK_EQUAL(GetLegacySigOpCount(CTransaction(tx)), 1U + i);
    }
}

BOOST_AUTO_TEST_SUITE_END()

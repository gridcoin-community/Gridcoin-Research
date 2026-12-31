// Copyright (c) 2011-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <map>
#include <stdexcept>
#include <string>
#include <boost/test/unit_test.hpp>

#include <streams.h>
#include <wallet/wallet.h>
#include <policy/policy.h>

#include <test/data/tx_valid.json.h>
#include <test/data/tx_invalid.json.h>

#include <univalue.h>

using namespace std;

static const std::map<std::string, unsigned int> mapFlagNames = {
    {"P2SH", SCRIPT_VERIFY_P2SH},
    {"DERSIG", SCRIPT_VERIFY_DERSIG},
    {"NULLDUMMY", SCRIPT_VERIFY_NULLDUMMY},
    {"STRICTENC", SCRIPT_VERIFY_STRICTENC},
    {"MINIMALDATA", SCRIPT_VERIFY_MINIMALDATA},
    {"DISCOURAGE_UPGRADABLE_NOPS", SCRIPT_VERIFY_DISCOURAGE_UPGRADABLE_NOPS},
    {"CLEANSTACK", SCRIPT_VERIFY_CLEANSTACK},
    {"LOW_S", SCRIPT_VERIFY_LOW_S},
    {"SIGPUSHONLY", SCRIPT_VERIFY_SIGPUSHONLY},
};

static unsigned int ParseScriptFlags(std::string strFlags)
{
    unsigned int flags = SCRIPT_VERIFY_NONE;
    if (strFlags.empty() || strFlags == "NONE") return flags;

    std::vector<std::string> words = SplitString(strFlags, ',');
    for (const std::string& word : words)
    {
        if (!mapFlagNames.count(word)) {
            BOOST_ERROR("Bad test: unknown verification flag '" << word << "'");
            continue;
        }
        flags |= mapFlagNames.at(word);
    }
    return flags;
}

// In script_tests.cpp
extern UniValue read_json(const std::string& jsondata);
extern CScript ParseScript(string s);

// This is in anonymous namespace as the CMutableBitcoinTransaction is only used here in this testing suite.
namespace {
/** A mutable version of the Bitcoin CTransaction. This is only used to adapt the Bitcoin transactions in the test suite
 * to the Gridcoin format.
 */
struct CMutableBitcoinTransaction
{
    int32_t nVersion;
    std::vector<CTxIn> vin;
    std::vector<CTxOut> vout;
    uint32_t nLockTime;

    ADD_SERIALIZE_METHODS;

    template <typename Stream, typename Operation>
    inline void SerializationOp(Stream& s, Operation ser_action) {
        READWRITE(nVersion);
        READWRITE(vin);
        READWRITE(vout);
        READWRITE(nLockTime);
    }

};

CTransaction ConvertFromMutableBitcoinTransaction(CMutableBitcoinTransaction& btx)
{
    CMutableTransaction mtx;

    mtx.nVersion = btx.nVersion;
    mtx.nTime = 0;
    mtx.vin = btx.vin;
    mtx.vout = btx.vout;
    mtx.nLockTime = btx.nLockTime;

    return CTransaction(std::move(mtx));
}
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(transaction_tests)

BOOST_AUTO_TEST_CASE(tx_valid)
{
    // Read tests from test/data/tx_valid.json
    // Format is an array of arrays
    // Inner arrays are either [ "comment" ]
    // or [[[prevout hash, prevout index, prevout scriptPubKey], [input 2], ...],
    //     serializedTransaction, verifyFlags]
    // verifyFlags can be a bool (legacy enforceP2SH) or a string of flag names.
    UniValue tests = read_json(std::string(json_tests::tx_valid, json_tests::tx_valid + sizeof(json_tests::tx_valid)));

    for (unsigned int idx = 0; idx < tests.size(); idx++)
    {
        UniValue test = tests[idx];
        string strTest = test.write();
        if (test[0].isArray())
        {
            if (test.size() != 3 || !test[1].isStr() || (!test[2].isBool() && !test[2].isStr()))
            {
                BOOST_ERROR("Bad test 1: " << strTest);
                continue;
            }

            map<COutPoint, CScript> mapprevOutScriptPubKeys;
            UniValue inputs = test[0].get_array();
            bool fValid = true;
            for (unsigned int inpIdx = 0; inpIdx < inputs.size(); inpIdx++)
            {
                const UniValue& input = inputs[inpIdx];
                if (!input.isArray())
                {
                    fValid = false;
                    break;
                }
                UniValue vinput = input.get_array();
                if (vinput.size() != 3)
                {
                    fValid = false;
                    break;
                }

                COutPoint outpoint(uint256S(vinput[0].get_str()), uint32_t(vinput[1].get_int()));
                mapprevOutScriptPubKeys[outpoint] = ParseScript(vinput[2].get_str());
            }

            if (!fValid)
            {
                BOOST_ERROR("Bad test 2: " << strTest);
                continue;
            }

            string transaction = test[1].get_str();
            CDataStream stream(ParseHex(transaction), SER_NETWORK, PROTOCOL_VERSION);
            CMutableBitcoinTransaction btx;
            stream >> btx;
            CTransaction tx = ConvertFromMutableBitcoinTransaction(btx);

            CValidationState valid_state;
            BOOST_CHECK_MESSAGE(CheckTransaction(tx, valid_state), strTest);

            for (unsigned int i = 0; i < tx.vin.size(); i++)
            {
                if (!mapprevOutScriptPubKeys.count(tx.vin[i].prevout))
                {
                    BOOST_ERROR("Bad test 3: " << strTest);
                    break;
                }

                // Support both old format (bool enforceP2SH) and new format (string flags)
                unsigned int verify_flags = test[2].isBool()
                    ? static_cast<unsigned int>(test[2].get_bool() ? SCRIPT_VERIFY_P2SH
                                                                   : SCRIPT_VERIFY_NONE)
                    : ParseScriptFlags(test[2].get_str());
                BOOST_CHECK_MESSAGE(VerifyScript(tx.vin[i].scriptSig, mapprevOutScriptPubKeys[tx.vin[i].prevout], verify_flags, tx, i),
                        strTest);
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(tx_invalid)
{
    // Read tests from test/data/tx_invalid.json
    // Format is an array of arrays
    // Inner arrays are either [ "comment" ]
    // or [[[prevout hash, prevout index, prevout scriptPubKey], [input 2], ...],
    //     serializedTransaction, verifyFlags]
    // verifyFlags can be a bool (legacy enforceP2SH) or a string of flag names.
    UniValue tests = read_json(std::string(json_tests::tx_invalid, json_tests::tx_invalid + sizeof(json_tests::tx_invalid)));

    for (unsigned int idx = 0; idx < tests.size(); idx++)
    {
        UniValue test = tests[idx];
        std::string strTest = test.write();
        if (test[0].isArray())
        {
            if (test.size() != 3 || !test[1].isStr() || (!test[2].isBool() && !test[2].isStr()))
            {
                BOOST_ERROR("Bad test 1: " << strTest);
                continue;
            }

            map<COutPoint, CScript> mapprevOutScriptPubKeys;
            UniValue inputs = test[0].get_array();
            bool fValid = true;
            for (unsigned int inpIdx = 0; inpIdx < inputs.size(); inpIdx++)
            {
                const UniValue& input = inputs[inpIdx];
                if (!input.isArray()) {
                    fValid = false;
                    break;
                }
                UniValue vinput = input.get_array();
                if (vinput.size() != 3) {
                    fValid = false;
                    break;
                }
                COutPoint outpoint(uint256S(vinput[0].get_str()), uint32_t(vinput[1].get_int()));
                mapprevOutScriptPubKeys[outpoint] = ParseScript(vinput[2].get_str());
            }
            if (!fValid)
            {
                BOOST_ERROR("Bad test 2: " << strTest);
                continue;
            }

            string transaction = test[1].get_str();
            CDataStream stream(ParseHex(transaction), SER_NETWORK, PROTOCOL_VERSION);
            CMutableBitcoinTransaction btx;
            stream >> btx;
            CTransaction tx = ConvertFromMutableBitcoinTransaction(btx);

            CValidationState invalid_state;
            fValid = CheckTransaction(tx, invalid_state);

            for (unsigned int i = 0; i < tx.vin.size() && fValid; i++)
            {
                if (!mapprevOutScriptPubKeys.count(tx.vin[i].prevout))
                {
                    BOOST_ERROR("Bad test 3: " << strTest);
                    break;
                }

                // Support both old format (bool enforceP2SH) and new format (string flags)
                unsigned int verify_flags = test[2].isBool()
                    ? static_cast<unsigned int>(test[2].get_bool() ? SCRIPT_VERIFY_P2SH
                                                                   : SCRIPT_VERIFY_NONE)
                    : ParseScriptFlags(test[2].get_str());
                fValid = VerifyScript(tx.vin[i].scriptSig, mapprevOutScriptPubKeys[tx.vin[i].prevout], verify_flags, tx, i);
            }

            BOOST_CHECK_MESSAGE(!fValid, strTest);
        }
    }
}

BOOST_AUTO_TEST_CASE(basic_transaction_tests)
{
    // Random real transaction (e2769b09e784f32f62ef849763d4f45b98e07ba658647343b915ff832b110436)
    unsigned char ch[] = {0x01, 0x00, 0x00, 0x00, 0x01, 0x6b, 0xff, 0x7f, 0xcd, 0x4f, 0x85, 0x65,
                          0xef, 0x40, 0x6d, 0xd5, 0xd6, 0x3d, 0x4f, 0xf9, 0x4f, 0x31, 0x8f, 0xe8,
                          0x20, 0x27, 0xfd, 0x4d, 0xc4, 0x51, 0xb0, 0x44, 0x74, 0x01, 0x9f, 0x74,
                          0xb4, 0x00, 0x00, 0x00, 0x00, 0x8c, 0x49, 0x30, 0x46, 0x02, 0x21, 0x00,
                          0xda, 0x0d, 0xc6, 0xae, 0xce, 0xfe, 0x1e, 0x06, 0xef, 0xdf, 0x05, 0x77,
                          0x37, 0x57, 0xde, 0xb1, 0x68, 0x82, 0x09, 0x30, 0xe3, 0xb0, 0xd0, 0x3f,
                          0x46, 0xf5, 0xfc, 0xf1, 0x50, 0xbf, 0x99, 0x0c, 0x02, 0x21, 0x00, 0xd2,
                          0x5b, 0x5c, 0x87, 0x04, 0x00, 0x76, 0xe4, 0xf2, 0x53, 0xf8, 0x26, 0x2e,
                          0x76, 0x3e, 0x2d, 0xd5, 0x1e, 0x7f, 0xf0, 0xbe, 0x15, 0x77, 0x27, 0xc4,
                          0xbc, 0x42, 0x80, 0x7f, 0x17, 0xbd, 0x39, 0x01, 0x41, 0x04, 0xe6, 0xc2,
                          0x6e, 0xf6, 0x7d, 0xc6, 0x10, 0xd2, 0xcd, 0x19, 0x24, 0x84, 0x78, 0x9a,
                          0x6c, 0xf9, 0xae, 0xa9, 0x93, 0x0b, 0x94, 0x4b, 0x7e, 0x2d, 0xb5, 0x34,
                          0x2b, 0x9d, 0x9e, 0x5b, 0x9f, 0xf7, 0x9a, 0xff, 0x9a, 0x2e, 0xe1, 0x97,
                          0x8d, 0xd7, 0xfd, 0x01, 0xdf, 0xc5, 0x22, 0xee, 0x02, 0x28, 0x3d, 0x3b,
                          0x06, 0xa9, 0xd0, 0x3a, 0xcf, 0x80, 0x96, 0x96, 0x8d, 0x7d, 0xbb, 0x0f,
                          0x91, 0x78, 0xff, 0xff, 0xff, 0xff, 0x02, 0x8b, 0xa7, 0x94, 0x0e, 0x00,
                          0x00, 0x00, 0x00, 0x19, 0x76, 0xa9, 0x14, 0xba, 0xde, 0xec, 0xfd, 0xef,
                          0x05, 0x07, 0x24, 0x7f, 0xc8, 0xf7, 0x42, 0x41, 0xd7, 0x3b, 0xc0, 0x39,
                          0x97, 0x2d, 0x7b, 0x88, 0xac, 0x40, 0x94, 0xa8, 0x02, 0x00, 0x00, 0x00,
                          0x00, 0x19, 0x76, 0xa9, 0x14, 0xc1, 0x09, 0x32, 0x48, 0x3f, 0xec, 0x93,
                          0xed, 0x51, 0xf5, 0xfe, 0x95, 0xe7, 0x25, 0x59, 0xf2, 0xcc, 0x70, 0x43,
                          0xf9, 0x88, 0xac, 0x00, 0x00, 0x00, 0x00, 0x00};
    vector<unsigned char> vch(ch, ch + sizeof(ch) -1);
    CDataStream stream(vch, SER_DISK, CLIENT_VERSION);
    CMutableBitcoinTransaction btx;
    stream >> btx;
    CTransaction tx = ConvertFromMutableBitcoinTransaction(btx);
    CValidationState deser_state;
    BOOST_CHECK_MESSAGE(CheckTransaction(tx, deser_state), "Simple deserialized transaction should be valid.");

    // Check that duplicate txins fail
    CMutableTransaction mtxDup(tx);
    mtxDup.vin.push_back(mtxDup.vin[0]);
    CValidationState dup_state;
    BOOST_CHECK_MESSAGE(!CheckTransaction(CTransaction(mtxDup), dup_state), "Transaction with duplicate txins should be invalid.");
    BOOST_CHECK(dup_state.IsInvalid());
    BOOST_CHECK_EQUAL(dup_state.GetRejectReason(), "bad-txns-inputs-duplicate");
}

//
// Helper: create two dummy transactions, each with
// two outputs.  The first has 11 and 50 CENT outputs
// paid to a TX_PUBKEY, the second 21 and 22 CENT outputs
// paid to a TX_PUBKEYHASH.
//
static std::vector<CTransaction>
SetupDummyInputs(CBasicKeyStore& keystoreRet, MapPrevTx& inputsRet)
{
    std::vector<CTransaction> dummyTransactions;

    // Add some keys to the keystore:
    CKey key[4];
    for (int i = 0; i < 4; i++)
    {
        key[i].MakeNewKey(i % 2);
        BOOST_CHECK(keystoreRet.AddKey(key[i]));
    }

    // Create some dummy input transactions
    CMutableTransaction mtx0;
    mtx0.vout.resize(2);
    mtx0.vout[0].nValue = 11*CENT;
    mtx0.vout[0].scriptPubKey << key[0].GetPubKey() << OP_CHECKSIG;
    mtx0.vout[1].nValue = 50*CENT;
    mtx0.vout[1].scriptPubKey << key[1].GetPubKey() << OP_CHECKSIG;
    dummyTransactions.push_back(CTransaction(std::move(mtx0)));
    inputsRet[dummyTransactions[0].GetHash()] = make_pair(CTxIndex(), dummyTransactions[0]);

    CMutableTransaction mtx1;
    mtx1.vout.resize(2);
    mtx1.vout[0].nValue = 21*CENT;
    mtx1.vout[0].scriptPubKey.SetDestination(key[2].GetPubKey().GetID());
    mtx1.vout[1].nValue = 22*CENT;
    mtx1.vout[1].scriptPubKey.SetDestination(key[3].GetPubKey().GetID());
    dummyTransactions.push_back(CTransaction(std::move(mtx1)));
    inputsRet[dummyTransactions[1].GetHash()] = make_pair(CTxIndex(), dummyTransactions[1]);

    return dummyTransactions;
}

BOOST_AUTO_TEST_CASE(test_Get)
{
    CBasicKeyStore keystore;
    MapPrevTx dummyInputs;
    std::vector<CTransaction> dummyTransactions = SetupDummyInputs(keystore, dummyInputs);

    CMutableTransaction mt1;
    mt1.vin.resize(3);
    mt1.vin[0].prevout.hash = dummyTransactions[0].GetHash();
    mt1.vin[0].prevout.n = 1;
    mt1.vin[0].scriptSig << std::vector<unsigned char>(65, 0);
    mt1.vin[1].prevout.hash = dummyTransactions[1].GetHash();
    mt1.vin[1].prevout.n = 0;
    mt1.vin[1].scriptSig << std::vector<unsigned char>(65, 0) << std::vector<unsigned char>(33, 4);
    mt1.vin[2].prevout.hash = dummyTransactions[1].GetHash();
    mt1.vin[2].prevout.n = 1;
    mt1.vin[2].scriptSig << std::vector<unsigned char>(65, 0) << std::vector<unsigned char>(33, 4);
    mt1.vout.resize(2);
    mt1.vout[0].nValue = 90*CENT;
    mt1.vout[0].scriptPubKey << OP_1;

    BOOST_CHECK(AreInputsStandard(CTransaction(mt1), dummyInputs));

    // Adding extra junk to the scriptSig should make it non-standard:
    mt1.vin[0].scriptSig << OP_11;
    BOOST_CHECK(!AreInputsStandard(CTransaction(mt1), dummyInputs));

    // ... as should not having enough:
    mt1.vin[0].scriptSig = CScript();
    BOOST_CHECK(!AreInputsStandard(CTransaction(mt1), dummyInputs));
}

BOOST_AUTO_TEST_CASE(test_GetThrow)
{
    CBasicKeyStore keystore;
    MapPrevTx dummyInputs;
    std::vector<CTransaction> dummyTransactions = SetupDummyInputs(keystore, dummyInputs);

    MapPrevTx missingInputs;

    CMutableTransaction mt1;
    mt1.vin.resize(3);
    mt1.vin[0].prevout.hash = dummyTransactions[0].GetHash();
    mt1.vin[0].prevout.n = 0;
    mt1.vin[1].prevout.hash = dummyTransactions[1].GetHash();;
    mt1.vin[1].prevout.n = 0;
    mt1.vin[2].prevout.hash = dummyTransactions[1].GetHash();;
    mt1.vin[2].prevout.n = 1;
    mt1.vout.resize(2);
    mt1.vout[0].nValue = 90*CENT;
    mt1.vout[0].scriptPubKey << OP_1;

    BOOST_CHECK_THROW(AreInputsStandard(CTransaction(mt1), missingInputs), runtime_error);
}

BOOST_AUTO_TEST_SUITE_END()

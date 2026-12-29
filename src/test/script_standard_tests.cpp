// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <keystore.h>
#include <policy/policy.h>
#include <script.h>
#include <script/sign.h>
#include <script/standard.h>
#include <streams.h>
#include <test/state_guard.h>
#include <timedata.h>
#include <util/strencodings.h>
#include <validation.h>
#include <version.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

namespace {
//! Thirty-two bytes that are no real address's hash: 0x40, 0x41 and so on.
std::vector<unsigned char> SampleHashBytes()
{
    std::vector<unsigned char> bytes(POST_QUANTUM_ADDRESS_HASH_SIZE);

    for (size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<unsigned char>(0x40 + i);
    }

    return bytes;
}

//! An opcode followed by one direct push of \p pushed.
CScript OpcodeAndPush(const opcodetype opcode, const std::vector<unsigned char>& pushed)
{
    return CScript() << opcode << pushed;
}

//! What Solver() says of a script.
struct Solved
{
    bool m_known = false;
    txnouttype m_type = TX_NONSTANDARD;
    std::vector<std::vector<unsigned char>> m_solutions;
};

Solved Solve(const CScript& script)
{
    Solved solved;
    solved.m_known = Solver(script, solved.m_type, solved.m_solutions);

    return solved;
}

//! A transaction of one input and one output that pays \p script, final and timed for the next block.
CTransaction PayTo(const CScript& script)
{
    CMutableTransaction mtx;
    mtx.nTime = GetAdjustedTime();
    mtx.vin.resize(1);
    mtx.vin[0].prevout.hash = uint256S("0x01");
    mtx.vin[0].prevout.n = 0;
    mtx.vin[0].scriptSig << std::vector<unsigned char>(72, 0x30);
    mtx.vout.emplace_back(COIN, script);

    return CTransaction(mtx);
}

constexpr int V16_TEST_HEIGHT = 4'300'000;
} // anonymous namespace

BOOST_AUTO_TEST_SUITE(script_standard_tests)

// Each of the two shapes is one opcode and one direct push of exactly 32 bytes. Solver() gives the 32 bytes.
BOOST_AUTO_TEST_CASE(solver_knows_the_two_post_quantum_shapes)
{
    const std::vector<unsigned char> hash = SampleHashBytes();

    const Solved two_part = Solve(OpcodeAndPush(OP_1, hash));
    BOOST_CHECK(two_part.m_known);
    BOOST_CHECK_EQUAL(two_part.m_type, TX_TWO_PART_ADDRESS);
    BOOST_REQUIRE_EQUAL(two_part.m_solutions.size(), 1U);
    BOOST_CHECK(two_part.m_solutions[0] == hash);

    const Solved script_address = Solve(OpcodeAndPush(OP_2, hash));
    BOOST_CHECK(script_address.m_known);
    BOOST_CHECK_EQUAL(script_address.m_type, TX_SCRIPT_ADDRESS);
    BOOST_REQUIRE_EQUAL(script_address.m_solutions.size(), 1U);
    BOOST_CHECK(script_address.m_solutions[0] == hash);

    BOOST_CHECK_EQUAL(HexStr(OpcodeAndPush(OP_1, hash)).substr(0, 4), "5120");
    BOOST_CHECK_EQUAL(HexStr(OpcodeAndPush(OP_2, hash)).substr(0, 4), "5220");
    BOOST_CHECK_EQUAL(OpcodeAndPush(OP_1, hash).size(), 34U);

    BOOST_CHECK_EQUAL(std::string(GetTxnOutputType(TX_TWO_PART_ADDRESS)), "twopartaddress");
    BOOST_CHECK_EQUAL(std::string(GetTxnOutputType(TX_SCRIPT_ADDRESS)), "scriptaddress");
}

BOOST_AUTO_TEST_CASE(solver_refuses_what_is_near_a_post_quantum_shape)
{
    const std::vector<unsigned char> hash = SampleHashBytes();

    std::vector<unsigned char> longer = hash;
    longer.push_back(0x60);

    const std::vector<unsigned char> shorter(hash.begin(), hash.end() - 1);

    // The same 32 bytes pushed with OP_PUSHDATA1, which is not the direct push.
    CScript indirect;
    indirect << OP_1;
    indirect.push_back(OP_PUSHDATA1);
    indirect.push_back(static_cast<unsigned char>(hash.size()));
    indirect.insert(indirect.end(), hash.begin(), hash.end());

    // Two scripts of exactly 34 bytes that begin with OP_1, which only the push's own length byte tells from an
    // address: a push of 31 bytes and one more opcode, and 31 bytes pushed with OP_PUSHDATA1.
    const CScript short_push_and_opcode = OpcodeAndPush(OP_1, shorter) << OP_NOP;

    CScript short_indirect;
    short_indirect << OP_1;
    short_indirect.push_back(OP_PUSHDATA1);
    short_indirect.push_back(static_cast<unsigned char>(shorter.size()));
    short_indirect.insert(short_indirect.end(), shorter.begin(), shorter.end());

    BOOST_REQUIRE_EQUAL(short_push_and_opcode.size(), 34U);
    BOOST_REQUIRE_EQUAL(short_indirect.size(), 34U);

    const std::vector<std::pair<std::string, CScript>> near_misses = {
        {"33 bytes", OpcodeAndPush(OP_1, longer)},
        {"31 bytes", OpcodeAndPush(OP_1, shorter)},
        {"33 bytes after OP_2", OpcodeAndPush(OP_2, longer)},
        {"OP_0", OpcodeAndPush(OP_0, hash)},
        {"OP_3", OpcodeAndPush(OP_3, hash)},
        {"OP_16", OpcodeAndPush(OP_16, hash)},
        {"OP_1NEGATE", OpcodeAndPush(OP_1NEGATE, hash)},
        {"a byte after the push", OpcodeAndPush(OP_1, hash) << OP_NOP},
        {"a second push", OpcodeAndPush(OP_2, hash) << hash},
        {"OP_PUSHDATA1", indirect},
        {"34 bytes: a 31-byte push and an opcode", short_push_and_opcode},
        {"34 bytes: 31 bytes by OP_PUSHDATA1", short_indirect},
        {"the push alone", CScript() << hash},
        {"the opcode alone", CScript() << OP_1},
    };

    for (const auto& [what, script] : near_misses) {
        const Solved solved = Solve(script);

        BOOST_CHECK_MESSAGE(!solved.m_known, what);
        BOOST_CHECK_MESSAGE(solved.m_type == TX_NONSTANDARD, what);
        BOOST_CHECK_MESSAGE(solved.m_solutions.empty(), what);

        CTxDestination dest;
        BOOST_CHECK_MESSAGE(!ExtractDestination(script, dest), what);
    }
}

BOOST_AUTO_TEST_CASE(a_post_quantum_script_gives_its_destination_and_the_destination_its_script)
{
    const std::vector<unsigned char> hash = SampleHashBytes();
    const CScript two_part_script = OpcodeAndPush(OP_1, hash);
    const CScript script_address_script = OpcodeAndPush(OP_2, hash);

    CTxDestination two_part;
    BOOST_REQUIRE(ExtractDestination(two_part_script, two_part));
    BOOST_REQUIRE(std::holds_alternative<TwoPartAddressHash>(two_part));
    BOOST_CHECK(std::get<TwoPartAddressHash>(two_part) == TwoPartAddressHash(uint256(hash)));

    CTxDestination script_address;
    BOOST_REQUIRE(ExtractDestination(script_address_script, script_address));
    BOOST_REQUIRE(std::holds_alternative<ScriptAddressHash>(script_address));
    BOOST_CHECK(std::get<ScriptAddressHash>(script_address) == ScriptAddressHash(uint256(hash)));

    // The same 32 bytes under the two kinds are two destinations.
    BOOST_CHECK(two_part != script_address);

    CScript back;
    back.SetDestination(two_part);
    BOOST_CHECK(back == two_part_script);
    back.SetDestination(script_address);
    BOOST_CHECK(back == script_address_script);

    for (const CScript& script : {two_part_script, script_address_script}) {
        txnouttype type;
        std::vector<CTxDestination> addresses;
        int required = 0;

        BOOST_REQUIRE(ExtractDestinations(script, type, addresses, required));
        BOOST_CHECK_EQUAL(addresses.size(), 1U);
        BOOST_CHECK_EQUAL(required, 1);
    }

    BOOST_CHECK(IsValidDestination(two_part));
    BOOST_CHECK(IsValidDestination(script_address));
    BOOST_CHECK(IsPostQuantumDestination(two_part));
    BOOST_CHECK(IsPostQuantumDestination(script_address));
    BOOST_CHECK(!IsPostQuantumDestination(CTxDestination(CNoDestination())));
    BOOST_CHECK(!IsPostQuantumDestination(CTxDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x11))))));
    BOOST_CHECK(!IsPostQuantumDestination(CTxDestination(CScriptID(uint160(std::vector<unsigned char>(20, 0x22))))));

    // The same of an output's type.
    BOOST_CHECK(IsPostQuantumOutputType(TX_TWO_PART_ADDRESS));
    BOOST_CHECK(IsPostQuantumOutputType(TX_SCRIPT_ADDRESS));

    for (const txnouttype other : {TX_NONSTANDARD, TX_PUBKEY, TX_PUBKEYHASH, TX_SCRIPTHASH, TX_MULTISIG, TX_NULL_DATA}) {
        BOOST_CHECK_MESSAGE(!IsPostQuantumOutputType(other), "type " << GetTxnOutputType(other));
    }
}

// A mandatory sidestake stores a destination as the place of its alternative and then its bytes, so the three
// alternatives there were keep their places, and the two new ones are places 3 and 4 with 32 bytes each.
BOOST_AUTO_TEST_CASE(a_stored_destination_keeps_its_place)
{
    const std::vector<unsigned char> hash = SampleHashBytes();
    const std::vector<unsigned char> twenty(20, 0x11);

    const std::vector<std::pair<CTxDestination, std::string>> stored = {
        {CTxDestination(CNoDestination()), "00"},
        {CTxDestination(CKeyID(uint160(twenty))), "01" + HexStr(twenty)},
        {CTxDestination(CScriptID(uint160(twenty))), "02" + HexStr(twenty)},
        {CTxDestination(TwoPartAddressHash(uint256(hash))), "03" + HexStr(hash)},
        {CTxDestination(ScriptAddressHash(uint256(hash))), "04" + HexStr(hash)},
    };

    for (const auto& [dest, hex] : stored) {
        CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);
        stream << dest;
        BOOST_CHECK_EQUAL(HexStr(stream), hex);

        CTxDestination read;
        stream >> read;
        BOOST_CHECK(read == dest);
        BOOST_CHECK(stream.empty());
    }
}

// No key store holds a key of a post-quantum algorithm yet, and no input script spends such an output: the
// wallet does not count one as its own, the signer makes nothing for one, and a spend of one is not standard.
BOOST_AUTO_TEST_CASE(a_post_quantum_output_is_not_mine_and_no_input_script_spends_it)
{
    CBasicKeyStore keystore;
    CKey key;
    key.MakeNewKey(true);
    BOOST_REQUIRE(keystore.AddKey(key));

    const std::vector<unsigned char> hash = SampleHashBytes();

    CMutableTransaction mtx_from;
    mtx_from.vout.resize(2);
    mtx_from.vout[0] = CTxOut(COIN, OpcodeAndPush(OP_1, hash));
    mtx_from.vout[1] = CTxOut(COIN, OpcodeAndPush(OP_2, hash));
    const CTransaction tx_from(mtx_from);

    std::map<uint256, std::pair<CTxIndex, CTransaction>> inputs;
    inputs[tx_from.GetHash()] = std::make_pair(CTxIndex(), tx_from);

    for (unsigned int n = 0; n < tx_from.vout.size(); ++n) {
        const CScript& script = tx_from.vout[n].scriptPubKey;

        BOOST_CHECK_EQUAL(IsMine(keystore, script), ISMINE_NO);

        CTxDestination dest;
        BOOST_REQUIRE(ExtractDestination(script, dest));
        BOOST_CHECK_EQUAL(IsMine(keystore, dest), ISMINE_NO);

        std::vector<CKeyID> affected;
        ExtractAffectedKeys(keystore, script, affected);
        BOOST_CHECK(affected.empty());

        const Solved solved = Solve(script);
        BOOST_CHECK_EQUAL(ScriptSigArgsExpected(solved.m_type, solved.m_solutions), -1);

        CMutableTransaction mtx_to;
        mtx_to.vin.resize(1);
        mtx_to.vin[0].prevout.hash = tx_from.GetHash();
        mtx_to.vin[0].prevout.n = n;
        mtx_to.vout.emplace_back(COIN, CScript() << OP_1);

        BOOST_CHECK(!SignSignature(keystore, tx_from, mtx_to, 0));
        BOOST_CHECK(!::AreInputsStandard(CTransaction(mtx_to), inputs));
    }
}

// The readers below judged an output of a post-quantum shape as one of a script they do not know while the solver
// did not know the shapes. The solver knows them now, and each still answers as it answers a script that no
// version knows (here OP_3 and a 32-byte push). None of the three reads the gate: a later stage that gives one of
// them a rule for the new shapes has its own height to prove.

// The master key check looks for an input that spends an output at the master key's address.
BOOST_AUTO_TEST_CASE(the_master_key_check_takes_a_post_quantum_output_as_an_unknown_script)
{
    const int height = 4'000'000;
    const std::vector<unsigned char> hash = SampleHashBytes();

    CScript master_script;
    master_script.SetDestination(CWallet::MasterAddress(height));

    CMutableTransaction mtx_from;
    mtx_from.vout.emplace_back(COIN, OpcodeAndPush(OP_1, hash));
    mtx_from.vout.emplace_back(COIN, OpcodeAndPush(OP_2, hash));
    mtx_from.vout.emplace_back(COIN, OpcodeAndPush(OP_3, hash));
    mtx_from.vout.emplace_back(COIN, master_script);
    const CTransaction tx_from(mtx_from);

    MapPrevTx inputs;
    inputs[tx_from.GetHash()] = std::make_pair(CTxIndex(), tx_from);

    const auto spends = [&](const unsigned int n) {
        CMutableTransaction mtx_to;
        mtx_to.vin.resize(1);
        mtx_to.vin[0].prevout = COutPoint(tx_from.GetHash(), n);

        return HasMasterKeyInput(CTransaction(mtx_to), inputs, height);
    };

    BOOST_CHECK(!spends(0)); // a two-part address
    BOOST_CHECK(!spends(1)); // a script address
    BOOST_CHECK(!spends(2)); // a script no version knows
    BOOST_CHECK(spends(3));  // the master key's address
}

// A block's signing key is the key of its coinstake's own output, which pays a public key.
BOOST_AUTO_TEST_CASE(the_block_signing_key_is_not_read_from_a_post_quantum_output)
{
    const std::vector<unsigned char> hash = SampleHashBytes();

    CKey key;
    key.MakeNewKey(true);

    const auto signing_key = [](const CScript& script, CPubKey& public_key) {
        CMutableTransaction coinstake;
        coinstake.vin.resize(1);
        coinstake.vout.resize(2);
        coinstake.vout[1] = CTxOut(COIN, script);

        CBlock block;
        block.vtx.push_back(CTransaction());
        block.vtx.push_back(CTransaction(coinstake));

        return GetBlockSigningKey(block, public_key);
    };

    CPubKey found;
    BOOST_CHECK(!signing_key(OpcodeAndPush(OP_1, hash), found));
    BOOST_CHECK(!signing_key(OpcodeAndPush(OP_2, hash), found));
    BOOST_CHECK(!signing_key(OpcodeAndPush(OP_3, hash), found));

    BOOST_REQUIRE(signing_key(CScript() << key.GetPubKey() << OP_CHECKSIG, found));
    BOOST_CHECK(found == key.GetPubKey());
}

// A pay-to-script-hash spend is standard only with a redeem script the solver or the HTLC template can count
// arguments for. A redeem script of a post-quantum shape is known to the solver now, and has no argument count.
BOOST_AUTO_TEST_CASE(a_redeem_script_of_a_post_quantum_shape_is_not_a_standard_spend)
{
    const std::vector<unsigned char> hash = SampleHashBytes();

    CScript key_hash_script;
    key_hash_script.SetDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x11))));

    const auto standard = [](const CScript& redeem_script, const size_t arguments) {
        CMutableTransaction mtx_from;
        mtx_from.vout.resize(1);
        mtx_from.vout[0].nValue = COIN;
        mtx_from.vout[0].scriptPubKey.SetDestination(CScriptID(redeem_script));
        const CTransaction tx_from(mtx_from);

        MapPrevTx inputs;
        inputs[tx_from.GetHash()] = std::make_pair(CTxIndex(), tx_from);

        CMutableTransaction mtx_to;
        mtx_to.vin.resize(1);
        mtx_to.vin[0].prevout = COutPoint(tx_from.GetHash(), 0);

        for (size_t i = 0; i < arguments; ++i) {
            mtx_to.vin[0].scriptSig << std::vector<unsigned char>(33, 0x02);
        }

        mtx_to.vin[0].scriptSig << std::vector<unsigned char>(redeem_script.begin(), redeem_script.end());
        mtx_to.vout.emplace_back(COIN, CScript() << OP_1);

        return ::AreInputsStandard(CTransaction(mtx_to), inputs);
    };

    for (const size_t arguments : {0U, 1U, 2U}) {
        BOOST_CHECK(!standard(OpcodeAndPush(OP_1, hash), arguments));
        BOOST_CHECK(!standard(OpcodeAndPush(OP_2, hash), arguments));
        BOOST_CHECK(!standard(OpcodeAndPush(OP_3, hash), arguments));
    }

    // A redeem script that pays a key's hash is spent with a signature and a public key.
    BOOST_CHECK(standard(key_hash_script, 2));
    BOOST_CHECK(!standard(key_hash_script, 1));
}

// An output to an address of a post-quantum form is standard by the rules of the next block: not while that
// block is below version 16, and from the block before the gate on.
BOOST_AUTO_TEST_CASE(a_post_quantum_output_is_standard_from_the_gate)
{
    grc_test::StateGuard state_guard; // nBestHeight
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", V16_TEST_HEIGHT));
    BOOST_REQUIRE_EQUAL(GetBlockV16Height(), V16_TEST_HEIGHT);

    const std::vector<unsigned char> hash = SampleHashBytes();
    const CTransaction to_two_part = PayTo(OpcodeAndPush(OP_1, hash));
    const CTransaction to_script_address = PayTo(OpcodeAndPush(OP_2, hash));

    CScript key_hash_script;
    key_hash_script.SetDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x11))));
    const CTransaction to_key_hash = PayTo(key_hash_script);

    LOCK(cs_main);

    // The next block is the last below the gate.
    nBestHeight = V16_TEST_HEIGHT - 2;
    BOOST_CHECK(IsStandardTx(to_key_hash));
    BOOST_CHECK(!IsStandardTx(to_two_part));
    BOOST_CHECK(!IsStandardTx(to_script_address));

    // The next block is the first of version 16.
    nBestHeight = V16_TEST_HEIGHT - 1;
    BOOST_CHECK(IsStandardTx(to_key_hash));
    BOOST_CHECK(IsStandardTx(to_two_part));
    BOOST_CHECK(IsStandardTx(to_script_address));

    nBestHeight = V16_TEST_HEIGHT;
    BOOST_CHECK(IsStandardTx(to_two_part));
    BOOST_CHECK(IsStandardTx(to_script_address));
}

BOOST_AUTO_TEST_SUITE_END()

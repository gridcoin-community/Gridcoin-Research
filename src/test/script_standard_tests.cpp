// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <htlc.h>
#include <keystore.h>
#include <policy/policy.h>
#include <script.h>
#include <script/sign.h>
#include <script/standard.h>
#include <sigscheme.h>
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

//! A key identifier of 32 bytes that begin at \p first.
uint256 SampleKeyId(const unsigned char first)
{
    std::vector<unsigned char> bytes(32);

    for (size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<unsigned char>(first + i);
    }

    return uint256(bytes);
}

std::vector<unsigned char> IdBytes(const uint256& key_id)
{
    return std::vector<unsigned char>(key_id.begin(), key_id.end());
}

//! "m <id> ... <id> n OP_CHECKMULTISIG" over \p count identifiers, each number written as its opcode up
//! to 16 and as a push of one byte above.
CScript KeyIdMultisig(const int required, const int count)
{
    const auto number = [](CScript& script, const int n) {
        if (n >= 0 && n <= 16) {
            script << CScript::EncodeOP_N(n);
        } else {
            script << std::vector<unsigned char>{static_cast<unsigned char>(n)};
        }
    };

    CScript script;
    number(script, required);

    for (int i = 0; i < count; ++i) {
        script << IdBytes(SampleKeyId(static_cast<unsigned char>(i)));
    }

    number(script, count);
    script << OP_CHECKMULTISIG;

    return script;
}

TxShownAddress ShownScript(const CScript& script, std::vector<std::vector<unsigned char>> arguments = {})
{
    TxShownScriptAddress shown;
    shown.script = script;
    shown.arguments = std::move(arguments);

    return TxShownAddress(shown);
}

//! An entry of a hash-based key for the positions given, with bytes of the right lengths that are no key and
//! no signature.
TxSignatureEntry SampleEntry(const unsigned char first, std::vector<uint32_t> inputs)
{
    const sigscheme::Form& form = sigscheme::GetForm(sigscheme::Algorithm::SLH_DSA_SHA2_128S);

    TxSignatureEntry entry;
    entry.algorithm = sigscheme::Algorithm::SLH_DSA_SHA2_128S;
    entry.public_key.assign(form.public_key_size, first);
    entry.inputs = std::move(inputs);
    entry.signature.assign(form.signature_size, first);

    return entry;
}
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

// The multisignature template of a script address: "m <id> ... <id> n OP_CHECKMULTISIG" over 1 to 20 key
// identifiers of 32 bytes, m from 1 to n, each number in its one form.
BOOST_AUTO_TEST_CASE(the_key_identifier_multisignature_template_is_matched_in_its_one_form)
{
    int required = 0;
    std::vector<uint256> key_ids;

    for (const auto& [m, n] : std::vector<std::pair<int, int>>{{1, 1}, {2, 3}, {16, 16}, {1, 17}, {17, 17}, {20, 20}, {1, 20}}) {
        BOOST_REQUIRE_MESSAGE(MatchKeyIdMultisig(KeyIdMultisig(m, n), required, key_ids), m << " of " << n);
        BOOST_CHECK_EQUAL(required, m);
        BOOST_REQUIRE_EQUAL(key_ids.size(), static_cast<size_t>(n));
        BOOST_CHECK(key_ids.front() == SampleKeyId(0));
        BOOST_CHECK(key_ids.back() == SampleKeyId(static_cast<unsigned char>(n - 1)));
    }

    // 17 identifiers are written with the count as one pushed byte, 0x01 0x11, after seventeen pushes of 32.
    const CScript seventeen = KeyIdMultisig(1, 17);

    BOOST_CHECK_EQUAL(seventeen.size(), 1U + 17U * 33U + 2U + 1U);
    BOOST_CHECK_EQUAL(seventeen[seventeen.size() - 3], 0x01);
    BOOST_CHECK_EQUAL(seventeen[seventeen.size() - 2], 17);

    // None required, more required than named, no identifier, 21 identifiers.
    BOOST_CHECK(!MatchKeyIdMultisig(KeyIdMultisig(0, 1), required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(KeyIdMultisig(2, 1), required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(KeyIdMultisig(18, 17), required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(KeyIdMultisig(1, 0), required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(KeyIdMultisig(1, 21), required, key_ids));

    // A count that is not the number of identifiers.
    CScript wrong_count = CScript() << OP_1 << IdBytes(SampleKeyId(0)) << IdBytes(SampleKeyId(1)) << OP_3 << OP_CHECKMULTISIG;

    BOOST_CHECK(!MatchKeyIdMultisig(wrong_count, required, key_ids));

    // A number up to 16 written as a pushed byte, and 17 written as two.
    BOOST_CHECK(!MatchKeyIdMultisig(CScript() << std::vector<unsigned char>{1} << IdBytes(SampleKeyId(0)) << OP_1 << OP_CHECKMULTISIG,
                                    required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(CScript() << OP_1 << IdBytes(SampleKeyId(0)) << std::vector<unsigned char>{1} << OP_CHECKMULTISIG,
                                    required, key_ids));

    CScript seventeen_in_two_bytes = CScript() << OP_1;

    for (int i = 0; i < 17; ++i) {
        seventeen_in_two_bytes << IdBytes(SampleKeyId(static_cast<unsigned char>(i)));
    }

    seventeen_in_two_bytes << std::vector<unsigned char>{17, 0} << OP_CHECKMULTISIG;

    BOOST_CHECK(!MatchKeyIdMultisig(seventeen_in_two_bytes, required, key_ids));

    // An item of 31 or 33 bytes, which Solver()'s template takes for a key when it is 33.
    for (const size_t size : {31U, 33U}) {
        BOOST_CHECK(!MatchKeyIdMultisig(CScript() << OP_1 << std::vector<unsigned char>(size, 0x02) << OP_1 << OP_CHECKMULTISIG,
                                        required, key_ids));
    }

    // An identifier pushed by another opcode than the one that pushes 32 bytes.
    CScript long_push = CScript() << OP_1;
    long_push.push_back(OP_PUSHDATA1);
    long_push.push_back(32);

    const std::vector<unsigned char> id_bytes = IdBytes(SampleKeyId(0));
    long_push.insert(long_push.end(), id_bytes.begin(), id_bytes.end());
    long_push << OP_1 << OP_CHECKMULTISIG;

    BOOST_CHECK(!MatchKeyIdMultisig(long_push, required, key_ids));

    // The verifying opcode, a byte after the opcode, and a script that ends early.
    CScript verify = CScript() << OP_1 << IdBytes(SampleKeyId(0)) << OP_1 << OP_CHECKMULTISIGVERIFY;
    CScript trailing = KeyIdMultisig(1, 1);
    trailing << OP_NOP;
    CScript cut = KeyIdMultisig(1, 1);
    cut.pop_back();

    BOOST_CHECK(!MatchKeyIdMultisig(verify, required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(trailing, required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(cut, required, key_ids));
    BOOST_CHECK(!MatchKeyIdMultisig(CScript(), required, key_ids));

    // The template is not one of Solver()'s: as an output's own script it is not standard.
    txnouttype type;
    std::vector<std::vector<unsigned char>> solutions;

    BOOST_CHECK(!Solver(KeyIdMultisig(2, 3), type, solutions));
    BOOST_CHECK(type == TX_NONSTANDARD);
}

// The hash time-locked contract of a script address: the template of the form that holds the secret to 32
// bytes, with a key identifier where a redeem script has a key. A claim shows the secret and the selector
// 01, and a refund the empty selector alone.
BOOST_AUTO_TEST_CASE(the_key_identifier_contract_template_takes_a_claim_or_a_refund)
{
    const std::vector<unsigned char> hash(32, 0xab);
    const std::vector<unsigned char> secret(32, 0xcd);
    const uint256 receiver = SampleKeyId(1);
    const uint256 sender = SampleKeyId(101);
    const int64_t timeout = 1800000000;
    const CScript script = CreateHTLCKeyIdScript(hash, receiver, sender, timeout);

    std::vector<unsigned char> hash_read;
    uint256 receiver_read;
    uint256 sender_read;
    int64_t timeout_read = 0;

    BOOST_REQUIRE(ParseHTLCKeyIdScript(script, hash_read, receiver_read, sender_read, timeout_read));
    BOOST_CHECK(hash_read == hash);
    BOOST_CHECK(receiver_read == receiver);
    BOOST_CHECK(sender_read == sender);
    BOOST_CHECK_EQUAL(timeout_read, timeout);

    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(script, {secret, {1}}), 2);
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(script, {{}}), 1);

    // Another selector, and none.
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(script, {secret, {2}}), -1);
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(script, {secret, {1, 0}}), -1);
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(script, {secret, {0}}), -1);
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(script, {}), -1);

    // The script is not read as a redeem script's, whose parties are public keys, and a redeem script is
    // not read as this one.
    CPubKey receiver_key;
    CPubKey sender_key;
    HTLCForm form;

    BOOST_CHECK(!ParseHTLCScript(script, hash_read, receiver_key, sender_key, timeout_read, form));

    CKey key;
    key.MakeNewKey(true);

    const CScript redeem_script = CreateHTLCScript(hash, key.GetPubKey(), key.GetPubKey(), timeout, HTLCForm::SECRET_32);

    BOOST_CHECK(!ParseHTLCKeyIdScript(redeem_script, hash_read, receiver_read, sender_read, timeout_read));
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(redeem_script, {secret, {1}}), -1);

    // The form that does not hold the secret to 32 bytes is not a script address's: the same script without
    // the three items after OP_IF, which are four bytes (OP_SIZE, the pushed byte 32, OP_EQUALVERIFY).
    CScript any_size = CScript() << OP_IF;
    any_size.insert(any_size.end(), script.begin() + 5, script.end());

    BOOST_REQUIRE_EQUAL(script[1], OP_SIZE);
    BOOST_REQUIRE_EQUAL(script[4], OP_EQUALVERIFY);
    BOOST_REQUIRE_EQUAL(script[5], OP_SHA256);
    BOOST_CHECK(!ParseHTLCKeyIdScript(any_size, hash_read, receiver_read, sender_read, timeout_read));
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(any_size, {secret, {1}}), -1);

    // The template with a byte after it.
    CScript trailing = script;
    trailing << OP_NOP;

    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(trailing, {secret, {1}}), -1);

    // The same script with its hash pushed by OP_PUSHDATA1. It reads as the template, with the same fields,
    // and it is not the one form the writer gives, so no arguments are expected for it.
    CScript other_push(script.begin(), script.begin() + 6);
    other_push.push_back(OP_PUSHDATA1);
    other_push.insert(other_push.end(), script.begin() + 6, script.end());

    BOOST_REQUIRE_EQUAL(script[6], 32);
    BOOST_REQUIRE(ParseHTLCKeyIdScript(other_push, hash_read, receiver_read, sender_read, timeout_read));
    BOOST_CHECK(hash_read == hash);
    BOOST_CHECK(receiver_read == receiver);
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(other_push, {secret, {1}}), -1);
    BOOST_CHECK_EQUAL(HTLCKeyIdArgsExpected(other_push, {{}}), -1);
}

// Relay passes what a section shows for a script address only where the script is one of the two templates
// with the arguments that template takes. A two-part address shows nothing to judge.
BOOST_AUTO_TEST_CASE(relay_passes_a_shown_script_only_as_a_known_template_with_its_arguments)
{
    const std::vector<unsigned char> secret(32, 0xcd);
    const CScript multisig = KeyIdMultisig(2, 3);
    const CScript contract = CreateHTLCKeyIdScript(std::vector<unsigned char>(32, 0xab), SampleKeyId(1), SampleKeyId(101), 1800000000);

    const auto standard = [](std::vector<TxShownAddress> addresses) {
        TxSignatureSection section;
        section.addresses = std::move(addresses);

        return AreShownScriptsStandard(section);
    };

    TxShownTwoPartAddress two_part;
    two_part.owner_key_id = SampleKeyId(7);

    BOOST_CHECK(standard({}));
    BOOST_CHECK(standard({TxShownAddress(two_part)}));
    BOOST_CHECK(standard({ShownScript(multisig)}));
    BOOST_CHECK(standard({ShownScript(contract, {secret, {1}})}));
    BOOST_CHECK(standard({ShownScript(contract, {{}})}));
    BOOST_CHECK(standard({TxShownAddress(two_part), ShownScript(multisig), ShownScript(contract, {{}})}));

    // A multisignature with an argument.
    BOOST_CHECK(!standard({ShownScript(multisig, {{}})}));
    BOOST_CHECK(!standard({ShownScript(multisig, {{1}})}));

    // A claim with an item too many and with none but the selector; a refund with an item too many; a
    // selector that is neither.
    BOOST_CHECK(!standard({ShownScript(contract, {{9}, secret, {1}})}));
    BOOST_CHECK(!standard({ShownScript(contract, {{1}})}));
    BOOST_CHECK(!standard({ShownScript(contract, {secret, {}})}));
    BOOST_CHECK(!standard({ShownScript(contract, {secret, {2}})}));
    BOOST_CHECK(!standard({ShownScript(contract)}));

    // Any other script, and one such script beside standard ones.
    BOOST_CHECK(!standard({ShownScript(CScript() << OP_TRUE)}));
    BOOST_CHECK(!standard({ShownScript(CScript() << IdBytes(SampleKeyId(0)) << OP_CHECKSIG)}));
    BOOST_CHECK(!standard({ShownScript(CScript())}));
    BOOST_CHECK(!standard({ShownScript(multisig), ShownScript(CScript() << OP_TRUE), TxShownAddress(two_part)}));
}

// The version relay passes follows the next block: 2 while that block is below version 16 and 3 from it. A
// transaction's base part is held to the size a whole transaction was, and its section to 160,000 bytes
// with the two bytes of the marker.
BOOST_AUTO_TEST_CASE(relay_passes_version_3_from_the_gate_and_bounds_the_section)
{
    grc_test::StateGuard state_guard; // nBestHeight
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", V16_TEST_HEIGHT));
    BOOST_REQUIRE_EQUAL(GetBlockV16Height(), V16_TEST_HEIGHT);

    CScript key_hash_script;
    key_hash_script.SetDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x11))));

    CMutableTransaction version_2(PayTo(key_hash_script));
    version_2.vin[0].scriptSig.clear();

    CMutableTransaction version_3 = version_2;
    version_3.nVersion = 3;

    CMutableTransaction with_section = version_3;
    with_section.sig_section.emplace();

    TxShownTwoPartAddress two_part;
    two_part.owner_key_id = SampleKeyId(7);
    with_section.sig_section->addresses.emplace_back(two_part);
    with_section.sig_section->entries.push_back(SampleEntry(1, {0}));

    CMutableTransaction version_4 = version_2;
    version_4.nVersion = 4;

    // Twenty keys at twenty addresses, one input each: 159,124 bytes with the marker, as the design counts
    // them. Further positions on the first entry's list bring it to the bound and one byte over.
    CMutableTransaction largest = version_3;
    largest.sig_section.emplace();

    for (unsigned char i = 0; i < 20; ++i) {
        two_part.owner_key_id = SampleKeyId(i);
        largest.sig_section->addresses.emplace_back(two_part);
        largest.sig_section->entries.push_back(SampleEntry(i, {0}));
    }

    const auto section_size = [](const CMutableTransaction& tx) {
        return GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION)
               - GetSerializeSize(tx, SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION);
    };

    BOOST_REQUIRE_EQUAL(section_size(largest), 159124U);

    // 876 bytes are left: 252 more positions of one byte each, which also lengthen the count from one
    // byte to three at 253 positions, and positions of three bytes from 253 on.
    std::vector<uint32_t>& positions = largest.sig_section->entries[0].inputs;

    while (section_size(largest) < MAX_STANDARD_TX_SIGSECTION_SIZE) {
        positions.push_back(static_cast<uint32_t>(positions.size()));
    }

    while (section_size(largest) > MAX_STANDARD_TX_SIGSECTION_SIZE) {
        // The last position took the size past the bound: a smaller one in its place takes fewer bytes.
        positions.pop_back();
        positions.push_back(0);

        if (section_size(largest) > MAX_STANDARD_TX_SIGSECTION_SIZE) {
            positions.pop_back();
        }
    }

    while (section_size(largest) < MAX_STANDARD_TX_SIGSECTION_SIZE) {
        positions.push_back(0);
    }

    BOOST_REQUIRE_EQUAL(section_size(largest), MAX_STANDARD_TX_SIGSECTION_SIZE);

    CMutableTransaction too_large = largest;
    too_large.sig_section->entries[0].inputs.push_back(0);

    BOOST_REQUIRE_EQUAL(section_size(too_large), MAX_STANDARD_TX_SIGSECTION_SIZE + 1);

    // A section that shows a script relay does not pass.
    CMutableTransaction other_script = with_section;
    other_script.sig_section->addresses.push_back(ShownScript(CScript() << OP_TRUE));

    LOCK(cs_main);

    // The next block is the last below the gate.
    nBestHeight = V16_TEST_HEIGHT - 2;
    BOOST_CHECK(IsStandardTx(CTransaction(version_2)));
    BOOST_CHECK(!IsStandardTx(CTransaction(version_3)));
    BOOST_CHECK(!IsStandardTx(CTransaction(with_section)));
    BOOST_CHECK(!IsStandardTx(CTransaction(version_4)));

    // The next block is the first of version 16, and the one after it.
    for (const int tip : {V16_TEST_HEIGHT - 1, V16_TEST_HEIGHT}) {
        nBestHeight = tip;
        BOOST_CHECK(IsStandardTx(CTransaction(version_2)));
        BOOST_CHECK(IsStandardTx(CTransaction(version_3)));
        BOOST_CHECK(IsStandardTx(CTransaction(with_section)));
        BOOST_CHECK(!IsStandardTx(CTransaction(version_4)));

        BOOST_CHECK(IsStandardTx(CTransaction(largest)));
        BOOST_CHECK(!IsStandardTx(CTransaction(too_large)));
        BOOST_CHECK(!IsStandardTx(CTransaction(other_script)));
    }
}

// An input that spends a coin at an address of a post-quantum form is standard from the gate, with an empty
// script. The caller says whether the next block is version 16; with nothing said it is not.
BOOST_AUTO_TEST_CASE(relay_passes_an_input_at_a_post_quantum_address_from_the_gate)
{
    const std::vector<unsigned char> hash = SampleHashBytes();

    for (const opcodetype opcode : {OP_1, OP_2}) {
        CMutableTransaction mtx_from;
        mtx_from.vout.resize(1);
        mtx_from.vout[0].nValue = COIN;
        mtx_from.vout[0].scriptPubKey = OpcodeAndPush(opcode, hash);
        const CTransaction tx_from(mtx_from);

        MapPrevTx inputs;
        inputs[tx_from.GetHash()] = std::make_pair(CTxIndex(), tx_from);

        CMutableTransaction mtx_to;
        mtx_to.nVersion = 3;
        mtx_to.vin.resize(1);
        mtx_to.vin[0].prevout = COutPoint(tx_from.GetHash(), 0);
        mtx_to.vout.emplace_back(COIN, CScript() << OP_1);
        mtx_to.sig_section.emplace();

        BOOST_CHECK(!::AreInputsStandard(CTransaction(mtx_to), inputs));
        BOOST_CHECK(!::AreInputsStandard(CTransaction(mtx_to), inputs, false));
        BOOST_CHECK(::AreInputsStandard(CTransaction(mtx_to), inputs, true));

        mtx_to.vin[0].scriptSig << OP_TRUE;

        BOOST_CHECK(!::AreInputsStandard(CTransaction(mtx_to), inputs, true));
    }
}

BOOST_AUTO_TEST_SUITE_END()

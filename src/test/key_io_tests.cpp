// Copyright (c) 2011-2023 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <test/data/key_io_invalid.json.h>
#include <test/data/key_io_valid.json.h>

#include <chain.h>
#include <chainparams.h>
#include <key.h>
#include <key_io.h>
#include <script.h>
#include <sigscheme.h>
#include <test/state_guard.h>
#include <tinyformat.h>
#include <util/strencodings.h>

#include <boost/test/unit_test.hpp>

#include <univalue.h>

UniValue read_json(const std::string& jsondata);

namespace {
//! Restores the selected chain when a case exits, however it exits.
//!
//! These cases switch chain params per vector, and the params are a process
//! global that the module fixture sets once (BOOST_GLOBAL_FIXTURE, not
//! per-case). This suite runs near the head of the binary, so whatever it
//! leaves selected is what nearly every later suite sees, and plenty of those
//! read Params() without selecting first. The cases used to end with an
//! explicit SelectParams(MAIN), which any throw skips -- get_str() on a
//! malformed vector, for one. Scope-based restoration cannot be skipped.
//!
//! Attached with BOOST_FIXTURE_TEST_SUITE rather than declared per case, so a
//! case added later is covered without anyone having to remember.
struct ChainParamsRestorer
{
    const std::string m_original{Params().NetworkIDString()};

    ~ChainParamsRestorer() { SelectParams(m_original); }
};
} // namespace

BOOST_FIXTURE_TEST_SUITE(key_io_tests, ChainParamsRestorer)

// Goal: check that parsed keys match test payload
BOOST_AUTO_TEST_CASE(key_io_valid_parse)
{
    UniValue tests = read_json(std::string(json_tests::key_io_valid, json_tests::key_io_valid + sizeof(json_tests::key_io_valid)));
    CKey privkey;
    CTxDestination destination;
    SelectParams(CBaseChainParams::MAIN);

    for (unsigned int idx = 0; idx < tests.size(); idx++) {
        const UniValue& test = tests[idx];
        std::string strTest = test.write();
        if (test.size() < 3) { // Allow for extra stuff (useful for comments)
            BOOST_ERROR("Bad test: " << strTest);
            continue;
        }
        std::string exp_base58string = test[0].get_str();
        const std::vector<unsigned char> exp_payload{ParseHex(test[1].get_str())};
        const UniValue &metadata = test[2].get_obj();
        bool isPrivkey = find_value(metadata, "isPrivkey").get_bool();
        SelectParams(find_value(metadata, "chain").get_str());
        bool try_case_flip = find_value(metadata, "tryCaseFlip").isNull() ? false : find_value(metadata, "tryCaseFlip").get_bool();
        if (isPrivkey) {
            bool isCompressed = find_value(metadata, "isCompressed").get_bool();
            // Must be valid private key
            privkey = DecodeSecret(exp_base58string);
            BOOST_CHECK_MESSAGE(privkey.IsValid(), "!IsValid:" + strTest);
            BOOST_CHECK_MESSAGE(privkey.IsCompressed() == isCompressed, "compressed mismatch:" + strTest);
            BOOST_CHECK_MESSAGE(Span{privkey} == MakeByteSpan(exp_payload), "key mismatch:" + strTest);

            // Private key must be invalid public key
            destination = DecodeDestination(exp_base58string);
            BOOST_CHECK_MESSAGE(!IsValidDestination(destination), "IsValid privkey as pubkey:" + strTest);
        } else {
            // Must be valid public key
            destination = DecodeDestination(exp_base58string);
            CScript script;
            script.SetDestination(destination);
            BOOST_CHECK_MESSAGE(IsValidDestination(destination), "!IsValid:" + strTest);
            BOOST_CHECK_EQUAL(HexStr(script), HexStr(exp_payload));

            // Try flipped case version
            for (char& c : exp_base58string) {
                if (c >= 'a' && c <= 'z') {
                    c = (c - 'a') + 'A';
                } else if (c >= 'A' && c <= 'Z') {
                    c = (c - 'A') + 'a';
                }
            }
            destination = DecodeDestination(exp_base58string);
            BOOST_CHECK_MESSAGE(IsValidDestination(destination) == try_case_flip, "!IsValid case flipped:" + strTest);
            if (IsValidDestination(destination)) {
                script.SetDestination(destination);
                BOOST_CHECK_EQUAL(HexStr(script), HexStr(exp_payload));
            }

            // Public key must be invalid private key
            privkey = DecodeSecret(exp_base58string);
            BOOST_CHECK_MESSAGE(!privkey.IsValid(), "IsValid pubkey as privkey:" + strTest);
        }
    }
}

// Goal: check that generated keys match test vectors
BOOST_AUTO_TEST_CASE(key_io_valid_gen)
{
    UniValue tests = read_json(std::string(json_tests::key_io_valid, json_tests::key_io_valid + sizeof(json_tests::key_io_valid)));

    for (unsigned int idx = 0; idx < tests.size(); idx++) {
        const UniValue& test = tests[idx];
        std::string strTest = test.write();
        if (test.size() < 3) // Allow for extra stuff (useful for comments)
        {
            BOOST_ERROR("Bad test: " << strTest);
            continue;
        }
        std::string exp_base58string = test[0].get_str();
        std::vector<unsigned char> exp_payload = ParseHex(test[1].get_str());
        const UniValue &metadata = test[2].get_obj();
        bool isPrivkey = find_value(metadata, "isPrivkey").get_bool();
        SelectParams(find_value(metadata, "chain").get_str());
        if (isPrivkey) {
            bool isCompressed = find_value(metadata, "isCompressed").get_bool();
            CKey key;
            key.Set(exp_payload.begin(), exp_payload.end(), isCompressed);
            assert(key.IsValid());
            BOOST_CHECK_MESSAGE(EncodeSecret(key) == exp_base58string, "result mismatch: " + strTest);
        } else {
            CTxDestination dest;
            CScript exp_script(exp_payload.begin(), exp_payload.end());
            BOOST_CHECK(ExtractDestination(exp_script, dest));
            std::string address = EncodeDestination(dest);

            BOOST_CHECK_EQUAL(address, exp_base58string);
        }
    }
}


namespace {
//! One chain's addresses of the post-quantum forms, worked out apart from the node's code (SHA-256 from Python's
//! hashlib, Bech32m written from BIP 350) for an owner key of 32 bytes of 0x11, a staking key of 1312 bytes of
//! 0x22 and the script OP_DUP OP_HASH160 <20 bytes of 0x33> OP_EQUALVERIFY OP_CHECKSIG.
struct PostQuantumAddressVector
{
    std::string m_chain;
    std::string m_owner_key_id;
    std::string m_staking_key_id;
    std::string m_two_part_hash;        //!< Owner and staker.
    std::string m_two_part_string;
    std::string m_no_staker_hash;       //!< Owner, and no staker.
    std::string m_no_staker_string;
    std::string m_script_hash;
    std::string m_script_string;
};

//! The vectors. A function, because the chains' names are another file's objects and are not yet made when
//! this file's own would be.
std::vector<PostQuantumAddressVector> PostQuantumAddressVectors()
{
    return {
    {
        CBaseChainParams::MAIN,
        "ee3a17f34a3aaa1f046c79fc621ac3ddb3a3b1e2c59933dfb394fe7434a467bd",
        "2e14ce1f1a358cbe6d91759c56660f1efcd8ac418f9611d45befa56cfc698a3f",
        "09290e2f0eaac7dc67e2bd496b10562f0c5aa0554f7a3e0f452e3952d13e243c",
        "grc1ppy5sutcw4tracelzh4ykkyzk9ux94gz4faarur699cu495f7ys7qaaaash",
        "f775c08c9bd954c963d875c9cb9dc28b23f12c976e7eb346a232d2240c59c5c7",
        "grc1p7a6uprymm92vjc7cwhyuh8wz3v3lztyhdeltx34zxtfzgrzechrsdq8p5y",
        "c47c316887b18291a8352be8c39796a144aa4999a431707d4623705cd1f51153",
        "grc1zc37rz6y8kxpfr2p4905v89uk59z25jve5schql2xydc9e504z9fsdzsca9",
    },
    {
        CBaseChainParams::TESTNET,
        "de6fe982c675bed0e2b53db23430d5e7628bf5cf591806ca3b1f0a80e958170a",
        "31792b5e96ed3ec0cd8da21b70db4236faa91d5229a6b61b1a2285fe7f1d3f44",
        "60889b4d49421ac55a547e0f8a3e38c1ed144301afc34351dedfbf5b1b5ff1a7",
        "tgrc1pvzyfkn2fggdv2kj50c8c503cc8k3gscp4lp5x5w7m7l4kx6l7xnstqnapz",
        "13c101875c21c9a9b6e17aada7c8ab73828b305754d863bb78655452d8a68716",
        "tgrc1pz0qsrp6uy8y6ndhp02k60j9twwpgkvzh2nvx8wmcv4299k9xsutq54kg3y",
        "e5313d97021377008f7d6d34f1b7e1cf09c741980c24a51dfcd69cba96d6ddbc",
        "tgrc1zu5cnm9czzdmsprmad560rdlpeuyuwsvcpsj2280u66wt49kkmk7qakx8k8",
    },
    {
        CBaseChainParams::REGTEST,
        "03e6af4da3e8aa887cf127be9a19add89de61f2a09fe9186bf58589b3a108ab6",
        "7160f60f350531e6accae765145f63b0898edc03ea17ce8b256b168db3c115a4",
        "544fa278d674c15de550cd6a796f5c370ea02b17123fc80e78b2479c18bb4250",
        "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq9svjjk",
        "2a42727be65c6295d41438f7b581d313966bbf23b633840e943141269bb15eed",
        "grcrt1p9fp8y7lxt33ft4q58rmmtqwnzwtxh0erkcecgr55x9qjdxa3tmksqudv3l",
        "8276a52f10dea34553b6ebdd052c9177dc3b7ab96856b94c0bb9fab06df4163d",
        "grcrt1zsfm22tcsm63525aka0ws2ty3wlwrk74edpttjnqth8atqm05zc7scazsjt",
    },
    };
}

//! The bytes of a hash-typed value as hex, in the order they are hashed, pushed and encoded.
template <typename Hash>
std::string HashHex(const Hash& hash)
{
    return HexStr(std::vector<unsigned char>(hash.begin(), hash.end()));
}

constexpr int V16_TEST_HEIGHT = 4'300'000;
} // namespace

// From keys to their identifiers, to the address's hash, to the output's script, to the string, and back.
BOOST_AUTO_TEST_CASE(post_quantum_address_vectors)
{
    const std::vector<unsigned char> owner_key(32, 0x11);
    const std::vector<unsigned char> staking_key(1312, 0x22);
    const CScript sample_script = CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, 0x33)
                                            << OP_EQUALVERIFY << OP_CHECKSIG;

    const std::vector<PostQuantumAddressVector> vectors = PostQuantumAddressVectors();

    for (const PostQuantumAddressVector& vector : vectors) {
        SelectParams(vector.m_chain);

        const sigscheme::NetworkName network = Params().OwnSignatureSchemes().Network();

        const std::optional<uint256> owner_key_id
            = sigscheme::KeyIdentifier(network, sigscheme::Algorithm::SLH_DSA_SHA2_128S, owner_key);
        const std::optional<uint256> staking_key_id
            = sigscheme::KeyIdentifier(network, sigscheme::Algorithm::ML_DSA_44, staking_key);

        BOOST_REQUIRE(owner_key_id);
        BOOST_REQUIRE(staking_key_id);
        BOOST_CHECK_EQUAL(HashHex(*owner_key_id), vector.m_owner_key_id);
        BOOST_CHECK_EQUAL(HashHex(*staking_key_id), vector.m_staking_key_id);

        const TwoPartAddressHash two_part(network, *owner_key_id, *staking_key_id);
        const TwoPartAddressHash no_staker(network, *owner_key_id, uint256());
        const ScriptAddressHash script_address(network, sample_script);

        BOOST_CHECK_EQUAL(HashHex(two_part), vector.m_two_part_hash);
        BOOST_CHECK_EQUAL(HashHex(no_staker), vector.m_no_staker_hash);
        BOOST_CHECK_EQUAL(HashHex(script_address), vector.m_script_hash);

        // The destination, its output script (the kind's opcode, a push of 32 bytes, the hash) and its string.
        const std::vector<std::tuple<CTxDestination, std::string, std::string>> cases = {
            {two_part, "5120" + vector.m_two_part_hash, vector.m_two_part_string},
            {no_staker, "5120" + vector.m_no_staker_hash, vector.m_no_staker_string},
            {script_address, "5220" + vector.m_script_hash, vector.m_script_string},
        };

        for (const auto& [dest, script_hex, string] : cases) {
            CScript script;
            script.SetDestination(dest);
            BOOST_CHECK_EQUAL(HexStr(script), script_hex);

            BOOST_CHECK_EQUAL(EncodeDestination(dest), string);

            std::string error;
            const CTxDestination decoded = DecodeDestination(string, error);
            BOOST_CHECK_MESSAGE(decoded == dest, string << ": " << error);
            BOOST_CHECK(error.empty());
            BOOST_CHECK(IsValidDestinationString(string));

            // A string all in upper case is the same address. Mixed case is none (below).
            BOOST_CHECK(DecodeDestination(ToUpper(string)) == dest);

            CTxDestination extracted;
            BOOST_REQUIRE(ExtractDestination(script, extracted));
            BOOST_CHECK(extracted == dest);
        }

        // An address of one network is not an address on another.
        for (const PostQuantumAddressVector& other : vectors) {
            if (other.m_chain == vector.m_chain) {
                continue;
            }

            for (const std::string& string : {other.m_two_part_string, other.m_no_staker_string, other.m_script_string}) {
                BOOST_CHECK_MESSAGE(!IsValidDestinationString(string), string << " on " << vector.m_chain);
            }

            BOOST_CHECK(HashHex(two_part) != other.m_two_part_hash);
        }
    }
}

// An address string is read the same at every height. A string of a post-quantum form is read as its address
// before block version 16 too: on every network, with no height set for version 16 and with one, and wherever the
// tip is. What may be done with such an address before then is refused where it is done, and not here.
BOOST_AUTO_TEST_CASE(post_quantum_address_strings_are_read_at_every_height)
{
    const std::vector<PostQuantumAddressVector> vectors = PostQuantumAddressVectors();
    const CTxDestination key_hash = CKeyID(uint160(std::vector<unsigned char>(20, 0x44)));

    const auto check_at_every_tip = [&key_hash](const PostQuantumAddressVector& vector) {
        const std::vector<std::pair<std::string, CTxDestination>> cases = {
            {vector.m_two_part_string, TwoPartAddressHash(uint256(ParseHex(vector.m_two_part_hash)))},
            {vector.m_no_staker_string, TwoPartAddressHash(uint256(ParseHex(vector.m_no_staker_hash)))},
            {vector.m_script_string, ScriptAddressHash(uint256(ParseHex(vector.m_script_hash)))},
        };
        const std::string base58 = EncodeDestination(key_hash);

        for (const int tip : {-1, 0, V16_TEST_HEIGHT - 2, V16_TEST_HEIGHT - 1, V16_TEST_HEIGHT, 2'000'000'000}) {
            g_tip_height.store(tip);

            for (const auto& [string, dest] : cases) {
                std::string error;
                const CTxDestination decoded = DecodeDestination(string, error);

                BOOST_CHECK_MESSAGE(decoded == dest, string << " with tip " << tip << ": " << error);
                BOOST_CHECK_MESSAGE(error.empty(), string << " with tip " << tip);
                BOOST_CHECK_MESSAGE(IsValidDestinationString(string), string << " with tip " << tip);
                BOOST_CHECK(DecodeDestination(ToUpper(string)) == dest);
                BOOST_CHECK_EQUAL(EncodeDestination(dest), string);
            }

            BOOST_CHECK(DecodeDestination(base58) == key_hash);
        }
    };

    const grc_test::StateGuard state_guard; // the tip's height and its copy

    // No network has a height for version 16.
    for (const PostQuantumAddressVector& vector : vectors) {
        SelectParams(vector.m_chain);
        check_at_every_tip(vector);
    }

    // A height is set.
    const grc_test::ForcedArgGuard v16_guard{"blockv16height", strprintf("%d", V16_TEST_HEIGHT)};

    for (const PostQuantumAddressVector& vector : vectors) {
        SelectParams(vector.m_chain);
        BOOST_REQUIRE_EQUAL(GetBlockV16Height(), V16_TEST_HEIGHT);
        check_at_every_tip(vector);
    }
}

// What is near an address string and is not one. Each is made from the regtest two-part address of the vectors.
BOOST_AUTO_TEST_CASE(post_quantum_address_strings_that_are_not_addresses)
{
    SelectParams(CBaseChainParams::REGTEST);

    const std::string good = "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq9svjjk";
    BOOST_REQUIRE(IsValidDestinationString(good));

    const std::vector<std::pair<std::string, std::string>> not_addresses = {
        {"a Bech32 checksum, not Bech32m", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgqsvu7h5"},
        {"kind 0", "grcrt1q2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq6muh0g"},
        {"kind 0 with a Bech32 checksum", "grcrt1q2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq08vm22"},
        {"kind 3", "grcrt1r2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgqjx9cpr"},
        {"kind 16", "grcrt1s2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgqx0x46y"},
        {"20 bytes", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chkm0vy6"},
        {"33 bytes", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgqqvpxr9s"},
        {"31 bytes", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgg4q9rah"},
        {"one changed character", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq9svjjq"},
        // The 256 bits end one bit into the last character, whose other four bits must be zero. These two have
        // a checksum that is right for bits that are not.
        {"one padding bit set", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgpcxc80y"},
        {"four padding bits set", "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfg06alwdw"},
        {"mixed case", "grcrt1p2386Y7XKWNQ4ME2SE448JM6UXU82Q2CHZGLUSRNCKFRECX9MGFGQ9SVJJK"},
        {"the mainnet prefix", "grc1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq3ucr3t"},
        {"the testnet prefix", "tgrc1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq6nuaw7"},
        {"the prefix and separator alone", "grcrt1"},
        {"nothing", ""},
    };

    for (const auto& [what, string] : not_addresses) {
        std::string error;
        const CTxDestination decoded = DecodeDestination(string, error);

        BOOST_CHECK_MESSAGE(!IsValidDestination(decoded), what);
        BOOST_CHECK_MESSAGE(!error.empty(), what);
        BOOST_CHECK_MESSAGE(!IsValidDestinationString(string), what);
    }
}

// Goal: check that base58 parsing code is robust against a variety of corrupted data
BOOST_AUTO_TEST_CASE(key_io_invalid)
{
    UniValue tests = read_json(std::string(json_tests::key_io_invalid, json_tests::key_io_invalid + sizeof(json_tests::key_io_invalid))); // Negative testcases
    CKey privkey;
    CTxDestination destination;

    for (unsigned int idx = 0; idx < tests.size(); idx++) {
        const UniValue& test = tests[idx];
        std::string strTest = test.write();
        if (test.size() < 1) // Allow for extra stuff (useful for comments)
        {
            BOOST_ERROR("Bad test: " << strTest);
            continue;
        }
        std::string exp_base58string = test[0].get_str();

        // must be invalid as public and as private key
        for (const auto& chain : { CBaseChainParams::MAIN, CBaseChainParams::TESTNET }) {
            SelectParams(chain);
            destination = DecodeDestination(exp_base58string);
            BOOST_CHECK_MESSAGE(!IsValidDestination(destination), "IsValid pubkey in mainnet:" + strTest);
            privkey = DecodeSecret(exp_base58string);
            BOOST_CHECK_MESSAGE(!privkey.IsValid(), "IsValid privkey in mainnet:" + strTest);
        }
    }
}

// Goal: a direct regression test on the restorer above.
//
// The suite fixture restores the chain around every case, so correctness no
// longer depends on where this sits. It is declared last only because it can
// only observe a leak from a case that ran before it: with the restorer
// neutered, key_io_invalid ends its loop on testnet and this fails
// "test != main".
BOOST_AUTO_TEST_CASE(key_io_leaves_chain_params_unchanged)
{
    BOOST_CHECK_EQUAL(Params().NetworkIDString(), CBaseChainParams::MAIN);
}

BOOST_AUTO_TEST_SUITE_END()

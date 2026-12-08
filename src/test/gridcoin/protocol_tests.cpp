// Copyright (c) 2014-2021 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chain.h"
#include "chainparams.h"
#include "chainparamsbase.h"
#include "dbwrapper.h"
#include "gridcoin/protocol.h"
#include "primitives/transaction.h"

#include <boost/test/unit_test.hpp>

#include "test/state_guard.h"

#include <string>
#include <tuple>
#include <utility>
#include <vector>

// Tests are single-threaded and drive the ProtocolRegistry contract
// handler directly. The handler is EXCLUSIVE_LOCKS_REQUIRED(cs_main);
// suppress the analyzer for this file rather than take a lock the
// tests do not need.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wthread-safety-analysis"
#endif

// anonymous namespace
namespace {
void AddProtocolEntry(const uint32_t& payload_version, const std::string& key, const std::string& value,
                      const int& height, const uint64_t time, const bool& reset_registry = false)
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    // Make sure the registry is reset.
    if (reset_registry) registry.Reset();

    CMutableTransaction dummy_tx;
    CBlockIndex dummy_index = CBlockIndex {};
    dummy_index.nHeight = height;
    dummy_tx.nTime = time;
    dummy_index.nTime = time;

    GRC::Contract contract;

    if (payload_version < 2) {
        contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                    uint32_t {2}, // Contract version (pre v13)
                    GRC::ContractAction::ADD,
                    key,
                    value);
    } else {
        contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                    uint32_t {3}, // Contract version (post v13)
                    GRC::ContractAction::ADD,
                    payload_version, // Protocol payload version (post v13)
                    key,
                    value,
                    GRC::ProtocolEntryStatus::ACTIVE);
    }

    dummy_tx.vContracts.push_back(contract);

    CTransaction ctx_tx(dummy_tx);
    registry.Add({contract, ctx_tx, &dummy_index});
}

void DeleteProtocolEntry(const uint32_t& payload_version, const std::string& key, const std::string& value,
                      const int& height, const uint64_t time, const bool& reset_registry = false)
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    // Make sure the registry is reset.
    if (reset_registry) registry.Reset();

    CMutableTransaction dummy_tx;
    CBlockIndex dummy_index = CBlockIndex {};
    dummy_index.nHeight = height;
    dummy_tx.nTime = time;
    dummy_index.nTime = time;

    GRC::Contract contract;

    if (payload_version < 2) {
        contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                    uint32_t {2}, // Contract version (pre v13)
                    GRC::ContractAction::REMOVE,
                    key,
                    value);
    } else {
        contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                    uint32_t {3}, // Contract version (post v13)
                    GRC::ContractAction::REMOVE,
                    payload_version, // Protocol payload version (post v13)
                    key,
                    value,
                    GRC::ProtocolEntryStatus::DELETED);
    }

    dummy_tx.vContracts.push_back(contract);

    CTransaction ctx_tx(dummy_tx);
    registry.Add({contract, ctx_tx, &dummy_index});
}


//! A protocol entry contract in the post-V13 form (contract v3, payload v2).
GRC::Contract MakeProtocolContract(const GRC::ContractAction action, const std::string& key, const std::string& value)
{
    return GRC::MakeContract<GRC::ProtocolEntryPayload>(
                uint32_t {3},
                action,
                uint32_t {2},
                key,
                value,
                action == GRC::ContractAction::ADD ? GRC::ProtocolEntryStatus::ACTIVE : GRC::ProtocolEntryStatus::DELETED);
}

//! The registry's verdict on a contract that would be mined at \p height, through the mempool path (which judges at
//! nBestHeight + 1) and through the block path.
struct Verdict
{
    bool mempool = false;
    int mempool_dos = 0;
    bool block = false;
    int block_dos = 0;
};

Verdict JudgeAt(const GRC::Contract& contract, const int height)
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    CMutableTransaction mtx;
    mtx.vContracts.push_back(contract);
    const CTransaction tx(mtx);

    Verdict verdict;

    nBestHeight = height - 1;
    verdict.mempool = registry.Validate(contract, tx, verdict.mempool_dos);

    CBlockIndex index {};
    index.nHeight = height;
    verdict.block = registry.BlockValidate({contract, tx, &index}, verdict.block_dos);

    return verdict;
}

//!
//! \brief Restart the registry from LevelDB, as a node does.
//!
//! \return The height the caller replays contracts from.
//!
int RestartProtocolRegistry()
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    registry.ResetInMemoryOnly();

    return registry.Initialize();
}

//!
//! \brief Read the protocol entry db version stored in LevelDB, or zero if none is stored.
//!
uint32_t StoredProtocolDBVersion()
{
    CTxDB txdb("r");

    std::pair<std::string, std::string> key = std::make_pair(std::string("protocol_db"), std::string("version"));
    uint32_t version = 0;

    if (!txdb.ReadGenericSerializable(key, version)) return 0;

    return version;
}

//! The value of the active protocol entry for key, or an empty string when there is none.
std::string ActiveValue(const std::string& key)
{
    const GRC::ProtocolEntryOption entry = GRC::GetProtocolRegistry().TryActive(key);

    return entry ? entry->m_value : std::string {};
}
} // anonymous namespace

// Symmetric reset: the cases reset the registry on entry only.
BOOST_AUTO_TEST_SUITE(protocol_tests, *boost::unit_test::fixture<grc_test::RegistryResetFor<GRC::ContractType::PROTOCOL>>())

// Note for these tests we are going to mix payload version 1 and 2 entries to make
// sure they act equivalently.

BOOST_AUTO_TEST_CASE(protocol_WrittenCacheShouldBeReadable)
{
    AddProtocolEntry(1, "key", "hello", 1, 123456789, true);
    BOOST_CHECK(ActiveValue("key") == "hello");

    AddProtocolEntry(2, "key", "no hello", 2, 123456790, false);
    BOOST_CHECK(ActiveValue("key") == "no hello");
}

BOOST_AUTO_TEST_CASE(protocol_ClearCacheShouldClearEntireSection)
{
    AddProtocolEntry(1, "key1", "hello", 1, 123456789, true);
    AddProtocolEntry(2, "key2", "no hello", 2, 123456790, false);

    BOOST_CHECK(ActiveValue("key1") == "hello");
    BOOST_CHECK(ActiveValue("key2") == "no hello");

    GRC::GetProtocolRegistry().Reset();

    BOOST_CHECK(ActiveValue("key1").empty() == true);
    BOOST_CHECK(ActiveValue("key2").empty() == true);

}

BOOST_AUTO_TEST_CASE(protocol_DeletingEntriesShouldSuppressActiveKeyValues)
{
    AddProtocolEntry(1, "key1", "hello", 1, 123456789, true);
    AddProtocolEntry(2, "key2", "no hello", 2, 123456790, false);

    BOOST_CHECK(ActiveValue("key1") == "hello");
    BOOST_CHECK(ActiveValue("key2") == "no hello");

    DeleteProtocolEntry(1, "key1", "hello", 1, 123456791, false);
    DeleteProtocolEntry(2, "key2", "no hello", 2, 123456792, false);

    BOOST_CHECK(ActiveValue("key1").empty() == true);
    BOOST_CHECK(ActiveValue("key2").empty() == true);
}

BOOST_AUTO_TEST_CASE(protocol_DeletingEntryShouldSuppressReversionShouldRestore)
{
    AddProtocolEntry(1, "key1", "foo", 1, 123456789, true);
    AddProtocolEntry(2, "key2", "fi", 2, 123456790, false);

    // Delete the protocol entry manually to retain the ctx.

    CMutableTransaction dummy_tx;
    CBlockIndex dummy_index {};
    dummy_index.nHeight = 123456791;
    dummy_tx.nTime = 123456791;
    dummy_index.nTime = 123456791;

    GRC::Contract contract;

    contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                uint32_t {3}, // Contract version (post v13)
                GRC::ContractAction::REMOVE,
                uint32_t {2}, // Protocol payload version (post v13)
                "key2",
                "fi", // The value is actually irrelevant here.
                GRC::ProtocolEntryStatus::DELETED);

    CTransaction ctx_tx(dummy_tx);
    GRC::ContractContext ctx(contract, ctx_tx, &dummy_index);

    GRC::GetProtocolRegistry().Add(ctx);

    BOOST_CHECK(ActiveValue("key2").empty() == true);

    GRC::ProtocolEntryOption active_entry = GRC::GetProtocolRegistry().TryActive("key2");

    BOOST_CHECK(!active_entry);

    GRC::ProtocolEntryOption entry = GRC::GetProtocolRegistry().Try("key2");

    BOOST_CHECK(entry && entry->m_status == GRC::ProtocolEntryStatus::DELETED);

    // Revert the deletion... the record should be resurrected to the state prior to deletion.

    int db_height = GRC::GetProtocolRegistry().GetDBHeight() - 1;

    GRC::GetProtocolRegistry().Revert(ctx);
    GRC::GetProtocolRegistry().SetDBHeight(db_height);

    BOOST_CHECK(ActiveValue("key2") == "fi");

    GRC::ProtocolEntryOption resurrected_entry = GRC::GetProtocolRegistry().Try("key2");

    BOOST_CHECK(resurrected_entry
                && resurrected_entry->m_value == "fi"
                && resurrected_entry->m_status == GRC::ProtocolEntryStatus::ACTIVE);
}

// ProtocolEntries() returns a by-value snapshot under cs_lock (not a reference to
// the live m_protocol_entries map — see doc/contract_registry_locking_design.md).
// This test pins that contract: a snapshot taken before a mutation must not observe
// the mutation, a fresh snapshot must, and the snapshot includes DELETED entries.
BOOST_AUTO_TEST_CASE(protocol_ProtocolEntriesReturnsIndependentSnapshot)
{
    AddProtocolEntry(2, "key1", "hello", 1, 123456789, true);
    AddProtocolEntry(2, "key2", "world", 2, 123456790, false);

    GRC::ProtocolRegistry::ProtocolEntryMap snapshot1 = GRC::GetProtocolRegistry().ProtocolEntries();
    BOOST_CHECK(snapshot1.size() == 2);
    BOOST_CHECK(snapshot1.at("key1")->m_value == "hello");
    BOOST_CHECK(snapshot1.at("key1")->m_status == GRC::ProtocolEntryStatus::ACTIVE);

    // Mutate the registry after snapshot1 is taken.
    AddProtocolEntry(2, "key3", "again", 3, 123456791, false);

    // snapshot1 is a value copy: it must not have grown.
    BOOST_CHECK(snapshot1.size() == 2);
    BOOST_CHECK(snapshot1.find("key3") == snapshot1.end());

    // A fresh snapshot reflects the mutation.
    GRC::ProtocolRegistry::ProtocolEntryMap snapshot2 = GRC::GetProtocolRegistry().ProtocolEntries();
    BOOST_CHECK(snapshot2.size() == 3);
    BOOST_CHECK(snapshot2.at("key3")->m_value == "again");

    // Delete an entry; the snapshot INCLUDES deleted entries, and the prior snapshot
    // still observes the pre-deletion status (object-level independence — AddDelete
    // swaps in a new entry pointer rather than mutating the published one in place).
    DeleteProtocolEntry(2, "key1", "hello", 4, 123456792, false);

    GRC::ProtocolRegistry::ProtocolEntryMap snapshot3 = GRC::GetProtocolRegistry().ProtocolEntries();
    BOOST_CHECK(snapshot3.size() == 3);
    BOOST_CHECK(snapshot3.at("key1")->m_status == GRC::ProtocolEntryStatus::DELETED);
    BOOST_CHECK(snapshot2.at("key1")->m_status == GRC::ProtocolEntryStatus::ACTIVE);
}

// The rule on the value alone: the reduced numerator and denominator are each at most 1,000,000, the value is
// positive, and the string parses. Reduction comes first, so 2000000/2000000 (= 1/1) passes. The accepted list ends
// with the entries made on mainnet and testnet so far.
BOOST_AUTO_TEST_CASE(protocol_magnitude_entry_value_bounds)
{
    std::string error;

    for (const char* ok : {"1000000/1", "1/1000000", "999999/1000000", "2000000/2000000", "1000000", "5",
                           "103050/100000", "618034/1000000", "201765/100000"}) {
        error.clear();
        BOOST_CHECK_MESSAGE(GRC::CheckMagnitudeEntryValue(ok, error), ok);
        BOOST_CHECK_MESSAGE(error.empty(), ok);
    }

    for (const char* bad : {"1000001/1000000", "1/1000001", "1000001", "0", "0/5", "-1/2", "1/-2",
                            "", "abc", "1/0", "1/2/3", "1.5"}) {
        error.clear();
        BOOST_CHECK_MESSAGE(!GRC::CheckMagnitudeEntryValue(bad, error), bad);
        BOOST_CHECK_MESSAGE(!error.empty(), bad);
    }

    BOOST_CHECK(GRC::IsMagnitudeProtocolKey("magnitudeunit"));
    BOOST_CHECK(GRC::IsMagnitudeProtocolKey("magnitudeweightfactor"));
    BOOST_CHECK(!GRC::IsMagnitudeProtocolKey("MagnitudeUnit"));
    BOOST_CHECK(!GRC::IsMagnitudeProtocolKey("blockreward1"));
}

// From v15 a magnitude entry whose reduced terms exceed the bound is refused on both paths, and only such an entry:
// the same contract passes one block earlier, and entries in force, removals and other keys pass at v15.
BOOST_AUTO_TEST_CASE(protocol_magnitude_entry_refused_from_v15)
{
    grc_test::StateGuard state_guard; // nBestHeight
    grc_test::V15HeightGuard v15(4'200'000);

    const int below = 4'199'999;
    const int at = 4'200'000;

    for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>> {
             {"magnitudeunit", "1000001/1000000"},
             {"magnitudeweightfactor", "1/1000001"}}) {
        const GRC::Contract contract = MakeProtocolContract(GRC::ContractAction::ADD, key, value);

        const Verdict before = JudgeAt(contract, below);
        BOOST_CHECK_MESSAGE(before.mempool && before.block, key + " = " + value + " below v15");

        const Verdict after = JudgeAt(contract, at);
        BOOST_CHECK_MESSAGE(!after.mempool && after.mempool_dos == 25, key + " = " + value + " mempool at v15");
        BOOST_CHECK_MESSAGE(!after.block && after.block_dos == 25, key + " = " + value + " block at v15");
    }

    const std::vector<std::tuple<GRC::ContractAction, std::string, std::string>> unaffected {
        {GRC::ContractAction::ADD, "magnitudeunit", "103050/100000"},
        {GRC::ContractAction::ADD, "magnitudeweightfactor", "618034/1000000"},
        {GRC::ContractAction::REMOVE, "magnitudeunit", "junk"},
        {GRC::ContractAction::ADD, "MagnitudeUnit", "junk"},
        {GRC::ContractAction::ADD, "blockreward1", "1000001/1000000"},
    };

    for (const auto& [action, key, value] : unaffected) {
        const Verdict verdict = JudgeAt(MakeProtocolContract(action, key, value), at);
        BOOST_CHECK_MESSAGE(verdict.mempool && verdict.block, key + " = " + value + " at v15");
    }
}

// A clear erases the version and the stored height and syncs, then erases the records, then writes the version
// (RegistryDB::clear_leveldb). Wherever a crash cuts it short, the next start finds no version, clears the area again
// and replays every contract. Each pass builds the LevelDB state one crash point leaves.
BOOST_AUTO_TEST_CASE(protocol_a_start_after_an_interrupted_db_clear_replays_every_contract)
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    for (const size_t records_erased : {0, 1, 2}) {
        BOOST_TEST_CONTEXT("records erased before the crash: " << records_erased) {
            AddProtocolEntry(2, "key1", "foo", 1, 123456789, true);
            AddProtocolEntry(2, "key2", "fi", 2, 123456790, false);

            const std::vector<uint256> hashes {registry.Try("key1")->m_hash, registry.Try("key2")->m_hash};

            // The stored state is whole: a restart loads both entries and replays from the stored height.
            BOOST_REQUIRE_EQUAL(RestartProtocolRegistry(), 2);
            BOOST_REQUIRE(registry.Try("key1") && registry.Try("key2"));
            BOOST_REQUIRE_EQUAL(StoredProtocolDBVersion(), 1U);

            {
                CTxDB txdb("rw");

                std::string key_type_db = "protocol_db";
                std::string start_key_hint_db {};

                BOOST_REQUIRE(txdb.EraseGenericSerializablesByKeyType(key_type_db, start_key_hint_db));

                for (size_t i = 0; i < records_erased; ++i) {
                    std::pair<std::string, uint256> key = std::make_pair(std::string("protocol"), hashes[i]);

                    BOOST_REQUIRE(txdb.EraseGenericSerializable(key));
                }
            }

            BOOST_CHECK_EQUAL(RestartProtocolRegistry(), 0);
            BOOST_CHECK(!registry.Try("key1"));
            BOOST_CHECK(!registry.Try("key2"));
            BOOST_CHECK_EQUAL(StoredProtocolDBVersion(), 1U);

            // No record survived the second clear: once the replay stores a height, a restart loads nothing.
            int height = 2;
            registry.SetDBHeight(height);

            BOOST_CHECK_EQUAL(RestartProtocolRegistry(), 2);
            BOOST_CHECK(!registry.Try("key1"));
            BOOST_CHECK(!registry.Try("key2"));
        }
    }

    registry.Reset();
}

// The rule on a scraper setting's value alone, by its setting. A whole number parses as its type and lies in the range
// the scraper runs with: scrapersleep from 60000 to 600000 (milliseconds) and activebeforesb from 300 to 86400 (seconds),
// the ranges of their arguments, SCRAPER_MISBEHAVING_NODE_BANSCORE from 0 to 100, SCRAPER_CONVERGENCE_MINIMUM at least
// the network's floor, the three retention periods zero or more, and the grace period from 60 to 600 (seconds). A bool
// value is "true", "false", "1" or "0", and a string value is not empty. A double value holds only digits, a sign, a
// decimal point and an exponent, and is from 1e-6 to 1e12, or to 1 for the two convergence ratios. The accepted lists
// hold the scraper's defaults and the entries in force on mainnet and testnet.
BOOST_AUTO_TEST_CASE(protocol_scraper_entry_value_bounds)
{
    const auto check = [](const std::vector<std::string>& keys, const std::vector<std::string>& ok,
                          const std::vector<std::string>& bad) {
        for (const std::string& key : keys) {
            BOOST_CHECK_MESSAGE(GRC::IsScraperProtocolKey(key), key);

            for (const std::string& value : ok) {
                std::string error;
                BOOST_CHECK_MESSAGE(GRC::CheckScraperEntryValue(key, value, error), key + " = " + value);
                BOOST_CHECK_MESSAGE(error.empty(), key + " = " + value);
            }

            for (const std::string& value : bad) {
                std::string error;
                BOOST_CHECK_MESSAGE(!GRC::CheckScraperEntryValue(key, value, error), key + " = " + value);
                BOOST_CHECK_MESSAGE(!error.empty(), key + " = " + value);
            }
        }
    };

    check({"scrapersleep"},
          {"60000", "+60000", "300000", "600000"},
          {"", "0", "300", "59999", "600001", "4294967295", "-1", "4294967296", "1.5", "6e4", "abc", " 300000",
           "300000 ", "0x10"});

    check({"activebeforesb"},
          {"300", "+300", "14400", "86400"},
          {"", "0", "299", "86401", "4294967295", "-1", "4294967296", "1.5", "1e3", "abc", " 300", "300 ", "0x10"});

    check({"SCRAPER_MISBEHAVING_NODE_BANSCORE"},
          {"0", "+5", "20", "100", "+100"},
          {"", "-0", "-1", "101", "300", "2147483648", "4294967295", "4294967296", "1.5", "1e2", "abc", " 20", "20 ",
           "0x10"});

    // At least 2 on mainnet, where the suite runs. The case below checks the other networks.
    check({"SCRAPER_CONVERGENCE_MINIMUM"},
          {"2", "+2", "3", "20", "4294967295"},
          {"", "0", "1", "+1", "-0", "-1", "4294967296", "1.5", "2e0", "abc", " 2", "2 ", "0x10"});

    check({"SCRAPER_FILE_RETENTION_TIME", "EXPLORER_EXTENDED_FILE_RETENTION_TIME", "SCRAPER_CMANIFEST_RETENTION_TIME"},
          {"0", "-0", "+5", "7200", "172800", "9223372036854775807"},
          {"", "-1", "-9223372036854775808", "9223372036854775808", "1.5", "1e5", "abc", " 1", "0x10"});

    check({"SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD"},
          {"60", "+60", "300", "600"},
          {"", "0", "-0", "59", "601", "-1", "9223372036854775807", "-9223372036854775808", "9223372036854775808",
           "1.5", "3e2", "abc", " 300", "300 ", "0x10"});

    check({"SCRAPER_RETAIN_NONCURRENT_FILES", "SCRAPER_CMANIFEST_RETAIN_NONCURRENT",
           "SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES", "ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD",
           "REQUIRE_TEAM_WHITELIST_MEMBERSHIP"},
          {"true", "false", "1", "0"},
          {"", "TRUE", "False", "yes", "2", " true", "false "});

    // The values every double setting refuses: forms other than digits, sign, point and exponent, values outside the
    // bounds, including values too small to be told from zero, and values that do not parse.
    std::vector<std::string> bad_doubles {
        "", "abc", "1e-7", "-1e-7", "9.9e-7", "1.000001e12", "1e13", "-1e13", "0x10", "0X10", "+0x10", "-0x1p4",
        "0X1P+4", "1e-320", "-1e-320", "1e-400", "-1e-400", "1e-6000000000", "1e400", "-1e400", "nan", "inf", "-inf",
        " 0.5", "0.5 ", "0,5", "1e", "--1"};
    bad_doubles.push_back("0." + std::string(400, '0') + "1");

    // No double setting may be zero or less.
    for (const char* value : {"0", "-0", "0.0", "0e5", "0.000e-400", "-1", "-0.01", "-1e-6", "-1e12"}) {
        bad_doubles.push_back(value);
    }

    std::vector<std::string> bad_ratios = bad_doubles;
    for (const char* value : {"1.000001", "1.5", "2", "1E3", "1e12", "1000000000000"}) bad_ratios.push_back(value);

    check({"SCRAPER_CONVERGENCE_RATIO", "CONVERGENCE_BY_PROJECT_RATIO"},
          {"0.6", "0.75", "+0.5", "0.5", "1", "1.0", "1e0", "100e-2", "6e-1", "1e-6", "0.000001"},
          bad_ratios);

    check({"MAG_ROUND", "NETWORK_MAGNITUDE", "CPID_MAG_LIMIT"},
          {"0.01", "115000", "32767", "1", "1e-6", "0.000001", "1e12", "1000000000000"},
          bad_doubles);

    check({"TEAM_WHITELIST", "EXTERNAL_ADAPTER_PROJECTS"},
          {"gridcoin", "Gridcoin|BOINC@AUSTRALIA", "folding@home", " "},
          {""});

    // The key must match exactly, and any other key fails.
    for (const std::string key : {"Scrapersleep", "scrapersleep ", "SCRAPERSLEEP", "TEAM_WHITELILST", "magnitudeunit",
                                  "blockreward1", ""}) {
        BOOST_CHECK_MESSAGE(!GRC::IsScraperProtocolKey(key), key);

        std::string error;
        BOOST_CHECK_MESSAGE(!GRC::CheckScraperEntryValue(key, "1", error), key);
        BOOST_CHECK_MESSAGE(!error.empty(), key);
    }

    // A value that passes parses to the value it reads as.
    unsigned int uint_value = 0;
    BOOST_CHECK(GRC::ParseScraperSettingValue("+300", uint_value));
    BOOST_CHECK_EQUAL(uint_value, 300U);

    int64_t int64_value = 0;
    BOOST_CHECK(GRC::ParseScraperSettingValue("-172800", int64_value));
    BOOST_CHECK_EQUAL(int64_value, -172800);

    double double_value = 0.0;
    BOOST_CHECK(GRC::ParseScraperSettingValue("6e-1", double_value));
    BOOST_CHECK_EQUAL(double_value, 0.6);

    // The parse of a double alone: zero written as zero, or an absolute value from 1e-6 to 1e12, whatever the sign.
    for (const char* value : {"0", "-0", "0.0", "0e5", "0.000e-400", "1e-6", "-1e-6", "1e12", "-1e12", "-0.5"}) {
        BOOST_CHECK_MESSAGE(GRC::ParseScraperSettingValue(value, double_value), value);
    }

    for (const char* value : {"1e-320", "-1e-320", "1e-400", "-1e-400", "9.9e-7", "-9.9e-7", "1.000001e12", "-1e13"}) {
        BOOST_CHECK_MESSAGE(!GRC::ParseScraperSettingValue(value, double_value), value);
    }

    BOOST_CHECK(GRC::ParseScraperSettingValue("0.000e-400", double_value));
    BOOST_CHECK_EQUAL(double_value, 0.0);

    bool bool_value = true;
    BOOST_CHECK(GRC::ParseScraperSettingValue("0", bool_value));
    BOOST_CHECK(!bool_value);
    BOOST_CHECK(GRC::ParseScraperSettingValue("true", bool_value));
    BOOST_CHECK(bool_value);

    std::string string_value;
    BOOST_CHECK(GRC::ParseScraperSettingValue("a|b", string_value));
    BOOST_CHECK_EQUAL(string_value, "a|b");
}

// The floor of SCRAPER_CONVERGENCE_MINIMUM depends on the network: 2 on mainnet, so a lone scraper never forms a
// convergence, and 1 on testnet and regtest, where a single scraper may form convergences for other testing.
BOOST_AUTO_TEST_CASE(protocol_scraper_convergence_minimum_floor_by_network)
{
    struct ParamsRestorer {
        std::string chain;
        ParamsRestorer() : chain(Params().NetworkIDString()) {}
        ~ParamsRestorer() { SelectParams(chain); }
    } restorer;

    const auto passes = [](const std::string& value) {
        std::string error;
        return GRC::CheckScraperEntryValue("SCRAPER_CONVERGENCE_MINIMUM", value, error);
    };

    SelectParams(CBaseChainParams::MAIN);
    BOOST_CHECK(!passes("0"));
    BOOST_CHECK(!passes("1"));
    BOOST_CHECK(passes("2"));

    for (const std::string& chain : {CBaseChainParams::TESTNET, CBaseChainParams::REGTEST}) {
        SelectParams(chain);
        BOOST_CHECK_MESSAGE(!passes("0"), chain);
        BOOST_CHECK_MESSAGE(passes("1"), chain);
        BOOST_CHECK_MESSAGE(passes("2"), chain);
    }
}

// From v15 an ADD of a scraper setting's entry whose value fails the check is refused on both paths, and only such an
// entry. The same contract passes one block earlier, and good values, removals and other keys pass at v15.
BOOST_AUTO_TEST_CASE(protocol_scraper_entry_refused_from_v15)
{
    grc_test::StateGuard state_guard; // nBestHeight
    grc_test::V15HeightGuard v15(4'200'000);

    const int below = 4'199'999;
    const int at = 4'200'000;

    for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>> {
             {"scrapersleep", "abc"},
             {"SCRAPER_FILE_RETENTION_TIME", "1.5"},
             {"REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "yes"},
             {"SCRAPER_CONVERGENCE_RATIO", "1e-320"},
             {"CONVERGENCE_BY_PROJECT_RATIO", "0X10"},
             {"MAG_ROUND", "0"},
             {"scrapersleep", "0"},
             {"activebeforesb", "86401"},
             {"SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD", "-1"},
             {"SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD", "601"},
             {"SCRAPER_MISBEHAVING_NODE_BANSCORE", "101"},
             {"SCRAPER_CONVERGENCE_RATIO", "-2"},
             {"CONVERGENCE_BY_PROJECT_RATIO", "1.5"},
             {"SCRAPER_CONVERGENCE_MINIMUM", "1"}}) {
        const GRC::Contract contract = MakeProtocolContract(GRC::ContractAction::ADD, key, value);

        const Verdict before = JudgeAt(contract, below);
        BOOST_CHECK_MESSAGE(before.mempool && before.block, key + " = " + value + " below v15");

        const Verdict after = JudgeAt(contract, at);
        BOOST_CHECK_MESSAGE(!after.mempool && after.mempool_dos == 25, key + " = " + value + " mempool at v15");
        BOOST_CHECK_MESSAGE(!after.block && after.block_dos == 25, key + " = " + value + " block at v15");
    }

    const std::vector<std::tuple<GRC::ContractAction, std::string, std::string>> unaffected {
        {GRC::ContractAction::ADD, "scrapersleep", "300000"},
        {GRC::ContractAction::ADD, "activebeforesb", "14400"},
        {GRC::ContractAction::ADD, "SCRAPER_CONVERGENCE_RATIO", "0.6"},
        {GRC::ContractAction::ADD, "SCRAPER_MISBEHAVING_NODE_BANSCORE", "20"},
        {GRC::ContractAction::ADD, "SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD", "300"},
        {GRC::ContractAction::ADD, "SCRAPER_CONVERGENCE_MINIMUM", "2"},
        {GRC::ContractAction::ADD, "ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD", "false"},
        {GRC::ContractAction::ADD, "MAG_ROUND", "0.01"},
        {GRC::ContractAction::ADD, "TEAM_WHITELIST", "Gridcoin|BOINC@AUSTRALIA"},
        {GRC::ContractAction::ADD, "EXTERNAL_ADAPTER_PROJECTS", "folding@home"},
        {GRC::ContractAction::REMOVE, "MAG_ROUND", "junk"},
        {GRC::ContractAction::ADD, "Scrapersleep", "junk"},
        {GRC::ContractAction::ADD, "blockreward1", "junk"},
    };

    for (const auto& [action, key, value] : unaffected) {
        const Verdict verdict = JudgeAt(MakeProtocolContract(action, key, value), at);
        BOOST_CHECK_MESSAGE(verdict.mempool && verdict.block, key + " = " + value + " at v15");
    }
}

// The newest usable entry for a scraper setting. A current entry that passes the check is used. One that fails sends
// the walk back through the entries it replaced, to the newest that passes. A deletion, or the start of the history,
// ends the walk with no entry. The walk reads entries that have left memory, and a restart gives the same answers.
BOOST_AUTO_TEST_CASE(protocol_scraper_newest_usable_entry_walks_back_to_a_deletion)
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    const auto usable_value = [&registry](const std::string& key) {
        const GRC::ProtocolEntryOption entry = registry.TryLastUsableScraperEntry(key);

        return entry ? entry->m_value : std::string {"(none)"};
    };

    registry.Reset();
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "(none)");

    // A usable entry is used, and entries that fail after it walk back to it.
    AddProtocolEntry(2, "scrapersleep", "120000", 1, 123456789);
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "120000");
    AddProtocolEntry(2, "scrapersleep", "abc", 2, 123456790);
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "120000");
    AddProtocolEntry(2, "scrapersleep", "59999", 3, 123456791);
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "120000");
    AddProtocolEntry(2, "scrapersleep", "240000", 4, 123456792);
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "240000");

    AddProtocolEntry(2, "MAG_ROUND", "0.05", 5, 123456793);
    AddProtocolEntry(2, "MAG_ROUND", "0", 6, 123456794);
    BOOST_CHECK_EQUAL(usable_value("MAG_ROUND"), "0.05");

    // A deletion ends the walk, also for an entry that fails after it.
    AddProtocolEntry(2, "activebeforesb", "600", 7, 123456795);
    DeleteProtocolEntry(2, "activebeforesb", "600", 8, 123456796);
    BOOST_CHECK_EQUAL(usable_value("activebeforesb"), "(none)");
    AddProtocolEntry(2, "activebeforesb", "abc", 9, 123456797);
    BOOST_CHECK_EQUAL(usable_value("activebeforesb"), "(none)");

    // So does the start of the history.
    AddProtocolEntry(2, "SCRAPER_CONVERGENCE_RATIO", "1e-320", 10, 123456798);
    BOOST_CHECK_EQUAL(usable_value("SCRAPER_CONVERGENCE_RATIO"), "(none)");

    // A key that is not a scraper setting has no usable entry.
    AddProtocolEntry(2, "blockreward1", "5", 11, 123456799);
    BOOST_CHECK_EQUAL(usable_value("blockreward1"), "(none)");

    // The replaced entries leave memory, and the walk reads them back from LevelDB.
    AddProtocolEntry(2, "scrapersleep", "x", 12, 123456800);
    registry.PassivateDB();
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "240000");
    BOOST_CHECK_EQUAL(usable_value("MAG_ROUND"), "0.05");

    BOOST_REQUIRE_EQUAL(RestartProtocolRegistry(), 12);
    BOOST_CHECK_EQUAL(usable_value("scrapersleep"), "240000");
    BOOST_CHECK_EQUAL(usable_value("MAG_ROUND"), "0.05");
    BOOST_CHECK_EQUAL(usable_value("activebeforesb"), "(none)");
    BOOST_CHECK_EQUAL(usable_value("SCRAPER_CONVERGENCE_RATIO"), "(none)");

    registry.Reset();
}

BOOST_AUTO_TEST_SUITE_END()

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

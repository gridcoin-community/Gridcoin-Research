// Copyright (c) 2014-2021 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "gridcoin/protocol.h"
#include "gridcoin/beacon.h"
#include "gridcoin/boinc.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/pool.h"
#include "gridcoin/project.h"
#include "gridcoin/researcher.h"
#include "node/ui_interface.h"
#include "util.h"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/test/unit_test.hpp>

#include "test/state_guard.h"
#include <iostream>
#include <optional>
#include <vector>

extern leveldb::DB *txdb;

namespace {

//!
//! \brief RAII helper retained for fixture-using tests. After the V15
//! rework grandfathered the 5 legacy pools into PoolRegistry's
//! constructor (plan §3), this fixture is largely a no-op — the
//! grcpool.com entry it used to seed manually is now present from boot.
//! The destructor calls ClearForTests() which re-seeds the builtins, so
//! subsequent tests still see the canonical registry shape. Kept so
//! existing BOOST_FIXTURE_TEST_CASEs continue to compile.
//!
struct PoolRegistryTestFixture
{
    PoolRegistryTestFixture() = default;

    ~PoolRegistryTestFixture()
    {
        GRC::GetPoolRegistry().ClearForTests();
    }
};

} // anonymous namespace

namespace {

//!
//! \brief Attempt to locate the test data directory that contains a BOINC
//! client_state.xml stub file.
//!
//! \return Path to the test data directory containing the stub.
//!
fs::path ResolveStubDir()
{
    const fs::path cwd = fs::current_path();
    const fs::path data_dir("src/test/data");
    const std::string stub = "client_state.xml";

    // Test harness run from subdirectory of repo root (src/, build/, etc.):
    if (fs::exists(cwd / ".." / data_dir / stub)) {
        return fs::canonical(cwd / ".." / data_dir);
    }

    // Test harness run from platform-specific build sub-directory
    // (ex: build/gridcoin-x86_64-unknown-linux-gnu/)
    if (fs::exists(cwd / ".." / ".." / data_dir / stub)) {
        return fs::canonical(cwd / ".." / ".." / data_dir);
    }

    // Test harness run from sub-directory in a platform-specific build sub-
    // directory (Travis; ex: build/gridcoin-x86_64-unknown-linux-gnu/src)
    if (fs::exists(cwd / ".." / ".." / ".." / data_dir / stub)) {
        return fs::canonical(cwd / ".." / ".." / ".." / data_dir);
    }

    // Test harness run from test directory (src/test/):
    if (fs::exists(cwd / "data" / stub)) {
        return cwd / "data";
    }

    // Test harness run from repo root:
    return cwd / data_dir;
}

// Why do we count the beacons?
// Because otherwise the hashes of all beacon entries collide since calls to GetAdjustedTime
// are equal. Since the previously deleted beacon entries are retained, subsequent beacon additions
// fail as the hash for the new beacon is equal to the previously deleted ones.
int64_t nBeaconCount = 0;

//!
//! \brief Register an active beacon for testing.
//!
//! \param cpid External CPID used in the test.
//!
void AddTestBeacon(const GRC::Cpid cpid) NO_THREAD_SAFETY_ANALYSIS
{
    // TODO: mock the beacon registry
    CPubKey public_key = CPubKey(ParseHex(
        "111111111111111111111111111111111111111111111111111111111111111111"));

    const CKeyID key_id = public_key.GetID();
    const int64_t now = GetAdjustedTime() + nBeaconCount;
    nBeaconCount++;


    // Dummy transaction for the contract handler API:
    CMutableTransaction tx;
    tx.nTime = now;
    CTransaction ctx_tx(tx);

    GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
        GRC::ContractAction::ADD,
        cpid,
        std::move(public_key));

    GRC::GetBeaconRegistry().Add({ contract, ctx_tx, nullptr });
    GRC::GetBeaconRegistry().ActivatePending({ key_id }, now, uint256(), -1);
}

//!
//! \brief Register an expired beacon for testing.
//!
//! \param cpid External CPID used in the test.
//!
void AddExpiredTestBeacon(const GRC::Cpid cpid) NO_THREAD_SAFETY_ANALYSIS
{
    // TODO: mock the beacon registry
    CPubKey public_key = CPubKey(ParseHex(
        "111111111111111111111111111111111111111111111111111111111111111111"));

    const CKeyID key_id = public_key.GetID();

    // Dummy transaction for the contract handler API:
    CMutableTransaction tx;
    tx.nTime = nBeaconCount;
    nBeaconCount++;
    CTransaction ctx_tx(tx);

    GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
        GRC::ContractAction::ADD,
        cpid,
        std::move(public_key));

    GRC::GetBeaconRegistry().Add({ contract, ctx_tx, nullptr });
    GRC::GetBeaconRegistry().ActivatePending({ key_id }, 0, uint256(), -1);
}

//!
//! \brief Remove a beacon added for testing.
//!
//! \param cpid External CPID used in the test.
//!
void RemoveTestBeacon(const GRC::Cpid cpid) NO_THREAD_SAFETY_ANALYSIS
{
    // TODO: mock the beacon registry
    CPubKey public_key = CPubKey(ParseHex(
        "111111111111111111111111111111111111111111111111111111111111111111"));

    // Dummy transaction for the contract handler API:
    CMutableTransaction tx;
    tx.nTime = 0;
    CTransaction ctx_tx(tx);

    uint256 mock_superblock_hash = uint256();

    GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
        GRC::ContractAction::ADD,
        cpid,
        std::move(public_key));

    GRC::GetBeaconRegistry().Deactivate(mock_superblock_hash, 0);
    GRC::GetBeaconRegistry().Delete({ contract, ctx_tx, nullptr });
}

void AddProtocolEntry(const uint32_t& payload_version, const std::string& key, const std::string& value,
                      const int& height, const bool& reset_registry = false) NO_THREAD_SAFETY_ANALYSIS
{
    GRC::ProtocolRegistry& registry = GRC::GetProtocolRegistry();

    // Make sure the registry is reset.
    if (reset_registry) registry.Reset();

    CMutableTransaction dummy_tx;
    CBlockIndex dummy_index = CBlockIndex {};
    dummy_index.nHeight = height;

    //use time = height for these tests
    dummy_index.nTime = height;
    dummy_tx.nTime = height;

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

//! Deletes a protocol entry with a post-V13 REMOVE contract. The contract carries the entry's last value, so the
//! registry still holds that value under a DELETED status.
void DeleteProtocolEntry(const std::string& key, const std::string& value, const int& height) NO_THREAD_SAFETY_ANALYSIS
{
    CMutableTransaction dummy_tx;
    CBlockIndex dummy_index = CBlockIndex {};
    dummy_index.nHeight = height;

    // Use time = height for these tests.
    dummy_index.nTime = height;
    dummy_tx.nTime = height;

    const GRC::Contract contract = GRC::MakeContract<GRC::ProtocolEntryPayload>(
                uint32_t {3}, // Contract version (post v13)
                GRC::ContractAction::REMOVE,
                uint32_t {2}, // Protocol payload version (post v13)
                key,
                value,
                GRC::ProtocolEntryStatus::DELETED);

    dummy_tx.vContracts.push_back(contract);

    CTransaction ctx_tx(dummy_tx);
    GRC::GetProtocolRegistry().Add({contract, ctx_tx, &dummy_index});
}
} // anonymous namespace

// -----------------------------------------------------------------------------
// MiningProject
// -----------------------------------------------------------------------------

// Suite-level guard: cases force email / forcecpid / noncruncher /
// pooloperator and restore them by hand to values, not to absent.
BOOST_AUTO_TEST_SUITE(MiningProject, *boost::unit_test::fixture<grc_test::StateGuard>())

BOOST_AUTO_TEST_CASE(it_initializes_with_project_data)
{
    GRC::Cpid expected(std::vector<unsigned char> {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
    });

    GRC::MiningProject project("project name", expected, "team name", "url",
                               0.0);

    BOOST_CHECK(project.m_name == "project name");
    BOOST_CHECK(project.m_cpid == expected);
    BOOST_CHECK(project.m_team == "team name");
    BOOST_CHECK(project.m_url == "url");
    BOOST_CHECK(project.m_rac == 0.0);
    BOOST_CHECK(project.m_error == GRC::MiningProject::Error::NONE);
}

BOOST_AUTO_TEST_CASE(it_parses_a_project_xml_string)
{
    gArgs.ForceSetArg("email", "researcher@example.com");

    // The XML string contains a subset of data found within a <project> element
    // from BOINC's client_state.xml file:
    //
    GRC::MiningProject project = GRC::MiningProject::Parse(
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name</project_name>
          <team_name>Team Name</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
          <user_expavg_credit>123.45</user_expavg_credit>
        </project>
        )XML");

    GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");

    BOOST_CHECK(project.m_name == "project name");
    BOOST_CHECK(project.m_cpid == cpid);
    BOOST_CHECK(project.m_team == "team name");
    BOOST_CHECK(project.m_url == "https://example.com/");
    BOOST_CHECK(project.m_rac == 123.45);
    BOOST_CHECK(project.m_error == GRC::MiningProject::Error::NONE);

    // Clean up:
    gArgs.ForceSetArg("email", "");
}

BOOST_AUTO_TEST_CASE(it_falls_back_to_compute_a_missing_external_cpid)
{
    gArgs.ForceSetArg("email", "researcher@example.com");

    // A bug in BOINC sometimes results in the empty empty external CPID field
    // as shown below. This will recompute the CPID from the internal CPID and
    // the email address defined above if the email hash field matches the MD5
    // digest of the email address:
    //
    GRC::MiningProject project = GRC::MiningProject::Parse(
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name</project_name>
          <team_name>Team Name</team_name>
          <email_hash>b8b58cce3c90c7dc9f3601674202b21c</email_hash>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid></external_cpid>
          <user_expavg_credit>123.45</user_expavg_credit>
        </project>
        )XML");

    GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");

    BOOST_CHECK(project.m_name == "project name");
    BOOST_CHECK(project.m_cpid == cpid);
    BOOST_CHECK(project.m_team == "team name");
    BOOST_CHECK(project.m_url == "https://example.com/");
    BOOST_CHECK(project.m_rac == 123.45);
    BOOST_CHECK(project.m_error == GRC::MiningProject::Error::NONE);

    // Clean up:
    gArgs.ForceSetArg("email", "");
}

BOOST_AUTO_TEST_CASE(it_normalizes_project_names)
{
    GRC::MiningProject project("Project_NAME", GRC::Cpid(), "team name", "url",
                               0.0);

    BOOST_CHECK(project.m_name == "project name");
}

BOOST_AUTO_TEST_CASE(it_converts_team_names_to_lowercase)
{
    GRC::MiningProject project("project name", GRC::Cpid(), "TEAM NAME", "url",
                               0.0);

    BOOST_CHECK(project.m_team == "team name");
}

BOOST_AUTO_TEST_CASE(it_determines_whether_a_project_is_eligible)
{
    // Eligibility is determined by the absence of an error set while loading
    // the project from BOINC's client_state.xml file.

    GRC::MiningProject project("project name", GRC::Cpid(), "team name", "url",
                               0.0);

    BOOST_CHECK(project.Eligible() == true);

    project.m_error = GRC::MiningProject::Error::INVALID_TEAM;

    BOOST_CHECK(project.Eligible() == false);
}

BOOST_FIXTURE_TEST_CASE(it_detects_projects_with_pool_cpids, PoolRegistryTestFixture)
{
    // The XML string contains a subset of data found within a <project> element
    // from BOINC's client_state.xml file:
    //
    GRC::MiningProject project = GRC::MiningProject::Parse(
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name</project_name>
          <team_name>Team Name</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>7d0d73fe026d66fd4ab8d5d8da32a611</external_cpid>
        </project>
        )XML");

    BOOST_CHECK(project.m_error == GRC::MiningProject::Error::POOL);
}

BOOST_FIXTURE_TEST_CASE(it_detects_projects_with_pool_usernames, PoolRegistryTestFixture)
{
    // The XML string contains a subset of data found within a <project> element
    // from BOINC's client_state.xml file. For this test case, we want to verify
    // that it detects a pool account for projects that don't send back external
    // CPIDs, so we leave the <external_cpid> field blank and provide a username
    // for a known Gridcoin pool:
    //
    GRC::MiningProject project = GRC::MiningProject::Parse(
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name</project_name>
          <team_name>Team Name</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid></external_cpid>
          <user_name>grcpool.com</user_name>
        </project>
        )XML");

    BOOST_CHECK(project.m_error == GRC::MiningProject::Error::POOL);
}

BOOST_AUTO_TEST_CASE(it_determines_whether_a_project_is_whitelisted)
{
    GRC::MiningProject project("project name", GRC::Cpid(), "team name", "url",
                               0.0);

    GRC::WhitelistSnapshot s(std::make_shared<GRC::ProjectList>(GRC::ProjectList {
        GRC::Project("Enigma", "http://enigma.test/@"),
        GRC::Project("Einstein@home", "http://einsteinathome.org/@"),
    }));

    BOOST_CHECK(project.Whitelisted(s) == false);

    // By name (exact):
    project.m_name = "Enigma";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // Invalidate the name so we can test the URL matching:
    project.m_name = "project name";

    // By URL (exact):
    BOOST_CHECK(project.Whitelisted(s) == false);
    project.m_url = "http://enigma.test/@";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (different scheme):
    project.m_url = "https://enigma.test/";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (no scheme):
    project.m_url = "enigma.test/";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (just domain):
    project.m_url = "enigma.test";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (different path):
    project.m_url = "enigma.test/boincitty-boinc-boinc";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (query parameter):
    project.m_url = "enigma.test?boincitty-boinc-boinc";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (mix):
    project.m_url = "https://enigma.test/test?boincitty-boinc-boinc";
    BOOST_CHECK(project.Whitelisted(s) == true);

    // By URL (port numbers count):
    project.m_url = "https://enigma.test:8000/";
    BOOST_CHECK(project.Whitelisted(s) == false);
    project.m_url = "enigma.test:8000";
    BOOST_CHECK(project.Whitelisted(s) == false);
}

BOOST_AUTO_TEST_CASE(it_formats_error_messages_for_display)
{
    GRC::MiningProject project("project name", GRC::Cpid(), "team name", "url",
                               0.0);

    BOOST_CHECK(project.ErrorMessage().empty() == true);

    project.m_error = GRC::MiningProject::Error::INVALID_TEAM;

    BOOST_CHECK(project.ErrorMessage().empty() == false);
}

BOOST_AUTO_TEST_SUITE_END()

// -----------------------------------------------------------------------------
// MiningProjectMap
// -----------------------------------------------------------------------------

// Suite-level guard: cases force email / forcecpid / noncruncher /
// pooloperator and restore them by hand to values, not to absent.
BOOST_AUTO_TEST_SUITE(MiningProjectMap, *boost::unit_test::fixture<grc_test::StateGuard>())

BOOST_AUTO_TEST_CASE(it_initializes_to_an_empty_collection)
{
    GRC::MiningProjectMap projects;

    BOOST_CHECK(projects.empty() == true);
}

BOOST_AUTO_TEST_CASE(it_is_iterable)
{
    GRC::MiningProjectMap projects;

    projects.Set(GRC::MiningProject("project name 1", GRC::Cpid(), "team name",
                                    "url", 0.0));
    projects.Set(GRC::MiningProject("project name 2", GRC::Cpid(), "team name",
                                    "url", 0.0));

    auto counter = 0;

    for (auto const& project : projects) {
        BOOST_CHECK(boost::starts_with(project.first, "project name") == true);
        counter++;
    }

    BOOST_CHECK(counter == 2);
}

BOOST_AUTO_TEST_CASE(it_parses_a_set_of_project_xml_sections)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    GRC::MiningProjectMap projects = GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/1</master_url>
          <project_name>Project Name 1</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>123.45</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/2</master_url>
          <project_name>Project Name 2</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>YYYYYYYYYYYYYYYYYYYYYYYYYYYYYYYY</cross_project_id>
          <user_expavg_credit>567.89</user_expavg_credit>
          <external_cpid>8edc235ddcecf9c416a5f9417d56f4fd</external_cpid>
        </project>
        )XML",
    });

    GRC::Cpid cpid_1 = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");
    GRC::Cpid cpid_2 = GRC::Cpid::Parse("8edc235ddcecf9c416a5f9417d56f4fd");

    BOOST_CHECK(projects.size() == 2);

    if (const GRC::ProjectOption project1 = projects.Try("project name 1")) {
        BOOST_CHECK(project1->m_name == "project name 1");
        BOOST_CHECK(project1->m_cpid == cpid_1);
        BOOST_CHECK(project1->m_team == "gridcoin");
        BOOST_CHECK(project1->m_url == "https://example.com/1");
        BOOST_CHECK(project1->m_rac == 123.45);
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project name 2")) {
        BOOST_CHECK(project2->m_name == "project name 2");
        BOOST_CHECK(project2->m_cpid == cpid_2);
        BOOST_CHECK(project2->m_team == "gridcoin");
        BOOST_CHECK(project2->m_url == "https://example.com/2");
        BOOST_CHECK(project2->m_rac == 567.89);
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    // Reload requires cs_main but the test fixture is single-threaded.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wthread-safety-analysis"
#endif
    GRC::Researcher::Reload(GRC::MiningProjectMap());
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
}

BOOST_AUTO_TEST_CASE(it_skips_loading_project_xml_with_empty_project_names)
{
    GRC::MiningProjectMap projects = GRC::MiningProjectMap::Parse({
        // Empty <project_name> element:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name></project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>123.45</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        // Missing <project_name> element:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>123.45</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    });

    // No valid projects loaded; mining ID should remain noncruncher:
    BOOST_CHECK(projects.empty() == true);
}

BOOST_AUTO_TEST_CASE(it_counts_the_number_of_projects)
{
    GRC::MiningProjectMap projects;

    BOOST_CHECK(projects.size() == 0);

    projects.Set(GRC::MiningProject("project name 1", GRC::Cpid(), "team name",
                                    "url", 0.0));
    projects.Set(GRC::MiningProject("project name 2", GRC::Cpid(), "team name",
                                    "url", 0.0));

    BOOST_CHECK(projects.size() == 2);
}

BOOST_AUTO_TEST_CASE(it_indicates_whether_it_contains_any_projects)
{
    GRC::MiningProjectMap projects;

    BOOST_CHECK(projects.empty() == true);

    projects.Set(GRC::MiningProject("project name", GRC::Cpid(), "team name",
                                    "url", 0.0));

    BOOST_CHECK(projects.empty() == false);
}

BOOST_AUTO_TEST_CASE(it_indicates_whether_it_contains_any_pool_projects)
{
    GRC::MiningProjectMap projects;
    GRC::MiningProject project("project name", GRC::Cpid(), "team name",
                               "url", 0.0);

    project.m_error = GRC::MiningProject::Error::POOL;
    projects.Set(std::move(project));

    BOOST_CHECK(projects.ContainsPool() == true);
}

BOOST_AUTO_TEST_CASE(it_fetches_a_project_by_name)
{
    GRC::MiningProjectMap projects;

    projects.Set(GRC::MiningProject("project name", GRC::Cpid(), "team name",
                                    "url", 0.0));

    BOOST_CHECK(projects.Try("project name")->m_name == "project name");
    BOOST_CHECK(projects.Try("nonexistent") == nullptr);
}

BOOST_AUTO_TEST_CASE(it_does_not_overwrite_projects_with_the_same_name)
{
    GRC::MiningProjectMap projects;

    projects.Set(GRC::MiningProject("project name", GRC::Cpid(), "team name 1",
                                    "url", 0.0));
    projects.Set(GRC::MiningProject("project name", GRC::Cpid(), "team name 2",
                                    "url", 0.0));

    BOOST_CHECK(projects.Try("project name")->m_team == "team name 1");
}

BOOST_AUTO_TEST_CASE(it_applies_a_provided_team_whitelist)
{
    GRC::MiningProjectMap projects;

    projects.Set(GRC::MiningProject("project 1", GRC::Cpid(), "gridcoin",
                                    "url", 1.0));
    projects.Set(GRC::MiningProject("project 2", GRC::Cpid(), "team 1",
                                    "url", 0.0));
    projects.Set(GRC::MiningProject("project 3", GRC::Cpid(), "team 2",
                                    "url", 0.0));

    // Before applying a whitelist, all projects are eligible:

    if (const GRC::ProjectOption project1 = projects.Try("project 1")) {
        BOOST_CHECK(project1->m_team == "gridcoin");
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project 2")) {
        BOOST_CHECK(project2->m_team == "team 1");
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project3 = projects.Try("project 3")) {
        BOOST_CHECK(project3->m_team == "team 2");
        BOOST_CHECK(project3->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project3->Eligible() == true);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // Applying this whitelist disables eligibility for project 1:
    //
    projects.ApplyTeamWhitelist({ "team 1", "team 2" });

    if (const GRC::ProjectOption project1 = projects.Try("project 1")) {
        BOOST_CHECK(project1->m_team == "gridcoin");
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project1->Eligible() == false);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project 2")) {
        BOOST_CHECK(project2->m_team == "team 1");
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project3 = projects.Try("project 3")) {
        BOOST_CHECK(project3->m_team == "team 2");
        BOOST_CHECK(project3->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project3->Eligible() == true);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // Applying an empty whitelist removes the team requirement:
    //
    projects.ApplyTeamWhitelist({ });

    if (const GRC::ProjectOption project1 = projects.Try("project 1")) {
        BOOST_CHECK(project1->m_team == "gridcoin");
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project 2")) {
        BOOST_CHECK(project2->m_team == "team 1");
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project3 = projects.Try("project 3")) {
        BOOST_CHECK(project3->m_team == "team 2");
        BOOST_CHECK(project3->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project3->Eligible() == true);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }
}

BOOST_AUTO_TEST_SUITE_END()

// -----------------------------------------------------------------------------
// Researcher
// -----------------------------------------------------------------------------

// Suite-level guard: cases force email / forcecpid / noncruncher /
// pooloperator and restore them by hand to values, not to absent.
BOOST_AUTO_TEST_SUITE(Researcher,
                      *boost::unit_test::fixture<grc_test::StateGuard>()
                      * boost::unit_test::fixture<grc_test::RegistryResetFor<GRC::ContractType::PROTOCOL>>())

// Researcher::Reload/Refresh are EXCLUSIVE_LOCKS_REQUIRED(cs_main). Tests
// invoke them directly on the single-threaded test fixture without acquiring
// cs_main. Suppress thread-safety warnings for the suite.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wthread-safety-analysis"
#endif

BOOST_AUTO_TEST_CASE(it_initializes_to_an_noncruncher)
{
    GRC::Researcher researcher;

    BOOST_CHECK(researcher.Id().Which() == GRC::MiningId::Kind::NONCRUNCHER);
    BOOST_CHECK(researcher.Projects().empty() == true);
}

BOOST_AUTO_TEST_CASE(it_initializes_with_researcher_context_data)
{
    GRC::MiningProjectMap expected;

    expected.Set(GRC::MiningProject("project name", GRC::Cpid(), "team name",
                                    "url", 0.0));

    GRC::Researcher researcher(GRC::Cpid(), expected);

    BOOST_CHECK(researcher.Id().Which() == GRC::MiningId::Kind::CPID);
    BOOST_CHECK(researcher.Projects().size() == 1);
}

BOOST_AUTO_TEST_CASE(it_converts_a_configured_email_address_to_lowercase)
{
    gArgs.ForceSetArg("email", "RESEARCHER@EXAMPLE.COM");

    BOOST_CHECK(GRC::Researcher::Email() == "researcher@example.com");

    // Clean up:
    gArgs.ForceSetArg("email", "");
}

BOOST_AUTO_TEST_CASE(the_auto_refresh_reload_honors_noncruncher_mode)
{
    // Regression: the per-block auto-refresh path (Refresh() -> the 2-arg Reload)
    // must honor non-cruncher mode, not just the no-arg Reload() used at startup /
    // by resetcpids / switchMode. Otherwise a non-cruncher wallet re-detects a CPID
    // it opted out of on the next block; on a long-lived -multiprocess daemon that
    // stale CPID then persists until a core restart or resetcpids (a fresh monolith
    // process self-heals via Initialize() -> the no-arg Reload()).
    gArgs.ForceSetArg("forcecpid", "f5d8234352e5a5ae3915debba7258294");

    // Sanity: with non-cruncher mode OFF, the 2-arg Reload adopts the forced CPID.
    // This proves the fixture really forces a CPID, so the check below is meaningful
    // rather than passing trivially.
    gArgs.ForceSetArg("noncruncher", "0");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
    BOOST_CHECK(GRC::Researcher::Get()->Id().Which() == GRC::MiningId::Kind::CPID);

    // With non-cruncher mode ON, the same 2-arg Reload must resolve to NONCRUNCHER.
    gArgs.ForceSetArg("noncruncher", "1");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());

    // Clean up: the researcher is already NONCRUNCHER from the check above; clear
    // the test args without another Reload (which would parse the now-empty
    // -forcecpid and log a benign "invalid CPID" error).
    gArgs.ForceSetArg("forcecpid", "");
    gArgs.ForceSetArg("noncruncher", "0");
}

//!
//! \brief Setup shared by the mode-change cases. Researcher::ChangeMode()
//! writes the read-write settings file, forces -email and -noncruncher, and
//! reloads the researcher context, which probes for BOINC. The fixture gives it
//! a data directory to write to and an empty BOINC directory to probe, so the
//! reload never reads the host's BOINC install. It restores every settings map,
//! the config-file layer included, when the case ends, even when an assertion
//! aborts the case, and then reloads the researcher context from the restored
//! settings. It does not restore the settings file on disk; every successful
//! write rewrites that file from the in-memory settings.
//!
struct ResearcherModeChangeFixture
{
    const std::string m_email{"researcher@example.com"};
    std::optional<grc_test::StateGuard> m_state;
    fs::path m_datadir;
    fs::path m_boinc_dir;

    ResearcherModeChangeFixture()
    {
        m_state.emplace();

        // TestingSetup points -datadir at a temp path but never creates it.
        m_datadir = gArgs.GetArg("-datadir", "");
        BOOST_REQUIRE(!m_datadir.empty());
        fs::create_directories(m_datadir);
        gArgs.ClearPathCache();

        m_boinc_dir = m_datadir / "boinc";
        fs::create_directories(m_boinc_dir);
        // An empty client_state.xml: the reload logs that BOINC is attached to no
        // projects and loads nothing. Without the file it would also raise the
        // message box for an unreadable BOINC directory.
        { fsbridge::ofstream create_empty(m_boinc_dir / "client_state.xml"); }

        // Start from the values this suite's cases leave behind, whatever ran before.
        gArgs.ForceSetArg("-boincdatadir", m_boinc_dir.string());
        gArgs.ForceSetArg("-email", "");
        gArgs.ForceSetArg("-noncruncher", "0");
    }

    ~ResearcherModeChangeFixture()
    {
        // Restore the settings first, so the reload below reads them.
        m_state.reset();
        GRC::ResetBoincDataDirCache();
        GRC::Researcher::Reload(GRC::MiningProjectMap());

        BOOST_CHECK(!gArgs.GetBoolArg("-investor", false));
        BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());
    }

    static std::string Forced(const std::string& key)
    {
        std::string value{"<absent>"};
        gArgs.LockSettings([&](util::Settings& settings) {
            const auto it = settings.forced_settings.find(key);
            if (it != settings.forced_settings.end()) {
                value = it->second.isStr() ? it->second.get_str() : it->second.write();
            }
        });
        return value;
    }

    static std::string Rw(const std::string& key)
    {
        const util::SettingsValue v = getRwSetting(key);
        if (v.isNull()) return "<absent>";
        return v.isStr() ? v.get_str() : v.write();
    }

    static void SetConfigFileValue(const std::string& key, const std::string& value)
    {
        // What ReadConfigStream() stores for key=value in the default section of the config file.
        gArgs.LockSettings([&](util::Settings& s) { s.ro_config[""][key] = {util::SettingsValue{value}}; });
    }
};

BOOST_FIXTURE_TEST_CASE(a_mode_change_clears_a_forced_legacy_investor_flag, ResearcherModeChangeFixture)
{
    // What changesettings investor=1 leaves behind: the value stored in the
    // read-write settings and forced into the running args.
    BOOST_REQUIRE(updateRwSetting("investor", util::SettingsValue{"1"}));
    grc_test::ForcedArgGuard forced_investor("investor", "1");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE(GRC::Researcher::Email().empty());

    // Email() is empty under the forced flag, so the early return is skipped.
    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));

    BOOST_CHECK_EQUAL(Forced("investor"), "<absent>");
    BOOST_CHECK_EQUAL(Forced("email"), m_email);
    BOOST_CHECK_EQUAL(Forced("noncruncher"), "0");
    BOOST_CHECK_EQUAL(Rw("email"), m_email);
    BOOST_CHECK_EQUAL(Rw("noncruncher"), "0");

    // What the user of the researcher wizard sees.
    BOOST_CHECK_EQUAL(GRC::Researcher::Email(), m_email);
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());

    // Fixture sanity checks: the forced BOINC directory and the empty
    // client_state.xml are what the reload read.
    BOOST_CHECK(GRC::GetBoincDataDir() == m_boinc_dir);
    BOOST_CHECK(GRC::Researcher::Get()->Projects().empty());
}

BOOST_FIXTURE_TEST_CASE(a_failed_mode_change_keeps_a_forced_legacy_investor_flag, ResearcherModeChangeFixture)
{
    // What changesettings investor=1 leaves behind: the value stored in the
    // read-write settings and forced into the running args.
    BOOST_REQUIRE(updateRwSetting("investor", util::SettingsValue{"1"}));
    grc_test::ForcedArgGuard forced_investor("investor", "1");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE(GRC::Researcher::Email().empty());
    BOOST_REQUIRE_EQUAL(Rw("email"), "<absent>");

    BOOST_REQUIRE(!fs::exists(m_datadir / "missing_subdir"));
    {
        // No directory of that name exists under the data directory, so the
        // settings write cannot open its temporary file and fails without throwing.
        grc_test::ForcedArgGuard broken_settings_path("settings", "missing_subdir/gridcoinsettings.json");

        BOOST_CHECK(!GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));
        BOOST_CHECK_EQUAL(Forced("investor"), "1");
        BOOST_CHECK_EQUAL(Forced("email"), "");
        BOOST_CHECK_EQUAL(Forced("noncruncher"), "0");
        BOOST_CHECK(GRC::Researcher::Email().empty());
        BOOST_CHECK(GRC::Researcher::ConfiguredForNoncruncherMode());

        // The failed write restored the read-write settings, so the new email
        // is not in memory either.
        BOOST_CHECK_EQUAL(Rw("email"), "<absent>");
    }
}

BOOST_FIXTURE_TEST_CASE(a_solo_mode_change_outranks_a_config_file_investor_flag, ResearcherModeChangeFixture)
{
    SetConfigFileValue("investor", "1");
    BOOST_REQUIRE_EQUAL(Rw("investor"), "<absent>");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE(GRC::Researcher::Email().empty());

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));

    BOOST_CHECK_EQUAL(Rw("investor"), "0");
    BOOST_CHECK_EQUAL(GRC::Researcher::Email(), m_email);
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());

    // Fixture sanity checks: the forced BOINC directory and the empty
    // client_state.xml are what the reload read.
    BOOST_CHECK(GRC::GetBoincDataDir() == m_boinc_dir);
    BOOST_CHECK(GRC::Researcher::Get()->Projects().empty());

    // Model a restart started the same way: forced values do not survive one,
    // and the read-write settings come from the file. The ClearForcedArg calls
    // carry the model; ReadSettingsFile() only round-trips the file just written.
    gArgs.ClearForcedArg("-investor");
    gArgs.ClearForcedArg("-email");
    gArgs.ClearForcedArg("-noncruncher");
    BOOST_REQUIRE(gArgs.ReadSettingsFile());

    BOOST_CHECK_EQUAL(Rw("investor"), "0");
    BOOST_CHECK_EQUAL(GRC::Researcher::Email(), m_email);
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());
}

BOOST_FIXTURE_TEST_CASE(a_pool_mode_change_outranks_a_config_file_investor_flag, ResearcherModeChangeFixture)
{
    SetConfigFileValue("investor", "1");
    BOOST_REQUIRE_EQUAL(Rw("investor"), "<absent>");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE(GRC::Researcher::Email().empty());
    // No mode change has written either key yet.
    BOOST_REQUIRE_EQUAL(Rw("email"), "<absent>");
    BOOST_REQUIRE_EQUAL(Rw("noncruncher"), "<absent>");

    // POOL has no early return.
    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::POOL, std::string()));

    BOOST_CHECK_EQUAL(Rw("investor"), "0");
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_CHECK(GRC::Researcher::Email().empty());

    // Model a restart started the same way: forced values do not survive one,
    // and the read-write settings come from the file. The ClearForcedArg calls
    // carry the model; ReadSettingsFile() only round-trips the file just written.
    gArgs.ClearForcedArg("-investor");
    gArgs.ClearForcedArg("-email");
    gArgs.ClearForcedArg("-noncruncher");
    BOOST_REQUIRE(gArgs.ReadSettingsFile());

    BOOST_CHECK_EQUAL(Rw("investor"), "0");
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());
}

BOOST_FIXTURE_TEST_CASE(a_pool_mode_change_after_noncruncher_mode_survives_a_restart, ResearcherModeChangeFixture)
{
    // What a switch to non-cruncher mode leaves in the read-write settings.
    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::NONCRUNCHER, std::string()));
    BOOST_REQUIRE_EQUAL(Rw("noncruncher"), "1");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::POOL, std::string()));
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());

    // Model a restart started the same way: forced values do not survive one,
    // and the read-write settings come from the file.
    gArgs.ClearForcedArg("-investor");
    gArgs.ClearForcedArg("-email");
    gArgs.ClearForcedArg("-noncruncher");
    BOOST_REQUIRE(gArgs.ReadSettingsFile());

    BOOST_CHECK_EQUAL(Rw("noncruncher"), "0");
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());
}

BOOST_FIXTURE_TEST_CASE(a_pool_mode_change_after_solo_mode_survives_a_restart, ResearcherModeChangeFixture)
{
    // What a switch to solo mode leaves in the read-write settings.
    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));
    BOOST_REQUIRE_EQUAL(Rw("email"), m_email);

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::POOL, std::string()));
    BOOST_CHECK(GRC::Researcher::Email().empty());

    // Model a restart, as in the case above.
    gArgs.ClearForcedArg("-investor");
    gArgs.ClearForcedArg("-email");
    gArgs.ClearForcedArg("-noncruncher");
    BOOST_REQUIRE(gArgs.ReadSettingsFile());

    BOOST_CHECK_EQUAL(Rw("email"), "");
    BOOST_CHECK(GRC::Researcher::Email().empty());
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());
}

BOOST_FIXTURE_TEST_CASE(a_pool_mode_change_outranks_a_config_file_email, ResearcherModeChangeFixture)
{
    // A pool mode change stores an empty email rather than erasing the key:
    // erased, a config-file email would apply again after a restart.
    SetConfigFileValue("email", m_email);
    // The fixture forces an empty email, which would outrank the config file.
    gArgs.ClearForcedArg("-email");
    BOOST_REQUIRE_EQUAL(Rw("email"), "<absent>");
    BOOST_REQUIRE_EQUAL(GRC::Researcher::Email(), m_email);

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::POOL, std::string()));
    BOOST_CHECK(GRC::Researcher::Email().empty());

    // Model a restart, as in the cases above.
    gArgs.ClearForcedArg("-investor");
    gArgs.ClearForcedArg("-email");
    gArgs.ClearForcedArg("-noncruncher");
    BOOST_REQUIRE(gArgs.ReadSettingsFile());

    BOOST_CHECK_EQUAL(Rw("email"), "");
    BOOST_CHECK(GRC::Researcher::Email().empty());
}

BOOST_FIXTURE_TEST_CASE(a_mode_change_keeps_a_changesettings_override_of_a_config_file_investor_flag, ResearcherModeChangeFixture)
{
    // Guards the in-session override that already works against a change that
    // clears the forced value without also storing "0".
    SetConfigFileValue("investor", "1");
    // What changesettings investor=0 leaves behind: the value stored in the
    // read-write settings and forced into the running args.
    BOOST_REQUIRE(updateRwSetting("investor", util::SettingsValue{"0"}));
    grc_test::ForcedArgGuard forced_investor("investor", "0");
    BOOST_REQUIRE(!GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE(GRC::Researcher::Email().empty());

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));

    BOOST_CHECK_EQUAL(GRC::Researcher::Email(), m_email);
    BOOST_CHECK(!GRC::Researcher::ConfiguredForNoncruncherMode());
}

//!
//! \brief A changesettings that lands inside a mode change, after its settings
//! write, must keep the value it stored, in the read-write settings and in the
//! running args alike. The listener runs inside the mode change's
//! RwSettingsUpdated emission, which is the point where another writer could
//! get in: it stores the key as changesettings does, applied to the running
//! args in the same step. The mode change must not touch the key after that.
//!
BOOST_FIXTURE_TEST_CASE(a_changesettings_email_during_a_mode_change_keeps_its_value, ResearcherModeChangeFixture)
{
    const std::string other{"other@example.com"};
    bool stored = false;
    boost::signals2::scoped_connection conn{uiInterface.RwSettingsUpdated_connect([&] {
        if (stored) return; // the listener's own write emits again
        stored = true;
        BOOST_CHECK(updateRwSetting("email", util::SettingsValue{other}, /*apply_to_running_args=*/true));
    })};

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));
    conn.disconnect();

    BOOST_REQUIRE(stored);
    BOOST_CHECK_EQUAL(Rw("email"), other);
    BOOST_CHECK_EQUAL(Forced("email"), other);
    BOOST_CHECK_EQUAL(GRC::Researcher::Email(), other);
}

//! The same for the legacy investor flag, whose forced value the mode change clears.
BOOST_FIXTURE_TEST_CASE(a_changesettings_investor_during_a_mode_change_keeps_its_value, ResearcherModeChangeFixture)
{
    bool stored = false;
    boost::signals2::scoped_connection conn{uiInterface.RwSettingsUpdated_connect([&] {
        if (stored) return; // the listener's own write emits again
        stored = true;
        BOOST_CHECK(updateRwSetting("investor", util::SettingsValue{"1"}, /*apply_to_running_args=*/true));
    })};

    BOOST_REQUIRE(GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));
    conn.disconnect();

    BOOST_REQUIRE(stored);
    BOOST_CHECK_EQUAL(Rw("investor"), "1");
    BOOST_CHECK_EQUAL(Forced("investor"), "1");
    BOOST_CHECK(GRC::Researcher::ConfiguredForNoncruncherMode());
}

BOOST_FIXTURE_TEST_CASE(a_failed_mode_change_leaves_a_config_investor_flag_in_force, ResearcherModeChangeFixture)
{
    // A failed settings write restores the read-write settings, including the
    // investor "0" a mode change now writes, so a config-file investor=1 stays
    // in force and no investor value is left forced.
    SetConfigFileValue("investor", "1");
    BOOST_REQUIRE_EQUAL(Rw("investor"), "<absent>");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());

    BOOST_REQUIRE(!fs::exists(m_datadir / "missing_subdir"));
    {
        // No directory of that name exists under the data directory, so the
        // settings write cannot open its temporary file and fails without throwing.
        grc_test::ForcedArgGuard broken_settings_path("settings", "missing_subdir/gridcoinsettings.json");

        BOOST_CHECK(!GRC::Researcher::Get()->ChangeMode(GRC::ResearcherMode::SOLO, m_email));
        BOOST_CHECK_EQUAL(Rw("investor"), "<absent>");
        BOOST_CHECK(GRC::Researcher::ConfiguredForNoncruncherMode());

        BOOST_CHECK_EQUAL(Forced("investor"), "<absent>");
    }
}

//!
//! \brief The mode-change setup as a node reads it at startup: nothing is forced
//! for -email or -noncruncher, so the values a case puts in the config file or
//! in the settings file are the ones in effect.
//!
struct ResearcherStartupFixture : ResearcherModeChangeFixture
{
    ResearcherStartupFixture()
    {
        gArgs.ClearForcedArg("-email");
        gArgs.ClearForcedArg("-noncruncher");
    }
};

BOOST_FIXTURE_TEST_CASE(a_config_file_noncruncher_that_switches_off_an_email_is_reported, ResearcherStartupFixture)
{
    SetConfigFileValue("noncruncher", "1");
    SetConfigFileValue("email", m_email);

    // The node is a non-cruncher and does not use the email.
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE(GRC::Researcher::Email().empty());
    BOOST_REQUIRE_EQUAL(gArgs.GetArg("-email", ""), m_email);

    BOOST_CHECK(GRC::Researcher::NoncruncherSwitchesOffAnEmail());
}

BOOST_FIXTURE_TEST_CASE(a_noncruncher_with_no_email_to_switch_off_is_not_reported, ResearcherStartupFixture)
{
    // Nothing set.
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());

    // An email alone is a researcher.
    SetConfigFileValue("email", m_email);
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());

    // An email with noncruncher=0 is a researcher too.
    SetConfigFileValue("noncruncher", "0");
    BOOST_REQUIRE(!GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());

    // noncruncher alone has no email to switch off.
    SetConfigFileValue("noncruncher", "1");
    SetConfigFileValue("email", "");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());

    // An email value that itself asks for non-cruncher mode did so before
    // -noncruncher was read from the config file.
    for (const std::string email : {"investor", "noncruncher", "NonCruncher"}) {
        SetConfigFileValue("email", email);
        BOOST_CHECK_MESSAGE(!GRC::Researcher::NoncruncherSwitchesOffAnEmail(), email);
    }

    // So did the legacy investor flag.
    SetConfigFileValue("email", m_email);
    BOOST_REQUIRE(GRC::Researcher::NoncruncherSwitchesOffAnEmail());
    SetConfigFileValue("investor", "1");
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());
}

BOOST_FIXTURE_TEST_CASE(a_noncruncher_mode_held_in_the_settings_file_is_not_reported, ResearcherStartupFixture)
{
    // What a switch to non-cruncher mode in the researcher wizard, or a
    // changesettings noncruncher=1, leaves for the next start, with an email
    // still in the config file. The settings file was read by its key all along.
    SetConfigFileValue("email", m_email);
    BOOST_REQUIRE(updateRwSetting("noncruncher", util::SettingsValue{"1"}, /*apply_to_running_args=*/false));
    BOOST_REQUIRE_EQUAL(Forced("noncruncher"), "<absent>");
    BOOST_REQUIRE(GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_REQUIRE_EQUAL(gArgs.GetArg("-email", ""), m_email);

    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());

    // The same with the line in the config file as well.
    SetConfigFileValue("noncruncher", "1");
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());

    // A settings file that holds noncruncher=0 outranks the config file line,
    // and the node is a researcher.
    BOOST_REQUIRE(updateRwSetting("noncruncher", util::SettingsValue{"0"}, /*apply_to_running_args=*/false));
    BOOST_REQUIRE(!GRC::Researcher::ConfiguredForNoncruncherMode());
    BOOST_CHECK(!GRC::Researcher::NoncruncherSwitchesOffAnEmail());
}

BOOST_AUTO_TEST_CASE(it_provides_access_to_a_global_researcher_singleton)
{
    GRC::ResearcherPtr researcher(GRC::Researcher::Get());

    BOOST_CHECK(researcher->Id() == GRC::MiningId::ForNoncruncher());
}

BOOST_AUTO_TEST_CASE(it_determines_whether_a_wallet_is_eligible_for_rewards)
{
    GRC::Researcher researcher;

    BOOST_CHECK(researcher.Eligible() == false);
    BOOST_CHECK(researcher.IsNoncruncher() == true);

    // A zero-value CPID is technically a valid CPID:
    researcher = GRC::Researcher(GRC::Cpid(), GRC::MiningProjectMap());

    AddTestBeacon(GRC::Cpid());

    BOOST_CHECK(researcher.Eligible() == true);
    BOOST_CHECK(researcher.IsNoncruncher() == false);

    // Clean up:
    RemoveTestBeacon(GRC::Cpid());
}

BOOST_AUTO_TEST_CASE(it_reports_ineligible_when_beacon_missing_or_expired)
{
    GRC::Researcher researcher{GRC::Cpid(), GRC::MiningProjectMap()};

    BOOST_CHECK(researcher.Eligible() == false);

    AddExpiredTestBeacon(GRC::Cpid());

    BOOST_CHECK(researcher.Eligible() == false);

    RemoveTestBeacon(GRC::Cpid());
    AddTestBeacon(GRC::Cpid());

    BOOST_CHECK(researcher.Eligible() == true);

    // Clean up:
    RemoveTestBeacon(GRC::Cpid());
}

BOOST_AUTO_TEST_CASE(it_provides_an_overall_status_of_the_researcher_context)
{
    GRC::Researcher researcher;

    BOOST_CHECK(researcher.Status() == GRC::ResearcherStatus::NONCRUNCHER);

    GRC::MiningProjectMap projects;
    projects.Set(GRC::MiningProject("ineligible", GRC::Cpid(), "team name",
                                    "url", 0.0));

    researcher = GRC::Researcher(GRC::MiningId::ForNoncruncher(), projects);

    // Has projects but none eligible (noncruncher):
    BOOST_CHECK(researcher.Status() == GRC::ResearcherStatus::NO_PROJECTS);

    researcher = GRC::Researcher(GRC::Cpid(), projects);

    // Has eligible projects but no beacon:
    BOOST_CHECK(researcher.Status() == GRC::ResearcherStatus::NO_BEACON);

    AddTestBeacon(GRC::Cpid());

    BOOST_CHECK(researcher.Status() == GRC::ResearcherStatus::ACTIVE);

    // Clean up:
    RemoveTestBeacon(GRC::Cpid());
}

BOOST_AUTO_TEST_CASE(it_parses_project_xml_to_a_global_researcher_singleton)
{
    // Reset registry to go back to default values, including team requirement
    // and default team whitelist requirement.
    GRC::GetProtocolRegistry().Reset();

    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/1</master_url>
          <project_name>Project Name 1</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>1.1</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/2</master_url>
          <project_name>Project Name 2</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>YYYYYYYYYYYYYYYYYYYYYYYYYYYYYYYY</cross_project_id>
          <user_expavg_credit>2.2</user_expavg_credit>
          <external_cpid>8edc235ddcecf9c416a5f9417d56f4fd</external_cpid>
        </project>
        )XML",
    }));

    GRC::Cpid cpid_1 = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");
    GRC::Cpid cpid_2 = GRC::Cpid::Parse("8edc235ddcecf9c416a5f9417d56f4fd");

    // Primary CPID is selected from the last valid CPID loaded:
    BOOST_CHECK(GRC::Researcher::Get()->Id() == cpid_2);

    const GRC::MiningProjectMap& projects = GRC::Researcher::Get()->Projects();
    BOOST_CHECK(projects.size() == 2);

    if (const GRC::ProjectOption project1 = projects.Try("project name 1")) {
        BOOST_CHECK(project1->m_name == "project name 1");
        BOOST_CHECK(project1->m_cpid == cpid_1);
        BOOST_CHECK(project1->m_team == "gridcoin");
        BOOST_CHECK(project1->m_url == "https://example.com/1");
        BOOST_CHECK(project1->m_rac == 1.1);
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project name 2")) {
        BOOST_CHECK(project2->m_name == "project name 2");
        BOOST_CHECK(project2->m_cpid == cpid_2);
        BOOST_CHECK(project2->m_team == "gridcoin");
        BOOST_CHECK(project2->m_url == "https://example.com/2");
        BOOST_CHECK(project2->m_rac == 2.2);
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_looks_up_loaded_boinc_projects_by_name)
{
    // Simulate a protocol control directive that disables the team requirement:
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "false", 1, true);

    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Name</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>1.1</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");

    const GRC::ProjectOption project = GRC::Researcher::Get()->Project("name");

    if (project) {
        BOOST_CHECK(project->m_name == "name");
        BOOST_CHECK(project->m_cpid == cpid);
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_url == "https://example.com/");
        BOOST_CHECK(project->m_rac == 1.1);
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_resets_to_noncruncher_mode_when_parsing_no_projects)
{
    GRC::Researcher::Reload(GRC::MiningProjectMap());

    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());
    BOOST_CHECK(GRC::Researcher::Get()->Projects().empty() == true);
}

BOOST_FIXTURE_TEST_CASE(it_tags_invalid_projects_with_errors_when_parsing_xml, PoolRegistryTestFixture)
{
    // Simulate a protocol control directive that enables the team requirement. Resetting
    // the protocol registry defaults the team whitelist to just Gridcoin.
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 1, true);

    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        // Required team mismatch:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 1</project_name>
          <team_name>Not Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>1.1</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        // <team_name> element missing:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 2</project_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>2.2</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        // Malformed external CPID:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 3</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>3.3</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>invalid</external_cpid>
        </project>
        )XML",
        // <external_cpid> element missing:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 4</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>4.4</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
        </project>
        )XML",
        // Mismatched external CPID to internal CPID/email address:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 5</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>5.5</user_expavg_credit>
          <cross_project_id>invalid</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        // <cross_project_id> element missing:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 6</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>6.6</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        // Pool CPID:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 7</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>7.7</user_expavg_credit>
          <external_cpid>7d0d73fe026d66fd4ab8d5d8da32a611</external_cpid>
        </project>
        )XML",
        // Pool Username (for projects missing <external_cpid>):
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 8</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>8.8</user_expavg_credit>
          <external_cpid></external_cpid>
          <user_name>grcpool.com</user_name>
        </project>
        )XML",
        // Malformed RAC:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 9</project_name>
          <team_name>Not Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>FOO</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");

    // No valid projects loaded; mining ID should remain noncruncher:
    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());

    const GRC::MiningProjectMap& projects = GRC::Researcher::Get()->Projects();
    BOOST_CHECK(projects.size() == 9);

    if (const GRC::ProjectOption project1 = projects.Try("project name 1")) {
        BOOST_CHECK(project1->m_name == "project name 1");
        BOOST_CHECK(project1->m_cpid == cpid);
        BOOST_CHECK(project1->m_team == "not gridcoin");
        BOOST_CHECK(project1->m_rac == 1.1);
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project1->Eligible() == false);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project name 2")) {
        BOOST_CHECK(project2->m_name == "project name 2");
        BOOST_CHECK(project2->m_cpid == cpid);
        BOOST_CHECK(project2->m_team.empty() == true);
        BOOST_CHECK(project2->m_rac == 2.2);
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project2->Eligible() == false);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project3 = projects.Try("project name 3")) {
        BOOST_CHECK(project3->m_name == "project name 3");
        BOOST_CHECK(project3->m_cpid == GRC::Cpid());
        BOOST_CHECK(project3->m_team == "gridcoin");
        BOOST_CHECK(project3->m_rac == 3.3);
        BOOST_CHECK(project3->m_error == GRC::MiningProject::Error::MALFORMED_CPID);
        BOOST_CHECK(project3->Eligible() == false);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project4 = projects.Try("project name 4")) {
        BOOST_CHECK(project4->m_name == "project name 4");
        BOOST_CHECK(project4->m_cpid == GRC::Cpid());
        BOOST_CHECK(project4->m_team == "gridcoin");
        BOOST_CHECK(project4->m_rac == 4.4);
        BOOST_CHECK(project4->m_error == GRC::MiningProject::Error::MALFORMED_CPID);
        BOOST_CHECK(project4->Eligible() == false);
    } else {
        BOOST_FAIL("Project 4 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project5 = projects.Try("project name 5")) {
        BOOST_CHECK(project5->m_name == "project name 5");
        BOOST_CHECK(project5->m_cpid == cpid);
        BOOST_CHECK(project5->m_team == "gridcoin");
        BOOST_CHECK(project5->m_rac == 5.5);
        BOOST_CHECK(project5->m_error == GRC::MiningProject::Error::MISMATCHED_CPID);
        BOOST_CHECK(project5->Eligible() == false);
    } else {
        BOOST_FAIL("Project 5 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project6 = projects.Try("project name 6")) {
        BOOST_CHECK(project6->m_name == "project name 6");
        BOOST_CHECK(project6->m_cpid == cpid);
        BOOST_CHECK(project6->m_team == "gridcoin");
        BOOST_CHECK(project6->m_rac == 6.6);
        BOOST_CHECK(project6->m_error == GRC::MiningProject::Error::MISMATCHED_CPID);
        BOOST_CHECK(project6->Eligible() == false);
    } else {
        BOOST_FAIL("Project 6 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project7 = projects.Try("project name 7")) {
        BOOST_CHECK(project7->m_name == "project name 7");
        BOOST_CHECK(project7->m_rac == 7.7);
        BOOST_CHECK(project7->m_error == GRC::MiningProject::Error::POOL);
        BOOST_CHECK(project7->Eligible() == false);
    } else {
        BOOST_FAIL("Project 7 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project8 = projects.Try("project name 8")) {
        BOOST_CHECK(project8->m_name == "project name 8");
        BOOST_CHECK(project8->m_cpid.IsZero() == true);
        BOOST_CHECK(project8->m_rac == 8.8);
        BOOST_CHECK(project8->m_error == GRC::MiningProject::Error::POOL);
        BOOST_CHECK(project8->Eligible() == false);
    } else {
        BOOST_FAIL("Project 8 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project9 = projects.Try("project name 9")) {
        BOOST_CHECK(project9->m_name == "project name 9");
        BOOST_CHECK(project9->m_cpid == cpid);
        BOOST_CHECK(project9->m_team == "not gridcoin");
        BOOST_CHECK(project9->m_rac == 0.0);
        BOOST_CHECK(project9->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project9->Eligible() == false);
    } else {
        BOOST_FAIL("Project 9 does not exist in the mining project map.");
    }

    // HasRAC should be false.
    BOOST_CHECK(!GRC::Researcher::Get()->HasRAC());

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_skips_loading_project_xml_with_empty_project_names)
{
    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        // Empty <project_name> element:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name></project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        // Missing <project_name> element:
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    // No valid projects loaded; mining ID should remain noncruncher:
    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());
    BOOST_CHECK(GRC::Researcher::Get()->Projects().empty() == true);

    // Clean up:
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_skips_the_team_requirement_when_set_by_protocol)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "false", 1, true);

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 1</project_name>
          <team_name>! Not Gridcoin !</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <user_expavg_credit>1.1</user_expavg_credit>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");

    // Primary CPID is selected from the last valid CPID loaded:
    BOOST_CHECK(GRC::Researcher::Get()->Id() == cpid);

    const GRC::MiningProjectMap& projects = GRC::Researcher::Get()->Projects();
    BOOST_CHECK(projects.size() == 1);

    if (const GRC::ProjectOption project1 = projects.Try("project name 1")) {
        BOOST_CHECK(project1->m_name == "project name 1");
        BOOST_CHECK(project1->m_cpid == cpid);
        BOOST_CHECK(project1->m_team == "! not gridcoin !");
        BOOST_CHECK(project1->m_rac == 1.1);
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    // HasRAC should be true.
    BOOST_CHECK(GRC::Researcher::Get()->HasRAC());

    // Clean up:
    gArgs.ForceSetArg("email", "");
    //DeleteCache(Section::PROTOCOL, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_applies_the_team_whitelist_when_set_by_the_protocol)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 1, true);
    AddProtocolEntry(2, "TEAM_WHITELIST", "team 1|Team 2", 1, false);

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 1</project_name>
          <team_name>! Not Gridcoin !</team_name>
          <user_expavg_credit>1.1</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 2</project_name>
          <team_name>Team 1</team_name>
          <user_expavg_credit>0</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 3</project_name>
          <team_name>Team 2</team_name>
          <user_expavg_credit>0</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");

    // Primary CPID is selected from the last valid CPID loaded:
    BOOST_CHECK(GRC::Researcher::Get()->Id() == cpid);

    const GRC::MiningProjectMap& projects = GRC::Researcher::Get()->Projects();
    BOOST_CHECK(projects.size() == 3);

    if (const GRC::ProjectOption project1 = projects.Try("project name 1")) {
        BOOST_CHECK(project1->m_name == "project name 1");
        BOOST_CHECK(project1->m_cpid == cpid);
        BOOST_CHECK(project1->m_team == "! not gridcoin !");
        BOOST_CHECK(project1->m_rac == 1.1);
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project1->Eligible() == false);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project name 2")) {
        BOOST_CHECK(project2->m_name == "project name 2");
        BOOST_CHECK(project2->m_cpid == cpid);
        BOOST_CHECK(project2->m_team == "team 1");
        BOOST_CHECK(project2->m_rac == 0);
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project3 = projects.Try("project name 3")) {
        BOOST_CHECK(project3->m_name == "project name 3");
        BOOST_CHECK(project3->m_cpid == cpid);
        BOOST_CHECK(project3->m_team == "team 2");
        BOOST_CHECK(project3->m_rac == 0);
        BOOST_CHECK(project3->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project3->Eligible() == true);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // HasRAC should be false, because the only eligible projects have zero RAC.
    BOOST_CHECK(!GRC::Researcher::Get()->HasRAC());

    // Clean up:
    gArgs.ForceSetArg("email", "");
    //DeleteCache(Section::PROTOCOL, "TEAM_WHITELIST");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_falls_back_to_the_gridcoin_team_when_the_team_whitelist_is_deleted)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // The registry keeps a deleted entry's last value. The team whitelist must not use it.
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 1, true);
    AddProtocolEntry(2, "TEAM_WHITELIST", "team 1|Team 2", 1, false);
    DeleteProtocolEntry("TEAM_WHITELIST", "team 1|Team 2", 2);

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 1</project_name>
          <team_name>Gridcoin</team_name>
          <user_expavg_credit>1.1</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Project Name 2</project_name>
          <team_name>Team 1</team_name>
          <user_expavg_credit>0</user_expavg_credit>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    const GRC::MiningProjectMap& projects = GRC::Researcher::Get()->Projects();
    BOOST_CHECK(projects.size() == 2);

    if (const GRC::ProjectOption project1 = projects.Try("project name 1")) {
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("project name 2")) {
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project2->Eligible() == false);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_applies_the_team_requirement_dynamically)
{
    // Simulate a protocol control directive that enables the team requirement:
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 1, true);

    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>name</project_name>
          <team_name>! Not Gridcoin !</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    BOOST_CHECK(GRC::Researcher::Get()->IsNoncruncher() == true);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("name")) {
        BOOST_CHECK(project->m_team == "! not gridcoin !");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Simulate a protocol control directive that disables the team requirement:
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "false", 2, false);

    // Rescan in-memory projects for previously-ineligible teams:
    GRC::Researcher::MarkDirty();
    GRC::Researcher::Refresh();

    BOOST_CHECK(GRC::Researcher::Get()->IsNoncruncher() == false);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("name")) {
        BOOST_CHECK(project->m_team == "! not gridcoin !");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Simulate a protocol control directive that enables the team requirement:
    AddProtocolEntry(2, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 3, false);

    // Rescan in-memory projects for previously-eligible teams:
    GRC::Researcher::MarkDirty();
    GRC::Researcher::Refresh();

    BOOST_CHECK(GRC::Researcher::Get()->IsNoncruncher() == true);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("name")) {
        BOOST_CHECK(project->m_team == "! not gridcoin !");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    //DeleteCache(Section::PROTOCOL, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

namespace {
//! Reloads the researcher with one project whose team is in no whitelist and checks whether the team requirement made
//! that project ineligible.
void CheckTeamRequirement(const bool required)
{
    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>name</project_name>
          <team_name>! Not Gridcoin !</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    BOOST_CHECK_EQUAL(GRC::Researcher::Get()->IsNoncruncher(), required);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("name")) {
        BOOST_CHECK(project->m_error == (required ? GRC::MiningProject::Error::INVALID_TEAM
                                                  : GRC::MiningProject::Error::NONE));
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }
}
} // anonymous namespace

BOOST_AUTO_TEST_CASE(it_reads_the_team_requirement_as_the_scraper_does)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // The value is parsed as the scraper parses it: true or 1 turns the team requirement on, and false or 0 turns it
    // off. From block version 15 a contract cannot add any other value. An older one is passed over, and with no
    // entry before it, as here, the requirement is off.
    const std::vector<std::pair<std::string, bool>> cases {
        {"true", true}, {"1", true}, {"false", false}, {"0", false},
        {"TRUE", false}, {"yes", false}, {"", false}, {" true", false}, {"2", false},
    };

    for (const auto& [value, required] : cases) {
        BOOST_TEST_CONTEXT("REQUIRE_TEAM_WHITELIST_MEMBERSHIP = \"" << value << "\"") {
            AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", value, 1, true);
            CheckTeamRequirement(required);
        }
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_skips_the_team_requirement_without_its_protocol_entry)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // Without a REQUIRE_TEAM_WHITELIST_MEMBERSHIP entry the requirement is off, as the scraper's built-in default is,
    // even when a team whitelist exists.
    AddProtocolEntry(2, "TEAM_WHITELIST", "team 1|Team 2", 1, true);
    CheckTeamRequirement(false);

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_skips_the_team_requirement_when_its_protocol_entry_is_deleted)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    AddProtocolEntry(2, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 1, true);
    CheckTeamRequirement(true);

    // The registry keeps a deleted entry's last value. The team requirement must not use it.
    DeleteProtocolEntry("REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 2);
    CheckTeamRequirement(false);

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_passes_over_a_team_requirement_value_that_does_not_parse_as_the_scraper_does)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // An entry added before block version 15 can hold a value that does not parse. The scraper passes over it to the
    // newest entry before it that parses, and stops at a deletion or at the start of the history. The researcher must
    // reach the same entry, or the wallet could use a CPID whose statistics the scraper leaves out.
    const std::string key = "REQUIRE_TEAM_WHITELIST_MEMBERSHIP";

    BOOST_TEST_CONTEXT("true") {
        AddProtocolEntry(2, key, "true", 1, true);
        CheckTeamRequirement(true);
    }
    BOOST_TEST_CONTEXT("true, then yes") {
        AddProtocolEntry(2, key, "yes", 2);
        CheckTeamRequirement(true);
    }
    BOOST_TEST_CONTEXT("true, yes, then 0") {
        AddProtocolEntry(2, key, "0", 3);
        CheckTeamRequirement(false);
    }
    BOOST_TEST_CONTEXT("true, yes, 0, then TRUE") {
        AddProtocolEntry(2, key, "TRUE", 4);
        CheckTeamRequirement(false);
    }
    BOOST_TEST_CONTEXT("true, yes, 0, TRUE, then 1") {
        AddProtocolEntry(2, key, "1", 5);
        CheckTeamRequirement(true);
    }
    BOOST_TEST_CONTEXT("true, yes, 0, TRUE, 1, deleted") {
        DeleteProtocolEntry(key, "1", 6);
        CheckTeamRequirement(false);
    }
    BOOST_TEST_CONTEXT("true, yes, 0, TRUE, 1, deleted, then yes") {
        AddProtocolEntry(2, key, "yes", 7);
        CheckTeamRequirement(false);
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_applies_the_team_whitelist_dynamically)
{
    // Simulate a protocol control directive that enables the team requirement. Resetting
    // the protocol registry defaults the team whitelist to just Gridcoin.
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 1, true);

    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>p1</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>p2</project_name>
          <team_name>Team 1</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>p3</project_name>
          <team_name>Team 2</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p1")) {
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p2")) {
        BOOST_CHECK(project->m_team == "team 1");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p3")) {
        BOOST_CHECK(project->m_team == "team 2");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // Simulate a protocol control directive that changes the team whitelist from the default.
    AddProtocolEntry(1, "TEAM_WHITELIST", "Team 1|Team 2", 2, false);

    // Rescan in-memory projects for previously-ineligible teams:
    GRC::Researcher::MarkDirty();
    GRC::Researcher::Refresh();

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p1")) {
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p2")) {
        BOOST_CHECK(project->m_team == "team 1");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p3")) {
        BOOST_CHECK(project->m_team == "team 2");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // Simulate a protocol control directive that disables the team whitelist:
    AddProtocolEntry(2, "TEAM_WHITELIST", "", 3, false);

    // Rescan in-memory projects for previously-eligible teams:
    GRC::Researcher::MarkDirty();
    GRC::Researcher::Refresh();

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p1")) {
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p2")) {
        BOOST_CHECK(project->m_team == "team 1");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p3")) {
        BOOST_CHECK(project->m_team == "team 2");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    //DeleteCache(Section::PROTOCOL, "TEAM_WHITELIST");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_AUTO_TEST_CASE(it_ignores_the_team_whitelist_without_the_team_requirement)
{
    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // Simulate a protocol control directive that disables the team requirement:
    AddProtocolEntry(1, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "false", 1, true);

    AddTestBeacon(GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294"));

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>p1</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    BOOST_CHECK(GRC::Researcher::Get()->Eligible() == true);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p1")) {
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Simulate a protocol control directive that enables the team whitelist:
    AddProtocolEntry(2, "TEAM_WHITELIST", "Team 1|Team 2", 2, false);

    // Rescan in-memory projects for previously-eligible teams:
    GRC::Researcher::MarkDirty();
    GRC::Researcher::Refresh();

    BOOST_CHECK(GRC::Researcher::Get()->Eligible() == true);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p1")) {
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project->Eligible() == true);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Simulate a protocol control directive that enables the team requirement
    // (and thus, the whitelist):
    AddProtocolEntry(2, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 3, false);

    // Rescan in-memory projects for previously-eligible teams:
    GRC::Researcher::MarkDirty();
    GRC::Researcher::Refresh();

    BOOST_CHECK(GRC::Researcher::Get()->Eligible() == false);

    if (const GRC::ProjectOption project = GRC::Researcher::Get()->Project("p1")) {
        BOOST_CHECK(project->m_team == "gridcoin");
        BOOST_CHECK(project->m_error == GRC::MiningProject::Error::INVALID_TEAM);
        BOOST_CHECK(project->Eligible() == false);
    } else {
        BOOST_FAIL("Project does not exist in the mining project map.");
    }

    // Clean up:
    gArgs.ForceSetArg("email", "");
    //DeleteCache(Section::PROTOCOL, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP");
    //DeleteCache(Section::PROTOCOL, "TEAM_WHITELIST");
    RemoveTestBeacon(GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294"));
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

// Note: the precondition skips this test case when the test harness cannot
// resolve the client_state.xml stub.
void it_parses_project_xml_from_a_client_state_xml_file()
{
    // This test case reads a client_state.xml stub file in test/data/ and loads
    // the projects and CPIDs into the global researcher context.

    // External CPIDs generated with this email address:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // Set the directory from which the wallet will open the client_state.xml.
    // We point it at our test stub:
    gArgs.ForceSetArg("boincdatadir", ResolveStubDir().string() + "/");

    // Read the stub and load projects and CPIDs into the researcher context:
    GRC::Researcher::Reload();

    GRC::Cpid cpid_1 = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");
    GRC::Cpid cpid_2 = GRC::Cpid::Parse("8edc235ddcecf9c416a5f9417d56f4fd");

    // Primary CPID is selected from the last valid CPID loaded:
    BOOST_CHECK(GRC::Researcher::Get()->Id() == cpid_2);

    const GRC::MiningProjectMap& projects = GRC::Researcher::Get()->Projects();

    // The stub contains 4 projects. One invalid project omits the project name
    // so the wallet skips it:
    BOOST_CHECK(projects.size() == 3);

    if (const GRC::ProjectOption project1 = projects.Try("valid project 1")) {
        BOOST_CHECK(project1->m_name == "valid project 1");
        BOOST_CHECK(project1->m_cpid == cpid_1);
        BOOST_CHECK(project1->m_team == "gridcoin");
        BOOST_CHECK(project1->m_rac == 1.1);
        BOOST_CHECK(project1->m_url == "https://project1.example.com/boinc/");
        BOOST_CHECK(project1->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project1->Eligible() == true);
    } else {
        BOOST_FAIL("Project 1 does not exist in the mining project map.");
    }

    if (const GRC::ProjectOption project2 = projects.Try("valid project 2")) {
        BOOST_CHECK(project2->m_name == "valid project 2");
        BOOST_CHECK(project2->m_cpid == cpid_2);
        BOOST_CHECK(project2->m_team == "gridcoin");
        BOOST_CHECK(project2->m_rac == 2.2);
        BOOST_CHECK(project2->m_url == "https://project2.example.com/boinc/");
        BOOST_CHECK(project2->m_error == GRC::MiningProject::Error::NONE);
        BOOST_CHECK(project2->Eligible() == true);
    } else {
        BOOST_FAIL("Project 2 does not exist in the mining project map.");
    }

    // The client_state.xml stub contains an invalid project for this test:
    if (const GRC::ProjectOption project3 = projects.Try("invalid project 3")) {
        BOOST_CHECK(project3->m_name == "invalid project 3");
        BOOST_CHECK(project3->m_cpid == cpid_2);
        BOOST_CHECK(project3->m_team == "gridcoin");
        BOOST_CHECK(project3->m_rac == 3.3);
        BOOST_CHECK(project3->m_url == "https://project3.example.com/boinc/");
        BOOST_CHECK(project3->m_error == GRC::MiningProject::Error::MISMATCHED_CPID);
        BOOST_CHECK(project3->Eligible() == false);
    } else {
        BOOST_FAIL("Project 3 does not exist in the mining project map.");
    }

    // HasRAC should be true.
    BOOST_CHECK(GRC::Researcher::Get()->HasRAC());

    // Clean up:
    gArgs.ForceSetArg("email", "");
    gArgs.ForceSetArg("boincdatadir", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

// Note: the precondition skips this test case when the test harness cannot
// resolve the client_state.xml stub.
void it_resets_to_noncruncher_mode_when_explicitly_configured()
{
    gArgs.ForceSetArg("noncruncher", "1");

    // For a valid test, set the email address because it will also pass falsely
    // if this is absent:
    gArgs.ForceSetArg("email", "researcher@example.com");

    // For a valid test, ensure that we can access the client_state.xml stub
    // because it will also pass falsely if this is unset:
    gArgs.ForceSetArg("boincdatadir", ResolveStubDir().string() + "/");

    GRC::Researcher::Reload();

    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());
    BOOST_CHECK(GRC::Researcher::Get()->Projects().empty() == true);

    // Clean up:
    gArgs.ForceSetArg("noncruncher", "0");
    gArgs.ForceSetArg("email", "");
    gArgs.ForceSetArg("boincdatadir", "");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

//!
//! \brief Precondition that skips tests that read a client_state.xml stub from
//! disk if it does not exist.
//!
BOOST_AUTO_TEST_CASE(client_state_stub_exists)
{
    if (fs::exists(ResolveStubDir() / "client_state.xml")) {
        boost::unit_test::framework::master_test_suite().add(BOOST_TEST_CASE(&it_parses_project_xml_from_a_client_state_xml_file));
        boost::unit_test::framework::master_test_suite().add(BOOST_TEST_CASE(&it_resets_to_noncruncher_mode_when_explicitly_configured));
    } else {
        BOOST_TEST_MESSAGE("client_state.xml test stub not found");
    }
}

BOOST_FIXTURE_TEST_CASE(it_resets_to_noncruncher_when_it_only_finds_pool_projects, PoolRegistryTestFixture)
{
    const GRC::Cpid cpid = GRC::Cpid::Parse("f5d8234352e5a5ae3915debba7258294");
    gArgs.ForceSetArg("email", "researcher@example.com");
    AddTestBeacon(cpid);

    // External CPID is a pool CPID:
    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Pool Project</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>7d0d73fe026d66fd4ab8d5d8da32a611</external_cpid>
        </project>
        )XML",
    }));

    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());
    BOOST_CHECK(GRC::Researcher::Get()->Eligible() == false);
    BOOST_CHECK(GRC::Researcher::Get()->Status() == GRC::ResearcherStatus::POOL);

    // If whitelist membership rule is false, then the second project, which is
    // a non-pool CPID should match the original cpid at the top.
    AddProtocolEntry(2, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "false", 1, true);

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>My Project</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>7d0d73fe026d66fd4ab8d5d8da32a611</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Pool Project</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    BOOST_CHECK(GRC::Researcher::Get()->Id() == cpid);
    BOOST_CHECK(GRC::Researcher::Get()->Eligible() == true);
    BOOST_CHECK(GRC::Researcher::Get()->Status() != GRC::ResearcherStatus::POOL);

    // If whitelist membership rule is true and the non-pool project does not match the whitelist,
    // then researcher should be noncruncher status.
    AddProtocolEntry(2, "REQUIRE_TEAM_WHITELIST_MEMBERSHIP", "true", 2, false);
    AddProtocolEntry(2, "TEAM_WHITELIST", "Team 1|Team 2", 3, false);

    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>My Project</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>7d0d73fe026d66fd4ab8d5d8da32a611</external_cpid>
        </project>
        )XML",
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Pool Project</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>f5d8234352e5a5ae3915debba7258294</external_cpid>
        </project>
        )XML",
    }));

    BOOST_CHECK(GRC::Researcher::Get()->Id() == GRC::MiningId::ForNoncruncher());
    BOOST_CHECK(GRC::Researcher::Get()->Eligible() == false);
    BOOST_CHECK(GRC::Researcher::Get()->Status() == GRC::ResearcherStatus::POOL);

    // Clean up:
    gArgs.ForceSetArg("email", "");
    RemoveTestBeacon(cpid);
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

BOOST_FIXTURE_TEST_CASE(it_allows_pool_operators_to_load_pool_cpids, PoolRegistryTestFixture)
{
    gArgs.ForceSetArg("pooloperator", "1");

    // External CPID is a pool CPID:
    GRC::Researcher::Reload(GRC::MiningProjectMap::Parse({
        R"XML(
        <project>
          <master_url>https://example.com/</master_url>
          <project_name>Name</project_name>
          <team_name>Gridcoin</team_name>
          <cross_project_id>XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX</cross_project_id>
          <external_cpid>7d0d73fe026d66fd4ab8d5d8da32a611</external_cpid>
        </project>
        )XML",
    }));

    // We can't completely test that a pool CPID loads, but we can check that
    // the it didn't fail because of the pool CPID:
    //
    BOOST_CHECK(GRC::Researcher::Get()->Status() != GRC::ResearcherStatus::POOL);

    // Clean up:
    gArgs.ForceSetArg("pooloperator", "0");
    GRC::Researcher::Reload(GRC::MiningProjectMap());
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

BOOST_AUTO_TEST_SUITE_END()

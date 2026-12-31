// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chainparams.h"
#include "interfaces/node.h"
#include "rpc/server.h"
#include "sync.h"
#include "test/state_guard.h"
#include "util/system.h"
#include "wallet/diagnose.h"
#include "wallet/wallet.h"

#include <chrono>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <univalue.h>
#include <vector>

#include <boost/test/unit_test.hpp>

extern CWallet* pwalletMain;

BOOST_AUTO_TEST_SUITE(diagnose_tests)

//! A port test site whose name does not resolve is a failed check, not an
//! exception: walletdiagnose and the Diagnostics dialog both call runCheck()
//! with nothing to catch one.
//!
//! No resolver is asked. numeric_host refuses any name that is not an address
//! literal before a lookup starts, so the case is the same offline, on a
//! filtered resolver and on a working one; ".invalid" (RFC 6761) is a second
//! guard. The check does nothing on a mockable chain, so the case selects
//! mainnet itself rather than relying on the network the binary started with,
//! and the guard puts that network back.
BOOST_AUTO_TEST_CASE(an_unresolvable_port_test_site_is_reported_not_thrown)
{
    grc_test::StateGuard guard;
    SelectParams(CBaseChainParams::MAIN);
    BOOST_REQUIRE(!Params().IsMockableChain());

    DiagnoseLib::VerifyTCPPort check("gridcoin-port-test.invalid", boost::asio::ip::resolver_base::numeric_host);

    BOOST_CHECK_NO_THROW(check.runCheck());
    BOOST_CHECK_EQUAL(check.getResults(), DiagnoseLib::Diagnose::WARNING);
    BOOST_CHECK(check.getResultsTip().find("unable to be resolved") != std::string::npos);
}

namespace {

//! Makes the wallet the researcher of one project for the life of the object.
//! However the case ends, the destructor returns the researcher to non-cruncher
//! mode, as other suites leave it, and puts back the diagnostics' mode flags,
//! the time of the last best block and the settings. The beacon registry is
//! empty on entry and on exit.
//!
//! The constructor empties that registry and changes nothing else, so a
//! requirement that fails in a member function still reaches the destructor.
struct ResearcherScope
{
    grc_test::StateGuard m_guard;
    grc_test::RegistryResetFor<GRC::ContractType::BEACON> m_beacons;

    const GRC::Cpid m_cpid{GRC::Cpid::Parse("00010203040506070809101112131415")};
    const bool m_researcher_mode{DiagnoseLib::Diagnose::m_researcher_mode};
    const bool m_has_eligible_projects{DiagnoseLib::Diagnose::m_hasEligibleProjects};
    const bool m_has_pool_projects{DiagnoseLib::Diagnose::m_hasPoolProjects};
    const bool m_noncruncher_mode{DiagnoseLib::Diagnose::m_configured_for_noncruncher_mode};
    const int64_t m_time_best_received{g_nTimeBestReceived.load()};

    //! Load one eligible project with this RAC, and set the mode the checks read.
    void LoadProject(double rac)
    {
        // A check that fails then gives its own tip, not the one for a wallet
        // that has not been in sync since it started.
        g_nTimeBestReceived.store(GetAdjustedTime());

        BOOST_REQUIRE(!gArgs.IsArgSet("-forcecpid"));
        gArgs.ForceSetArg("-noncruncher", "0");

        GRC::MiningProjectMap projects;
        projects.Set(GRC::MiningProject("project", m_cpid, "gridcoin", "https://example.com/", rac));

        {
            LOCK(cs_main);
            GRC::Researcher::Reload(projects);
        }

        DiagnoseLib::Diagnose::setResearcherModel();
        BOOST_REQUIRE(DiagnoseLib::Diagnose::m_hasEligibleProjects);
        BOOST_REQUIRE(DiagnoseLib::Diagnose::m_researcher_mode);
    }

    //! Register a beacon for the CPID and activate it, as a superblock does. One
    //! that is only pending does not satisfy the check.
    void ActivateBeacon()
    {
        const CPubKey public_key(ParseHex("111111111111111111111111111111111111111111111111111111111111111111"));
        const int64_t now = GetAdjustedTime();

        CMutableTransaction mtx;
        mtx.nTime = now;
        const CTransaction tx(mtx);
        const GRC::Contract contract = GRC::MakeContract<GRC::BeaconPayload>(
            GRC::ContractAction::ADD, m_cpid, public_key);

        LOCK(cs_main);
        GRC::BeaconRegistry& beacons = GRC::GetBeaconRegistry();
        beacons.Add({contract, tx, nullptr});
        beacons.ActivatePending({public_key.GetID()}, now, uint256(), -1);
        BOOST_REQUIRE(beacons.ContainsActive(m_cpid));
    }

    ~ResearcherScope()
    {
        gArgs.ForceSetArg("-noncruncher", "1");

        {
            LOCK(cs_main);
            GRC::Researcher::Reload(GRC::MiningProjectMap());
        }

        DiagnoseLib::Diagnose::m_researcher_mode = m_researcher_mode;
        DiagnoseLib::Diagnose::m_hasEligibleProjects = m_has_eligible_projects;
        DiagnoseLib::Diagnose::m_hasPoolProjects = m_has_pool_projects;
        DiagnoseLib::Diagnose::m_configured_for_noncruncher_mode = m_noncruncher_mode;
        g_nTimeBestReceived.store(m_time_best_received);
    }
};

} // anonymous namespace

//! A new solo researcher: RAC, and no beacon yet. Only the RAC check passes, and
//! the tip of the other one is about the beacon. The Diagnostics dialog finds a
//! check's label by its test id, so the case checks the ids too.
BOOST_AUTO_TEST_CASE(a_cpid_with_rac_and_no_beacon_passes_only_the_rac_check)
{
    ResearcherScope scope;
    scope.LoadProject(1.0);
    BOOST_REQUIRE(GRC::Researcher::Get()->HasRAC());

    DiagnoseLib::VerifyCPIDHasRAC has_rac;
    DiagnoseLib::VerifyCPIDIsActive is_active;
    has_rac.runCheck();
    is_active.runCheck();

    BOOST_CHECK_EQUAL(has_rac.getTestName(), DiagnoseLib::Diagnose::VerifyCPIDHasRAC);
    BOOST_CHECK_EQUAL(is_active.getTestName(), DiagnoseLib::Diagnose::VerifyCPIDIsActive);
    BOOST_CHECK_EQUAL(has_rac.getResults(), DiagnoseLib::Diagnose::PASS);
    BOOST_CHECK_EQUAL(is_active.getResults(), DiagnoseLib::Diagnose::FAIL);
    BOOST_CHECK(is_active.getResultsTip().find("advertise and verify your beacon") != std::string::npos);
}

//! The reverse: an active beacon, and no RAC. Only the active check passes, and
//! the tip of the other one is about completing work.
BOOST_AUTO_TEST_CASE(a_cpid_with_a_beacon_and_no_rac_passes_only_the_active_check)
{
    ResearcherScope scope;
    scope.ActivateBeacon();
    scope.LoadProject(0.0);
    BOOST_REQUIRE(!GRC::Researcher::Get()->HasRAC());

    DiagnoseLib::VerifyCPIDHasRAC has_rac;
    DiagnoseLib::VerifyCPIDIsActive is_active;
    has_rac.runCheck();
    is_active.runCheck();

    BOOST_CHECK_EQUAL(has_rac.getTestName(), DiagnoseLib::Diagnose::VerifyCPIDHasRAC);
    BOOST_CHECK_EQUAL(is_active.getTestName(), DiagnoseLib::Diagnose::VerifyCPIDIsActive);
    BOOST_CHECK_EQUAL(is_active.getResults(), DiagnoseLib::Diagnose::PASS);
    BOOST_CHECK_EQUAL(has_rac.getResults(), DiagnoseLib::Diagnose::FAIL);
    BOOST_CHECK(has_rac.getResultsTip().find("completed workunits") != std::string::npos);
}

//! walletdiagnose and the Diagnostics dialog fill a check's text with its
//! arguments through ArgSubstitute(), the way QString::arg() does: each
//! argument replaces every occurrence of the lowest-numbered "%N" marker left.
BOOST_AUTO_TEST_CASE(arg_substitute_fills_markers_the_way_qstring_arg_does)
{
    using DiagnoseLib::ArgSubstitute;

    BOOST_CHECK_EQUAL(ArgSubstitute("Clock skew of %1 seconds", {"5"}), "Clock skew of 5 seconds");
    BOOST_CHECK_EQUAL(ArgSubstitute("%1 and %1", {"x"}), "x and x");

    // The lowest-numbered marker takes the first argument, wherever it is.
    BOOST_CHECK_EQUAL(ArgSubstitute("%2 before %1", {"a", "b"}), "b before a");

    // A marker is its whole number, so %10 is not an occurrence of %1.
    BOOST_CHECK_EQUAL(ArgSubstitute("%1 %10", {"a", "b"}), "a b");

    // Arguments beyond the markers are dropped, and markers beyond the arguments stay.
    BOOST_CHECK_EQUAL(ArgSubstitute("%1", {"a", "b"}), "a");
    BOOST_CHECK_EQUAL(ArgSubstitute("no markers", {"a"}), "no markers");
    BOOST_CHECK_EQUAL(ArgSubstitute("%1 %2", {"a"}), "a %2");
    BOOST_CHECK_EQUAL(ArgSubstitute("%1", {}), "%1");

    // An argument is copied as it is; "$" in it has no meaning.
    BOOST_CHECK_EQUAL(ArgSubstitute("%1", {"$1 $& $$"}), "$1 $& $$");
}

//! walletdiagnose holds cs_main only over its state phase and never holds
//! cs_wallet; the ETTS check takes cs_wallet itself where it needs it. Here
//! another thread holds cs_wallet over the whole call, which still returns.
//!
//! The case runs on regtest, where the clock and port checks return before any
//! network access and the client version check returns before its download,
//! and in investor mode (-noncruncher), where no check takes cs_wallet: the
//! ETTS check returns before its stake estimate. The two NA results at the end
//! confirm that this run took the investor path. The guard puts the network
//! and the arguments back.
BOOST_AUTO_TEST_CASE(walletdiagnose_returns_while_another_thread_holds_cs_wallet)
{
    grc_test::StateGuard guard;
    SelectParams(CBaseChainParams::REGTEST);
    BOOST_REQUIRE(Params().IsMockableChain());
    gArgs.ForceSetArg("-noncruncher", "1");

    std::promise<void> held;
    std::future<void> is_held = held.get_future();
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();

    std::thread holder([&held, released] {
        LOCK(pwalletMain->cs_wallet);
        held.set_value();
        released.wait();
    });
    is_held.wait();

    std::future<UniValue> fut = std::async(std::launch::async, [] {
        return walletdiagnose(UniValue(UniValue::VARR));
    });

    BOOST_CHECK(fut.wait_for(std::chrono::seconds{30}) == std::future_status::ready);

    // The holder lets go whatever the check above found, so a call that waits
    // for cs_wallet ends here instead of hanging the binary.
    release.set_value();
    holder.join();

    const UniValue report = fut.get();
    BOOST_REQUIRE_EQUAL(report["check_etts"]["result"].get_str(), "NA");
    BOOST_REQUIRE_EQUAL(report["verify_cpid_has_rac"]["result"].get_str(), "NA");
}

//! Both callers resolve the researcher mode at the start of their state phase,
//! before any check that reads it, and walletdiagnose does so under its
//! cs_main hold. It runs in the case above's environment, where -noncruncher
//! resolves the mode to false; the case presets it to true, so a researcher
//! check that ran before the mode was resolved would report a result, not NA. While
//! this thread holds cs_main, walletdiagnose neither returns nor writes the
//! mode. Node::runDiagnostics() takes no cs_main, so its leg holds nothing.
//! The legs run one after the other, since the two callers never overlap. The
//! mode is put back at the end.
BOOST_AUTO_TEST_CASE(walletdiagnose_and_run_diagnostics_resolve_the_mode_before_the_state_checks)
{
    grc_test::StateGuard guard;
    SelectParams(CBaseChainParams::REGTEST);
    BOOST_REQUIRE(Params().IsMockableChain());
    gArgs.ForceSetArg("-noncruncher", "1");

    struct RestoreMode {
        const bool saved{DiagnoseLib::Diagnose::m_researcher_mode};
        ~RestoreMode() { DiagnoseLib::Diagnose::m_researcher_mode = saved; }
    } restore_mode;

    // The preset below differs from the mode a run computes here.
    DiagnoseLib::Diagnose::setResearcherModel();
    BOOST_REQUIRE(!DiagnoseLib::Diagnose::m_researcher_mode);

    const std::vector<std::string> researcher_checks{
        "verify_boinc_path", "verify_cpid_valid", "verify_cpid_has_rac", "verify_cpid_is_Active", "check_etts"};

    // walletdiagnose
    DiagnoseLib::Diagnose::m_researcher_mode = true;
    std::future<UniValue> rpc_run;
    {
        LOCK(cs_main);

        rpc_run = std::async(std::launch::async, [] {
            return walletdiagnose(UniValue(UniValue::VARR));
        });

        BOOST_CHECK(rpc_run.wait_for(std::chrono::seconds{2}) == std::future_status::timeout);
        BOOST_CHECK(DiagnoseLib::Diagnose::m_researcher_mode);
    }
    BOOST_CHECK(rpc_run.wait_for(std::chrono::seconds{30}) == std::future_status::ready);
    const UniValue report = rpc_run.get();
    for (const std::string& check : researcher_checks) {
        BOOST_CHECK_MESSAGE(report[check]["result"].get_str() == "NA",
                            "walletdiagnose " << check << ": " << report[check]["result"].get_str());
    }

    // Node::runDiagnostics()
    DiagnoseLib::Diagnose::m_researcher_mode = true;
    const std::unique_ptr<interfaces::Node> node = interfaces::MakeNode();
    std::future<std::vector<interfaces::DiagnosticResult>> node_run = std::async(std::launch::async, [&node] {
        return node->runDiagnostics();
    });
    BOOST_CHECK(node_run.wait_for(std::chrono::seconds{30}) == std::future_status::ready);
    const std::set<int> researcher_ids{
        static_cast<int>(interfaces::DiagnosticTest::VerifyBoincPath),
        static_cast<int>(interfaces::DiagnosticTest::VerifyCPIDValid),
        static_cast<int>(interfaces::DiagnosticTest::VerifyCPIDHasRAC),
        static_cast<int>(interfaces::DiagnosticTest::VerifyCPIDIsActive),
        static_cast<int>(interfaces::DiagnosticTest::CheckETTS)};
    int seen = 0;
    for (const interfaces::DiagnosticResult& result : node_run.get()) {
        if (researcher_ids.count(result.test_id) == 0) continue;
        ++seen;
        BOOST_CHECK_MESSAGE(result.status == static_cast<int>(interfaces::DiagnosticStatus::NONE),
                            "runDiagnostics test " << result.test_id << ": status " << result.status);
    }
    BOOST_CHECK_EQUAL(seen, 5);
}

//! One diagnostic run at a time: walletdiagnose and Node::runDiagnostics(), the
//! Diagnostics dialog's entry point, both wait for cs_diagnose_run. While this
//! thread holds it neither returns, nor has either resolved the researcher
//! mode or registered a test in the shared map; once it lets go both return.
//! The environment is the case above's, so a run with the lock free reaches
//! no network and takes a small fraction of the two seconds allowed here.
BOOST_AUTO_TEST_CASE(walletdiagnose_and_run_diagnostics_wait_for_the_run_lock)
{
    grc_test::StateGuard guard;
    SelectParams(CBaseChainParams::REGTEST);
    BOOST_REQUIRE(Params().IsMockableChain());
    gArgs.ForceSetArg("-noncruncher", "1");

    const std::unique_ptr<interfaces::Node> node = interfaces::MakeNode();
    std::future<UniValue> rpc_run;
    std::future<std::vector<interfaces::DiagnosticResult>> node_run;

    // A researcher mode that no run sets under -noncruncher, and an empty test
    // map, so that the checks below see any work a caller does before it has
    // the lock.
    DiagnoseLib::Diagnose::m_researcher_mode = true;
    for (int name = 0; name < DiagnoseLib::Diagnose::TestSize; ++name) {
        BOOST_REQUIRE(DiagnoseLib::Diagnose::getTest(static_cast<DiagnoseLib::Diagnose::TestNames>(name)) == nullptr);
    }

    {
        LOCK(DiagnoseLib::Diagnose::cs_diagnose_run);

        rpc_run = std::async(std::launch::async, [] {
            return walletdiagnose(UniValue(UniValue::VARR));
        });
        node_run = std::async(std::launch::async, [&node] {
            return node->runDiagnostics();
        });

        BOOST_CHECK(rpc_run.wait_for(std::chrono::seconds{2}) == std::future_status::timeout);
        BOOST_CHECK(node_run.wait_for(std::chrono::seconds{2}) == std::future_status::timeout);

        // Neither caller has resolved the researcher mode or built a test while
        // the lock is held.
        BOOST_CHECK(DiagnoseLib::Diagnose::m_researcher_mode);
        for (int name = 0; name < DiagnoseLib::Diagnose::TestSize; ++name) {
            BOOST_CHECK(DiagnoseLib::Diagnose::getTest(static_cast<DiagnoseLib::Diagnose::TestNames>(name)) == nullptr);
        }
    }

    BOOST_CHECK(rpc_run.wait_for(std::chrono::seconds{30}) == std::future_status::ready);
    BOOST_CHECK(node_run.wait_for(std::chrono::seconds{30}) == std::future_status::ready);
}

//! The two phases of a run: exactly the seven tests that read chain or
//! researcher state run in the second, the one walletdiagnose holds cs_main
//! over; the five network tests run in the first.
BOOST_AUTO_TEST_CASE(runs_under_cs_main_selects_the_state_tests)
{
    using Diagnose = DiagnoseLib::Diagnose;
    const std::set<Diagnose::TestNames> state_tests{
        Diagnose::VerifyWalletIsSynced, Diagnose::VerifyBoincPath, Diagnose::VerifyCPIDHasRAC,
        Diagnose::VerifyCPIDIsActive, Diagnose::VerifyCPIDValid, Diagnose::CheckDifficulty, Diagnose::CheckETTS};

    for (int name = 0; name < Diagnose::TestSize; ++name) {
        const auto test = static_cast<Diagnose::TestNames>(name);
        BOOST_CHECK_MESSAGE(Diagnose::RunsUnderCsMain(test) == (state_tests.count(test) == 1), "test " << name);
    }
}

BOOST_AUTO_TEST_SUITE_END()

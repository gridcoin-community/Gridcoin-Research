// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chainparams.h"
#include "test/state_guard.h"
#include "wallet/diagnose.h"

#include <boost/test/unit_test.hpp>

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

BOOST_AUTO_TEST_SUITE_END()

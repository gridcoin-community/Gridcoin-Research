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

#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""walletdiagnose runs its researcher checks on a researcher node.

Five checks of walletdiagnose (the CPID, its RAC, whether it is active, the
BOINC path and the ETTS) run only in researcher mode and report "NA"
otherwise. The RPC never resolved that mode, so on a daemon all five said "NA",
researcher or not. It now resolves it in each run, before the checks that read
it, as the Diagnostics dialog does.

node0 is a researcher through -forcecpid; node1 is an investor (no CPID and no
BOINC project). Neither has peers or blocks, so both are out of sync, and the
checks that look at the chain warn rather than pass or fail. Last, node0's
client_state.xml is removed, and the BOINC path check then fails instead of
passing on a file it cannot read.
"""

import os

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal

CPID = "00010203040506070809101112131415"

RESEARCHER_CHECKS = [
    "verify_cpid_valid",
    "verify_boinc_path",
    "verify_cpid_has_rac",
    "verify_cpid_is_Active",
    "check_etts",
]


class WalletDiagnoseResearcherModeTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [
            ["-staking=0", f"-forcecpid={CPID}"],
            ["-staking=0"],
        ]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_network(self):
        # The two nodes are not connected: neither check needs a peer.
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        researcher, investor = self.nodes

        self.log.info("a -forcecpid node runs the researcher checks")
        report = researcher.walletdiagnose()
        assert_equal(report["verify_cpid_valid"]["result"], "PASS")
        # The framework writes <datadir>/boinc/client_state.xml for every node.
        assert_equal(report["verify_boinc_path"]["result"], "PASS")
        # No beacon, no RAC and no balance; out of sync, these three warn.
        assert_equal(report["verify_cpid_has_rac"]["result"], "WARNING")
        assert_equal(report["verify_cpid_is_Active"]["result"], "WARNING")
        assert_equal(report["check_etts"]["result"], "WARNING")

        self.log.info("an investor node still reports them NA")
        report = investor.walletdiagnose()
        for check in RESEARCHER_CHECKS:
            assert_equal(report[check]["result"], "NA")

        self.log.info("the BOINC path check fails once client_state.xml is gone")
        os.remove(os.path.join(researcher.datadir, "boinc", "client_state.xml"))
        report = researcher.walletdiagnose()
        assert_equal(report["verify_boinc_path"]["result"], "FAIL")


if __name__ == '__main__':
    WalletDiagnoseResearcherModeTest().main()

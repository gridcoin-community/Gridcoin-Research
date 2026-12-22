#!/usr/bin/env python3
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""RPC wallet keypool / address operations on regtest.

Investor-mode only, no spendable coins required:

  - keypoolrefill grows the keypool to at least the requested size;
  - getnewaddress yields distinct, valid, wallet-owned addresses;
  - getnewaddress with an account label still produces a valid address;
  - dumpprivkey reveals the key for a wallet address;
  - a stop right after walletpassphrase waits for the key pool top-up the
    unlock began, and the node stops cleanly.

The wallet is on disk (-diskwallet), so that it is still encrypted after the
restart encryptwallet makes.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_greater_than_or_equal

PASSPHRASE = "keypool-test"

# The key pool size of the restart after the encryption. The top-up the unlock
# begins makes the keys from the 100 the encryption made up to this, which
# takes long enough that the stop comes while it is still running.
STOP_POOL = 1000


class WalletKeypoolTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0", "-connect=0", "-listen=0", "-diskwallet"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        node = self.nodes[0]

        # --- keypoolrefill grows the pool to the requested size ---
        assert "keypoolsize" in node.getwalletinfo(), node.getwalletinfo()
        node.keypoolrefill(20)
        assert_greater_than_or_equal(node.getwalletinfo()["keypoolsize"], 20)
        self.log.info("keypoolrefill grew keypool to >= 20")

        # --- getnewaddress yields distinct, valid, wallet-owned addresses ---
        first = node.getnewaddress()
        second = node.getnewaddress()
        assert first != second, "getnewaddress returned a duplicate"
        for addr in (first, second):
            info = node.validateaddress(addr)
            assert info["isvalid"] and info.get("ismine", False), info
        self.log.info("getnewaddress produced distinct wallet-owned addresses")

        # --- account-labelled address is still valid ---
        labelled = node.getnewaddress("functional-test-label")
        assert node.validateaddress(labelled)["isvalid"], labelled

        # --- dumpprivkey reveals the wallet key for an address ---
        priv = node.dumpprivkey(first)
        assert isinstance(priv, str) and priv, "empty private key"
        self.log.info("dumpprivkey round-trip OK")

        # --- a stop right after an unlock waits for the key pool top-up ---
        # The top-up walletpassphrase begins runs on the scheduler, which the
        # shutdown stops before it flushes and deletes the wallet and calls
        # ECC_Stop(). A top-up left running past those made keys from a wallet
        # that was gone, and the node died with SIGSEGV. stop_node() fails the
        # test on a non-zero exit code.
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0, extra_args=self.extra_args[0] + [f"-keypool={STOP_POOL}"])
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        self.stop_node(0)

        with open(node.debug_log_path, encoding="utf-8") as f:
            log = f.read()
        # The log holds both starts, which log the same categories, so a line
        # from either shows the category is logged, and its absence after the
        # final flush means no key was made there.
        assert "keypool added" in log
        final_flush = log.rindex("Final flush of wallet database")
        assert "keypool added" not in log[final_flush:], "a key was made after the final wallet flush"
        self.log.info("the node stopped cleanly, and no key was made after the final wallet flush")


if __name__ == "__main__":
    WalletKeypoolTest().main()

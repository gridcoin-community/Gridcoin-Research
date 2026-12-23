#!/usr/bin/env python3
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""RPC PSGT (Partially Signed Gridcoin Transaction) round-trip on regtest.

Investor-mode only. PSGT is Gridcoin's PSBT analogue and has had no functional
coverage. Exercises the surface against a staked coinstake output (tx-indexed):

  - createpsgt builds an unsigned PSGT from a real UTXO;
  - decodepsgt round-trips the embedded transaction;
  - converttopsgt turns an equivalent raw tx into the same PSGT input;
  - combinepsgt merges duplicates without losing the transaction;
  - utxoupdatepsgt fills in the input UTXO from the tx index, then
    walletprocesspsgt signs with wallet keys and finalizepsgt extracts the
    completed transaction.

walletcreatefundedpsgt, against wallet coins: spends exactly the inputs it is
given, in order (and refuses an unavailable, duplicated, too-new or too-small
one), pays the fee of the largest size several inputs can sign to, and keeps
the change key it reserves, so two PSGTs that draw their change key from the
pool do not share it.

Amounts are floats (AmountFromValue rejects strings).
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# What each walletcreatefundedpsgt case sends, in GRC: far below every
# confirmed coin (the regtest premine pays 100,000 GRC per output).
SMALL = 1


class RpcPsgtTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        node = self.nodes[0]

        # stake so we have a mature, tx-indexed coinstake output to spend
        node.generatetoaddress(10, node.getnewaddress())
        utxo, amount = self.newest_coinstake_utxo(node)
        inputs = [{"txid": utxo["txid"], "vout": utxo["vout"]}]
        dest = node.getnewaddress()
        outputs = {dest: amount}

        # --- createpsgt + decodepsgt round-trip ---
        psgt = node.createpsgt(inputs, outputs)
        assert isinstance(psgt, str) and psgt, "empty PSGT"
        decoded = node.decodepsgt(psgt)
        assert_equal(decoded["tx"]["vin"][0]["txid"], utxo["txid"])
        assert_equal(len(decoded["tx"]["vout"]), 1)
        self.log.info("createpsgt/decodepsgt round-trip OK")

        # --- createpsgt takes a non-negative ntime as given and refuses a negative one ---
        assert_equal(node.decodepsgt(node.createpsgt(inputs, outputs, 1000000000))["tx"]["time"], 1000000000)
        assert_raises_rpc_error(-8, "ntime -1 must not be negative", node.createpsgt, inputs, outputs, -1)
        self.log.info("createpsgt ntime range OK")

        # --- converttopsgt from an equivalent raw tx yields the same input ---
        raw = node.createrawtransaction(inputs, outputs)
        converted = node.converttopsgt(raw)
        assert_equal(node.decodepsgt(converted)["tx"]["vin"][0]["txid"], utxo["txid"])

        # --- combinepsgt of duplicates keeps the transaction intact ---
        combined = node.combinepsgt([psgt, psgt])
        assert_equal(node.decodepsgt(combined)["tx"]["vin"][0]["txid"], utxo["txid"])
        self.log.info("converttopsgt/combinepsgt round-trips OK")

        # --- fill UTXO data, sign with the wallet, then finalize ---
        updated = node.utxoupdatepsgt(psgt)
        processed = node.walletprocesspsgt(updated)
        assert "psgt" in processed and "complete" in processed, processed
        final = node.finalizepsgt(processed["psgt"])
        # The input is a wallet-owned UTXO signed by walletprocesspsgt, so finalize
        # must complete; assert unconditionally so a signing regression can't pass
        # silently.
        assert final.get("complete"), final
        assert final.get("hex"), "complete PSGT missing extracted hex"
        assert_equal(
            node.decoderawtransaction(final["hex"])["vin"][0]["txid"], utxo["txid"])
        self.log.info("walletprocesspsgt/finalizepsgt completed and extracted OK")

        # walletcreatefundedpsgt. setup_inputs() always runs; each case after it
        # is one call here, so any one case can run with the others commented out.
        self.setup_inputs()
        self.exact_input()
        self.unavailable_input()
        self.duplicated_input()
        self.too_small_input()
        self.change_key_kept()
        self.two_inputs_in_order()
        self.fee_at_largest_size()
        # Last, so that no other case sees the mock time it sets.
        self.too_new_input()

    def setup_inputs(self):
        """Mint every address the cases use, before any case draws a change key,
        then B: 150,000 GRC this wallet sends itself, left at depth 0. An own
        depth-0 output whose parents are confirmed is trusted. No block is made,
        since a block could stake B."""
        node = self.nodes[0]
        self.dest = node.getnewaddress()
        addr_b = node.getnewaddress()
        self.addr_c = node.getnewaddress()
        self.addr_e = node.getnewaddress()
        self.fee_coin_addrs = [node.getnewaddress() for _ in range(3)]
        self.fee_dests = [node.getnewaddress() for _ in range(14)]
        self.fee_dests.append(node.addmultisigaddress(1, [node.getnewpubkey()]))
        self.fee_change = node.getnewaddress()
        self.B = self.own_output(node.sendtoaddress(addr_b, 150000), addr_b)
        self.log.info("walletcreatefundedpsgt inputs set up")

    def own_output(self, txid, address):
        """The output of txid that pays address, as listunspent(0) lists it."""
        found = [u for u in self.nodes[0].listunspent(0) if u["txid"] == txid and u["address"] == address]
        assert_equal(len(found), 1)
        return found[0]

    def funded_tx(self, inputs):
        """The decoded transaction of walletcreatefundedpsgt(inputs, {dest: SMALL})."""
        node = self.nodes[0]
        return node.decodepsgt(node.walletcreatefundedpsgt(inputs, {self.dest: SMALL})["psgt"])["tx"]

    @staticmethod
    def outpoint(coin):
        return {"txid": coin["txid"], "vout": coin["vout"]}

    @staticmethod
    def name(coin):
        return "{}:{}".format(coin["txid"], coin["vout"])

    def spent(self, tx):
        """The outputs a decoded transaction spends, in order."""
        return [self.name(txin) for txin in tx["vin"]]

    def exact_input(self):
        node = self.nodes[0]
        auto = self.funded_tx([])
        assert_equal(len(auto["vin"]), 1)
        a = [u for u in node.listunspent(0) if self.name(u) == self.spent(auto)[0]]
        assert_equal(len(a), 1)
        # Without the fix the inputs are ignored, and SelectCoinsMinConf returns
        # the lowest coin of at least target+CENT: A is still a candidate, so a
        # coin worth more than A is never that pick.
        assert self.B["amount"] > a[0]["amount"], (self.B, a[0])
        assert_equal(self.spent(self.funded_tx([self.outpoint(self.B)])), [self.name(self.B)])
        self.log.info("walletcreatefundedpsgt spends the one input it is given")

    def unavailable_input(self):
        node = self.nodes[0]
        missing = {"txid": "00" * 31 + "01", "vout": 0}
        assert_raises_rpc_error(-8, "input not available to spend",
                                node.walletcreatefundedpsgt, [missing], {self.dest: SMALL})
        # An output this wallet owned until the transaction that made B spent it.
        used = self.outpoint(node.getrawtransaction(self.B["txid"], 1)["vin"][0])
        assert_raises_rpc_error(-8, "input not available to spend",
                                node.walletcreatefundedpsgt, [used], {self.dest: SMALL})
        self.log.info("walletcreatefundedpsgt refuses an input the wallet cannot spend")

    def duplicated_input(self):
        node = self.nodes[0]
        assert_raises_rpc_error(-8, "duplicated input",
                                node.walletcreatefundedpsgt, [self.outpoint(self.B), self.outpoint(self.B)],
                                {self.dest: SMALL})
        self.log.info("walletcreatefundedpsgt refuses a duplicated input")

    def too_small_input(self):
        node = self.nodes[0]
        # C is worth less than the amount sent, at depth 0 (no block).
        c = self.own_output(node.sendtoaddress(self.addr_c, 0.5), self.addr_c)
        # A selection is never topped up with other coins.
        assert_raises_rpc_error(-4, "CreateTransaction failed",
                                node.walletcreatefundedpsgt, [self.outpoint(c)], {self.dest: SMALL})
        self.log.info("walletcreatefundedpsgt refuses inputs that do not cover the outputs")

    def change_key_kept(self):
        node = self.nodes[0]
        # Back to back: no call that draws a key from the pool runs between them.
        first = self.funded_tx([])
        second = self.funded_tx([])
        changes = []
        for tx in (first, second):
            assert_equal(len(tx["vout"]), 2)
            changes += [o["scriptPubKey"]["addresses"][0] for o in tx["vout"]
                        if o["scriptPubKey"]["addresses"][0] != self.dest]
        assert_equal(len(changes), 2)
        assert changes[0] != changes[1], "both PSGTs pay their change to one address"
        # GetKeyFromPool takes the oldest key in the pool and keeps it: without the
        # fix, that is the change key the last call returned to the pool.
        assert node.getnewaddress() not in changes, "getnewaddress gave out a PSGT's change address"
        self.log.info("walletcreatefundedpsgt keeps the change key it reserves")

    def two_inputs_in_order(self):
        node = self.nodes[0]
        d = next(u for u in node.listunspent() if self.name(u) != self.name(self.B))
        for coins in ([self.B, d], [d, self.B]):
            tx = self.funded_tx([self.outpoint(coin) for coin in coins])
            assert_equal(self.spent(tx), [self.name(coin) for coin in coins])
        self.log.info("walletcreatefundedpsgt spends two inputs in the order given")

    def fee_at_largest_size(self):
        """Three pay-to-pubkey-hash inputs, 14 pay-to-pubkey-hash outputs, one
        pay-to-script-hash output and change sign to 998 bytes at most with this
        wallet's low-R signatures, and to 1001 with the largest low-S ones. The
        fee steps up at 1000 bytes, and is the one for the larger size."""
        node = self.nodes[0]
        step = node.walletcreatefundedpsgt([self.outpoint(self.B)], {self.dest: SMALL})["fee"]
        coins = [self.own_output(node.sendtoaddress(addr, 100), addr) for addr in self.fee_coin_addrs]
        funded = node.walletcreatefundedpsgt([self.outpoint(coin) for coin in coins],
                                             {dest: SMALL for dest in self.fee_dests},
                                             {"changeAddress": self.fee_change})
        tx = node.decodepsgt(funded["psgt"])["tx"]
        assert_equal(self.spent(tx), [self.name(coin) for coin in coins])
        assert_equal(len(tx["vout"]), len(self.fee_dests) + 1)
        final = node.finalizepsgt(funded["psgt"])
        assert final["complete"], final
        # The signed size alone would need one step.
        size = len(final["hex"]) // 2
        assert 990 <= size < 1000, size
        assert_equal(funded["fee"], 2 * step)
        assert_equal(node.testmempoolaccept([final["hex"]])[0]["allowed"], True)
        self.log.info("walletcreatefundedpsgt pays the fee of the largest signed size")

    def too_new_input(self):
        node = self.nodes[0]
        now = node.mock_now()
        node.setmocktime(now + 3600)
        e_txid = node.sendtoaddress(self.addr_e, 150000)
        # The transaction's own time, the one the input timestamp rule compares
        # (gettransaction's "time" is the wallet's receive time).
        assert node.getrawtransaction(e_txid, 1)["time"] > now
        node.setmocktime(0)
        e = self.own_output(e_txid, self.addr_e)
        assert_raises_rpc_error(-8, "input is newer than this transaction's time",
                                node.walletcreatefundedpsgt, [self.outpoint(e)], {self.dest: SMALL})
        self.log.info("walletcreatefundedpsgt refuses an input newer than the transaction")


if __name__ == "__main__":
    RpcPsgtTest().main()

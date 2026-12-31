#!/usr/bin/env python3
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Phase 4A mempool acceptance / rejection on regtest.

Investor-mode only. Cases 1-3 drive sendrawtransaction + getrawmempool directly
against a staked coinstake output, and case 4 reads a reject reason from
testmempoolaccept:

  - a valid raw tx is accepted into the mempool;
  - a double-spend of the same in-mempool UTXO is rejected;
  - a spend of an outpoint already spent by a CONFIRMED transaction is rejected;
  - a raw tx that lists the same input twice is refused by testmempoolaccept
    with the reason bad-txns-inputs-duplicate.

The third case is a different code path from the second. An in-mempool conflict
is caught by AcceptToMemoryPool's mapNextTx scan; a conflict with a confirmed
spend is not visible there and is only caught in ConnectInputs, against
txindex.vSpent. A staked block gives us a confirmed spend for free: the coinstake
consumes a wallet UTXO, so that outpoint is spent on-chain and can be replayed.

assert_raises is used (not assert_raises_rpc_error) so the rejection check does
not depend on Gridcoin's specific RPC error codes.

NOTE: mining/confirmation is not asserted here. On the current regtest stack,
generatetoaddress blocks contain only the coinbase + coinstake (mempool
transactions are not included), so a mempool tx never confirms. Re-add a
confirm-and-clear step once regtest block assembly includes mempool transactions.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class MempoolAcceptTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def _signed_spend(self, node, utxo, dest, amount):
        raw = node.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}], {dest: amount})
        signed = node.signrawtransactionwithwallet(raw)
        assert signed.get("complete"), signed
        return signed["hex"]

    def _confirmed_spent_outpoint(self, node):
        """Find an outpoint a confirmed coinstake already spent.

        Walks blocks from the tip looking for a coinstake (vout[0] empty by
        Gridcoin convention) and returns its first real input along with the
        scriptPubKey and amount needed to re-sign a spend of it.
        """
        for height in range(node.getblockcount(), 0, -1):
            block = node.getblock(node.getblockhash(height), True)
            for tx in block.get("tx", []):
                vin = tx.get("vin", [])
                vout = tx.get("vout", [])
                # coinstake: first output is empty; skip coinbase (no prevout)
                if not vout or vout[0].get("value") != 0:
                    continue
                for entry in vin:
                    if "txid" not in entry:
                        continue
                    prev = node.getrawtransaction(entry["txid"], 1)
                    out = prev["vout"][entry["vout"]]
                    return (entry["txid"], entry["vout"],
                            out["scriptPubKey"]["hex"], out["value"])
        return None

    def run_test(self):
        node = self.nodes[0]
        assert_equal(len(node.listunspent(0)), 10)

        # stake so we have a mature, tx-indexed coinstake output to spend
        node.generatetoaddress(10, node.getnewaddress())
        u, amt = self.newest_coinstake_utxo(node)  # ~1 GRC fee

        # 1. a valid tx is accepted into the mempool
        first = self._signed_spend(node, u, node.getnewaddress(), amt)
        txid = node.sendrawtransaction(first)
        assert txid in node.getrawmempool(), "valid tx not accepted into mempool"
        self.log.info("valid tx accepted into mempool: %s", txid)

        # 2. a double-spend of the same UTXO is rejected (any RPC error code)
        second = self._signed_spend(node, u, node.getnewaddress(), amt)
        assert_raises_rpc_error(None, None, node.sendrawtransaction, second)
        self.log.info("in-mempool double-spend correctly rejected")

        # 3. spending an outpoint already consumed by a confirmed transaction.
        #
        # Note this asserts REJECTION, not the ordering of the checks inside
        # ConnectInputs. It cannot: this transaction has a single input, so the
        # conflict is found at index 0 either way. The ordering guarantee -- that
        # a conflicting input costs zero signature verifications -- is asserted
        # in connectinputs_tests, which counts them.
        #
        # Distinct from case 2: mapNextTx only knows about the mempool, so this
        # reaches ConnectInputs and is rejected against txindex.vSpent. That is
        # the check the signature loop depends on running first -- if it ever
        # regresses to being tested per-input alongside VerifySignature, a
        # transaction like this one costs a full signature verification for
        # every input ahead of the conflicting one before being dropped.
        # Assertions, not skips. run_test() stakes ten blocks above, so a
        # coinstake with a spendable input is a property of the setup rather than
        # something that may or may not turn up. Warning and returning here would
        # let the case that motivates this whole file stop running while the test
        # still reported success -- the failure mode being guarded against
        # everywhere else in it.
        spent = self._confirmed_spent_outpoint(node)
        assert spent is not None, (
            "no confirmed coinstake input found: the ten staked blocks in run_test() "
            "should always provide one, so the setup no longer does what case 3 needs")

        prev_txid, prev_vout, prev_spk, prev_amt = spent
        assert prev_amt > 1, (
            "coinstake input of {} is too small to build a spend with the ~1 GRC fee; "
            "the staking setup no longer produces an output case 3 can use".format(prev_amt))

        raw = node.createrawtransaction(
            [{"txid": prev_txid, "vout": prev_vout}],
            {node.getnewaddress(): prev_amt - 1})
        signed = node.signrawtransactionwithwallet(
            raw,
            [{"txid": prev_txid, "vout": prev_vout,
              "scriptPubKey": prev_spk, "amount": prev_amt}])

        # Without this the test passes vacuously: an unsigned transaction is
        # rejected too, for an entirely different reason, so a regression in the
        # conflict check would go unnoticed.
        assert signed.get("complete"), signed

        assert_raises_rpc_error(None, None, node.sendrawtransaction, signed["hex"])
        self.log.info("confirmed-spend replay correctly rejected (%s:%d)",
                      prev_txid, prev_vout)

        # 4. duplicate inputs are refused with a named reason. CheckTransaction
        # runs before any input lookup, so the outpoint need not exist and the
        # transaction need not be signed.
        fake = {"txid": "11" * 32, "vout": 0}
        dup = node.createrawtransaction([fake, fake], {node.getnewaddress(): 1})
        res = node.testmempoolaccept([dup])
        assert_equal(res[0]["allowed"], False)
        assert_equal(res[0]["reject-reason"], "bad-txns-inputs-duplicate")


if __name__ == "__main__":
    MempoolAcceptTest().main()

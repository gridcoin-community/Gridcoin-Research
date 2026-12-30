#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Mining past the v15 height on regtest, for a test that sets the height itself.

A mandatory release sets six heights together for block version 15 (doc/consensus.md, section 1). A test that crosses
them passes each as a hidden argument, and from there a block's time is bound to its parent's, so node0 moves every
node's clock a fixed lead past its tip before each block it makes.

The mixin also makes node0's wallet pay a script that the test wrote itself, for the tests of the block version 16
address forms.
"""

from decimal import Decimal
from io import BytesIO

from .messages import COIN, CTransaction
from .test_framework import STAKE_TIMESTAMP_MASK
from .util import assert_equal

# The six heights of block version 15, as argument names without the dash.
V15_HEIGHT_ARGS = [
    "blockv15height",
    "pollmultiaddressheight",
    "autogreylistdeepcopyheight",
    "autogreylisttotalcreditfixheight",
    "autogreylistredesignheight",
    "messagecontractdisableheight",
]


class V15ChainMixin:
    """For a GridcoinTestFramework test whose node0 mines every block."""

    def advance(self, seconds=128):
        """Move every node's clock to the next stake slot at least `seconds` past node0's tip."""
        tip_time = self.nodes[0].getblock(self.nodes[0].getbestblockhash())["time"]
        slot = (tip_time + seconds) & ~STAKE_TIMESTAMP_MASK
        for node in self.nodes:
            node.setmocktime(slot)

    def mine(self, count=1):
        node0 = self.nodes[0]
        for _ in range(count):
            self.advance()
            node0.generatetoaddress(1, node0.getnewaddress())

    def mine_to(self, height):
        self.mine(height - self.nodes[0].getblockcount())
        assert_equal(self.nodes[0].getblockcount(), height)

    def largest_coin(self):
        """The largest of node0's coins that have a confirmation."""
        node0 = self.nodes[0]
        return max(
            (u for u in node0.listunspent(1) if u["confirmations"] <= node0.getblockcount()),
            key=lambda u: u["amount"],
        )

    def raw_payment_to_script(self, script, amount):
        """A signed transaction of node0 that pays `amount` to the script, with the rest less a fee back to node0.

        It is made for one of node0's own addresses, and the script of that output, given as bytes, is then put in
        by hand, so the script is the test's own and not what the node makes of an address string.
        """
        node0 = self.nodes[0]
        utxo = self.largest_coin()
        change = utxo["amount"] - Decimal(str(amount)) - Decimal("0.01")
        raw = node0.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}],
            {node0.getnewaddress(): amount, node0.getnewaddress(): float(change)},
        )
        tx = CTransaction()
        tx.deserialize(BytesIO(bytes.fromhex(raw)))
        paying = [out for out in tx.vout if out.nValue == int(Decimal(str(amount)) * COIN)]
        assert_equal(len(paying), 1)
        paying[0].scriptPubKey = script

        signed = node0.signrawtransactionwithwallet(tx.serialize().hex())
        assert signed["complete"], signed
        return signed["hex"]

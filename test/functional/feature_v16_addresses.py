#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""The two address forms of block version 16, before the gate and from it.

A two-part address and a script address are Bech32m strings (grcrt1p... and grcrt1z... on regtest) whose outputs are
OP_1 or OP_2 and a push of the address's 32-byte hash. The node reads and writes the strings at any height.

While the next block is below version 16 none is paid, relayed, mined or booked. The address book does not take one.
The wallet's send to one is refused by the pool and leaves the wallet's coins as they were. A transaction that pays
one, made by hand, decodes with its address and is not standard, so the pool refuses it and no peer sees it.

When the next block is the first of version 16 the wallet pays the addresses, peers relay the payments, the first
version 16 block holds them, and the address book takes them. Such an output is spent by a version 3 transaction
with a signature section (feature_v16_transaction_form.py). A spend with none is refused.
"""

from decimal import Decimal
from io import BytesIO

from test_framework.messages import CTransaction
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error
from test_framework.v15_chain import V15_HEIGHT_ARGS, V15ChainMixin

V15_HEIGHT = 10
V16_HEIGHT = 24
COIN = 100000000

# The regtest vectors of the unit suite key_io_tests: the address of an owner key and a staking key, and the address
# of a script, each with the hash its output carries.
TWO_PART = "grcrt1p2386y7xkwnq4me2se448jm6uxu82q2chzglusrnckfrecx9mgfgq9svjjk"
TWO_PART_HASH = "544fa278d674c15de550cd6a796f5c370ea02b17123fc80e78b2479c18bb4250"
SCRIPT_ADDRESS = "grcrt1zsfm22tcsm63525aka0ws2ty3wlwrk74edpttjnqth8atqm05zc7scazsjt"
SCRIPT_ADDRESS_HASH = "8276a52f10dea34553b6ebdd052c9177dc3b7ab96856b94c0bb9fab06df4163d"
# The mainnet address of the same keys, which is no address here at any height.
MAINNET_TWO_PART = "grc1ppy5sutcw4tracelzh4ykkyzk9ux94gz4faarur699cu495f7ys7qaaaash"

FORMS = (
    (TWO_PART, "twopartaddress", "5120" + TWO_PART_HASH),
    (SCRIPT_ADDRESS, "scriptaddress", "5220" + SCRIPT_ADDRESS_HASH),
)

NOT_BOOKED = "An address of this form can be booked once this node's chain reaches block version 16"


class V16AddressesTest(V15ChainMixin, GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        args = ["-staking=0", f"-blockv16height={V16_HEIGHT}"] + [f"-{arg}={V15_HEIGHT}" for arg in V15_HEIGHT_ARGS]
        # node0's wallet is a file, so that it is there to salvage at the end. A regtest wallet is otherwise kept
        # in memory.
        self.extra_args = [args + ["-diskwallet"], args]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()
        self.connect_nodes(0, 1)

    def output_with_script(self, decoded, script_hex):
        """The one output of a decoded transaction whose script is `script_hex`."""
        outputs = [out for out in decoded["vout"] if out["scriptPubKey"]["hex"] == script_hex]
        assert_equal(len(outputs), 1)
        return outputs[0]

    def raw_payment_to_script(self, script_hex, amount):
        """A signed transaction of node0 that pays `amount` to the script, with the rest less a fee back to node0.

        It is made for one of node0's own addresses, and the script of that output is then put in by hand, so the
        script is the test's own and not what the node makes of an address string.
        """
        node0 = self.nodes[0]
        utxo = max(
            (u for u in node0.listunspent(1) if u["confirmations"] <= node0.getblockcount()),
            key=lambda u: u["amount"],
        )
        change = utxo["amount"] - Decimal(str(amount)) - Decimal("0.01")
        raw = node0.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}],
            {node0.getnewaddress(): amount, node0.getnewaddress(): float(change)},
        )
        tx = CTransaction()
        tx.deserialize(BytesIO(bytes.fromhex(raw)))
        paying = [out for out in tx.vout if out.nValue == int(Decimal(str(amount)) * COIN)]
        assert_equal(len(paying), 1)
        paying[0].scriptPubKey = bytes.fromhex(script_hex)

        signed = node0.signrawtransactionwithwallet(tx.serialize().hex())
        assert signed["complete"], signed
        return signed["hex"]

    def check_strings_are_addresses(self):
        """The strings are addresses of this network, and not the wallet's. So it is at every height."""
        node0 = self.nodes[0]
        for address, _, _ in FORMS:
            info = node0.validateaddress(address)
            assert info["isvalid"], info
            assert_equal(info["address"], address)
            assert not info["ismine"], info
        assert not node0.validateaddress(MAINNET_TWO_PART)["isvalid"]

        # A command that wants a script-hash address refuses one, as it refuses a key's address.
        for address in (TWO_PART, SCRIPT_ADDRESS, node0.getnewaddress()):
            assert_raises_rpc_error(
                -4, "Failed to retrieve redeemScript from wallet", node0.consolidatemsunspent, address, 1, 2
            )

    def check_none_is_paid_or_booked(self):
        """Below the gate: no label, no payment from the wallet, no payment made by hand."""
        node0, node1 = self.nodes
        balance = node0.getbalance()
        unspent = sorted((coin["txid"], coin["vout"]) for coin in node0.listunspent(0))

        for address, kind, script_hex in FORMS:
            assert_raises_rpc_error(-4, NOT_BOOKED, node0.setlabel, address, "early")
            assert_raises_rpc_error(-4, NOT_BOOKED, node0.setaccount, address, "early")

            with node0.assert_debug_log(expected_msgs=["AcceptToMemoryPool : nonstandard transaction type"]):
                assert_raises_rpc_error(-4, "The transaction was rejected", node0.sendtoaddress, address, 1.0)

            # The node makes the address's script from the string, and the script decodes with the address.
            signed_hex = self.raw_payment_to_script(script_hex, 1.0)
            output = self.output_with_script(node0.decoderawtransaction(signed_hex), script_hex)
            assert_equal(output["scriptPubKey"]["type"], kind)
            assert_equal(output["scriptPubKey"]["addresses"], [address])
            unsigned = node0.createrawtransaction([], {address: 1.0})
            self.output_with_script(node0.decoderawtransaction(unsigned), script_hex)

            with node0.assert_debug_log(expected_msgs=["AcceptToMemoryPool : nonstandard transaction type"]):
                assert_raises_rpc_error(-22, "TX rejected", node0.sendrawtransaction, signed_hex)

        assert "early" not in node0.listlabels()
        assert_equal(node0.getrawmempool(), [])
        assert_equal(node1.getrawmempool(), [])
        # The refused sends were abandoned: the balance is whole and every coin they chose is free again.
        assert_equal(node0.getbalance(), balance)
        assert_equal(sorted((coin["txid"], coin["vout"]) for coin in node0.listunspent(0)), unspent)

    def run_test(self):
        node0, node1 = self.nodes

        self.mine_to(V15_HEIGHT + 4)
        self.sync_blocks()

        self.log.info("Below the gate the strings are addresses, and none is paid or booked")
        self.check_strings_are_addresses()
        self.check_none_is_paid_or_booked()

        self.log.info("While the next block is still below the gate, the same")
        self.mine_to(V16_HEIGHT - 2)
        self.sync_blocks()
        self.check_strings_are_addresses()
        self.check_none_is_paid_or_booked()

        self.log.info("When the next block is the first of version 16, the wallet pays them and peers relay them")
        self.mine_to(V16_HEIGHT - 1)
        self.sync_blocks()
        assert_equal(node0.getblock(node0.getbestblockhash())["version"], 15)
        self.check_strings_are_addresses()

        sent = {}
        for address, _, _ in FORMS:
            sent[address] = node0.sendtoaddress(address, 1.0)
        raw_txid = node0.sendrawtransaction(self.raw_payment_to_script(FORMS[0][2], 2.0))

        self.sync_mempools(flush_scheduler=False)
        assert_equal(sorted(node1.getrawmempool()), sorted(list(sent.values()) + [raw_txid]))

        self.log.info("The address book takes them")
        node0.setlabel(SCRIPT_ADDRESS, "at the gate")
        assert_equal(list(node0.getaddressesbylabel("at the gate")), [SCRIPT_ADDRESS])

        self.log.info("The first version 16 block holds them")
        self.mine()
        self.sync_blocks()
        assert_equal(node0.getblockcount(), V16_HEIGHT)
        assert_equal(node1.getblock(node1.getbestblockhash())["version"], 16)
        assert_equal(node1.getrawmempool(), [])

        for address, kind, script_hex in FORMS:
            for node in (node0, node1):
                transaction = node.getrawtransaction(sent[address], 1)
                assert transaction["confirmations"] >= 1, transaction
                output = self.output_with_script(transaction, script_hex)
                assert_equal(output["scriptPubKey"]["type"], kind)
                assert_equal(output["scriptPubKey"]["addresses"], [address])
                assert_equal(output["value"], Decimal("1"))

        self.log.info("A spend of such an output with no signature section is refused")
        output = self.output_with_script(node0.getrawtransaction(sent[TWO_PART], 1), FORMS[0][2])
        spend = node0.createrawtransaction(
            [{"txid": sent[TWO_PART], "vout": output["n"]}], {node0.getnewaddress(): 0.99}
        )
        assert not node0.signrawtransactionwithwallet(spend)["complete"]
        with node0.assert_debug_log(
            expected_msgs=["signature section refused: bad-txns-new-form-input-no-sigsection"]
        ):
            assert_raises_rpc_error(-22, "TX rejected", node0.sendrawtransaction, spend)
        assert_equal(node0.getrawmempool(), [])

        self.log.info("The chain goes on")
        self.mine(2)
        self.sync_blocks()
        assert_equal(node1.getblockcount(), V16_HEIGHT + 2)

        self.log.info("A label of a new address survives a salvage, which reads the wallet before the chain is loaded")
        node0.setlabel(TWO_PART, "after the gate")
        assert_equal(list(node0.getaddressesbylabel("after the gate")), [TWO_PART])
        with node0.assert_debug_log(["Salvage recovered"], timeout=60):
            self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        assert_equal(list(node0.getaddressesbylabel("after the gate")), [TWO_PART])
        assert_equal(list(node0.getaddressesbylabel("at the gate")), [SCRIPT_ADDRESS])


if __name__ == "__main__":
    V16AddressesTest().main()

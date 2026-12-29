#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""The version 3 transaction and its signature section, before the gate and from it.

A coin at an address of one of the two post-quantum forms is spent by an input with an empty script, and what
satisfies the input is in a signature section at the end of the transaction. A transaction with a section is version
3, and is written with the two bytes 00 01 where its count of inputs would be.

While the next block is below version 16 nothing changes: a transaction with a section is refused, from the wallet
and from a peer, and a version 3 transaction with none is not standard as before.

When the next block is version 16 the form is in force. A version 3 transaction has a section, no version is above
3, and a section goes with an input that spends a coin of a new form and with no other transaction. The test pays a
two-part address whose owner key it chose itself, and then offers spends of that coin that each break one rule: no
section; a section that shows no address, another address, or one too many; no entry, or another key's; a script in
the input; a position that is no input. Each is refused for the rule it breaks. Last, a section that is right in
every part but whose signature is no signature reaches the verification of the signature and is refused there, from
the wallet and from a peer.

The test holds no secret key, so no spend here is accepted: a hash-based signature is made by the wallet, which
comes with a later stage. The unit suite spends such a coin with a real signature, through the pool and in a block
the miner builds (connectinputs_tests, miner_block_assembly_tests).
"""

from decimal import Decimal
from io import BytesIO

from test_framework.messages import (
    CTransaction,
    TxShownTwoPartAddress,
    TxSignatureEntry,
    TxSignatureSection,
    msg_tx,
)
from test_framework.p2p import P2PInterface
from test_framework.pq import SLH_DSA_SHA2_128S, key_identifier, two_part_address_hash, two_part_script
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error
from test_framework.v15_chain import V15_HEIGHT_ARGS, V15ChainMixin

V15_HEIGHT = 10
V16_HEIGHT = 24

# Thirty-two bytes that stand for an owner's hash-based key, and for another's. No secret key goes with either.
OWNER_KEY = bytes([0x41]) * 32
OTHER_KEY = bytes([0x42]) * 32
# Bytes of a signature's length that are no signature.
NO_SIGNATURE = bytes([0x5a]) * 7856

NOT_STANDARD = "AcceptToMemoryPool : nonstandard transaction type"
SECTION_REFUSED = "signature section refused: "


class V16TransactionFormTest(V15ChainMixin, GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        args = ["-staking=0", f"-blockv16height={V16_HEIGHT}"] + [f"-{arg}={V15_HEIGHT}" for arg in V15_HEIGHT_ARGS]
        self.extra_args = [args, args]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()
        self.connect_nodes(0, 1)

    def wallet_spend(self, version, section=None):
        """A transaction of `version` that spends one of node0's coins back to node0, signed by the wallet. With
        `section` it is written with that signature section."""
        node0 = self.nodes[0]
        utxo = self.largest_coin()
        raw = node0.createrawtransaction(
            [{"txid": utxo["txid"], "vout": utxo["vout"]}],
            {node0.getnewaddress(): float(utxo["amount"] - Decimal("0.01"))},
        )
        tx = CTransaction()
        tx.deserialize(BytesIO(bytes.fromhex(raw)))
        tx.nVersion = version
        tx.sig_section = section

        signed = node0.signrawtransactionwithwallet(tx.serialize().hex())
        assert signed["complete"], signed

        # The wallet signs what it was given: the version and the section are as they were.
        back = CTransaction()
        back.deserialize(BytesIO(bytes.fromhex(signed["hex"])))
        assert_equal(back.nVersion, version)
        assert_equal(back.sig_section is None, section is None)
        return signed["hex"]

    def spend_of(self, coin, version=3, section=None, script_sig=b""):
        """A transaction that spends the coin (txid, n, amount) to node0, with the version, the section and the
        input script given. Nothing in it is signed."""
        node0 = self.nodes[0]
        txid, n, amount = coin
        raw = node0.createrawtransaction(
            [{"txid": txid, "vout": n}], {node0.getnewaddress(): float(amount - Decimal("0.5"))}
        )
        tx = CTransaction()
        tx.deserialize(BytesIO(bytes.fromhex(raw)))
        tx.nVersion = version
        tx.sig_section = section
        tx.vin[0].scriptSig = script_sig
        return tx.serialize().hex()

    def refused(self, raw_hex, log_line):
        """The pool of node0 refuses the transaction, for the reason its log gives."""
        node0 = self.nodes[0]
        with node0.assert_debug_log(expected_msgs=[log_line]):
            assert_raises_rpc_error(-22, "TX rejected", node0.sendrawtransaction, raw_hex)
        assert_equal(node0.getrawmempool(), [])

    def refused_from_a_peer(self, raw_hex, log_line, scored):
        """A peer sends node0 the transaction as a tx message. The node reads it, section and all, and refuses it
        for the reason its log gives. The node does not act on a score for a local peer, and logs the score it
        would have given: that line is there exactly when the refusal carries a score."""
        node0 = self.nodes[0]
        tx = CTransaction()
        tx.deserialize(BytesIO(bytes.fromhex(raw_hex)))
        # The node's clock is the test's, far from the real one: the peer gives the node's own time as its own.
        peer = P2PInterface()
        peer.version_time = node0.mock_now()
        node0.add_p2p_connection(peer)
        score_line = "misbehaving (delta"
        expected = [log_line, score_line] if scored else [log_line]
        unexpected = [] if scored else [score_line]
        with node0.assert_debug_log(expected_msgs=expected, unexpected_msgs=unexpected):
            peer.send_message(msg_tx(tx))
            peer.sync_with_ping()
        assert_equal(node0.getrawmempool(), [])
        node0.disconnect_p2ps()

    def check_below_the_gate(self):
        node0 = self.nodes[0]

        with_section = self.wallet_spend(3, TxSignatureSection())
        # The node reads the bytes at any height: whether they are a transaction with a section does not depend
        # on the tip. What it does with one does.
        assert_equal(node0.decoderawtransaction(with_section)["version"], 3)
        self.refused(with_section, "a signature section below block version 16")
        # Below the gate the refusal depends on this node's height, so it carries no score.
        self.refused_from_a_peer(with_section, "a signature section below block version 16", scored=False)

        # A version above 2 was not standard before, and is not now.
        self.refused(self.wallet_spend(3), NOT_STANDARD)
        self.refused(self.wallet_spend(4), NOT_STANDARD)

        # Version 2 is what it always was.
        txid = node0.sendrawtransaction(self.wallet_spend(2))
        self.sync_mempools(flush_scheduler=False)
        self.mine()
        self.sync_blocks()
        assert node0.getrawtransaction(txid, 1)["confirmations"] >= 1

    def run_test(self):
        node0, node1 = self.nodes

        owner_id = key_identifier(self.chain, SLH_DSA_SHA2_128S, OWNER_KEY)
        other_id = key_identifier(self.chain, SLH_DSA_SHA2_128S, OTHER_KEY)
        address_hash = two_part_address_hash(self.chain, owner_id)
        script = two_part_script(address_hash)

        self.mine_to(V15_HEIGHT + 4)
        self.sync_blocks()

        self.log.info("Below the gate a section is refused and nothing else changes")
        self.check_below_the_gate()

        self.log.info("While the next block is still below the gate, the same")
        self.mine_to(V16_HEIGHT - 2)
        self.sync_blocks()
        self.check_below_the_gate()
        assert_equal(node0.getblockcount(), V16_HEIGHT - 1)

        self.log.info("When the next block is the first of version 16, the form is in force")
        assert_equal(node0.getblock(node0.getbestblockhash())["version"], 15)
        self.refused(self.wallet_spend(3), "a version 3 transaction with no signature section")
        self.refused(self.wallet_spend(4), "transaction version 4")
        # A section goes with an input that spends a coin of a new form, and this one spends a key's coin.
        self.refused(self.wallet_spend(3, TxSignatureSection()),
                     SECTION_REFUSED + "bad-txns-sigsection-no-new-form-input")

        self.log.info("A coin is paid to a two-part address whose owner key the test chose")
        paid = node0.sendrawtransaction(self.raw_payment_to_script(script, 5.0))
        self.sync_mempools(flush_scheduler=False)
        self.mine()
        self.sync_blocks()
        assert_equal(node1.getblock(node1.getbestblockhash())["version"], 16)
        outputs = [out for out in node1.getrawtransaction(paid, 1)["vout"] if out["scriptPubKey"]["hex"] == script.hex()]
        assert_equal(len(outputs), 1)
        assert_equal(outputs[0]["scriptPubKey"]["type"], "twopartaddress")
        coin = (paid, outputs[0]["n"], Decimal("5"))

        shown = TxShownTwoPartAddress(owner_id)
        other_shown = TxShownTwoPartAddress(other_id)

        def entry(key=OWNER_KEY, inputs=(0,)):
            return TxSignatureEntry(SLH_DSA_SHA2_128S, key, list(inputs), NO_SIGNATURE)

        def section(addresses=(shown,), entries=None):
            return TxSignatureSection(list(addresses), [entry()] if entries is None else list(entries))

        self.log.info("A spend of it that breaks one rule is refused for that rule")
        cases = [
            ("no section, in a version 2 transaction",
             self.spend_of(coin, version=2), SECTION_REFUSED + "bad-txns-new-form-input-no-sigsection"),
            ("version 3 written with no section",
             self.spend_of(coin), "a version 3 transaction with no signature section"),
            ("a section that shows no address",
             self.spend_of(coin, section=section(addresses=())), SECTION_REFUSED + "bad-txns-sigsection-address-missing"),
            ("a section that shows another address",
             self.spend_of(coin, section=section(addresses=(other_shown,))),
             SECTION_REFUSED + "bad-txns-sigsection-address-mismatch"),
            ("a section that shows an address no input spends",
             self.spend_of(coin, section=section(addresses=(shown, other_shown))),
             SECTION_REFUSED + "bad-txns-sigsection-address-extra"),
            ("no entry",
             self.spend_of(coin, section=section(entries=())), SECTION_REFUSED + "bad-txns-sigsection-two-part-input"),
            ("an entry of a key that is not the owner's",
             self.spend_of(coin, section=section(entries=(entry(OTHER_KEY),))),
             SECTION_REFUSED + "bad-txns-sigsection-two-part-input"),
            ("an entry for a position that is no input",
             self.spend_of(coin, section=section(entries=(entry(inputs=(0, 1)),))),
             SECTION_REFUSED + "bad-txns-sigsection-entry-position"),
            ("an entry with no positions",
             self.spend_of(coin, section=section(entries=(entry(inputs=()),))),
             SECTION_REFUSED + "bad-txns-sigsection-entry-empty"),
            # The pool turns this one away as not standard before it reaches the rule, which refuses it too.
            ("a script in the input",
             self.spend_of(coin, section=section(), script_sig=b"\x51"),
             "AcceptToMemoryPool : nonstandard transaction input"),
        ]
        for description, raw_hex, log_line in cases:
            self.log.info("  %s", description)
            self.refused(raw_hex, log_line)

        self.log.info("A section over the relay bound is not standard, and one within it is judged by the rules")
        keys = [bytes([i]) * 32 for i in range(1, 22)]
        self.refused(self.spend_of(coin, section=section(entries=[entry(key) for key in keys])), NOT_STANDARD)
        self.refused(self.spend_of(coin, section=section(entries=[entry(key) for key in keys[:20]])), SECTION_REFUSED)

        self.log.info("A section right in every part but the signature is refused at the signature")
        self.refused(self.spend_of(coin, section=section()), "signature entry does not verify")
        self.refused_from_a_peer(self.spend_of(coin, section=section()), "signature entry does not verify",
                                 scored=True)

        self.log.info("The chain goes on, and the coin is still there")
        self.mine(2)
        self.sync_blocks()
        assert_equal(node1.getblockcount(), V16_HEIGHT + 2)
        assert_equal(node1.getrawmempool(), [])
        self.refused(self.spend_of(coin, section=section()), "signature entry does not verify")


if __name__ == '__main__':
    V16TransactionFormTest().main()

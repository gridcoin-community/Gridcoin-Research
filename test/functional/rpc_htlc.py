#!/usr/bin/env python3
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""RPC HTLC (Hash Time-Locked Contract) on regtest: construction, claim and refund.

Two isolated nodes, one under the rules of the chain's start and one with block
version 15 active from block 1. On each:

  - createhtlc returns a P2SH address + redeem script for a (receiver, sender,
    hash, timeout) tuple, echoing the hash/timeout back;
  - the P2SH address validates;
  - decodescript on the redeem script exposes Gridcoin's "htlc" detail object,
    whose hash/timeout/pubkeys match what createhtlc produced, with the size
    of the preimage the contract takes (32 bytes);
  - claimhtlc refuses a preimage of another size for that contract;
  - a funded contract is claimed with the preimage: the node's memory pool
    takes the claim and a block confirms it;
  - a funded contract is refunded, once with a lock that is a height and once
    with a lock that is a time: before the lock refundhtlc refuses, and from
    the first block or second it allows the memory pool takes the refund and a
    block confirms it;
  - createhtlc refuses a timeout below 17 and a timeout above the 32-bit maximum;
  - a contract in the form earlier versions wrote, which has no size check on
    the preimage, is loaded with addredeemscript and funded: decodescript shows
    it without a preimage size, it is claimed with a preimage of 6 bytes, and
    another one is refunded.
"""

import hashlib

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# The lock of the refund by height, in blocks above the height at which its contract is made.
LOCK_BLOCKS = 5

# The lock of the refund by time, in seconds after the time at which its contract is made.
LOCK_SECONDS = 600

# The size check at the start of the claim branch of the contract createhtlc writes, in hex:
# OP_SIZE <32> OP_EQUALVERIFY.
SIZE_CHECK = "82012088"


class RpcHtlcTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        common = ["-staking=0", "-connect=0", "-listen=0"]
        self.extra_args = [common, common + ["-blockv15height=1"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def mine(self, node, sink, blocks=1):
        for _ in range(blocks):
            node.setmocktime(node.mock_now() + 64)
            node.generatetoaddress(1, sink)

    def fund(self, node, sink, receiver, sender, digest, timeout):
        """Make a contract funded with 10 GRC, confirm it, and return its txid and output index."""
        htlc = node.createhtlc(receiver, sender, digest, timeout, 10)
        tx = node.getrawtransaction(htlc["txid"], 1)
        vout = [o["n"] for o in tx["vout"] if htlc["p2sh_address"] in o["scriptPubKey"].get("addresses", [])]
        assert_equal(len(vout), 1)
        self.mine(node, sink)
        assert node.getrawtransaction(htlc["txid"], 1)["confirmations"] >= 1
        return htlc["txid"], vout[0]

    def earlier_form(self, redeem_script):
        """The contract in the form earlier versions wrote: the same script without the size check."""
        assert_equal(redeem_script[:2], "63")  # OP_IF
        assert_equal(redeem_script[2:10], SIZE_CHECK)
        return redeem_script[:2] + redeem_script[10:]

    def fund_script(self, node, sink, redeem_script):
        """Load a redeem script, pay 10 GRC to it, confirm the payment, and return its txid and output index."""
        address = node.addredeemscript(redeem_script)
        txid = node.sendtoaddress(address, 10)
        tx = node.getrawtransaction(txid, 1)
        vout = [o["n"] for o in tx["vout"] if address in o["scriptPubKey"].get("addresses", [])]
        assert_equal(len(vout), 1)
        self.mine(node, sink)
        assert node.getrawtransaction(txid, 1)["confirmations"] >= 1
        return txid, vout[0]

    def confirm_spend(self, node, sink, spend):
        """The memory pool holds the spend, and the next block confirms it."""
        assert spend["txid"] in node.getrawmempool(), spend
        self.mine(node, sink)
        assert spend["txid"] not in node.getrawmempool()
        assert node.getrawtransaction(spend["txid"], 1)["confirmations"] >= 1

    def run_node(self, node):
        sink = node.getnewaddress()
        node.generatetoaddress(12, sink)

        receiver = node.getnewaddress()
        sender = node.getnewaddress()
        preimage = bytes(range(32))
        digest = hashlib.sha256(preimage).hexdigest()
        timeout = node.getblockcount() + 100

        # --- createhtlc (unfunded) ---
        htlc = node.createhtlc(receiver, sender, digest, timeout)
        assert htlc.get("p2sh_address"), htlc
        assert htlc.get("redeem_script"), htlc
        assert_equal(htlc["hash"], digest)
        assert_equal(htlc["timeout"], timeout)
        self.log.info("createhtlc produced P2SH address %s", htlc["p2sh_address"])

        # --- the P2SH address is a valid Gridcoin address ---
        assert node.validateaddress(htlc["p2sh_address"])["isvalid"], htlc["p2sh_address"]

        # --- decodescript exposes the HTLC terms baked into the redeem script ---
        decoded = node.decodescript(htlc["redeem_script"])
        assert "htlc" in decoded, decoded
        terms = decoded["htlc"]
        assert_equal(terms["hash"], digest)
        assert_equal(terms["timeout"], timeout)
        assert_equal(terms["receiver_pubkey"], htlc["receiver_pubkey"])
        assert_equal(terms["sender_pubkey"], htlc["sender_pubkey"])
        assert_equal(terms["preimage_size"], 32)
        self.log.info("decodescript HTLC terms match createhtlc output")

        # --- claim: the preimage and the receiver's signature ---
        txid, vout = self.fund(node, sink, receiver, sender, digest, timeout)

        # The contract takes a preimage of 32 bytes and no other size.
        for size in (31, 33):
            assert_raises_rpc_error(-8, "The preimage must be 32 bytes for this contract",
                                    node.claimhtlc, txid, vout, bytes(range(size)).hex(), node.getnewaddress())
        assert_equal(node.getrawmempool(), [])

        claim = node.claimhtlc(txid, vout, preimage.hex(), node.getnewaddress())
        self.confirm_spend(node, sink, claim)
        self.log.info("claimhtlc confirmed in a block")

        # --- refund, lock by height: the sender's signature, from the block of the lock ---
        lock = node.getblockcount() + LOCK_BLOCKS
        txid, vout = self.fund(node, sink, receiver, sender, digest, lock)
        self.mine(node, sink, lock - 1 - node.getblockcount())
        assert_equal(node.getblockcount(), lock - 1)
        assert_raises_rpc_error(-25, "HTLC timeout height has not yet been reached",
                                node.refundhtlc, txid, vout, node.getnewaddress())
        assert_equal(node.getrawmempool(), [])

        self.mine(node, sink)
        assert_equal(node.getblockcount(), lock)
        refund = node.refundhtlc(txid, vout, node.getnewaddress())
        self.confirm_spend(node, sink, refund)
        self.log.info("refundhtlc by height refused before the lock and confirmed in a block from it")

        # --- refund, lock by time: from the second after the lock ---
        lock = node.mock_now() + LOCK_SECONDS
        txid, vout = self.fund(node, sink, receiver, sender, digest, lock)
        assert node.mock_now() < lock
        assert_raises_rpc_error(-25, "HTLC timeout has not yet passed",
                                node.refundhtlc, txid, vout, node.getnewaddress())
        assert_equal(node.getrawmempool(), [])

        node.setmocktime(lock + 1)
        refund = node.refundhtlc(txid, vout, node.getnewaddress())
        self.confirm_spend(node, sink, refund)
        self.log.info("refundhtlc by time refused before the lock and confirmed in a block after it")

        # --- createhtlc takes a timeout from 17 to the greatest lock time ---
        assert_raises_rpc_error(-8, "Timeout must be at least 17",
                                node.createhtlc, receiver, sender, digest, 16)
        assert node.createhtlc(receiver, sender, digest, 17).get("p2sh_address")
        assert_raises_rpc_error(-8, "Timeout must be at most 4294967295",
                                node.createhtlc, receiver, sender, digest, 2**32)
        assert node.createhtlc(receiver, sender, digest, 2**32 - 1).get("p2sh_address")

        # --- a contract in the form earlier versions wrote: claim with a preimage that is not 32 bytes ---
        short_preimage = b"secret"
        short_digest = hashlib.sha256(short_preimage).hexdigest()
        timeout = node.getblockcount() + 100
        script = self.earlier_form(node.createhtlc(receiver, sender, short_digest, timeout)["redeem_script"])

        terms = node.decodescript(script)["htlc"]
        assert_equal(terms["hash"], short_digest)
        assert_equal(terms["timeout"], timeout)
        assert "preimage_size" not in terms, terms

        txid, vout = self.fund_script(node, sink, script)
        claim = node.claimhtlc(txid, vout, short_preimage.hex(), node.getnewaddress())
        self.confirm_spend(node, sink, claim)
        self.log.info("claimhtlc of a contract in the earlier form, with a 6-byte preimage, confirmed in a block")

        # --- a contract in the form earlier versions wrote: refund ---
        lock = node.getblockcount() + LOCK_BLOCKS
        script = self.earlier_form(node.createhtlc(receiver, sender, short_digest, lock)["redeem_script"])
        txid, vout = self.fund_script(node, sink, script)
        self.mine(node, sink, lock - node.getblockcount())
        assert_equal(node.getblockcount(), lock)
        refund = node.refundhtlc(txid, vout, node.getnewaddress())
        self.confirm_spend(node, sink, refund)
        self.log.info("refundhtlc of a contract in the earlier form confirmed in a block")

    def run_test(self):
        for index, rules in enumerate(("rules of the chain's start", "block version 15 from block 1")):
            self.log.info("node %d: %s", index, rules)
            self.run_node(self.nodes[index])


if __name__ == "__main__":
    RpcHtlcTest().main()

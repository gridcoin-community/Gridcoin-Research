#!/usr/bin/env python3
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A manual research claim (MRC) requested by one node and paid by another's coinstake.

Two regtest nodes. node1 runs as a researcher (-forcecpid) and advertises a
beacon; node0 is an investor and does all the staking, including the two
superblocks (the second activates node1's beacon at magnitude 100). After a day
of accrual node1 sends an MRC request. The request is a contract transaction
bound to the current tip (its last_block_hash), so it is valid only for the very
next block, and the miner refuses to pay an MRC for its own CPID: node0, staking
as an investor, is the one that can pay it.

Asserted on the block node0 stakes: the claim's MRC map names node1's CPID, the
coinstake carries an output for the request's research subsidy minus its fee to
node1's beacon address, node1's wallet sees that output, and the block minted
block subsidy plus the whole research subsidy (payout plus the fee split between
staker and foundation). Before the request the same node's block carried no
such output, which is what the comparison is against. getblock's
mrc_foundation_fees and mrc_staker_fees for that block, and getmrcinfo's
mrc_total_foundation_fees and mrc_total_staker_fees for node1's CPID, give the
fee split: the foundation's share is the request's fee times 4/5, truncated to
whole Halfords, and the staker has the rest.

The lifetime and network RPCs count the request's research subsidy, before its
fee: lifetime lists the block for node1's CPID and for no other, and network's
two-week research total rises by the subsidy.

With --v15 both nodes run the block version 15 rules from block 1. From block
version 15 block validation also requires that a block's MRCs not include its
claim's CPID; node0's investor claim names no CPID, so both nodes accept the
block that pays node1's request.

With --v15-at-payment the block that pays the request is the first of block
version 15: the request is made on the last block below it.

A block pays MRCs of one version, 2 from block version 15 and 1 below it, and a
wallet makes a request of the version of the block that would pay it. So the
request is of version 2 in both of those runs, and of version 1 in the plain
run.
"""

from decimal import Decimal

from test_framework.messages import COIN
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, assert_raises_rpc_error, satoshi_round

CPID = "00010203040506070809101112131415"
# A CPID that earns nothing here.
OTHER_CPID = "15141312111009080706050403020100"

# See feature_beacon_activation.py for both constants.
STAKE_TIMESTAMP_MASK = 15
SUPERBLOCK_SPACING = 43200

# A day of accrual at magnitude 100 before the request; also well past the
# regtest MRCZeroPaymentInterval (10 minutes), after which the fee is a fraction
# of the reward rather than all of it (createmrcrequest refuses reward == fee
# off testnet).
ACCRUAL_SPAN = 86400

# The height of the block that pays the request: five blocks to node0, the
# block with the advertisement, two superblock blocks and the control block
# come before it.
PAYMENT_HEIGHT = 10


class MrcTest(GridcoinTestFramework):
    def add_options(self, parser):
        parser.add_argument("--v15", dest="v15", default=False, action="store_true",
                            help="run the block version 15 rules from block 1")
        parser.add_argument("--v15-at-payment", dest="v15_at_payment", default=False, action="store_true",
                            help="run the block version 15 rules from the block that pays the request")

    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        common = ["-staking=0"]
        if self.options.v15:
            common.append("-blockv15height=1")
        elif self.options.v15_at_payment:
            common.append(f"-blockv15height={PAYMENT_HEIGHT}")
        self.extra_args = [common[:], common + [f"-forcecpid={CPID}"]]

    def setup_network(self):
        # The framework gives each node a BOINC data directory of its own whose
        # client_state.xml names no project (initialize_datadir in
        # test_framework/util.py). node1's CPID comes from -forcecpid, and
        # node0 gets no CPID, so it stays an investor.
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()
        self.connect_nodes(0, 1)

    def advance_to_slot(self, seconds=64):
        """Move both nodes' mocktime forward onto one stake-timestamp boundary.

        A jump longer than the peer timeout (TIMEOUT_INTERVAL in net.h, 20
        minutes on the adjusted clock, which setmocktime pins) makes each node
        see the other as silent for that long and drop the link, so after such
        a jump the link is re-made. The jump itself has moved the accepting
        node past its inbound rate-limit window (see disconnect_nodes).
        """
        node0, node1 = self.nodes
        tip_time = node0.getblock(node0.getbestblockhash())["time"]
        slot = (tip_time + seconds) & ~STAKE_TIMESTAMP_MASK
        for node in self.nodes:
            node.setmocktime(slot)
        if seconds > 20 * 60:
            self.wait_until(lambda: node0.getconnectioncount() == 0
                            and node1.getconnectioncount() == 0, timeout=30)
            self.connect_nodes(0, 1)
        return slot

    def stake_and_sync(self):
        """node0 stakes one block on the current slot; both nodes see it."""
        node0 = self.nodes[0]
        node0.generatetoaddress(1, node0.getnewaddress())
        self.sync_blocks()
        return node0.getblock(node0.getbestblockhash(), True)

    def run_test(self):
        node0, node1 = self.nodes

        node0.generatetoaddress(5, node0.getnewaddress())
        self.sync_blocks()

        self.log.info("node1 advertises its beacon; node0 carries it in a block")
        self.advance_to_slot()
        advertised = node1.advertisebeacon()
        assert_equal(advertised["result"], "SUCCESS")
        public_key = advertised["public_key"]
        self.sync_mempools(flush_scheduler=False)
        self.stake_and_sync()
        assert_equal(len(node1.beaconstatus(CPID)["pending"]), 1)

        self.log.info("two superblocks from node0: the second activates the beacon")
        self.advance_to_slot()
        node0.generatesuperblock({CPID: 100})
        self.sync_blocks()
        self.advance_to_slot(SUPERBLOCK_SPACING + 600)
        node0.generatesuperblock({CPID: 100}, None, [public_key])
        self.sync_blocks()
        active = node1.beaconstatus(CPID)["active"]
        assert_equal(len(active), 1)
        assert_equal(active[0]["magnitude"], 100)
        beacon_address = active[0]["address"]
        assert_equal(node1.validateaddress(beacon_address)["ismine"], True)

        self.log.info("control: a block with no request pays nothing beyond the block subsidy")
        self.advance_to_slot(ACCRUAL_SPAN)
        control = self.stake_and_sync()
        assert_equal(control["claim"]["m_mrc_tx_map_size"], 0)
        block_subsidy = Decimal(control["claim"]["block_subsidy"])
        assert_equal(Decimal(str(control["mint"])), block_subsidy)

        # The control block is the last below the block that pays the request.
        assert_equal(node0.getblockcount(), PAYMENT_HEIGHT - 1)
        v15_payment = self.options.v15 or self.options.v15_at_payment
        assert_equal(control["version"], 15 if self.options.v15 else 14)

        # No block has paid the CPID a research reward yet.
        assert_equal([node.lifetime(CPID) for node in self.nodes], [{}, {}])
        two_weeks_before = node0.network()["research_paid_two_weeks"]

        self.log.info("node1 requests an MRC for its accrued reward")
        self.advance_to_slot()
        # A dry run on the empty queue: nothing pending, the request would be
        # first, and the queue is short of the block's MRC limit. assert_equal
        # takes 0 for False and 1 for True, so outstanding_request and
        # mrcs_in_queue are also checked for their JSON type.
        r0 = node1.createmrcrequest(True)
        assert_equal(r0["outstanding_request"], False)
        assert r0["outstanding_request"] is False, r0["outstanding_request"]
        assert_equal(r0["mrcs_in_queue"], 0)
        assert type(r0["mrcs_in_queue"]) is int, r0["mrcs_in_queue"]
        assert_equal(r0["pos"], 1)
        assert_equal(r0["head_fee"], 0)
        assert_equal(r0["tail_fee"], 0)
        assert_equal(r0["pay_limit_position_fee"], "N/A")
        request = node1.createmrcrequest()
        mrc = request["mrc"]
        assert_equal(mrc["cpid"], CPID)
        # The request is of the version of the block that pays it.
        assert_equal(mrc["version"], 2 if v15_payment else 1)
        research_subsidy = Decimal(mrc["research_subsidy"])
        fee = Decimal(mrc["fee"])
        assert_greater_than(research_subsidy, 0)
        assert_greater_than(fee, 0)
        assert_greater_than(research_subsidy, fee)
        assert_equal(mrc["last_block_hash"], node0.getbestblockhash())
        txid = request["txid"]
        self.sync_mempools(flush_scheduler=False)
        assert txid in node0.getrawmempool()

        # A dry run with the request pending: it is the queue's only entry, so
        # it is first, head and tail are its fee, and the queue is short of the
        # block's MRC limit (9 on regtest).
        r1 = node1.createmrcrequest(True)
        assert_equal(r1["outstanding_request"], True)
        assert r1["outstanding_request"] is True, r1["outstanding_request"]
        assert_equal(r1["mrcs_in_queue"], 1)
        assert type(r1["mrcs_in_queue"]) is int, r1["mrcs_in_queue"]
        assert_equal(r1["pos"], 1)
        assert_equal(r1["limit"], 9)
        assert_equal(r1["pay_limit_position_fee"], "N/A")
        assert_equal(r1["head_fee"], fee)
        assert_equal(r1["tail_fee"], fee)

        # A second, non-dry request is refused while the first is pending.
        assert_raises_rpc_error(-1, "Outstanding MRC request already present in the mempool for CPID.",
                                node1.createmrcrequest)

        self.log.info("node0's next coinstake pays the request to node1's beacon address")
        paid = self.stake_and_sync()
        # stake_and_sync returns once node1 holds the block too, so both nodes
        # accepted it, under the version 15 rules with --v15.
        assert_equal(paid["version"], 15 if v15_payment else 14)
        assert_equal(node0.getblockcount(), PAYMENT_HEIGHT)
        claim = paid["claim"]
        assert_equal(claim["m_mrc_tx_map_size"], 1)
        # The bound MRC must be node1's, not merely counted: the claim decodes
        # the paid requests under "mrcs", each carrying its CPID.
        assert_equal(len(claim["mrcs"]), 1)
        assert_equal(claim["mrcs"][0]["cpid"], CPID)
        assert_equal(node0.getrawmempool(), [])

        self.log.info("lifetime and network count the request's research subsidy")
        paid_blocks = {str(PAYMENT_HEIGHT): research_subsidy}
        assert_equal([node.lifetime(CPID) for node in self.nodes], [paid_blocks, paid_blocks])
        assert_equal(node0.lifetime(OTHER_CPID), {})
        # The daily average is a fourteenth of the total, with what is below a
        # satoshi dropped.
        network = node0.network()
        two_weeks = two_weeks_before + research_subsidy
        assert_equal([network["research_paid_two_weeks"], network["research_paid_daily_average"]],
                     [two_weeks, satoshi_round(two_weeks / 14)])

        # getblock's verbose "tx" entries are objects here, not txid strings.
        coinstake_entry = paid["tx"][1]
        coinstake_txid = coinstake_entry["txid"] if isinstance(coinstake_entry, dict) else coinstake_entry
        coinstake = node0.getrawtransaction(coinstake_txid, True)
        payout = research_subsidy - fee
        payout_outputs = [
            out for out in coinstake["vout"]
            if Decimal(str(out["value"])) == payout
            and beacon_address in out["scriptPubKey"].get("addresses", [])
        ]
        assert_equal(len(payout_outputs), 1)

        # The whole research subsidy is minted: the payout to node1 plus the MRC
        # fee, which the staker and the foundation split between them. The only
        # other thing in the block is the request transaction itself, whose
        # network fee the coinstake also collects.
        request_fee = abs(Decimal(str(node1.gettransaction(txid)["fee"])))
        assert_greater_than(request_fee, 0)
        assert_equal(Decimal(str(paid["mint"])), block_subsidy + research_subsidy + request_fee)

        self.log.info("getblock and getmrcinfo give the fee split of the request")
        # The foundation's share is the request's MRC fee (not the network fee
        # of its transaction) times 4/5, truncated to whole Halfords; the
        # staker has the rest.
        fee_sat = int(fee * COIN)
        foundation_fees = Decimal(fee_sat * 4 // 5) / COIN
        staker_fees = Decimal(fee_sat - fee_sat * 4 // 5) / COIN
        assert_equal(Decimal(str(paid["mrc_foundation_fees"])), foundation_fees)
        assert_equal(Decimal(str(paid["mrc_staker_fees"])), staker_fees)
        # With no CPID given, getmrcinfo reports on node1's own, its -forcecpid.
        info = node1.getmrcinfo(False)
        assert_equal(Decimal(str(info["mrc_total_foundation_fees"])), foundation_fees)
        assert_equal(Decimal(str(info["mrc_total_staker_fees"])), staker_fees)

        self.log.info("node1's wallet sees the payout as a spendable output")
        # Coinstake outputs are mature at once under -regtest
        # (CMerkleTx::GetBlocksToMaturity), so the payout is already unspent
        # and spendable from node1's point of view.
        received = [
            u for u in node1.listunspent(0)
            if u["txid"] == coinstake_txid and u["address"] == beacon_address
            and Decimal(str(u["amount"])) == payout
        ]
        assert_equal(len(received), 1)
        self.log.info("MRC paid: %s research subsidy, %s fee, %s to the requester",
                      research_subsidy, fee, payout)


if __name__ == "__main__":
    MrcTest().main()

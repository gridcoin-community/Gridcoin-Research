#!/usr/bin/env python3
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Votes claim the wallet's own recirculated change by its origin (v15 polls).

The wallet claims only outputs with at least CLAIM_DEPTH confirmations
(CWalletTx::IsConfirmed). For polls that start at or after the v15 height, the
tally follows a claimed output through a coinstake and through any vote
transaction to their outputs at the same address. A young output that one of
the wallet's own votes or coinstakes paid back to the address of one of its
inputs is therefore claimed by naming that input (its origin) once the input
has the usual confirmations; the tally walks forward from it. A claim never
names an outpoint younger than CLAIM_DEPTH.

node0 holds the regtest premine and creates the polls; node2 stakes the blocks.
The voters:

  - node1 starts with a single coin: immediate re-votes (on a poll mined in the
    block at exactly V15_HEIGHT), votes on two polls in one sitting, a vote in
    the block after its coin stakes, a plain send of its coin to its own
    address, votes cast before its last vote confirms, and finally a poll that
    started before v15, which its single coin cannot vote on;
  - node3 holds 30 small coins and one large one;
  - node4 holds one large coin and a few small ones, and chains votes deeper
    than the trace limit;
  - node5 holds an ordinary coin and a 2-of-2 multisig output of its own keys,
    and later a second ordinary coin;
  - node6 holds a single coin and splits its stakes (-enablestakesplit), so
    several young outputs trace to one origin;
  - node7 holds 1.01 and 0.5 GRC at one address, so its first vote spends both;
    at the end it holds 1000 and 1.07 GRC;
  - node8 holds 1.012 GRC at a single-key address and 1.015 GRC at a multisig
    address of its own keys, so its first vote spends both; at the end it holds
    1000, 0.5 and 0.05 GRC, then 1000 and 10 GRC. It runs with -paytxfee=0;
  - node9 holds only a multisig output of its own keys that it has just
    received, and later a smaller coin at a single-key address too;
  - node10 holds three equal coins, so the change of a vote that spends one of
    them is smaller than the others;
  - node11 holds three equal coins at three addresses, and votes on v15 polls
    and on polls that started before v15 before the first vote confirms.

node3 also votes again before a block confirms its first vote, on one poll and
then on two: the second claim names the first vote's mature input through that
vote's unconfirmed change. node10 re-votes before its first vote confirms, and
on a second poll once its first vote has one confirmation: each re-vote pays its
fee from the first vote's change, not from a larger coin, so it spends that
vote's change and cannot confirm before it. node11 votes on a v15 poll, then on
a poll that started before v15, then re-votes on the v15 poll: the re-vote pays
from the change of the vote it replaces, not from the larger change of the vote
on the older poll. A poll mined one block before V15_HEIGHT keeps the earlier
rules, so node1's single coin cannot vote on it, and its vote there after a vote
on a v15 poll waits for the confirmations.

The tally of a poll that started before v15 gives no weight to a claimed coin
that the vote itself spends. When the largest-first choice would spend one, the
fee of such a vote comes from one other coin if it can: the smallest single-key
coin that covers it and that the claim does not name, a confirmed one first, or
else the smallest claimed coin that covers it.

Weights are compared with each voter's unspent outputs once its votes are
confirmed and buried. The weight that a vote adds to a poll that started before
v15 is mostly measured as a rise, because several voters share those polls.
"""

from decimal import Decimal

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, assert_raises_rpc_error

STAKE_TIMESTAMP_MASK = 15
# Block spacing on the mock clock: close to the 90 s target, so the difficulty
# stays where node2's weight can meet it on every block.
SPACING = 96

V15_HEIGHT = 30
POLL_DAYS = 7
CLAIM_DEPTH = 10
# The wallet's limit on how many of its own vote or coinstake transactions it
# traces back through to find a claimable origin (MAX_TRACE_DEPTH, builders.cpp).
MAX_TRACE_DEPTH = 64
# How many votes scenario_trace_limit casts in each block, so that a chain of
# MAX_TRACE_DEPTH votes fits in fewer than CLAIM_DEPTH blocks.
VOTES_PER_BLOCK = 8
# node1's single coin, which node1 also stakes: at the regtest minimum
# difficulty 50000 GRC finds a kernel on every stake slot.
FUNDING = Decimal("50000")
FRAGMENTS = 30
FRAGMENT = Decimal("2")
LARGE = Decimal("1000")
SMALL = Decimal("10")
MULTISIG_FUNDING = Decimal("2")
# A vote's burn for one claimed output is 0.021 GRC, and on a v15 poll the
# largest-first fee selection wants burn + 1 GRC, so a largest coin below
# 1.021 GRC takes a second.
TWO_INPUT_LARGE = Decimal("1.01")
TWO_INPUT_SMALL = Decimal("0.5")
# Both below burn + 1 GRC, so node8's first vote spends both; the multisig coin
# is the larger, and the change still goes to the single-key coin's address.
MIXED_SINGLE_KEY = Decimal("1.012")
MIXED_MULTISIG = Decimal("1.015")
FEE = Decimal("0.01")
# The wallet's refusal of a vote on a poll that started before v15 whose fee
# spends every coin its claim names (VoteBuilder::BuildContractTx).
NO_WEIGHT = "This vote would carry no weight"
# The three coins of node10 and of node11.
EQUAL = Decimal("1000")
# A coin sent to node10 that is too young to be claimed when it pays a fee.
YOUNG = Decimal("5")
# The confirmations a received coin needs before the wallet spends it.
SPEND_DEPTH = 3
# node5's second single-key coin, and node9's only one.
SECOND_COIN = Decimal("500")
UNDER_MULTISIG = Decimal("1.5")
# node7's small coin at the end: it pays for three votes in a row, and before the
# last of them it is worth less than burn + 1 GRC.
SHRINKING = Decimal("1.07")
# node8's small coins at the end. Its vote claims one output, so a coin that
# spares it has to cover 0.021 GRC of burn and 0.101 GRC for the size fee of the
# largest standard transaction: the first does, the second does not.
COVERS_THE_FEE = Decimal("0.5")
UNDER_THE_FEE = Decimal("0.05")
# Votes on an older poll between a vote on a v15 poll and its re-vote.
OLDER_POLL_VOTES = 16

# addpoll arguments: the weight type is passed as PollWeightType - 1, so 1 is
# BALANCE; response type 2 is SINGLE_CHOICE. SURVEY is the one poll type that
# may weigh by balance alone, which keeps magnitude and superblocks out of it.
WEIGHT_BALANCE = 1
RESPONSE_SINGLE_CHOICE = 2


class VoteOriginClaimsTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 12
        self.chain = "regtest"
        self.setup_clean_chain = True
        common = ["-staking=0", f"-blockv15height={V15_HEIGHT}", "-debug=vote"]
        self.extra_args = [common[:] for _ in range(self.num_nodes)]
        self.extra_args[6].append("-enablestakesplit=1")
        self.extra_args[8].append("-paytxfee=0")

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()
        self.connect_all()

    def connect_all(self):
        # Two hubs, so no node holds more than six links: past six, a node drops
        # every link older than two hours on its clock (CConnman inactivity check).
        for i in (1, 2, 3, 4, 5, 11):
            self.connect_nodes(0, i)
        for i in (6, 7, 8, 9, 10):
            self.connect_nodes(2, i)

    def stake(self, node=None):
        """Stake one block SPACING seconds on (node2 unless told) and sync all nodes.

        Every pending transaction is stamped before the new slot, so the block
        carries them (see advance_to_next_stake_slot).
        """
        node = node or self.nodes[2]
        now = max(n.mock_now() for n in self.nodes)
        target = (now + SPACING) & ~STAKE_TIMESTAMP_MASK
        for n in self.nodes:
            n.advance_mocktime_to(target)
        node.generatetoaddress(1, node.getnewaddress())
        self.sync_blocks(wait=0.1)

    def confirm(self, node=None):
        """Carry the mempool into the next block."""
        self.sync_mempools(wait=0.1, flush_scheduler=False)
        self.stake(node)

    def bury(self):
        """Stake CLAIM_DEPTH blocks, so the newest coins can be claimed."""
        for _ in range(CLAIM_DEPTH):
            self.stake()

    def send_raw(self, node, inputs, outputs):
        raw = node.createrawtransaction(
            [{"txid": u["txid"], "vout": u["vout"]} for u in inputs], outputs)
        signed = node.signrawtransactionwithwallet(raw)
        assert_equal(signed["complete"], True)
        return node.sendrawtransaction(signed["hex"])

    def take_premine_off_shared_key(self):
        """Take the premine off the key every regtest node holds.

        init.cpp plants the premine key in every regtest wallet, so node1 would
        otherwise own node0's coins and vote with them. node0 spends nine premine
        outputs to its own addresses and node2's in a block it stakes with the
        tenth, then spends that block's coinstake output, which returns to the
        shared key, in a block node2 stakes. The premine outputs are the ones with
        more confirmations than the chain height (see feature_reorg_conflicted.py).
        """
        node0, node1, node2 = self.nodes[:3]
        premine = [u for u in node0.listunspent(0) if u["confirmations"] > node0.getblockcount()]
        assert_equal(len(premine), 10)
        spent = premine[:9]
        outputs = {node0.getnewaddress(): Decimal("150000") for _ in range(2)}
        outputs.update({node2.getnewaddress(): Decimal("150000") for _ in range(3)})
        outputs[node2.getnewaddress()] = sum(u["amount"] for u in spent) - Decimal("750000") - FEE
        self.send_raw(node0, spent, outputs)
        self.confirm(node0)

        shared = node1.listunspent(0)
        assert_equal(len(shared), 1)
        self.send_raw(node0, shared, {node0.getnewaddress(): shared[0]["amount"] - FEE})
        self.confirm()
        assert_equal(node1.listunspent(0), [])

    def add_poll(self, title):
        poll = self.nodes[0].addpoll("survey", title, POLL_DAYS, "Which?", "A;B",
                                     WEIGHT_BALANCE, RESPONSE_SINGLE_CHOICE,
                                     "https://gridcoin.us")
        self.confirm()
        return poll["id"]

    def results(self, poll_id):
        return self.nodes[1].getpollresults(poll_id)

    @staticmethod
    def claimed(voter, txid):
        """The outpoints a vote's balance claim names, as (txid, vout) pairs."""
        return [(o["txid"], o["offset"])
                for address in voter.getvotingclaim(txid)["balance_claim"]
                for o in address["outpoints"]]

    def cast(self, voter, poll, choice):
        """Vote now and return the vote's txid.

        Checked before the vote is mined, while the chain is where the wallet
        built the claim: every outpoint the claim names has at least CLAIM_DEPTH
        confirmations.
        """
        txid = voter.votebyid(poll, choice)["vote_txid"]
        for outpoint in self.claimed(voter, txid):
            depth = voter.gettransaction(outpoint[0])["confirmations"]
            assert depth >= CLAIM_DEPTH, (outpoint, depth)
        return txid

    @staticmethod
    def outpoints(unspent):
        return [(u["txid"], u["vout"]) for u in unspent]

    @staticmethod
    def inputs(voter, txid):
        """The outpoints a transaction spends, as (txid, vout) pairs."""
        return [(i["txid"], i["vout"]) for i in voter.getrawtransaction(txid, 1)["vin"]]

    def weight(self, poll):
        return self.results(poll)["total_weight"]

    def send_all_away(self, node):
        """Send everything the node holds to node0."""
        coins = node.listunspent(0)
        self.send_raw(node, coins, {self.nodes[0].getnewaddress(): sum(u["amount"] for u in coins) - FEE})
        self.confirm()
        assert_equal(node.listunspent(0), [])

    @staticmethod
    def own_multisig_address(node):
        """A 2-of-2 multisig (P2SH) address of two of the node's own keys."""
        keys = [node.validateaddress(node.getnewaddress())["pubkey"] for _ in range(2)]
        return node.addmultisigaddress(2, keys)

    def fund_voters(self):
        """Fund the voters from node0; return node5's multisig outpoint, node4's
        large coin and node8's multisig outpoint."""
        node0 = self.nodes[0]
        single, fragmented, deep, multisig, splitter, sub_coin, mixed, equal, three_equal = (
            self.nodes[i] for i in (1, 3, 4, 5, 6, 7, 8, 10, 11))
        for voter in (single, fragmented, deep, multisig, splitter, sub_coin, mixed, equal, three_equal):
            assert_equal(voter.listunspent(0), [])

        p2sh = self.own_multisig_address(multisig)
        mixed_p2sh = self.own_multisig_address(mixed)
        deep_large = deep.getnewaddress()
        sub_coin_address = sub_coin.getnewaddress()

        outputs = {single.getnewaddress(): FUNDING, splitter.getnewaddress(): FUNDING}
        outputs.update({fragmented.getnewaddress(): FRAGMENT for _ in range(FRAGMENTS)})
        outputs[fragmented.getnewaddress()] = LARGE
        outputs[deep_large] = LARGE
        outputs.update({deep.getnewaddress(): SMALL for _ in range(3)})
        outputs[multisig.getnewaddress()] = LARGE
        outputs[p2sh] = MULTISIG_FUNDING
        outputs[sub_coin_address] = TWO_INPUT_LARGE
        outputs[mixed.getnewaddress()] = MIXED_SINGLE_KEY
        outputs[mixed_p2sh] = MIXED_MULTISIG
        outputs.update({equal.getnewaddress(): EQUAL for _ in range(3)})
        outputs.update({three_equal.getnewaddress(): EQUAL for _ in range(3)})
        txid = node0.sendmany("", outputs)
        # sendmany pays each address once; the second coin at node7's address
        # comes in its own transaction.
        node0.sendtoaddress(sub_coin_address, TWO_INPUT_SMALL)
        self.confirm()

        vouts = node0.getrawtransaction(txid, 1)["vout"]

        def outpoint_to(address):
            found = [o["n"] for o in vouts if o["scriptPubKey"].get("addresses") == [address]]
            assert_equal(len(found), 1)
            return (txid, found[0])

        return outpoint_to(p2sh), outpoint_to(deep_large), outpoint_to(mixed_p2sh)

    def scenario_single_coin_immediate_revotes(self, voter, poll):
        """Single coin: vote, then two re-votes without waiting; the newest vote
        carries the coin, and every claim names the coin's mature origin."""
        coin = self.outpoints(voter.listunspent(0))
        assert_equal(len(coin), 1)
        votes = []
        for choice in (0, 1, 0):
            votes.append(self.cast(voter, poll, choice))
            self.confirm()
        self.bury()
        for txid in votes:
            assert_equal(self.claimed(voter, txid), coin)
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["total_weight"], held)
        assert_equal(result["responses"][0]["weight"], held)
        assert_equal(result["responses"][1]["weight"], 0)
        assert_equal((result["invalid_votes"], result["superseded_votes"]), (0, 2))

    def scenario_two_polls_in_one_sitting(self, voter):
        """Vote on A then immediately on B, then immediately re-vote A: both polls
        carry the coin."""
        poll_a, poll_b = self.add_poll("sitting a"), self.add_poll("sitting b")
        self.cast(voter, poll_a, 0)
        self.confirm()
        self.cast(voter, poll_b, 1)
        self.confirm()
        self.cast(voter, poll_a, 1)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        assert_equal(self.results(poll_a)["total_weight"], held)
        assert_equal(self.results(poll_a)["responses"][1]["weight"], held)
        assert_equal(self.results(poll_b)["total_weight"], held)

    def scenario_vote_right_after_stake(self, voter, split=False):
        """The coin stakes and the wallet votes in the next block: the claim names
        the staked input, and the vote carries the coinstake output. When the
        stake splits, every split output traces to that input, named once."""
        poll = self.add_poll("after split stake" if split else "after stake")
        staked = self.outpoints(voter.listunspent(0))
        assert_equal(len(staked), 1)
        self.stake(voter)
        assert_equal(len(voter.listunspent(0)) > 1, split)
        txid = self.cast(voter, poll, 0)
        assert_equal(self.claimed(voter, txid), staked)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        assert_equal(self.results(poll)["total_weight"], held)

    def scenario_fragmented_wallet(self, voter, fragments):
        """A wallet with 30 small coins and one large one re-votes immediately: the
        claim lists every coin, and the new answer carries them all."""
        poll = self.add_poll("fragmented")
        self.cast(voter, poll, 0)
        self.confirm()
        txid = self.cast(voter, poll, 1)
        self.confirm()
        self.bury()
        assert_equal(len(self.claimed(voter, txid)), fragments + 1)
        held = sum(u["amount"] for u in voter.listunspent(0) if u["amount"] >= 1)
        result = self.results(poll)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal(result["responses"][0]["weight"], 0)

    def scenario_revote_before_the_block(self, voter):
        """A wallet with many coins re-votes before its first vote confirms. The
        re-vote's claim names the first vote's mature input through that vote's
        unconfirmed change, so once both confirm the new answer carries the
        whole holding and the first vote is superseded."""
        poll = self.add_poll("re-vote before the block")
        first = self.cast(voter, poll, 0)
        second = self.cast(voter, poll, 1)
        spent = {(i["txid"], i["vout"]) for i in voter.getrawtransaction(first, 1)["vin"]}
        assert spent & set(self.claimed(voter, second)), "the re-vote names none of the first vote's inputs"
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0) if u["amount"] >= 1)
        result = self.results(poll)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal(result["responses"][0]["weight"], 0)
        assert_equal(result["total_weight"], held)
        assert_equal((result["invalid_votes"], result["superseded_votes"]), (0, 1))

    def scenario_equal_coins_revote(self, voter, title, blocks_between):
        """Equal coins: the wallet votes, then re-votes after `blocks_between`
        blocks. The first vote spends one coin and returns its change, which is
        smaller than the coins left. The re-vote pays its fee from that change, so
        it cannot confirm before the first vote, and once both confirm the new
        answer carries the whole holding."""
        poll = self.add_poll(title)
        first = self.cast(voter, poll, 0)
        change = [(first, o["n"]) for o in voter.getrawtransaction(first, 1)["vout"]
                  if o["scriptPubKey"].get("addresses")]
        assert_equal(len(change), 1)
        for _ in range(blocks_between):
            self.confirm()
        second = self.cast(voter, poll, 1)
        assert_equal([(i["txid"], i["vout"]) for i in voter.getrawtransaction(second, 1)["vin"]], change)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["total_weight"], held)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal((result["invalid_votes"], result["superseded_votes"]), (0, 1))

    def scenario_revote_after_a_vote_on_an_older_poll(self, voter, older_poll):
        """Three equal coins: the wallet votes on a v15 poll, then on a poll that
        started before v15, then re-votes on the v15 poll, all before the first
        vote confirms. The vote on the older poll is told to claim the two coins
        left and to pay its fee from one of them, which leaves the larger change
        and the other coin to carry its weight. The re-vote still pays its fee
        from the change of the vote it replaces, so it cannot confirm before that
        vote, and once all confirm the new answer carries the whole holding."""
        poll = self.add_poll("re-vote after a vote on an older poll")
        first = self.cast(voter, poll, 0)
        mature = self.outpoints(voter.listunspent(CLAIM_DEPTH))
        assert_equal(len(mature), 2)
        other = voter.votewithclaim(older_poll, [0], [{"txid": t, "vout": n} for t, n in mature],
                                    "%s:%d" % mature[0])["vote_txid"]
        assert_equal(self.inputs(voter, other), mature[:1])

        def change_of(txid):
            change = [(txid, o["n"], o["value"]) for o in voter.getrawtransaction(txid, 1)["vout"]
                      if o["scriptPubKey"].get("addresses")]
            assert_equal(len(change), 1)
            return change[0]

        first_change, other_change = change_of(first), change_of(other)
        # The vote on the older poll left the larger change.
        assert_greater_than(other_change[2], first_change[2])
        second = self.cast(voter, poll, 1)
        assert_equal([(i["txid"], i["vout"]) for i in voter.getrawtransaction(second, 1)["vin"]],
                     [first_change[:2]])
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["total_weight"], held)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal((result["invalid_votes"], result["superseded_votes"]), (0, 1))
        # The older poll counts the claimed coin that its vote did not spend.
        older = self.results(older_poll)
        assert_equal((older["total_weight"], older["invalid_votes"]), (EQUAL, 0))

    def scenario_older_poll_vote_pays_from_change(self, voter, older_poll):
        """Three coins: the wallet votes on a v15 poll, and before that vote
        confirms it votes on a poll that started before v15. The second vote claims
        the two mature coins left and pays its fee from the first vote's change,
        which it cannot claim, so both coins count. A re-vote on the v15 poll then
        carries the whole holding."""
        poll = self.add_poll("a v15 poll before a vote on an older one")
        coins = voter.listunspent(0)
        assert_equal(len(coins), 3)
        before = self.weight(older_poll)
        first = self.cast(voter, poll, 0)
        left = [u for u in coins if (u["txid"], u["vout"]) not in self.inputs(voter, first)]
        assert_equal(len(left), 2)
        change = [(u["txid"], u["vout"]) for u in voter.listunspent(0) if u["txid"] == first]
        assert_equal(len(change), 1)

        other = self.cast(voter, older_poll, 0)
        assert_equal(self.inputs(voter, other), change)
        assert_equal(sorted(self.claimed(voter, other)), sorted(self.outpoints(left)))

        self.cast(voter, poll, 1)
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, sum(u["amount"] for u in left))
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["total_weight"], held)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal((result["invalid_votes"], result["superseded_votes"]), (0, 1))

    def scenario_revote_after_many_votes_on_an_older_poll(self, voter, older_poll):
        """Three coins of nearly one size: the wallet votes on a v15 poll, then
        sixteen times on a poll that started before v15, then re-votes on the v15
        poll, all before the first vote confirms. Every vote pays its fee from the
        change of the one before, so the re-vote traces that change back through
        seventeen votes. It claims the whole holding, and the new answer carries
        all of it."""
        poll = self.add_poll("re-vote after many votes on an older poll")
        coins = self.outpoints(voter.listunspent(0))
        assert_equal(len(coins), 3)
        self.cast(voter, poll, 0)
        for _ in range(OLDER_POLL_VOTES):
            self.cast(voter, older_poll, 0)
        second = self.cast(voter, poll, 1)
        assert_equal(sorted(self.claimed(voter, second)), sorted(coins))
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal(result["responses"][0]["weight"], 0)
        assert_equal(result["total_weight"], held)
        assert_equal((result["invalid_votes"], result["superseded_votes"]), (0, 1))

    def receive_young_coin(self, voter):
        """Send the voter a coin that it can spend but not claim yet."""
        self.nodes[0].sendtoaddress(voter.getnewaddress(), YOUNG)
        self.confirm()
        for _ in range(SPEND_DEPTH - 1):
            self.stake()
        coins = [u for u in voter.listunspent(0) if u["amount"] == YOUNG]
        assert_equal([u["confirmations"] for u in coins], [SPEND_DEPTH])
        return (coins[0]["txid"], coins[0]["vout"])

    def scenario_older_poll_vote_pays_from_a_young_coin(self, voter, older_poll):
        """A vote on a poll that started before v15 pays its fee from a coin that is
        too young to be claimed, so every mature coin counts. The wallet's own
        unconfirmed change would cover the fee of a second vote too, and it is the
        smaller coin, but the confirmed one pays."""
        mature = voter.listunspent(CLAIM_DEPTH)
        assert_equal(len(mature), len(voter.listunspent(0)))
        before = self.weight(older_poll)
        young = self.receive_young_coin(voter)
        first = self.cast(voter, older_poll, 0)
        assert_equal(self.inputs(voter, first), [young])
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, sum(u["amount"] for u in mature))

        young = self.receive_young_coin(voter)
        # A send takes the smallest coin, here the first vote's change.
        sent = voter.sendtoaddress(self.nodes[0].getnewaddress(), 2)
        assert_equal([txid for txid, _ in self.inputs(voter, sent)], [first])
        change = [u["amount"] for u in voter.listunspent(0) if u["confirmations"] == 0]
        assert_equal(len(change), 1)
        assert_greater_than(change[0], 1)
        assert_greater_than(YOUNG, change[0])
        second = self.cast(voter, older_poll, 0)
        assert_equal(self.inputs(voter, second), [young])
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, sum(u["amount"] for u in mature))

    def scenario_two_polls_before_the_block(self, voter):
        """The same wallet votes on two polls before the first vote confirms: both
        polls carry the whole holding."""
        poll_a, poll_b = self.add_poll("before the block a"), self.add_poll("before the block b")
        self.cast(voter, poll_a, 0)
        self.cast(voter, poll_b, 1)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0) if u["amount"] >= 1)
        for poll in (poll_a, poll_b):
            result = self.results(poll)
            assert_equal(result["total_weight"], held)
            assert_equal(result["invalid_votes"], 0)

    def scenario_multisig_output(self, voter, multisig):
        """A 2-of-2 multisig output of the voter's own keys has no P2PK/P2PKH
        destination: no claim names it, and the votes beside it succeed and carry
        the voter's other coin."""
        poll = self.add_poll("multisig")
        # The wallet counts the output as its own, so it is among the vote's
        # candidate coins.
        assert multisig in self.outpoints(voter.listunspent(0))
        votes = [self.cast(voter, poll, 0)]
        self.confirm()
        votes.append(self.cast(voter, poll, 1))
        self.confirm()
        self.bury()
        for txid in votes:
            assert multisig not in self.claimed(voter, txid), txid
        unspent = voter.listunspent(0)
        assert multisig in self.outpoints(unspent)
        held = sum(u["amount"] for u in unspent if (u["txid"], u["vout"]) != multisig)
        result = self.results(poll)
        assert_equal(result["total_weight"], held)
        assert_equal(result["responses"][1]["weight"], held)

    def scenario_multisig_coin_does_not_pay(self, voter, multisig, older_poll):
        """Two claimed coins and a smaller multisig coin that covers the fee of a
        vote on a poll that started before v15. The change of a multisig coin would
        go to a new single-key address, so the smaller claimed coin pays instead and
        the poll counts the larger one."""
        self.nodes[0].sendtoaddress(voter.getnewaddress(), SECOND_COIN)
        self.confirm()
        self.bury()
        single = sorted(u["amount"] for u in voter.listunspent(0) if (u["txid"], u["vout"]) != multisig)
        assert_equal(len(single), 2)
        assert_equal(single[0], SECOND_COIN)
        before = self.weight(older_poll)
        self.cast(voter, older_poll, 0)
        assert multisig in self.outpoints(voter.listunspent(0))
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, single[1])

    def scenario_sub_coin_input(self, voter):
        """The first vote spends two coins at one address, 1.01 and 0.5 GRC. The
        immediate re-vote claims the change by the 1.01 GRC input alone, since a
        claim never names an output under 1 GRC, and it carries the change."""
        poll = self.add_poll("input under 1 GRC")
        unspent = voter.listunspent(0)
        assert_equal(sorted(u["amount"] for u in unspent), [TWO_INPUT_SMALL, TWO_INPUT_LARGE])
        assert_equal(len({u["address"] for u in unspent}), 1)
        large = [(u["txid"], u["vout"]) for u in unspent if u["amount"] == TWO_INPUT_LARGE]
        small = [(u["txid"], u["vout"]) for u in unspent if u["amount"] == TWO_INPUT_SMALL]
        first = self.cast(voter, poll, 0)
        self.confirm()
        spent = [(i["txid"], i["vout"]) for i in voter.getrawtransaction(first, 1)["vin"]]
        assert_equal(sorted(spent), sorted(large + small))
        second = self.cast(voter, poll, 1)
        assert_equal(self.claimed(voter, second), large)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal(result["responses"][0]["weight"], 0)
        assert_equal(result["total_weight"], held)

    def scenario_other_address_input(self, voter, multisig):
        """The first vote spends two coins at different addresses: 1.012 GRC at a
        single-key address and 1.015 GRC at a multisig address of the voter's own
        keys. The change goes to the single-key coin's address, though the
        multisig coin is the larger input. The immediate re-vote claims the
        change by the input at its own address only; the multisig input is never
        named as an origin, and the re-vote carries the change."""
        poll = self.add_poll("input at another address")
        single = [(u["txid"], u["vout"]) for u in voter.listunspent(0)
                  if (u["txid"], u["vout"]) != multisig]
        assert_equal(len(single), 1)
        first = self.cast(voter, poll, 0)
        self.confirm()
        spent = [(i["txid"], i["vout"]) for i in voter.getrawtransaction(first, 1)["vin"]]
        assert_equal(sorted(spent), sorted(single + [multisig]))
        second = self.cast(voter, poll, 1)
        assert_equal(self.claimed(voter, second), single)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal(result["responses"][0]["weight"], 0)
        assert_equal(result["total_weight"], held)

    def scenario_poll_one_block_before_v15(self, voter, early_poll):
        """A poll mined one block before V15_HEIGHT keeps the earlier rules. They
        give no weight to a claimed coin that the vote itself spends, so a wallet
        whose only coin would pay the fee is refused. Nor is a vote's change
        claimed by its origin: in the block after a vote on a v15 poll, a vote on
        the earlier poll is refused until that change has the usual
        confirmations."""
        assert_equal(len(voter.listunspent(0)), 1)
        assert_raises_rpc_error(None, NO_WEIGHT, voter.votebyid, early_poll, 0)

        self.cast(voter, self.add_poll("a v15 poll before the earlier one"), 0)
        self.confirm()
        assert_raises_rpc_error(None, f"need {CLAIM_DEPTH - 1} more confirmation",
                                voter.votebyid, early_poll, 0)

    def scenario_plain_send_to_self(self, voter):
        """A plain transaction, neither a vote nor a coinstake, pays the voter's only
        coin back to its own address. Only votes and coinstakes are traced, so the
        vote is refused until that output has the usual confirmations."""
        poll = self.add_poll("plain send to self")
        coin = voter.listunspent(0)
        assert_equal(len(coin), 1)
        self.send_raw(voter, coin, {coin[0]["address"]: coin[0]["amount"] - FEE})
        self.confirm()
        assert_raises_rpc_error(None, f"need {CLAIM_DEPTH - 1} more confirmation",
                                voter.votebyid, poll, 0)
        self.bury()

    def scenario_vote_before_the_change_confirms(self, voter, legacy_poll):
        """A single-coin wallet votes again before its last vote confirms, so its
        only coin is that vote's unconfirmed change. On a v15 poll the change is
        claimed by its origin at once, and both polls carry the whole coin; on a
        poll that started before v15 the change needs CLAIM_DEPTH confirmations."""
        poll_a, poll_b = self.add_poll("before the change confirms a"), self.add_poll("before the change confirms b")
        coin = self.outpoints(voter.listunspent(0))
        assert_equal(len(coin), 1)
        self.cast(voter, poll_a, 0)
        assert_equal(self.claimed(voter, self.cast(voter, poll_b, 0)), coin)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        assert_equal(self.results(poll_a)["total_weight"], held)
        assert_equal(self.results(poll_b)["total_weight"], held)

        self.cast(voter, poll_a, 1)
        assert_raises_rpc_error(None, f"need {CLAIM_DEPTH} more confirmation",
                                voter.votebyid, legacy_poll, 0)
        self.confirm()
        self.bury()

    def scenario_young_multisig_output_only(self, voter, poll):
        """A wallet whose only coin is a multisig output of its own keys, one
        block deep, has no single-key coin to wait for: the refusal names no
        number of confirmations."""
        p2sh = self.own_multisig_address(voter)
        self.nodes[0].sendtoaddress(p2sh, MULTISIG_FUNDING)
        self.confirm()
        unspent = voter.listunspent(0)
        assert_equal([(u["address"], u["confirmations"]) for u in unspent], [(p2sh, 1)])
        try:
            voter.votebyid(poll, 0)
        except JSONRPCException as e:
            assert_equal(e.error["message"], "No eligible outputs greater than 1 GRC.")
        else:
            raise AssertionError("a vote with no single-key coin was not refused")

    def scenario_larger_multisig_coin_pays(self, voter, older_poll):
        """A multisig coin larger than the only claimed coin pays the fee of a vote on
        a poll that started before v15. The largest-first selection spends no
        claimed coin here, so it is kept, and the claimed coin counts."""
        multisig = self.outpoints(voter.listunspent(0))
        assert_equal(len(multisig), 1)
        self.nodes[0].sendtoaddress(voter.getnewaddress(), UNDER_MULTISIG)
        self.confirm()
        self.bury()
        before = self.weight(older_poll)
        txid = self.cast(voter, older_poll, 0)
        assert_equal(self.inputs(voter, txid), multisig)
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, UNDER_MULTISIG)

    def scenario_trace_limit(self, voter, large):
        """Eight votes per block for eight blocks chain one lineage sixty-four votes
        deep inside the claim window. The next vote still traces it to the large
        coin; one more link puts the coin past the trace limit, and the vote after
        that skips the young coin. Once it matures the next vote carries it.

        One vote per block can never reach the limit (64 > the 10-block window), so
        the voter holds other mature coins that keep each vote claimable while the
        largest coin's change pays every fee (largest-first) and chains through
        the mempool."""
        poll_a, poll_b = self.add_poll("trace limit a"), self.add_poll("trace limit b")
        others = [u for u in voter.listunspent(0) if (u["txid"], u["vout"]) != large]
        assert_equal(len(others), 3)
        others_held = sum(u["amount"] for u in others)
        for _ in range(MAX_TRACE_DEPTH // VOTES_PER_BLOCK):
            for _ in range(VOTES_PER_BLOCK // 2):
                self.cast(voter, poll_a, 0)
                self.cast(voter, poll_b, 0)
            self.confirm()
            for poll in (poll_a, poll_b):
                result = self.results(poll)
                held = sum(u["amount"] for u in voter.listunspent(0))
                assert result["total_weight"] <= held, (result, held)

        self.log.info("  sixty-four links: the trace reaches the large coin at the last step it takes")
        txid = self.cast(voter, poll_a, 0)
        assert_equal(sorted(self.claimed(voter, txid)), sorted(self.outpoints(others) + [large]))
        self.confirm()

        self.log.info("  sixty-five links: past the trace limit the young coin is skipped")
        txid = self.cast(voter, poll_a, 1)
        assert_equal(sorted(self.claimed(voter, txid)), sorted(self.outpoints(others)))
        self.confirm()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll_a)
        # The vote that skipped the young coin carries only the other coins; the
        # previous vote, the newest to reach the large coin's lineage, keeps it.
        assert_equal(result["responses"][1]["weight"], others_held)
        assert_equal(result["responses"][0]["weight"], held - others_held)
        assert_equal(result["total_weight"], held)

        self.log.info("  once the lineage matures the next vote carries it")
        self.bury()
        self.cast(voter, poll_a, 1)
        self.confirm()
        self.bury()
        held = sum(u["amount"] for u in voter.listunspent(0))
        result = self.results(poll_a)
        assert_equal(result["responses"][1]["weight"], held)
        assert_equal(result["responses"][0]["weight"], 0)
        assert_equal(result["total_weight"], held)

    def scenario_before_v15_wallet_messages(self, voter, legacy_poll):
        """A poll that started before v15. A wallet whose only coin would pay the
        vote's fee is refused, since those rules give that coin no weight. The
        wallet claims only mature coins, so after a vote on a v15 poll the vote is
        refused with the confirmation message. With a second coin the fee spends
        the smaller one and the vote counts the other."""
        assert_equal(len(voter.listunspent(0)), 1)
        assert_raises_rpc_error(None, NO_WEIGHT, voter.votebyid, legacy_poll, 0)

        self.cast(voter, self.add_poll("a v15 poll before the older one"), 0)
        self.confirm()
        assert_raises_rpc_error(None, f"need {CLAIM_DEPTH - 1} more confirmation",
                                voter.votebyid, legacy_poll, 0)

        # With two young coins the wait is the deeper coin's.
        self.nodes[0].sendtoaddress(voter.getnewaddress(), SMALL)
        self.confirm()
        depths = sorted(u["confirmations"] for u in voter.listunspent(0))
        assert_equal(depths, [1, 2])
        assert_raises_rpc_error(None, f"need {CLAIM_DEPTH - 2} more confirmation",
                                voter.votebyid, legacy_poll, 0)

        self.bury()
        coins = sorted(u["amount"] for u in voter.listunspent(0))
        assert_equal(len(coins), 2)
        assert_greater_than(coins[1], coins[0])
        before = self.results(legacy_poll)
        txid = self.cast(voter, legacy_poll, 0)
        assert_equal(sorted(a["amount"] for a in voter.listunspent(0) if a["txid"] != txid), [coins[1]])
        self.confirm()
        self.bury()
        after = self.results(legacy_poll)
        assert_equal(after["invalid_votes"], before["invalid_votes"])
        assert_equal(after["total_weight"], before["total_weight"] + coins[1])

    def scenario_small_coin_pays_for_older_polls(self, voter, first, second, third):
        """A wallet of one large coin and one just above 1 GRC votes on three polls
        that started before v15, on the third once its earlier change can be
        claimed. The small coin pays for all three votes although it has shrunk to
        less than burn + 1 GRC by then, so no vote spends the large coin and all
        three polls keep it."""
        self.send_all_away(voter)
        self.nodes[0].sendmany("", {voter.getnewaddress(): LARGE, voter.getnewaddress(): SHRINKING})
        self.confirm()
        self.bury()
        assert_equal(sorted(u["amount"] for u in voter.listunspent(0)), [SHRINKING, LARGE])
        polls = (first, second, third)
        before = [self.weight(poll) for poll in polls]
        self.cast(voter, first, 0)
        self.cast(voter, second, 0)
        self.confirm()
        self.bury()
        self.cast(voter, third, 0)
        self.confirm()
        self.bury()
        assert_equal([self.weight(poll) - was for poll, was in zip(polls, before)], [LARGE] * 3)

    def scenario_coin_under_1_grc_pays(self, voter, older_poll):
        """A coin under 1 GRC, which no claim names, pays the fee of a vote on a poll
        that started before v15 if it covers the burn and the size fee of the
        largest standard transaction. The size fee is reckoned at the minimum rate
        that a send pays even with -paytxfee=0, so the smallest coin here, which
        covers the burn, is passed over."""
        self.send_all_away(voter)
        amounts = (LARGE, COVERS_THE_FEE, UNDER_THE_FEE)
        self.nodes[0].sendmany("", {voter.getnewaddress(): amount for amount in amounts})
        self.confirm()
        self.bury()
        coins = voter.listunspent(0)
        assert_equal(sorted(u["amount"] for u in coins), sorted(amounts))
        before = self.weight(older_poll)
        txid = self.cast(voter, older_poll, 0)
        assert_equal(self.inputs(voter, txid), self.outpoints(u for u in coins if u["amount"] == COVERS_THE_FEE))
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, LARGE)

    def scenario_named_claim_is_spared(self, voter, older_poll):
        """A vote on a poll that started before v15 is told to claim the larger of
        two coins, and is not told which coin pays its fee. The coin that the claim
        leaves out pays, so the claimed coin counts."""
        self.send_all_away(voter)
        self.nodes[0].sendmany("", {voter.getnewaddress(): amount for amount in (LARGE, SMALL)})
        self.confirm()
        self.bury()
        coins = voter.listunspent(0)
        assert_equal(sorted(u["amount"] for u in coins), [SMALL, LARGE])
        named = self.outpoints(u for u in coins if u["amount"] == LARGE)
        left_out = self.outpoints(u for u in coins if u["amount"] == SMALL)
        claim = [{"txid": t, "vout": n} for t, n in named]
        before = self.weight(older_poll)
        txid = voter.votewithclaim(older_poll, [0], claim)["vote_txid"]
        assert_equal(self.claimed(voter, txid), named)
        assert_equal(self.inputs(voter, txid), left_out)
        self.confirm()
        self.bury()
        assert_equal(self.weight(older_poll) - before, LARGE)

    def run_test(self):
        node0, node1 = self.nodes[:2]

        self.take_premine_off_shared_key()
        self.bury()

        legacy_poll = self.add_poll("before v15")
        assert_greater_than(V15_HEIGHT, self.results(legacy_poll)["starting_block_height"])

        multisig, large, mixed_multisig = self.fund_voters()
        self.bury()

        self.log.info("a poll mined one block before V15_HEIGHT, and one in the block at exactly V15_HEIGHT")
        third_poll = self.add_poll("another one before v15")
        assert_greater_than(V15_HEIGHT, self.results(third_poll)["starting_block_height"])
        assert_greater_than(V15_HEIGHT - 2, node0.getblockcount())
        while node0.getblockcount() < V15_HEIGHT - 2:
            self.stake()
        early_poll = self.add_poll("one block before v15")
        assert_equal(self.results(early_poll)["starting_block_height"], V15_HEIGHT - 1)
        boundary_poll = self.add_poll("immediate re-votes")
        assert_equal(self.results(boundary_poll)["starting_block_height"], V15_HEIGHT)

        self.log.info("a single coin votes, then two re-votes without waiting (poll at V15_HEIGHT)")
        self.scenario_single_coin_immediate_revotes(node1, boundary_poll)

        self.log.info("votes on two polls in one sitting")
        self.scenario_two_polls_in_one_sitting(node1)

        self.log.info("a vote in the block after the coin stakes")
        self.scenario_vote_right_after_stake(node1)
        self.log.info("a vote in the block after a split stake")
        self.scenario_vote_right_after_stake(self.nodes[6], split=True)

        self.log.info("a fragmented wallet re-votes without waiting")
        self.scenario_fragmented_wallet(self.nodes[3], FRAGMENTS)

        self.log.info("a wallet with many coins re-votes before its first vote confirms")
        self.scenario_revote_before_the_block(self.nodes[3])
        self.log.info("a wallet with many coins votes on two polls before its first vote confirms")
        self.scenario_two_polls_before_the_block(self.nodes[3])
        self.log.info("a wallet with equal coins re-votes before its first vote confirms")
        assert_equal([u["amount"] for u in self.nodes[10].listunspent(0)], [EQUAL] * 3)
        self.scenario_equal_coins_revote(self.nodes[10], "equal coins", 0)
        self.log.info("a wallet with equal coins re-votes once its first vote has one confirmation")
        self.scenario_equal_coins_revote(self.nodes[10], "equal coins, one confirmation", 1)
        self.log.info("a vote on a poll that started before v15 pays its fee from a coin too young to be claimed")
        self.scenario_older_poll_vote_pays_from_a_young_coin(self.nodes[10], early_poll)
        self.log.info("a re-vote after a vote on a poll that started before v15")
        assert_equal([u["amount"] for u in self.nodes[11].listunspent(0)], [EQUAL] * 3)
        self.scenario_revote_after_a_vote_on_an_older_poll(self.nodes[11], legacy_poll)
        self.log.info("a vote on a poll that started before v15 pays its fee from the change of a v15 vote")
        self.scenario_older_poll_vote_pays_from_change(self.nodes[11], early_poll)
        self.log.info("a re-vote after %d votes on a poll that started before v15", OLDER_POLL_VOTES)
        self.scenario_revote_after_many_votes_on_an_older_poll(self.nodes[11], early_poll)

        self.log.info("a multisig output is never claimed")
        self.scenario_multisig_output(self.nodes[5], multisig)
        self.log.info("a multisig output does not pay in place of a claimed coin")
        self.scenario_multisig_coin_does_not_pay(self.nodes[5], multisig, early_poll)

        self.log.info("an input under 1 GRC is never named as an origin")
        self.scenario_sub_coin_input(self.nodes[7])

        self.log.info("an input at another address, a multisig one, is never named as an origin")
        self.scenario_other_address_input(self.nodes[8], mixed_multisig)

        self.log.info("a plain send to the voter's own address is not traced")
        self.scenario_plain_send_to_self(node1)

        self.log.info("a poll mined one block before V15_HEIGHT keeps the earlier rules")
        self.scenario_poll_one_block_before_v15(node1, early_poll)

        self.log.info("re-votes deeper than the trace limit (%d)", MAX_TRACE_DEPTH)
        self.scenario_trace_limit(self.nodes[4], large)

        self.log.info("a vote cast before the last vote confirms")
        self.scenario_vote_before_the_change_confirms(node1, legacy_poll)

        self.log.info("a young multisig output alone gives no wait")
        self.scenario_young_multisig_output_only(self.nodes[9], boundary_poll)
        self.log.info("a multisig output larger than the claimed coin still pays")
        self.scenario_larger_multisig_coin_pays(self.nodes[9], early_poll)

        self.log.info("a poll that started before v15 keeps the confirmation rule")
        self.scenario_before_v15_wallet_messages(node1, legacy_poll)

        self.log.info("a small coin pays for votes on three polls that started before v15")
        self.scenario_small_coin_pays_for_older_polls(self.nodes[7], legacy_poll, early_poll, third_poll)

        self.log.info("a coin under 1 GRC pays for a vote on a poll that started before v15")
        self.scenario_coin_under_1_grc_pays(self.nodes[8], third_poll)

        self.log.info("a vote told which coin to claim on a poll that started before v15 spares that coin")
        self.scenario_named_claim_is_spared(self.nodes[8], legacy_poll)


if __name__ == "__main__":
    VoteOriginClaimsTest().main()

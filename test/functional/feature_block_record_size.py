#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A reader of block data files takes a block record up to the largest block.

A block data file is a run of records: the network's message start, the size
of the block in four bytes, and the block. A -reindex, a -loadblock and a
bootstrap.dat all read such files through one function, which has no height at
hand and so holds each record's size to one bound for every version of block.
A block's body is held to MAX_BLOCK_SIZE, 1,000,000 bytes. From block version
15 a superblock is measured apart from the rest of its block, and from block
version 16 its transactions' signature sections are too, each against a bound
of its own, so a block can be larger than that. The reader's bound is the
three together, 13,000,000 bytes.

The reader holds the size in the record to the bound before it reads the
block, and a record over it is passed over: its block is not read, and the
blocks after it are dropped, their parent being missing. So the test does not
need a block of 13,000,000 bytes. It writes that size into the record of an
ordinary block and reindexes:

- With 13,000,000 in the record of block 6 the whole chain is read. The reader
  finds the next record where reading the block ended.
- With 13,000,001 there the chain stops at block 5.
"""

import os
import time

from test_framework.authproxy import JSONRPCException
from test_framework.messages import MAGIC_BYTES
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, chain_subdir, read_block_records

CHAIN_LENGTH = 12
TARGET_SPACING = 90
# The height of the block whose record's size is rewritten. Records are in the
# order the blocks were accepted, so in a chain mined by one node the record
# at a position is the block at that height, with the genesis block first.
REWRITTEN = 6
LARGEST_BLOCK = 13000000


class BlockRecordSizeTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def block_file(self):
        return os.path.join(self.nodes[0].datadir, chain_subdir(self.chain), "blk0001.dat")

    def records(self):
        """Where each record of the first block file starts, and the size it gives for its block."""
        magic = MAGIC_BYTES[self.chain]
        return [(start - 8, len(raw)) for start, raw in read_block_records(self.block_file(), magic)]

    def rewrite_size(self, position, size):
        """Write `size` as the size of the record at `position`, and give back the size it had."""
        offset, true_size = self.records()[position]
        with open(self.block_file(), "r+b") as f:
            f.seek(offset + 4)
            f.write(size.to_bytes(4, "little"))
        return true_size

    def run_test(self):
        node = self.nodes[0]
        # Arguments given to a start replace the node's extra_args, so each start
        # passes them again: on regtest a node stakes without peers, and a staked
        # block would move the chain under the checks.
        base = self.extra_args[0]

        # One block per target spacing, starting far enough in the past that the
        # whole chain is older than the real clock: a restarted node's clock is
        # no longer mocked, and an import refuses a block ahead of it. A slot
        # with no kernel is skipped.
        node.setmocktime(int(time.time()) - (CHAIN_LENGTH + 100) * TARGET_SPACING * 2)
        address = node.getnewaddress()
        while node.getblockcount() < CHAIN_LENGTH:
            tip_time = node.getblock(node.getbestblockhash())["time"]
            node.setmocktime(max(node.mock_now(), tip_time + TARGET_SPACING))
            try:
                node.generatetoaddress(1, address)
            except JSONRPCException as e:
                assert "no stake found" in e.error["message"], e.error
                node.setmocktime(node.mock_now() + TARGET_SPACING)
        assert_greater_than(int(time.time()), node.getblock(node.getbestblockhash())["time"])
        best = node.getbestblockhash()
        hash_before_rewritten = node.getblockhash(REWRITTEN - 1)
        self.stop_node(0)

        assert_equal(len(self.records()), CHAIN_LENGTH + 1)

        self.log.info("A record that gives the largest block's size is read, and the chain after it")
        true_size = self.rewrite_size(REWRITTEN, LARGEST_BLOCK)
        assert_greater_than(1000000, true_size)
        self.start_node(0, base + ["-reindex"])
        assert_equal(node.getblockcount(), CHAIN_LENGTH)
        assert_equal(node.getbestblockhash(), best)
        self.stop_node(0)

        # The reindex wrote the block files again, each record with its block's own size.
        assert_equal(len(self.records()), CHAIN_LENGTH + 1)
        assert_equal(self.records()[REWRITTEN][1], true_size)

        self.log.info("A record that gives one byte more is passed over, and the chain stops before it")
        self.rewrite_size(REWRITTEN, LARGEST_BLOCK + 1)
        self.start_node(0, base + ["-reindex"])
        assert_equal(node.getblockcount(), REWRITTEN - 1)
        assert_equal(node.getbestblockhash(), hash_before_rewritten)


if __name__ == '__main__':
    BlockRecordSizeTest().main()

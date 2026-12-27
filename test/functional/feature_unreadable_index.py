#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A block index database that cannot be read stops the start, and the block
files stay as they are.

A read error on the database's version record used to pass for a database of an
old version: the node deleted the database and every blk*.dat file and started
again from the genesis block. It must refuse to start instead and name the way
out, and a -reindex must then restore the chain from the block files.

LevelDB opens a table file when it first needs it, so zeroing the end of a
table, where its footer is, leaves a database that opens and fails at the first
read.

The second case is a database that opens and reads, but has lost its best chain
record. It used to pass for an empty one, and the node wrote a second genesis
block. The load fails without an exception there, so the message names debug.log
for the cause.

In the third case one part of the block index cannot be read, and the genesis
block and the best chain can. The scan loads what it can before it fails, so the
shutdown that follows takes the path of a node that has a block chain. It must
not change the block file either.

The fourth case has txleveldb as a link to a directory elsewhere. The -reindex
must empty that directory, or it would meet the same refusal, and leave the link
in place. The last case has the accrual directory as a link, which the -reindex
must empty too.
"""

import os
import re
import sys
import time

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import GridcoinTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_greater_than, chain_subdir, sha256sum_file

# Long enough that the block index records fill several blocks of a LevelDB table.
CHAIN_LENGTH = 40
TARGET_SPACING = 90
# The size of a LevelDB table's footer.
FOOTER_SIZE = 48
# The key of the best chain record.
BEST_CHAIN_KEY = b"hashBestChain"
# How the key of a block index record starts: a string with its length before it.
BLOCK_RECORD_KEY = b"\x0ablockindex"


def read_varints(data, pos, count):
    """Read count numbers of LevelDB's variable length from pos on. Returns them,
    and the position after the last one."""
    numbers = []
    for _ in range(count):
        number = shift = 0
        while True:
            byte = data[pos]
            pos += 1
            number |= (byte & 0x7f) << shift
            shift += 7
            if byte < 0x80:
                break
        numbers.append(number)
    return numbers, pos


def table_blocks(data):
    """The start and the end of each data block of a LevelDB table, from the table's
    index block, which the footer names after another one."""
    (_, _, start, size), _ = read_varints(data, len(data) - FOOTER_SIZE, 4)
    # The index block ends with the position of each of its entries, and their count.
    count = int.from_bytes(data[start + size - 4:start + size], "little")
    pos = start
    blocks = []
    for _ in range(count):
        # An entry is three lengths, a key, and the block's position and size.
        (_, key_size, value_size), pos = read_varints(data, pos, 3)
        (block, block_size), _ = read_varints(data, pos + key_size, 2)
        blocks.append((block, block + block_size))
        pos += key_size + value_size
    return blocks


class UnreadableIndexTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        # Arguments given to a start replace the node's extra_args, so each start
        # passes these again: on regtest a node stakes without peers, and a staked
        # block would move the chain under the checks.
        self.base_args = ["-staking=0"]
        self.extra_args = [self.base_args]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def chain_path(self, name):
        return os.path.join(self.nodes[0].datadir, chain_subdir(self.chain), name)

    def block_file_hash(self):
        return sha256sum_file(self.chain_path("blk0001.dat"))

    def move_records_into_tables(self):
        """Start and stop the stopped node: LevelDB writes the log of the run
        before into a table when it opens."""
        self.start_node(0, self.base_args)
        self.stop_node(0)

    def tables(self):
        database = self.chain_path("txleveldb")
        tables = [os.path.join(database, f) for f in os.listdir(database) if f.endswith(".ldb")]
        assert_greater_than(len(tables), 0)
        return tables

    def damage_every_table(self):
        for table in self.tables():
            size = os.path.getsize(table)
            with open(table, "r+b") as f:
                f.seek(-FOOTER_SIZE, os.SEEK_END)
                f.write(bytes(FOOTER_SIZE))
            assert_equal(os.path.getsize(table), size)

    def lose_the_best_chain_record(self):
        """Give the best chain record another key of the same length, in place.

        The bundled LevelDB does not compress the tables, and it does not check
        their checksums unless it is asked to. A table can hold older copies of
        the record, with the key cut short to what differs from the copy before,
        so every whole key is changed. The new key sorts where the old one did.
        If a copy were missed, the node would start and the test would fail."""
        renamed = 0
        for table in self.tables():
            with open(table, "rb") as f:
                data = f.read()
            renamed += data.count(BEST_CHAIN_KEY)
            with open(table, "wb") as f:
                f.write(data.replace(BEST_CHAIN_KEY, b"hashBestChaim"))
        assert_greater_than(renamed, 0)

    def damage_one_block_index_part(self, spared):
        """Make one block of a table unreadable that holds block index records only,
        and not the record of a block in spared: give the block a type that LevelDB
        does not know. The iterator skips such a block and reports the error."""
        # A key leaves out what it shares with the key before it, which can be the
        # first bytes of the hash, so those are not looked for.
        spared = [BEST_CHAIN_KEY] + [bytes.fromhex(block_hash)[::-1][4:] for block_hash in spared]
        for table in self.tables():
            with open(table, "rb") as f:
                data = f.read()
            for start, end in table_blocks(data):
                # Four bytes with three lengths come before the first key. The keys
                # are sorted, so the version record is in an earlier block.
                block = data[start:end]
                if not block[4:].startswith(BLOCK_RECORD_KEY) or any(key in block for key in spared):
                    continue
                # The type follows the block. Zero is a block that is not compressed.
                assert_equal(data[end], 0)
                with open(table, "r+b") as f:
                    f.seek(end)
                    f.write(b"\xff")
                return
        raise AssertionError("no part of the block index can be damaged alone")

    def unreadable(self):
        return "the database in " + self.chain_path("txleveldb") + " could not be read; the block files were not changed"

    def assert_start_refused(self, cause):
        # The whole of stderr, so that neither an uncaught exception nor another
        # refusal passes for this one.
        self.nodes[0].assert_start_raises_init_error(
            self.base_args,
            re.escape("Gridcoin: The block index database could not be loaded: " + cause
                      + ". Start Gridcoin again. If the error comes back, restart with -reindex to rebuild the "
                      "database from the block files."),
            match=ErrorMatch.FULL_REGEX)

    def assert_reindex_restores_the_chain(self):
        self.start_node(0, self.base_args + ["-reindex"])
        assert_equal(self.nodes[0].getblockcount(), self.height)
        assert_equal(self.nodes[0].getbestblockhash(), self.best)
        self.stop_node(0)

    def scenario_unreadable_database(self):
        self.log.info("A database that cannot be read is refused, and -reindex restores the chain")
        self.move_records_into_tables()
        block_file = self.block_file_hash()
        self.damage_every_table()

        self.assert_start_refused(self.unreadable())
        assert_equal(self.block_file_hash(), block_file)
        self.assert_reindex_restores_the_chain()

    def scenario_lost_best_chain(self):
        self.log.info("A database without its best chain record is refused, and -reindex restores the chain")
        self.move_records_into_tables()
        block_file = self.block_file_hash()
        self.lose_the_best_chain_record()

        self.assert_start_refused("see debug.log for the cause")
        assert_equal(self.block_file_hash(), block_file)
        self.assert_reindex_restores_the_chain()

    def scenario_partly_unreadable_index(self):
        self.log.info("A database with an unreadable part of the block index is refused, and -reindex restores the chain")
        self.move_records_into_tables()
        block_file = self.block_file_hash()
        self.damage_one_block_index_part([self.genesis, self.best])

        # The second message is of a shutdown without a genesis block, which would
        # not touch the block file.
        with self.nodes[0].assert_debug_log(["LevelDB read failure in the block index scan"],
                                            ["there is nothing to flush"]):
            self.assert_start_refused("see debug.log for the cause")
        assert_equal(self.block_file_hash(), block_file)
        self.assert_reindex_restores_the_chain()

    def scenario_linked_database(self):
        # Creating a symbolic link takes a privilege on Windows.
        if sys.platform == "win32":
            self.log.info("Skipping the linked database directory on Windows")
            return

        self.log.info("A database that cannot be read, in a txleveldb that is a link to a directory elsewhere")
        self.move_records_into_tables()
        database = self.chain_path("txleveldb")
        target = os.path.join(self.options.tmpdir, "linked_txleveldb")
        os.rename(database, target)
        os.symlink(target, database, target_is_directory=True)
        block_file = self.block_file_hash()
        self.damage_every_table()

        self.assert_start_refused(self.unreadable())
        assert_equal(self.block_file_hash(), block_file)
        self.assert_reindex_restores_the_chain()
        assert os.path.islink(database), "the reindex replaced the link"

    def scenario_linked_accrual(self):
        if sys.platform == "win32":
            self.log.info("Skipping the linked accrual directory on Windows")
            return

        self.log.info("-reindex empties an accrual directory that is a link to a directory elsewhere")
        accrual = self.chain_path("accrual")
        target = os.path.join(self.options.tmpdir, "linked_accrual")
        os.rename(accrual, target)
        os.symlink(target, accrual, target_is_directory=True)
        marker = os.path.join(target, "marker.dat")
        with open(marker, "wb") as f:
            f.write(b"left by an earlier run")

        # No check of the link: a node that resets its accrual snapshots replaces
        # the link with a directory.
        self.assert_reindex_restores_the_chain()
        assert not os.path.exists(marker), "the reindex left a file in the linked accrual directory"

    def run_test(self):
        node = self.nodes[0]

        # Mine one block per target spacing, starting far enough in the past that
        # the whole chain is older than the real clock: a restarted node's clock
        # is no longer mocked, and an import refuses a block more than 128 s ahead
        # of it. A slot with no kernel is skipped.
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
        self.height = node.getblockcount()
        self.best = node.getbestblockhash()
        self.genesis = node.getblockhash(0)
        self.stop_node(0)

        self.scenario_unreadable_database()
        self.scenario_lost_best_chain()
        self.scenario_partly_unreadable_index()
        self.scenario_linked_database()
        self.scenario_linked_accrual()


if __name__ == '__main__':
    UnreadableIndexTest().main()

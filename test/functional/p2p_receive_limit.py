#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A peer over the receive limit waits; a message that cannot fit is refused.

The receive limit is the most bytes of messages that a peer has sent and the
node has not yet processed. It is -maxreceivebuffer in thousands of bytes,
16,000 by default, and never under the largest block and 100,000 bytes more.

- A message of 6,000,000 bytes is read.
- The limit is on what waits, not on what a peer sends: 20,000,000 bytes in
  one burst are all processed, the node keeping up with them. A node that
  falls behind by more than the limit stops reading from the peer until it
  has caught up, and does not disconnect it. The socket handler reads
  64 kB from a peer every 10 ms, far less than the node processes, so no
  burst from a test peer gets it behind: that part is the unit suite's
  (net_tests).
- An unfinished message is not processed, so one that could not complete
  within the limit would never be read to its end. Its header is refused, and
  the peer with it, as for a message over the protocol's maximum.
- A node started with a lower setting than the least the limit can be says in
  its log what it uses.
"""

import struct

from test_framework.messages import msg_raw
from test_framework.p2p import P2PInterface
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal

RECEIVE_LIMIT = 16000 * 1000
HEADER_SIZE = 24
COMMAND = b"notacommand"


class P2PReceiveLimitTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0", "-debug=net"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        node = self.nodes[0]
        peer = node.add_p2p_connection(P2PInterface())

        self.log.info("A message of 6,000,000 bytes is read")
        # The node does not know the command and passes the message over. The
        # pong shows that it read to the message's end and kept the peer.
        peer.send_and_ping(msg_raw(COMMAND, b"\x61" * 6000000), timeout=120)

        self.log.info("More than the limit in all, while the node keeps up: every message is processed")
        one = peer.build_message(msg_raw(COMMAND, bytes(1000000)))
        peer.send_raw_message(one * 20)
        peer.sync_with_ping(timeout=240)
        assert peer.is_connected
        assert_equal(len(node.getpeerinfo()), 1)

        self.log.info("A header for a message that could not complete within the limit is refused")
        size = RECEIVE_LIMIT - HEADER_SIZE + 1
        header = peer.magic_bytes + b"block".ljust(12, b"\x00") + struct.pack("<I", size) + bytes(4)
        with node.assert_debug_log(["message of %d bytes refused at its header" % size]):
            peer.send_raw_message(header)
            peer.wait_for_disconnect(timeout=60)
        assert_equal(len(node.getpeerinfo()), 0)

        self.log.info("The largest message that fits is read to its end")
        # Alone in the queue it reaches the limit exactly as its last byte
        # arrives. The ping behind it can put the node over the limit for a
        # moment: it then waits, processes both and reads on. This is the
        # test's second connection from one address, so it is spaced past the
        # node's inbound rate limit.
        peer = self.add_p2p_connection_spaced(node, P2PInterface())
        with node.assert_debug_log(expected_msgs=[], unexpected_msgs=["refused at its header"]):
            peer.send_and_ping(msg_raw(COMMAND, bytes(RECEIVE_LIMIT - HEADER_SIZE)), timeout=240)
        assert peer.is_connected
        assert_equal(len(node.getpeerinfo()), 1)

        node.disconnect_p2ps()

        self.log.info("A setting under the least the limit can be is raised, and the log says so")
        raised = "-maxreceivebuffer=5000 is under the least the receive limit can be: 13100 is used"
        with node.assert_debug_log([raised], timeout=60):
            self.restart_node(0, self.extra_args[0] + ["-maxreceivebuffer=5000"])


if __name__ == "__main__":
    P2PReceiveLimitTest().main()

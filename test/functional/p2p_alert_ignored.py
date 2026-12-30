#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""An "alert" message from a peer is ignored and costs the peer nothing.

The alert system is retired, but peers of earlier releases still have it and
may send this node an alert. To this node "alert" is an unknown command: it
is not held against the sender, the connection stays up, and no part of the
payload is read.

A node with the alert system held an alert whose signature did not verify
against its sender (10 points toward a ban), and logged an exception for a
payload that did not deserialize. Each case below fails there.
"""

import struct
import time

from test_framework.messages import msg_raw, ser_compact_size, ser_string
from test_framework.p2p import P2PInterface
from test_framework.test_framework import GridcoinTestFramework


def alert_with_bad_signature():
    """The payload of an "alert" as releases with the alert system serialize it:
    an alert in effect for the next day, and 72 bytes that are not a signature
    of it."""
    now = int(time.time())
    unsigned_alert = b"".join([
        struct.pack("<i", 1),             # nVersion
        struct.pack("<q", now + 86400),   # nRelayUntil
        struct.pack("<q", now + 86400),   # nExpiration
        struct.pack("<i", 1),             # nID
        struct.pack("<i", 0),             # nCancel
        ser_compact_size(0),              # setCancel
        struct.pack("<i", 0),             # nMinVer
        struct.pack("<i", 0x7fffffff),    # nMaxVer
        ser_compact_size(0),              # setSubVer
        struct.pack("<i", 1),             # nPriority
        ser_string(b""),                  # strComment
        ser_string(b"upgrade required"),  # strStatusBar
        ser_string(b""),                  # strReserved
    ])

    return ser_string(unsigned_alert) + ser_string(b"\x30" * 72)


class P2PAlertIgnoredTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        node = self.nodes[0]
        peer = node.add_p2p_connection(P2PInterface())

        self.log.info("An alert whose signature does not verify is not held against its sender")
        # The test's peer is local, and a local peer is never scored: where a
        # remote peer's score would rise, the node logs "misbehaving" for a
        # local one. So the log tells whether the alert was held against it.
        with node.assert_debug_log(expected_msgs=[], unexpected_msgs=["misbehaving"]):
            # The pong proves the node read past the alert and kept the
            # connection.
            peer.send_and_ping(msg_raw(b"alert", alert_with_bad_signature()))

        self.log.info("A payload that is no alert is not read")
        with node.assert_debug_log(expected_msgs=[], unexpected_msgs=["ProcessMessages(alert"]):
            # A CompactSize in a non-canonical form, which no reader accepts.
            peer.send_and_ping(msg_raw(b"alert", b"\xfd\x01\x00"))

        node.disconnect_p2ps()


if __name__ == "__main__":
    P2PAlertIgnoredTest().main()

#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""disconnect_nodes must not wait on the acceptor for a link that had already dropped.

The framework's disconnect_nodes reads the links each node dialed, then each
node's inbound peers, and then disconnects. A link that drops between those
reads is in the dialed ids but not in the accepting node's snapshot of its
inbound peers, and its disconnect answers RPC_CLIENT_NODE_NOT_CONNECTED. No
departure from that snapshot can account for it, so the helper must not wait
for one. Two nodes: node 0 dials node 1, and the link drops after both id
reads and before node 1's snapshot.

The drop is injected deterministically rather than raced: node 0's
getpeerinfo is wrapped so that the helper's read of node 0's inbound peers
first has node 1 drop the link and waits until neither node lists a peer,
then runs the real RPC. A helper that waited for the acceptor to account for
every captured link timed out here.

Each node accepts one inbound link in this test: the daemon drops a second
inbound from the same IP within 5 s, and every node here is 127.0.0.1.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal


class DisconnectNodesDropTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        # Nodes must be able to accept the addnode links connect_nodes makes;
        # regtest has no auto-peering, so they stay isolated until then.
        self.extra_args = [["-staking=0"]] * 2

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        node0, node1 = self.nodes

        # Control first, so that on a helper that fails the pin below this
        # half is still on record: a plain disconnect. Node 1 dials node 0
        # here (node 0's one inbound accept).
        self.connect_nodes(1, 0)
        assert_equal(node0.getconnectioncount(), 1)
        self.disconnect_nodes(0, 1)
        assert_equal(node0.getconnectioncount(), 0)
        assert_equal(node1.getconnectioncount(), 0)
        self.log.info("plain disconnect_nodes drops the link on both sides")

        # Node 0 dials node 1 (node 1's one inbound accept).
        self.connect_nodes(0, 1)
        assert_equal(node1.getconnectioncount(), 1)

        # Wrap the RPC the helper reads node 0 with. TestNode routes unknown
        # attributes to the RPC connection through __getattr__, which only
        # runs for attributes the instance does not have, so an instance
        # attribute shadows the RPC for exactly as long as it is set.
        real_getpeerinfo = node0.getpeerinfo
        calls = []
        injected = []

        def getpeerinfo_with_drop(*args, **kwargs):
            calls.append(True)
            if len(calls) == 2:
                # The helper's read of node 0's inbound peers: both id reads
                # are done and node 1's snapshot is not. Node 1 drops the link
                # it accepted, and both nodes are seen to let it go.
                inbound = [p['id'] for p in node1.getpeerinfo() if p['inbound']]
                assert_equal(len(inbound), 1)
                node1.disconnectnode("", inbound[0])
                self.wait_until(lambda: not real_getpeerinfo() and not node1.getpeerinfo())
                injected.append(True)
            return real_getpeerinfo(*args, **kwargs)

        node0.getpeerinfo = getpeerinfo_with_drop
        try:
            self.disconnect_nodes(0, 1)
        finally:
            del node0.getpeerinfo
        assert_equal(len(injected), 1)
        self.log.info("disconnect_nodes returned for a link that dropped before its disconnect")

        assert_equal(node0.getconnectioncount(), 0)
        assert_equal(node1.getconnectioncount(), 0)


if __name__ == "__main__":
    DisconnectNodesDropTest().main()

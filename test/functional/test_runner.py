#!/usr/bin/env python3
# Copyright (c) 2014-2020 The Bitcoin Core developers
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Run regression test suite.

This module calls down into individual test cases via subprocess. It will
forward all unrecognized arguments onto the individual test scripts.

For a description of arguments recognized by test scripts, see
`test/functional/test_framework/test_framework.py:GridcoinTestFramework.main`.

"""

import argparse
from collections import deque
import configparser
import datetime
import os
import time
import shutil
import subprocess
import sys
import tempfile
import re
import logging
import unittest

from test_framework.port_window import HAVE_FLOCK, PortWindowUnavailable, reserve_port_window, window_end

# Formatting. Default colors to empty strings.
BOLD, GREEN, RED, GREY = ("", ""), ("", ""), ("", ""), ("", "")
try:
    # Make sure python thinks it can write unicode to its stdout
    "\u2713".encode("utf_8").decode(sys.stdout.encoding)
    TICK = "✓ "
    CROSS = "✖ "
    CIRCLE = "○ "
except UnicodeDecodeError:
    TICK = "P "
    CROSS = "x "
    CIRCLE = "o "

if os.name != 'nt' or sys.getwindowsversion() >= (10, 0, 14393):  # type: ignore[attr-defined]
    if os.name == 'nt':
        import ctypes
        kernel32 = ctypes.windll.kernel32  # type: ignore
        ENABLE_VIRTUAL_TERMINAL_PROCESSING = 4
        STD_OUTPUT_HANDLE = -11
        STD_ERROR_HANDLE = -12
        # Enable ascii color control to stdout
        stdout = kernel32.GetStdHandle(STD_OUTPUT_HANDLE)
        stdout_mode = ctypes.c_int32()
        kernel32.GetConsoleMode(stdout, ctypes.byref(stdout_mode))
        kernel32.SetConsoleMode(stdout, stdout_mode.value | ENABLE_VIRTUAL_TERMINAL_PROCESSING)
        # Enable ascii color control to stderr
        stderr = kernel32.GetStdHandle(STD_ERROR_HANDLE)
        stderr_mode = ctypes.c_int32()
        kernel32.GetConsoleMode(stderr, ctypes.byref(stderr_mode))
        kernel32.SetConsoleMode(stderr, stderr_mode.value | ENABLE_VIRTUAL_TERMINAL_PROCESSING)
    # primitive formatting on supported
    # terminal via ANSI escape sequences:
    BOLD = ('\033[0m', '\033[1m')
    GREEN = ('\033[0m', '\033[0;32m')
    RED = ('\033[0m', '\033[0;31m')
    GREY = ('\033[0m', '\033[1;30m')

TEST_EXIT_PASSED = 0
TEST_EXIT_SKIPPED = 77

# Under --ci the suite runs several daemons in parallel on machines that are
# often slow and heavily loaded (e.g. a full distro build job), so the default
# 60 s rpc_timeout / wait_until_* budgets are too tight and produce spurious
# "Unable to connect to gridcoinresearchd after 60s" flakes. Scale them up by
# this factor for CI runs (Bitcoin Core's --ci does the same). Callers can still
# override by passing an explicit --timeout-factor.
CI_TIMEOUT_FACTOR = 4

TEST_FRAMEWORK_MODULES = [
    # Phase 1 has util.py and test_node.py. Phase 3 will add address /
    # blocktools / key / script / messages once messages.py and p2p.py land.
    "util",
    "test_node",
    "port_window",
    "test_framework",
    "messages",
    "pq",
]

EXTENDED_SCRIPTS = [
    # These tests are not run by default (only with --extended).
    # Longest test should go first, to favor running tests in parallel.
    #
    # feature_stakelimit.py drives the background ThreadStakeMiner to verify the
    # regtest stakelimit height ceiling pauses and resumes staking. It is
    # wall-clock bound (staked blocks are ~16s apart via STAKE_TIMESTAMP_MASK),
    # so it takes tens of seconds and is opt-in rather than in the default suite.
    'feature_stakelimit.py',
    #
    # mining_fee_policy.py asserts on the contents of a staked block, so it has
    # to spend most of its wallet's UTXOs and then stake. CWallet marks a parent
    # spent on TxStateInMempool as well as TxStateConfirmed, so those outputs
    # leave AvailableCoinsForStaking and CreateCoinStake can fail with "no stake
    # found (need a mature UTXO with sufficient weight)". Same shared-premine
    # hazard feature_reorg.py used to carry. One case per node and a 2x UTXO universe
    # took it from ~4.5% to ~1.3% (2 failures in 150 runs) but did not remove it,
    # and a bounded mine retry does not help -- a retry advances the mock clock
    # one 16 s slot, which adds no stake weight. A chain fixture with spendable
    # coins (issue #3290) would let a unit test cover block assembly without
    # staking at all; mining_fee_escalator.py below shows the stake-supply
    # hazard is also avoidable by keeping the spender and the staker apart.
    'mining_fee_policy.py',
    #
    # mining_fee_escalator.py raises -blockmaxsize so the block-fill fee
    # escalator can fire, then packs ~300 KB of transactions into one staked
    # block to reach the nTxFees < nMinFee handler. It builds and relays 83
    # transactions before mining, so it is slower than the default suite
    # tolerates, and it asserts on staked block contents like the file above.
    'mining_fee_escalator.py',
]

BASE_SCRIPTS = [
    # Scripts that are run by default.
    # Phase 1 ships:
    #   - feature_hello.py: framework smoke test (start node, getblockchaininfo)
    #   - rpc_help.py: RPCHelpMan rollout coverage (the motivating use case
    #     from #2922 — exercises `help`, structured help format, and
    #     IsValidNumArgs() arity validation on converted commands)
    # Phase 2A adds:
    #   - feature_regtest_staking.py: regtest premine discovery, deterministic
    #     PoS block production (generatetoaddress), and the stakelimit RPC
    # Phase 3 adds (P2P wire protocol):
    #   - p2p_version_handshake.py: version/verack + ping/pong against a node
    #   - p2p_block_tx_relay.py: relay a node-produced tx and block over P2P
    # Phase 4A adds the investor-mode starter suite (no beacon/CPID required):
    #   - wallet_basic.py: premine via listunspent, staked balance, raw spend of a
    #     coinstake output (no sendtoaddress; confirmation not asserted)
    #   - wallet_backup.py: dumpprivkey returns a key + invalid-address error
    #     (backupwallet and importprivkey are not exercised)
    #   - mempool_accept.py: sendrawtransaction accept + double-spend rejection
    #   - rpc_net.py: two-node peer state, disconnectnode, disconnect_nodes
    #   - p2p_disconnect_nodes_churn.py: disconnect_nodes with a peer arriving mid-wait
    #   - p2p_disconnect_nodes_drop.py: disconnect_nodes with a link that dropped before its disconnect
    #   - feature_sidestake.py: local sidestaking config + reward split
    # Phase 4A.2 adds RPCHelpMan-surface tests (investor-mode, no beacon/CPID):
    #   - rpc_signmessage.py: signmessage/verifymessage/validateaddress
    #   - rpc_rawtransaction.py: createrawtransaction/decode/decodescript/sign
    #   - rpc_psgt.py: PSGT create/decode/convert/combine/process/finalize
    #   - rpc_htlc.py: createhtlc + decodescript of the redeem script; claim and refund into a block
    #   - rpc_htlc_two_party.py: a contract between two wallets; each side claims or refunds its own branch
    #   - rpc_txoutproof.py: gettxoutproof/verifytxoutproof Merkle inclusion proofs
    #   - wallet_keypool.py: keypoolrefill/getnewaddress/dumpprivkey; a stop right after an unlock waits for the key pool top-up
    #   - wallet_rescan_no_bookmark.py: a wallet with no best block record scans the chain without -rescan
    #   - wallet_salvage_file.py: a wallet file with foreign log sequence numbers loads; one that is no database stops the start cleanly
    #   - wallet_salvage_legacy.py: a wallet of independent keys with one encrypted key that does not open unlocks with that key set aside
    #   - wallet_salvage_hd.py: -salvagewallet on a plain and on an encrypted HD wallet, on disk (-diskwallet)
    #   - wallet_salvage_records.py: whether a salvage takes a wallet for plain or encrypted, and which records it keeps
    #   - wallet_salvage_hybrid.py: children of two seeds made again at the unlock, an imported key set aside
    #   - wallet_salvage_lost.py: the keys a salvage could not keep, named under keys_lost
    #   - rpc_blockchain.py: getblock*/getblockchaininfo/getdifficulty
    #   - p2p_ping.py: ping/pong keepalive over the P2P wire protocol
    #   - rpc_netinfo.py: getnetworkinfo/getnettotals/getconnectioncount/getpeerinfo
    #   - rpc_multisig.py: addmultisigaddress -> validateaddress
    #   - wallet_listtransactions.py: listtransactions/gettransaction/listsinceblock
    # Phase 4A.3 adds the CLI client-path test (#3018):
    #   - interface_cli.py: drives gridcoinresearchd in client mode and asserts
    #     string->JSON arg conversion (RPCConvertValues) round-trips for int/
    #     bool/array/object args plus the dual-mode `logging <category>` form
    # The longest scripts go first, so that a run of several scripts at a
    # time starts them before the short ones and does not end waiting on one
    # of them. These take from about 40 seconds to about 5 minutes each.
    # feature_vote_origin_claims.py: for polls that start at or after v15 the
    # wallet claims its own recirculated change by the mature input it came
    # from, so immediate re-votes, votes on two polls and a vote after a stake
    # carry the coin; the trace stops at its limit, multisig outputs are never
    # claimed, and older polls keep the confirmation rule.
    'feature_vote_origin_claims.py',
    # feature_vote_tally_oracle.py: seeded random voting, spending, staking,
    # reorgs and restarts, with every poll's result compared to an independent
    # Python tally. About 1-2 minutes per seed at the default steps. The second
    # seed drives more re-votes than the default one. Longer local runs:
    # --seed=N --steps=M.
    'feature_vote_tally_oracle.py',
    'feature_vote_tally_oracle.py --seed=5',
    # feature_vote_balance_weight.py: from v15 a vote whose own transaction
    # spends a claimed coin keeps that coin's weight in the change it returns,
    # and a re-vote replaces the earlier vote and takes the coin's weight.
    'feature_vote_balance_weight.py',
    'feature_vote_results.py',
    # feature_v15_spacing.py: crosses v15 on regtest and checks both retarget rules, kernel easing,
    # the miner's stamp guard and the penalty-free future band.
    'feature_v15_spacing.py',
    # feature_no_mainnet_seeds_on_regtest.py: neither compiled-in mainnet seed
    # list -- the DNS seed hostnames resolved at startup, nor the pnSeed
    # addresses injected after 60 seconds with an empty addrman -- may reach a
    # regtest node. The pnSeed arm spends ten seconds watching a connection loop
    # that must stay quiet. Like feature_mrc.py and wallet_splitunspent.py it
    # stays in BASE_SCRIPTS rather than EXTENDED_SCRIPTS: it is deterministic and
    # drives no staking, so duration is its only cost.
    'feature_no_mainnet_seeds_on_regtest.py',
    'feature_hello.py',
    'feature_stop_node_without_rpc.py',
    # feature_stop_node_twice.py: a second stop of a node that exited non-zero
    # reports that exit, not a ValueError from the closed stderr.
    'feature_stop_node_twice.py',
    'feature_regtest_staking.py',
    # feature_shutdown.py: `stop` must not hang on an in-service RPC connection
    # (issue #3123 -- StopRPCThreads must interrupt a worker parked in recv).
    'feature_shutdown.py',
    # feature_rpc_bind_conflict.py: an RPC loopback address held by another
    # program disables RPC with a logged error; the node keeps running.
    'feature_rpc_bind_conflict.py',
    # feature_notify_fd_inheritance.py: a notify child inherits neither the RPC listener nor an
    # accepted RPC connection.
    'feature_notify_fd_inheritance.py',
    # feature_rpc_bounded_close.py: a client that never reads or closes cannot hold a closed RPC
    # connection past the graceful close bound.
    'feature_rpc_bounded_close.py',
    'p2p_version_handshake.py',
    # p2p_version_timedrift.py: the VERSION handshake's 480 s clock-drift gate,
    # including a crafted nTime that overflowed the old abs() check.
    'p2p_version_timedrift.py',
    # p2p_version_floor.py: the VERSION handshake accepts the previous mandatory
    # release's protocol version and drops anything older; past the v15 grace
    # period it drops everything below the current version.
    'p2p_version_floor.py',
    # p2p_version_fields.py: getpeerinfo answers through a hundred handshakes
    # while three threads poll it; under ThreadSanitizer, the check that the
    # version handler's stores are synchronized with those reads.
    'p2p_version_fields.py',
    # p2p_time_votes.py: an outbound peer's time vote is cast on connect and
    # withdrawn when the connection is deleted.
    'p2p_time_votes.py',
    # p2p_message_exceptions.py: a malformed message is logged to debug.log;
    # it does not set the node's warning string or write to stderr.
    'p2p_message_exceptions.py',
    # p2p_receive_limit.py: a message of 6,000,000 bytes is read, 20,000,000
    # bytes in one burst are all processed, and a header for a message that
    # could not complete within the limit is refused.
    'p2p_receive_limit.py',
    # p2p_alert_ignored.py: an "alert" from a peer of an earlier release is an
    # unknown command; it costs the sender nothing and is not read.
    'p2p_alert_ignored.py',
    'p2p_mempool_request.py',
    'p2p_block_tx_relay.py',
    'p2p_part_announcement.py',
    'p2p_tx_after_its_block.py',
    # The PSGT multi-node tests run under deterministic mock-time lockstep
    # (sync_clocks/advance_to_next_stake_slot, #3165): no wall-clock sleeps on
    # their critical paths.
    'p2p_psgt_relay.py',
    'p2p_psgt_orphan.py',
    'p2p_psgt_read_cap.py',
    'p2p_ping.py',
    # p2p_getdata_send_queue.py: a getdata is served as the peer's send queue
    # has room, in the order asked, and the node goes on serving other peers.
    'p2p_getdata_send_queue.py',
    'rpc_help.py',
    'rpc_signmessage.py',
    'rpc_rawtransaction.py',
    'rpc_psgt.py',
    'rpc_psgtpool.py',
    # rpc_pool_v15_gate.py: the POOL RPCs and the PSGT pool RPCs refuse before the v15 height, and not from it.
    'rpc_pool_v15_gate.py',
    # rpc_votewithclaim.py: the regtest-only RPC that builds a vote claim from an
    # explicit output list, for the tally's tests.
    'rpc_votewithclaim.py',
    'rpc_htlc.py',
    'rpc_htlc_two_party.py',
    'rpc_txoutproof.py',
    'rpc_blockchain.py',
    'rpc_audit_snapshot_accrual.py',
    'rpc_netinfo.py',
    'rpc_getaddednodeinfo.py',
    # rpc_dumpcontracts.py: dumpcontracts refuses heights that are not on the chain.
    'rpc_dumpcontracts.py',
    'rpc_multisig.py',
    # rpc_votebyid.py: votebyid refuses a choice id outside 0..255.
    'rpc_votebyid.py',
    'wallet_basic.py',
    'wallet_backup.py',
    'wallet_keypool.py',
    'wallet_rescan_no_bookmark.py',
    'wallet_salvage_file.py',
    'wallet_salvage_hd.py',
    'wallet_salvage_hybrid.py',
    'wallet_salvage_legacy.py',
    'wallet_salvage_lost.py',
    'wallet_salvage_records.py',
    'wallet_listtransactions.py',
    # wallet_splitunspent.py: splitunspent count/size/optimal modes, the
    # per-piece fee floor, the piece cap in all three modes, the
    # -minstakesplitvalue floor and the consolidateunspent round trip
    # (#3192 follow-up).
    'wallet_splitunspent.py',
    'interface_cli.py',
    # interface_cli_settings.py: the RPC client reads the node's read-write settings
    # file, ignores its refused keys (connection options included) and never rewrites it.
    'interface_cli_settings.py',
    # feature_settings_file_refused.py: refused keys in the settings file are ignored at
    # startup, logged, listed by listsettings, and still erasable with changesettings.
    'feature_settings_file_refused.py',
    # feature_options_named_no.py: -noncruncher, -nonewprivs and -nobuildwarn are
    # taken by their own names on the command line and in the config file.
    'feature_options_named_no.py',
    # interface_cli_listener_check.py: the RPC client identifies the owner of the RPC
    # listener before it sends credentials; -rpcserviceuser and -rpcskiplistenercheck.
    'interface_cli_listener_check.py',
    # interface_cli_stdin.py: the RPC client reads wallet passphrases from standard input
    # (-stdinwalletpassphrase) and sends one for a single request (-stdinelevate).
    'interface_cli_stdin.py',
    'mempool_accept.py',
    # mempool_unbroadcast_persist.py: unbroadcast.dat follows the unbroadcast
    # set while the node runs, so a node killed without a shutdown reloads a
    # send it made since and keeps out a transaction it withdrew since.
    'mempool_unbroadcast_persist.py',
    'rpc_net.py',
    'p2p_disconnect_nodes_churn.py',
    'p2p_disconnect_nodes_drop.py',
    'rpc_net_connman.py',
    'feature_banlist_flush.py',
    # rpc_changesettings.py: an empty value erases a setting, handing it back to
    # the command line, config file or default, rather than forcing an empty
    # string that reads as true.
    'rpc_changesettings.py',
    'feature_sidestake.py',
    # feature_poll_registry.py: the poll registry keeps polls and votes across a reorg and a restart.
    'feature_poll_registry.py',
    # feature_poll_finish_by_block.py: a poll finishes at its first block past the end, not by the wall clock.
    'feature_poll_finish_by_block.py',
    # feature_poll_v15_window.py: from v15 a poll starts at its block and ends at its closing block.
    'feature_poll_v15_window.py',
    # feature_poll_title_rule.py: one poll per title key in the wallet, the mempool and, from v15, the registry.
    'feature_poll_title_rule.py',
    # feature_poll_pool_reorg.py: a reorg that un-confirms a claimed output's transaction keeps the pooled poll.
    'feature_poll_pool_reorg.py',
    # feature_poll_next_block_rules.py: the mempool judges a poll by the next block's poll rules.
    'feature_poll_next_block_rules.py',
    # feature_poll_title_lookup.py: every active poll is listed; a title lookup names every poll with its key.
    'feature_poll_title_lookup.py',
    # feature_poll_coherence_reset.py: startup coherence recovery resets the poll registry.
    'feature_poll_coherence_reset.py',
    'feature_generatesuperblock.py',
    # feature_reorg_resurrect.py: a wallet transaction whose block is
    # disconnected returns to the mempool and stays unconfirmed, not
    # conflicted, and is mined again by the next block.
    'feature_reorg_resurrect.py',
    # wallet_resend_stranded.py: a wallet transaction whose resurrection is
    # refused (here an nLockTime the rolled-back chain has not reached) is
    # offered back by the resend once it can be mined (#3382).
    'wallet_resend_stranded.py',
    # feature_reorg.py: split two nodes with disconnectnode, build competing
    # branches with node1's clock two stake slots ahead so no coinstake kernel
    # can collide, reconnect, and assert the shorter node reorganizes. It was
    # in EXTENDED_SCRIPTS while it raced two stakers on the shared premine.
    'feature_reorg.py',
    # feature_v15_six_heights.py: all six v15 heights at one block, the first superblocks past it, and a reorg back.
    'feature_v15_six_heights.py',
    # feature_v16_gate.py: a block's version below the v16 gate and from it; a node with no v16 height refuses the
    # first block at the gate; a v16 height below the v15 height is refused at startup.
    'feature_v16_gate.py',
    # feature_v16_addresses.py: the two address forms of block version 16; the node reads the strings at any height,
    # and books one, and pays, relays and mines an output to one, only when the next block is version 16.
    'feature_v16_addresses.py',
    # feature_v16_transaction_form.py: the version 3 transaction and its signature section; below the gate a section
    # is refused and nothing else changes, and from it a spend of a new-form coin that breaks one rule of the
    # section is refused for that rule.
    'feature_v16_transaction_form.py',
    # feature_reorg_conflicted.py: a wallet transaction conflicted by a block
    # stops being conflicted when that block is disconnected, provided whatever
    # took its outpoint went with the block; also the refused, descendant and
    # abandoned cases, and that the re-pooled transaction is re-announced.
    'feature_reorg_conflicted.py',
    'feature_beacon_activation.py',
    'feature_beacon_superblock_disconnects.py',
    'feature_beacon_reorg_restart.py',
    'feature_beacon_v15_rebuild.py',
    # feature_beacon_v15_stamp.py: the time a beacon is stamped with from the
    # block version 15 height.
    'feature_beacon_v15_stamp.py',
    'feature_research_reward.py',
    'feature_mrc.py',
    # feature_mrc.py --v15: the MRC test under the block version 15 rules.
    'feature_mrc.py --v15',
    # feature_mrc.py --v15-at-payment: the request is made on the last block
    # below block version 15 and paid by the first block of it.
    'feature_mrc.py --v15-at-payment',
    'feature_contract_replay.py',
    'feature_beacon_pending_proofs.py',
    # feature_own_boinc_dir.py: a test node reads the BOINC data directory the
    # framework gave it, not the host's, and a -boincdatadir on the command
    # line still decides the directory.
    'feature_own_boinc_dir.py',
    # feature_blockindex_verification.py: LoadBlockIndex's startup
    # verification pass over a block whose payload was corrupted without
    # disturbing its header, the one corruption class that arms its
    # CheckBlock branch and that Phase 2 coherence recovery does not cover.
    'feature_blockindex_verification.py',
    # feature_reindex_interrupted.py: a -reindex stopped after its rename or
    # during its import keeps the blk*.dat.orig files, and a later -reindex
    # imports them and restores the whole chain.
    'feature_reindex_interrupted.py',
    # feature_block_record_size.py: a reader of block data files takes a record
    # whose size is the largest block's, 13,000,000 bytes, and passes over one
    # that gives a byte more.
    'feature_block_record_size.py',
    # feature_reindex_loadblock.py: -reindex together with -loadblock is
    # refused at startup, before any block data file is renamed.
    'feature_reindex_loadblock.py',
    # feature_unreadable_index.py: a block index database that cannot be read
    # stops the start and leaves the block files alone, and a -reindex, also of a
    # linked txleveldb, restores the chain from them.
    'feature_unreadable_index.py',
    # feature_no_update_check_on_regtest.py: the GitHub release check must not be
    # armed on regtest. Pins the decision rather than the request, because
    # CScheduler runs on the real clock and setmocktime cannot reach the
    # 60-second delay.
    'feature_no_update_check_on_regtest.py',
    # feature_no_network_diagnose_on_regtest.py: walletdiagnose's NTP and port
    # checks report NA on regtest instead of reaching outside hosts (#3359).
    'feature_no_network_diagnose_on_regtest.py',
    # feature_datadir_tmpfs.py: an explicit -datadir on tmpfs warns in debug.log,
    # not on stderr, which the framework treats as a failure on every host whose
    # /tmp is tmpfs; the default data directory on tmpfs is still refused.
    # Skipped off Linux, and where /dev/shm is not tmpfs or has too little free
    # space for a node.
    'feature_datadir_tmpfs.py',
]

# Place EXTENDED_SCRIPTS first since longer tests benefit from being scheduled
# earlier when parallelism is available.
ALL_SCRIPTS = EXTENDED_SCRIPTS + BASE_SCRIPTS

NON_SCRIPTS = [
    # These are python files that live in the functional tests directory, but are not test scripts.
    "combine_logs.py",
    "create_cache.py",
    "test_runner.py",
]

def main():
    # Parse arguments and pass through unrecognised args
    parser = argparse.ArgumentParser(add_help=False,
                                     usage='%(prog)s [test_runner.py options] [script options] [scripts]',
                                     description=__doc__,
                                     epilog='''
    Help text and arguments for individual test script:''',
                                     formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--ansi', action='store_true', default=sys.stdout.isatty(), help="Use ANSI colors and dots in output (enabled by default when standard output is a TTY)")
    parser.add_argument('--combinedlogslen', '-c', type=int, default=0, metavar='n', help='On failure, print a log (of length n lines) to the console, combined from the test framework and all test nodes.')
    parser.add_argument('--coverage', action='store_true', help='generate a basic coverage report for the RPC interface')
    parser.add_argument('--ci', action='store_true', help='Run checks and code that are usually only enabled in a continuous integration environment')
    parser.add_argument('--exclude', '-x', help='specify a comma-separated-list of scripts to exclude.')
    parser.add_argument('--extended', action='store_true', help='run the extended test suite in addition to the basic tests')
    parser.add_argument('--help', '-h', '-?', action='store_true', help='print help text and exit')
    parser.add_argument('--jobs', '-j', type=int, default=4, help='how many test scripts to run in parallel. Default=4.')
    parser.add_argument('--attempts', '-a', type=int, default=1, help='how many times to run a script that fails with the known transient daemon RPC-startup signature before marking it failed. Default=1 (no retry). ONLY failures matching that signature are retried -- assertion/logic/build/sync failures are never retried, so real regressions are not masked as flaky.')
    parser.add_argument('--keepcache', '-k', action='store_true', help='the default behavior is to flush the cache directory on startup. --keepcache retains the cache from the previous testrun.')
    parser.add_argument('--quiet', '-q', action='store_true', help='only print dots, results summary and failure logs')
    parser.add_argument('--tmpdirprefix', '-t', default=tempfile.gettempdir(), help="Root directory for datadirs")
    parser.add_argument('--failfast', action='store_true', help='stop execution after the first test failure')
    parser.add_argument('--filter', help='filter scripts to run by regular expression')
    parser.add_argument('--configfile', default=os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "config.ini")),
                        help='Location of the config file generated by CMake (default: %(default)s). CMake writes it to <builddir>/test/config.ini.')

    args, unknown_args = parser.parse_known_args()
    if not args.ansi:
        global BOLD, GREEN, RED, GREY
        BOLD = ("", "")
        GREEN = ("", "")
        RED = ("", "")
        GREY = ("", "")

    # args to be passed on always start with two dashes; tests are the remaining unknown args
    tests = [arg for arg in unknown_args if arg[:2] != "--"]
    passon_args = [arg for arg in unknown_args if arg[:2] == "--"]

    # Read config generated by CMake (test/config.ini), located via --configfile.
    config = configparser.ConfigParser()
    configfile = os.path.abspath(args.configfile)
    config.read_file(open(configfile, encoding="utf8"))

    passon_args.append("--configfile=%s" % configfile)

    # On CI, scale per-test timeouts (rpc_timeout, wait_until_*) so slow daemon
    # startup under heavy parallel load doesn't fail spuriously. --timeout-factor
    # is consumed by the test framework (test_framework.py) and reaches each
    # script via passon_args. Skip if a caller already set one explicitly.
    if args.ci and not any(a.startswith("--timeout-factor") for a in passon_args):
        passon_args.append("--timeout-factor=%s" % CI_TIMEOUT_FACTOR)

    # Set up logging
    logging_level = logging.INFO if args.quiet else logging.DEBUG
    logging.basicConfig(format='%(message)s', level=logging_level)

    # Create base test directory
    tmpdir = "%s/test_runner_%s" % (args.tmpdirprefix, datetime.datetime.now().strftime("%Y%m%d_%H%M%S"))

    os.makedirs(tmpdir)

    logging.debug("Temporary test directory at %s" % tmpdir)

    enable_gridcoind = config["components"].getboolean("ENABLE_GRIDCOIND")

    if not enable_gridcoind:
        print("No functional tests to run.")
        print("Rerun cmake with -DENABLE_GRIDCOIND=ON and rebuild")
        sys.exit(0)

    # Build list of tests
    test_list = []
    if tests:
        # Individual tests have been specified. Run specified tests that exist
        # in the ALL_SCRIPTS list. Accept names with or without a .py extension.
        # Specified tests can contain wildcards, but in that case the supplied
        # paths should be coherent, e.g. the same path as that provided to call
        # test_runner.py. Examples:
        #   `test/functional/test_runner.py test/functional/wallet*`
        #   `test/functional/test_runner.py ./test/functional/wallet*`
        #   `test_runner.py wallet*`
        #   but not:
        #   `test/functional/test_runner.py wallet*`
        # Multiple wildcards can be passed:
        #   `test_runner.py tool* mempool*`
        for test in tests:
            script = test.split("/")[-1]
            script = script + ".py" if ".py" not in script else script
            if script in ALL_SCRIPTS:
                test_list.append(script)
            else:
                print("{}WARNING!{} Test '{}' not found in full test list.".format(BOLD[1], BOLD[0], test))
    elif args.extended:
        # Include extended tests
        test_list += ALL_SCRIPTS
    else:
        # Run base tests only
        test_list += BASE_SCRIPTS

    # Remove the test cases that the user has explicitly asked to exclude.
    if args.exclude:
        exclude_tests = [test.split('.py')[0] for test in args.exclude.split(',')]
        for exclude_test in exclude_tests:
            # Remove <test_name>.py and <test_name>.py --arg from the test list
            exclude_list = [test for test in test_list if test.split('.py')[0] == exclude_test]
            for exclude_item in exclude_list:
                test_list.remove(exclude_item)
            if not exclude_list:
                print("{}WARNING!{} Test '{}' not found in current test list.".format(BOLD[1], BOLD[0], exclude_test))

    if args.filter:
        test_list = list(filter(re.compile(args.filter).search, test_list))

    if not test_list:
        print("No valid test scripts specified. Check that your test is in one "
              "of the test lists in test_runner.py, or run test_runner.py with no arguments to run all tests")
        sys.exit(0)

    if args.help:
        # Print help for test_runner.py, then print help of the first script (with args removed) and exit.
        parser.print_help()
        subprocess.check_call([sys.executable, os.path.join(config["environment"]["SRCDIR"], 'test', 'functional', test_list[0].split()[0]), '-h'])
        sys.exit(0)

    check_script_list(src_dir=config["environment"]["SRCDIR"], fail_on_warn=args.ci)
    check_script_prefixes()

    if not args.keepcache:
        shutil.rmtree("%s/test/cache" % config["environment"]["BUILDDIR"], ignore_errors=True)

    run_tests(
        test_list=test_list,
        src_dir=config["environment"]["SRCDIR"],
        build_dir=config["environment"]["BUILDDIR"],
        tmpdir=tmpdir,
        jobs=args.jobs,
        enable_coverage=args.coverage,
        args=passon_args,
        combined_logs_len=args.combinedlogslen,
        failfast=args.failfast,
        attempts=args.attempts,
        use_term_control=args.ansi,
    )

# A script that fails with one of these signatures hit a known transient
# slow-node flake on loaded CI, NOT a logic/assertion/build failure. Only these --
# and only these -- are eligible for --attempts retry; every other failure (a real
# assertion mismatch, build error, RPC error, wallet/tx mismatch) is never retried,
# so retries cannot mask a genuine regression.
#
# Keep this list TIGHTLY scoped: each entry must be a string that only a transient
# slow-node timeout produces, never a deterministic failure. Do NOT add bare
# "AssertionError" or "timeout" -- they would swallow real bugs.
#   - "Unable to connect to gridcoinresearchd after": the daemon came up but its
#     RPC port never answered within the (timeout-factor-scaled) budget.
#   - "not true after": the exact phrasing of wait_until_helper()'s timeout
#     (util.py: 'Predicate <x> not true after <n> {attempts|seconds}') -- emitted
#     ONLY by a wait_until()/wait_until_stopped() timeout (a node too slow to reach
#     a state / shut down), never by assert_equal or other assertions.
#   - "Failed to listen on any port": the node aborted init because it could not
#     bind its P2P port -- another (leftover or concurrent) node transiently held
#     it ("Gridcoin is probably already running"). Ports are re-derived per run,
#     so a retry lands on a free port. Purely environmental: a real assertion/logic
#     failure never emits this, and a genuinely stuck port would fail every attempt
#     (reported red, never masked).
RETRY_SIGNATURES = (
    "Unable to connect to gridcoinresearchd after",
    "not true after",
    "Failed to listen on any port",
)

def run_tests(*, test_list, src_dir, build_dir, tmpdir, jobs=1, enable_coverage=False, args=None, combined_logs_len=0, failfast=False, attempts=1, use_term_control):
    args = args or []

    # Warn if there is a cache directory
    cache_dir = "%s/test/cache" % build_dir
    if os.path.isdir(cache_dir):
        print("%sWARNING!%s There is a cache directory here: %s. If tests fail unexpectedly, try deleting the cache directory." % (BOLD[1], BOLD[0], cache_dir))

    # Test Framework Tests
    print("Running Unit Tests for Test Framework Modules")
    test_framework_tests = unittest.TestSuite()
    for module in TEST_FRAMEWORK_MODULES:
        test_framework_tests.addTest(unittest.TestLoader().loadTestsFromName("test_framework.{}".format(module)))
    result = unittest.TextTestRunner(verbosity=1, failfast=True).run(test_framework_tests)
    if not result.wasSuccessful():
        logging.debug("Early exiting after failure in TestFramework unit tests")
        # `sys.exit(False)` exits with code 0 (False == 0). Use 1 so CI
        # actually reports the framework unit-test failure rather than
        # swallowing it as a success.
        sys.exit(1)

    reserve_ports(tmpdir)

    tests_dir = src_dir + '/test/functional/'

    flags = ['--cachedir={}'.format(cache_dir)] + args

    if enable_coverage:
        coverage = RPCCoverage()
        flags.append(coverage.flag)
        logging.debug("Initializing coverage directory at %s" % coverage.dir)
    else:
        coverage = None

    if len(test_list) > 1 and jobs > 1:
        # create_cache.py is not ported. Every script sets
        # setup_clean_chain = True and starts from its own clean regtest
        # chain, so none reads the shared cache and the scripts run in
        # parallel without one. The framework's cache builder does not run on
        # Gridcoin (it starts its node with -disablewallet, which
        # gridcoinresearchd rejects), so a script that left setup_clean_chain
        # unset would fail on its first run, one at a time or in parallel.
        create_cache_path = tests_dir + 'create_cache.py'
        if os.path.isfile(create_cache_path):
            # Populate cache
            try:
                subprocess.check_output([sys.executable, create_cache_path] + flags + ["--tmpdir=%s/cache" % tmpdir])
            except subprocess.CalledProcessError as e:
                sys.stdout.buffer.write(e.output)
                raise

    #Run Tests
    job_queue = TestHandler(
        num_tests_parallel=jobs,
        tests_dir=tests_dir,
        tmpdir=tmpdir,
        test_list=test_list,
        flags=flags,
        use_term_control=use_term_control,
    )
    start_time = time.time()
    test_results = []

    max_len_name = len(max(test_list, key=len))
    test_count = len(test_list)
    # Per-script retry bookkeeping for --attempts. retries_used caps re-runs at
    # (attempts - 1); retried records which scripts were re-run so a subsequent
    # pass is reported as "Passed (retried)" rather than a clean pass.
    retries_used = {}
    retried = set()
    i = 0
    while i < test_count:
        test_result, testdir, stdout, stderr = job_queue.get_next()

        # Retry only the known transient slow-node flakes, never a real failure.
        if (test_result.status == "Failed" and attempts > 1
                and retries_used.get(test_result.name, 0) < (attempts - 1)
                and any(sig in (stdout + stderr) for sig in RETRY_SIGNATURES)):
            n = retries_used.get(test_result.name, 0) + 1
            retries_used[test_result.name] = n
            retried.add(test_result.name)
            print("%s[RETRY %d/%d]%s %s failed with the transient RPC-startup signature; re-running" % (
                BOLD[1], n, attempts - 1, BOLD[0], test_result.name))
            # Re-enqueue the script (test_count += 1 schedules the extra run) AND
            # advance i: this branch has already consumed one get_next() result, and
            # the loop is `while i < test_count`. Bumping only test_count would leave
            # the loop expecting one more result than there are jobs once everything
            # drains, so it would call get_next() with no jobs left and hit the
            # "pop from empty list" guard. i and test_count must both advance so the
            # loop counts every consumed result against every scheduled job.
            job_queue.test_list.append(test_result.name)
            test_count += 1
            i += 1
            continue

        if test_result.name in retried and test_result.status == "Passed":
            test_result.retried = True
        test_results.append(test_result)
        i += 1
        done_str = "{}/{} - {}{}{}".format(i, test_count, BOLD[1], test_result.name, BOLD[0])
        if test_result.status == "Passed":
            logging.debug("%s passed, Duration: %s s" % (done_str, test_result.time))
        elif test_result.status == "Skipped":
            logging.debug("%s skipped" % (done_str))
        else:
            print("%s failed, Duration: %s s\n" % (done_str, test_result.time))
            print(BOLD[1] + 'stdout:\n' + BOLD[0] + stdout + '\n')
            print(BOLD[1] + 'stderr:\n' + BOLD[0] + stderr + '\n')
            if combined_logs_len and os.path.isdir(testdir):
                combine_logs_path = os.path.join(tests_dir, 'combine_logs.py')
                if os.path.isfile(combine_logs_path):
                    # Print the final `combinedlogslen` lines of the combined logs
                    print('{}Combine the logs and print the last {} lines ...{}'.format(BOLD[1], combined_logs_len, BOLD[0]))
                    print('\n============')
                    print('{}Combined log for {}:{}'.format(BOLD[1], testdir, BOLD[0]))
                    print('============\n')
                    combined_logs_args = [sys.executable, combine_logs_path, testdir]
                    if BOLD[0]:
                        combined_logs_args += ['--color']
                    combined_logs, _ = subprocess.Popen(combined_logs_args, universal_newlines=True, stdout=subprocess.PIPE).communicate()
                    print("\n".join(deque(combined_logs.splitlines(), combined_logs_len)))
                else:
                    # combine_logs.py hasn't been ported. Fall back to the
                    # captured stdout/stderr already printed above, so the
                    # caller still sees actionable failure context.
                    print("(combine_logs.py not present; printing per-process stdout/stderr only)")

            if failfast:
                logging.debug("Early exiting after test failure")
                break

    print_results(test_results, max_len_name, (int(time.time() - start_time)))

    if coverage:
        coverage_passed = coverage.report_rpc_coverage()

        logging.debug("Cleaning up coverage data")
        coverage.cleanup()
    else:
        coverage_passed = True

    # Clear up the temp directory if all subdirectories are gone
    if not os.listdir(tmpdir):
        os.rmdir(tmpdir)

    all_passed = all(map(lambda test_result: test_result.was_successful, test_results)) and coverage_passed

    # This will be a no-op unless failfast is True in which case there may be dangling
    # processes which need to be killed.
    job_queue.kill_and_join()

    sys.exit(not all_passed)

def reserve_ports(tmpdir):
    """Reserve this run's port window and pass it to every script it starts.

    The lock descriptors stay open, holding the window, until this process exits.
    With TEST_RUNNER_PORT_MIN set, only that window is tried; without it, the
    first free window is used (see test_framework/port_window.py)."""
    if not HAVE_FLOCK:
        return
    explicit = os.environ.get("TEST_RUNNER_PORT_MIN") or None
    try:
        port_min, _, refusals = reserve_port_window(int(explicit) if explicit else None)
    except PortWindowUnavailable as e:
        print("%sERROR:%s no free test port window: %s" % (BOLD[1], BOLD[0], e))
        if not os.listdir(tmpdir):
            os.rmdir(tmpdir)
        if explicit:
            print("Set TEST_RUNNER_PORT_MIN to another window, or unset it to let test_runner.py pick a free one.")
        sys.exit(1)
    for refusal in refusals:
        logging.debug("Port window %s" % refusal)
    os.environ["TEST_RUNNER_PORT_MIN"] = str(port_min)
    logging.debug("Test ports %d-%d (p2p, then rpc)" % (port_min, window_end(port_min) - 1))


def print_results(test_results, max_len_name, runtime):
    results = "\n" + BOLD[1] + "%s | %s | %s\n\n" % ("TEST".ljust(max_len_name), "STATUS   ", "DURATION") + BOLD[0]

    test_results.sort(key=TestResult.sort_key)
    all_passed = True
    time_sum = 0

    for test_result in test_results:
        all_passed = all_passed and test_result.was_successful
        time_sum += test_result.time
        test_result.padding = max_len_name
        results += str(test_result)

    status = TICK + "Passed" if all_passed else CROSS + "Failed"
    if not all_passed:
        results += RED[1]
    results += BOLD[1] + "\n%s | %s | %s s (accumulated) \n" % ("ALL".ljust(max_len_name), status.ljust(9), time_sum) + BOLD[0]
    if not all_passed:
        results += RED[0]
    results += "Runtime: %s s\n" % (runtime)
    print(results)

class TestHandler:
    """
    Trigger the test scripts passed in via the list.
    """

    def __init__(self, *, num_tests_parallel, tests_dir, tmpdir, test_list, flags, use_term_control):
        assert num_tests_parallel >= 1
        self.num_jobs = num_tests_parallel
        self.tests_dir = tests_dir
        self.tmpdir = tmpdir
        self.test_list = test_list
        self.flags = flags
        self.num_running = 0
        self.jobs = []
        self.use_term_control = use_term_control
        # Monotonic per-spawn portseed source. A --attempts retry re-enqueues the
        # script name; deriving portseed from len(self.test_list) could then hand the
        # retry the same portseed its failed run used, colliding with that run's kept
        # testdir (created with exist_ok=False) and risking a port clash with a still-
        # running job. A never-reused counter avoids both. util.p2p_port takes portseed
        # modulo the port range, so an unbounded counter stays in range, and consecutive
        # values keep concurrent jobs' port blocks non-overlapping just as before.
        self.next_portseed = 0

    def get_next(self):
        while self.num_running < self.num_jobs and self.test_list:
            # Add tests
            self.num_running += 1
            test = self.test_list.pop(0)
            portseed = self.next_portseed
            self.next_portseed += 1
            portseed_arg = ["--portseed={}".format(portseed)]
            log_stdout = tempfile.SpooledTemporaryFile(max_size=2**16)
            log_stderr = tempfile.SpooledTemporaryFile(max_size=2**16)
            test_argv = test.split()
            testdir = "{}/{}_{}".format(self.tmpdir, re.sub(".py$", "", test_argv[0]), portseed)
            tmpdir_arg = ["--tmpdir={}".format(testdir)]
            self.jobs.append((test,
                              time.time(),
                              subprocess.Popen([sys.executable, self.tests_dir + test_argv[0]] + test_argv[1:] + self.flags + portseed_arg + tmpdir_arg,
                                               universal_newlines=True,
                                               stdout=log_stdout,
                                               stderr=log_stderr),
                              testdir,
                              log_stdout,
                              log_stderr))
        if not self.jobs:
            raise IndexError('pop from empty list')

        # Print remaining running jobs when all jobs have been started.
        if not self.test_list:
            print("Remaining jobs: [{}]".format(", ".join(j[0] for j in self.jobs)))

        dot_count = 0
        while True:
            # Return first proc that finishes
            time.sleep(.5)
            for job in self.jobs:
                (name, start_time, proc, testdir, log_out, log_err) = job
                if proc.poll() is not None:
                    log_out.seek(0), log_err.seek(0)
                    [stdout, stderr] = [log_file.read().decode('utf-8') for log_file in (log_out, log_err)]
                    log_out.close(), log_err.close()
                    if proc.returncode == TEST_EXIT_PASSED and stderr == "":
                        status = "Passed"
                    elif proc.returncode == TEST_EXIT_SKIPPED:
                        status = "Skipped"
                    else:
                        status = "Failed"
                    self.num_running -= 1
                    self.jobs.remove(job)
                    if self.use_term_control:
                        clearline = '\r' + (' ' * dot_count) + '\r'
                        print(clearline, end='', flush=True)
                    dot_count = 0
                    return TestResult(name, status, int(time.time() - start_time)), testdir, stdout, stderr
            if self.use_term_control:
                print('.', end='', flush=True)
            dot_count += 1

    def kill_and_join(self):
        """Send SIGKILL to all jobs and block until all have ended."""
        procs = [i[2] for i in self.jobs]

        for proc in procs:
            proc.kill()

        for proc in procs:
            proc.wait()


class TestResult():
    def __init__(self, name, status, time):
        self.name = name
        self.status = status
        self.time = time
        self.padding = 0
        # Set True when the script passed only after a --attempts re-run, so the
        # summary flags it instead of reporting an unqualified pass.
        self.retried = False

    def sort_key(self):
        if self.status == "Passed":
            return 0, self.name.lower()
        elif self.status == "Failed":
            return 2, self.name.lower()
        elif self.status == "Skipped":
            return 1, self.name.lower()

    def __repr__(self):
        if self.status == "Passed":
            color = GREEN
            glyph = TICK
        elif self.status == "Failed":
            color = RED
            glyph = CROSS
        elif self.status == "Skipped":
            color = GREY
            glyph = CIRCLE

        status = self.status + (" (retried)" if self.retried else "")
        return color[1] + "%s | %s%s | %s s\n" % (self.name.ljust(self.padding), glyph, status.ljust(7), self.time) + color[0]

    @property
    def was_successful(self):
        return self.status != "Failed"


def check_script_prefixes():
    """Check that test scripts start with one of the allowed name prefixes."""

    good_prefixes_re = re.compile("^(example|feature|interface|mempool|mining|p2p|rpc|wallet|tool)_")
    bad_script_names = [script for script in ALL_SCRIPTS if good_prefixes_re.match(script) is None]

    if bad_script_names:
        print("%sERROR:%s %d tests not meeting naming conventions:" % (BOLD[1], BOLD[0], len(bad_script_names)))
        print("  %s" % ("\n  ".join(sorted(bad_script_names))))
        raise AssertionError("Some tests are not following naming convention!")


def check_script_list(*, src_dir, fail_on_warn):
    """Check scripts directory.

    Check that there are no scripts in the functional tests directory which are
    not being run by pull-tester.py."""
    script_dir = src_dir + '/test/functional/'
    python_files = set([test_file for test_file in os.listdir(script_dir) if test_file.endswith(".py")])
    missed_tests = list(python_files - set(map(lambda x: x.split()[0], ALL_SCRIPTS + NON_SCRIPTS)))
    if len(missed_tests) != 0:
        print("%sWARNING!%s The following scripts are not being run: %s. Check the test lists in test_runner.py." % (BOLD[1], BOLD[0], str(missed_tests)))
        if fail_on_warn:
            # On CI this warning is an error to prevent merging incomplete commits into master
            sys.exit(1)


class RPCCoverage():
    """
    Coverage reporting utilities for test_runner.

    Coverage calculation works by having each test script subprocess write
    coverage files into a particular directory. These files contain the RPC
    commands invoked during testing, as well as a complete listing of RPC
    commands per `gridcoin-cli help` (`rpc_interface.txt`).

    After all tests complete, the commands run are combined and diff'd against
    the complete list to calculate uncovered RPC commands.

    See also: test/functional/test_framework/coverage.py

    """
    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="coverage")
        self.flag = '--coveragedir=%s' % self.dir

    def report_rpc_coverage(self):
        """
        Print out RPC commands that were unexercised by tests.

        """
        uncovered = self._get_uncovered_rpc_commands()

        if uncovered:
            print("Uncovered RPC commands:")
            print("".join(("  - %s\n" % command) for command in sorted(uncovered)))
            return False
        else:
            print("All RPC commands covered.")
            return True

    def cleanup(self):
        return shutil.rmtree(self.dir)

    def _get_uncovered_rpc_commands(self):
        """
        Return a set of currently untested RPC commands.

        """
        # This is shared from `test/functional/test_framework/coverage.py`
        reference_filename = 'rpc_interface.txt'
        coverage_file_prefix = 'coverage.'

        coverage_ref_filename = os.path.join(self.dir, reference_filename)
        coverage_filenames = set()
        all_cmds = set()
        # Consider RPC generate covered, because it is overloaded in
        # test_framework/test_node.py and not seen by the coverage check.
        covered_cmds = set({'generate'})

        if not os.path.isfile(coverage_ref_filename):
            raise RuntimeError("No coverage reference found")

        with open(coverage_ref_filename, 'r', encoding="utf8") as coverage_ref_file:
            all_cmds.update([line.strip() for line in coverage_ref_file.readlines()])

        for root, _, files in os.walk(self.dir):
            for filename in files:
                if filename.startswith(coverage_file_prefix):
                    coverage_filenames.add(os.path.join(root, filename))

        for filename in coverage_filenames:
            with open(filename, 'r', encoding="utf8") as coverage_file:
                covered_cmds.update([line.strip() for line in coverage_file.readlines()])

        return all_cmds - covered_cmds


if __name__ == '__main__':
    main()

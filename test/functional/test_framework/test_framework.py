#!/usr/bin/env python3
# Copyright (c) 2014-2019 The Bitcoin Core developers
# Copyright (c) 2014-2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Base class for RPC testing."""

import configparser
from decimal import Decimal, ROUND_DOWN
from enum import Enum
import argparse
import logging
import os
import pdb
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

from .authproxy import JSONRPCException
from . import coverage
from .p2p import NetworkThread
from .test_node import TestNode
from .util import (
    MAX_NODES,
    PortSeed,
    assert_equal,
    chain_subdir,
    check_json_precision,
    get_datadir_path,
    initialize_datadir,
    p2p_port,
    wait_until_helper,
)


class TestStatus(Enum):
    PASSED = 1
    FAILED = 2
    SKIPPED = 3

TEST_EXIT_PASSED = 0
TEST_EXIT_FAILED = 1
TEST_EXIT_SKIPPED = 77

TMPDIR_PREFIX = "gridcoin_func_test_"

# Mirrors STAKE_TIMESTAMP_MASK in src/gridcoin/staking/kernel.h: proof-of-stake
# masks coinstake timestamps down to (mask+1)-second slots — 16 seconds — and
# the miner excludes mempool transactions with nTime > block.nTime, so block
# times march in 16-second steps and can legitimately run ahead of the wall
# clock. See advance_to_next_stake_slot() / sync_clocks().
STAKE_TIMESTAMP_MASK = 15


class SkipTest(Exception):
    """This exception is raised to skip a test"""

    def __init__(self, message):
        self.message = message


class GridcoinTestMetaClass(type):
    """Metaclass for GridcoinTestFramework.

    Ensures that any attempt to register a subclass of `GridcoinTestFramework`
    adheres to a standard whereby the subclass overrides `set_test_params` and
    `run_test` but DOES NOT override either `__init__` or `main`. If any of
    those standards are violated, a ``TypeError`` is raised."""

    def __new__(cls, clsname, bases, dct):
        if not clsname == 'GridcoinTestFramework':
            if not ('run_test' in dct and 'set_test_params' in dct):
                raise TypeError("GridcoinTestFramework subclasses must override "
                                "'run_test' and 'set_test_params'")
            if '__init__' in dct or 'main' in dct:
                raise TypeError("GridcoinTestFramework subclasses may not override "
                                "'__init__' or 'main'")

        return super().__new__(cls, clsname, bases, dct)


class GridcoinTestFramework(metaclass=GridcoinTestMetaClass):
    """Base class for a Gridcoin test script.

    Individual Gridcoin test scripts should subclass this class and override the set_test_params() and run_test() methods.

    Individual tests can also override the following methods to customize the test setup:

    - add_options()
    - setup_chain()
    - setup_network()
    - setup_nodes()

    The __init__() and main() methods should not be overridden.

    This class also contains various public and private helper methods."""

    chain = None  # type: str
    setup_clean_chain = None  # type: bool

    def __init__(self):
        """Sets test framework defaults. Do not override this method. Instead, override the set_test_params() method"""
        # Phase 1 default: "test" (gridcoinresearchd's NetworkIDString for -testnet).
        # Phase 2A will let subclasses switch to "regtest" once CRegTestParams lands.
        self.chain = 'test'
        self.setup_clean_chain = False
        self.nodes = []
        self.network_thread = None
        self.rpc_timeout = 60  # Wait for up to 60 seconds for the RPC server to respond
        self.supports_cli = True
        self.bind_to_localhost_only = True
        self.parse_args()
        # Gridcoin uses BDB wallets (no descriptors). Default wallet name is empty
        # (selects the daemon's default wallet.dat).
        self.default_wallet_name = ""
        self.wallet_data_filename = "wallet.dat"
        # Optional list of wallet names that can be set in set_test_params to
        # create and import keys to. If unset, default is len(nodes) *
        # [default_wallet_name]. If wallet names are None, wallet creation is
        # skipped. If list is truncated, wallet creation is skipped and keys
        # are not imported.
        self.wallet_names = None
        self.set_test_params()
        assert self.wallet_names is None or len(self.wallet_names) <= self.num_nodes
        if self.options.timeout_factor == 0 :
            self.options.timeout_factor = 99999
        self.rpc_timeout = int(self.rpc_timeout * self.options.timeout_factor) # optionally, increase timeout by a factor

    def main(self):
        """Main function. This should not be overridden by the subclass test scripts."""

        assert hasattr(self, "num_nodes"), "Test must set self.num_nodes in set_test_params()"

        try:
            self.setup()
            self.run_test()
        except JSONRPCException:
            self.log.exception("JSONRPC error")
            self.success = TestStatus.FAILED
        except SkipTest as e:
            self.log.warning("Test Skipped: %s" % e.message)
            self.success = TestStatus.SKIPPED
        except AssertionError:
            self.log.exception("Assertion failed")
            self.success = TestStatus.FAILED
        except KeyError:
            self.log.exception("Key error")
            self.success = TestStatus.FAILED
        except subprocess.CalledProcessError as e:
            self.log.exception("Called Process failed with '{}'".format(e.output))
            self.success = TestStatus.FAILED
        except Exception:
            self.log.exception("Unexpected exception caught during testing")
            self.success = TestStatus.FAILED
        except KeyboardInterrupt:
            self.log.warning("Exiting after keyboard interrupt")
            self.success = TestStatus.FAILED
        finally:
            exit_code = self.shutdown()
            sys.exit(exit_code)

    def parse_args(self):
        previous_releases_path = os.getenv("PREVIOUS_RELEASES_DIR") or os.getcwd() + "/releases"
        parser = argparse.ArgumentParser(usage="%(prog)s [options]")
        parser.add_argument("--nocleanup", dest="nocleanup", default=False, action="store_true",
                            help="Leave gridcoinresearchds and test.* datadir on exit or error")
        parser.add_argument("--noshutdown", dest="noshutdown", default=False, action="store_true",
                            help="Don't stop gridcoinresearchds after the test execution")
        parser.add_argument("--cachedir", dest="cachedir", default=os.path.abspath(os.path.dirname(os.path.realpath(__file__)) + "/../../cache"),
                            help="Directory for caching pregenerated datadirs (default: %(default)s)")
        parser.add_argument("--tmpdir", dest="tmpdir", help="Root directory for datadirs")
        parser.add_argument("-l", "--loglevel", dest="loglevel", default="INFO",
                            help="log events at this level and higher to the console. Can be set to DEBUG, INFO, WARNING, ERROR or CRITICAL. Passing --loglevel DEBUG will output all logs to console. Note that logs at all levels are always written to the test_framework.log file in the temporary test directory.")
        parser.add_argument("--tracerpc", dest="trace_rpc", default=False, action="store_true",
                            help="Print out all RPC calls as they are made")
        parser.add_argument("--portseed", dest="port_seed", default=os.getpid(), type=int,
                            help="The seed to use for assigning port numbers (default: current process id)")
        parser.add_argument("--previous-releases", dest="prev_releases", action="store_true",
                            default=os.path.isdir(previous_releases_path) and bool(os.listdir(previous_releases_path)),
                            help="Force test of previous releases (default: %(default)s)")
        parser.add_argument("--coveragedir", dest="coveragedir",
                            help="Write tested RPC commands into this directory")
        parser.add_argument("--configfile", dest="configfile",
                            default=os.path.abspath(os.path.dirname(os.path.realpath(__file__)) + "/../../config.ini"),
                            help="Location of the test framework config file (default: %(default)s)")
        parser.add_argument("--pdbonfailure", dest="pdbonfailure", default=False, action="store_true",
                            help="Attach a python debugger if test fails")
        parser.add_argument("--usecli", dest="usecli", default=False, action="store_true",
                            help="use gridcoin-cli instead of RPC for all commands")
        parser.add_argument("--perf", dest="perf", default=False, action="store_true",
                            help="profile running nodes with perf for the duration of the test")
        parser.add_argument("--valgrind", dest="valgrind", default=False, action="store_true",
                            help="run nodes under the valgrind memory error detector: expect at least a ~10x slowdown, valgrind 3.14 or later required")
        parser.add_argument("--randomseed", type=int,
                            help="set a random seed for deterministically reproducing a previous test run")
        parser.add_argument('--timeout-factor', dest="timeout_factor", type=float, default=1.0, help='adjust test timeouts by a factor. Setting it to 0 disables all timeouts')

        # Gridcoin: no --descriptors / --legacy-wallet flags. Gridcoin's wallet is
        # always BDB-backed. The Phase 1 framework drops Bitcoin Core's
        # descriptor/legacy wallet selector entirely.

        self.add_options(parser)
        self.options = parser.parse_args()
        self.options.previous_releases_path = previous_releases_path

    def setup(self):
        """Call this method to start up the test framework object with options set."""

        PortSeed.n = self.options.port_seed

        check_json_precision()

        self.options.cachedir = os.path.abspath(self.options.cachedir)

        config = configparser.ConfigParser()
        config.read_file(open(self.options.configfile))
        self.config = config
        fname_gridcoind = os.path.join(
            config["environment"]["BUILDDIR"],
            "bin",
            "gridcoinresearchd" + config["environment"]["EXEEXT"],
        )
        # Gridcoin has no separate gridcoin-cli binary; gridcoinresearchd doubles
        # as the RPC client (it runs CommandLineRPC when given a non-switch argv).
        # Default the "cli" binary to the daemon so direct invocations work; the
        # CMake suite also exports GRIDCOINCLI pointing at the same binary.
        fname_gridcoincli = os.path.join(
            config["environment"]["BUILDDIR"],
            "bin",
            "gridcoinresearchd" + config["environment"]["EXEEXT"],
        )
        self.options.gridcoind = os.getenv("GRIDCOIND", default=fname_gridcoind)
        self.options.gridcoincli = os.getenv("GRIDCOINCLI", default=fname_gridcoincli)

        os.environ['PATH'] = os.pathsep.join([
            os.path.join(config['environment']['BUILDDIR'], 'src'),
            os.path.join(config['environment']['BUILDDIR'], 'src', 'qt'), os.environ['PATH']
        ])

        # Set up temp directory and start logging
        if self.options.tmpdir:
            self.options.tmpdir = os.path.abspath(self.options.tmpdir)
            os.makedirs(self.options.tmpdir, exist_ok=False)
        else:
            self.options.tmpdir = tempfile.mkdtemp(prefix=TMPDIR_PREFIX)
        self._start_logging()

        # Seed the PRNG. Note that test runs are reproducible if and only if
        # a single thread accesses the PRNG. For more information, see
        # https://docs.python.org/3/library/random.html#notes-on-reproducibility.
        # The network thread shouldn't access random. If we need to change the
        # network thread to access randomness, it should instantiate its own
        # random.Random object.
        seed = self.options.randomseed

        if seed is None:
            seed = random.randrange(sys.maxsize)
        else:
            self.log.debug("User supplied random seed {}".format(seed))

        random.seed(seed)
        self.log.debug("PRNG seed is: {}".format(seed))

        self.log.debug('Setting up network thread')
        self.network_thread = NetworkThread()
        self.network_thread.start()

        if self.options.usecli:
            if not self.supports_cli:
                raise SkipTest("--usecli specified but test does not support using CLI")
            self.skip_if_no_cli()
        self.skip_test_if_missing_module()
        self.setup_chain()
        self.setup_network()

        self.success = TestStatus.PASSED

    # A DEBUG_LOCKORDER daemon reports a lock-order inversion to its debug.log
    # and carries on (sync.cpp: g_debug_lockorder_abort is off), so the test
    # itself passes and, without this, the report is deleted with the tmpdir.
    # A daemon built without the checker never writes the banner, so on every
    # other build the scan finds nothing.
    LOCK_ORDER_REPORT_START = "POTENTIAL DEADLOCK DETECTED"
    LOCK_ORDER_REPORT_END = "potential deadlock detected:"
    LOCK_ORDER_REPORT_MAX_LINES = 80

    def _check_lock_order_reports(self):
        """Fail the test if any node's debug.log holds a lock-order report.

        Every report found is logged, whatever the test's status; a passing test
        is marked failed, which also keeps its tmpdir for inspection. A report
        runs from the banner to the "potential deadlock detected: a -> b -> a"
        line; one thrown rather than logged has no closing line, so each is
        capped.
        """
        found = 0
        for i, node in enumerate(self.nodes):
            try:
                with open(node.debug_log_path, encoding='utf-8', errors='replace') as f:
                    lines = f.read().splitlines()
            except FileNotFoundError:
                continue

            block = None
            for line in lines:
                if self.LOCK_ORDER_REPORT_START in line:
                    block = [line]
                elif block is not None:
                    block.append(line)

                if block is not None and (self.LOCK_ORDER_REPORT_END in line
                                          or len(block) >= self.LOCK_ORDER_REPORT_MAX_LINES):
                    found += 1
                    self.log.error("node%d reported a lock-order inversion:\n%s", i, "\n".join(block))
                    block = None

            if block is not None:
                found += 1
                self.log.error("node%d reported a lock-order inversion:\n%s", i, "\n".join(block))

        if found and self.success == TestStatus.PASSED:
            self.log.error("%d lock-order report(s) in the nodes' debug.log; failing the test", found)
            self.success = TestStatus.FAILED

    def shutdown(self):
        """Call this method to shut down the test framework object."""

        if self.success == TestStatus.FAILED and self.options.pdbonfailure:
            print("Testcase failed. Attaching python debugger. Enter ? for help")
            pdb.set_trace()

        self.log.debug('Closing down network thread')
        # Guard against early-setup failures: setup() initializes
        # network_thread on the success path only. If setup raised before
        # the assignment (e.g. log-init failure), the attribute is still
        # None and the unconditional .close() would AttributeError, masking
        # the original failure.
        if self.network_thread is not None:
            try:
                self.network_thread.close()
            except Exception:
                # Best-effort: log the cleanup failure but don't mask the
                # original error that led us here.
                self.log.exception("network_thread.close() failed during shutdown")
        if not self.options.noshutdown:
            self.log.info("Stopping nodes")
            if self.nodes:
                # The scan runs even when stopping raised: a node that failed to
                # stop cleanly is exactly the run whose reports are worth reading.
                try:
                    self.stop_nodes()
                except Exception:
                    self.log.error("stop_nodes() failed during shutdown; failing the test")
                    self.success = TestStatus.FAILED
                finally:
                    self._check_lock_order_reports()
        else:
            for node in self.nodes:
                node.cleanup_on_exit = False
            self.log.info("Note: gridcoinresearchds were not stopped and may still be running")

        should_clean_up = (
            not self.options.nocleanup and
            not self.options.noshutdown and
            self.success != TestStatus.FAILED and
            not self.options.perf
        )
        if should_clean_up:
            self.log.info("Cleaning up {} on exit".format(self.options.tmpdir))
            cleanup_tree_on_exit = True
        elif self.options.perf:
            self.log.warning("Not cleaning up dir {} due to perf data".format(self.options.tmpdir))
            cleanup_tree_on_exit = False
        else:
            self.log.warning("Not cleaning up dir {}".format(self.options.tmpdir))
            cleanup_tree_on_exit = False

        if self.success == TestStatus.PASSED:
            self.log.info("Tests successful")
            exit_code = TEST_EXIT_PASSED
        elif self.success == TestStatus.SKIPPED:
            self.log.info("Test skipped")
            exit_code = TEST_EXIT_SKIPPED
        else:
            self.log.error("Test failed. Test logging available at %s/test_framework.log", self.options.tmpdir)
            self.log.error("")
            combine_logs_path = os.path.normpath(os.path.dirname(os.path.realpath(__file__)) + "/../combine_logs.py")
            if os.path.isfile(combine_logs_path):
                self.log.error("Hint: Call {} '{}' to consolidate all logs".format(combine_logs_path, self.options.tmpdir))
            else:
                # combine_logs.py hasn't been ported to this PR. Point users
                # at the per-node log directory until Phase 3 lands the
                # script.
                self.log.error("Hint: Per-node logs are under '{}/node*/<chain>/debug.log' (combine_logs.py not present in this build).".format(self.options.tmpdir))
            self.log.error("")
            self.log.error("If this failure happened unexpectedly or intermittently, please file a bug and provide a link or upload of the combined log.")
            self.log.error(self.config['environment']['PACKAGE_BUGREPORT'])
            self.log.error("")
            exit_code = TEST_EXIT_FAILED
        # Logging.shutdown will not remove stream- and filehandlers, so we must
        # do it explicitly. Handlers are removed so the next test run can apply
        # different log handler settings.
        # See: https://docs.python.org/3/library/logging.html#logging.shutdown
        for h in list(self.log.handlers):
            h.flush()
            h.close()
            self.log.removeHandler(h)
        rpc_logger = logging.getLogger("GridcoinRPC")
        for h in list(rpc_logger.handlers):
            h.flush()
            rpc_logger.removeHandler(h)
        if cleanup_tree_on_exit:
            shutil.rmtree(self.options.tmpdir)

        self.nodes.clear()
        return exit_code

    # Methods to override in subclass test scripts.
    def set_test_params(self):
        """Tests must this method to change default values for number of nodes, topology, etc"""
        raise NotImplementedError

    def add_options(self, parser):
        """Override this method to add command-line options to the test"""
        pass

    def skip_test_if_missing_module(self):
        """Override this method to skip a test if a module is not compiled"""
        pass

    def setup_chain(self):
        """Override this method to customize blockchain setup"""
        self.log.info("Initializing test directory " + self.options.tmpdir)
        if self.setup_clean_chain:
            self._initialize_chain_clean()
        else:
            self._initialize_chain()

    def setup_network(self):
        """Override this method to customize test network topology"""
        self.setup_nodes()

        # Connect the nodes as a "chain".  This allows us
        # to split the network between nodes 1 and 2 to get
        # two halves that can work on competing chains.
        #
        # Topology looks like this:
        # node0 <-- node1 <-- node2 <-- node3
        #
        # If all nodes are in IBD (clean chain from genesis), node0 is assumed to be the source of blocks (miner). To
        # ensure block propagation, all nodes will establish outgoing connections toward node0.
        # See fPreferredDownload in net_processing.
        #
        # If further outbound connections are needed, they can be added at the beginning of the test with e.g.
        # self.connect_nodes(1, 2)
        for i in range(self.num_nodes - 1):
            self.connect_nodes(i + 1, i)
        self.sync_all()

    def setup_nodes(self):
        """Override this method to customize test node setup.

        Gridcoin Phase 1 note: the Bitcoin Core 199-block-cache assertion and
        per-node coinbase import only make sense under regtest. Until Phase 2A
        introduces CRegTestParams, this method skips both of those steps when
        the chain is not 'regtest'."""
        extra_args = [[]] * self.num_nodes
        if hasattr(self, "extra_args"):
            extra_args = self.extra_args
        self.add_nodes(self.num_nodes, extra_args)
        self.start_nodes()
        if self.chain == 'regtest' and self.is_wallet_compiled():
            self.import_deterministic_coinbase_privkeys()
        if self.chain == 'regtest' and not self.setup_clean_chain:
            for n in self.nodes:
                assert_equal(n.getblockchaininfo()["blocks"], 199)
            # To ensure that all nodes are out of IBD, the most recent block
            # must have a timestamp not too old (see IsInitialBlockDownload()).
            self.log.debug('Generate a block with current time')
            block_hash = self.nodes[0].generate(1)[0]
            block = self.nodes[0].getblock(blockhash=block_hash, verbosity=0)
            for n in self.nodes:
                n.submitblock(block)
                chain_info = n.getblockchaininfo()
                assert_equal(chain_info["blocks"], 200)
                assert_equal(chain_info["initialblockdownload"], False)

    def import_deterministic_coinbase_privkeys(self):
        for i in range(self.num_nodes):
            self.init_wallet(i)

    def init_wallet(self, i):
        wallet_name = self.default_wallet_name if self.wallet_names is None else self.wallet_names[i] if i < len(self.wallet_names) else False
        if wallet_name is not False:
            n = self.nodes[i]
            if wallet_name is not None:
                n.createwallet(wallet_name=wallet_name, load_on_startup=True)
            n.importprivkey(privkey=n.get_deterministic_priv_key().key, label='coinbase')

    def run_test(self):
        """Tests must override this method to define test logic"""
        raise NotImplementedError

    # Public helper methods. These can be accessed by the subclass test scripts.

    def add_nodes(self, num_nodes: int, extra_args=None, *, rpchost=None, binary=None, binary_cli=None, versions=None):
        """Instantiate TestNode objects.

        Should only be called once after the nodes have been specified in
        set_test_params()."""
        def get_bin_from_version(version, bin_name, bin_default):
            if not version:
                return bin_default
            return os.path.join(
                self.options.previous_releases_path,
                re.sub(
                    r'\.0$',
                    '',  # remove trailing .0 for point releases
                    'v{}.{}.{}.{}'.format(
                        (version % 100000000) // 1000000,
                        (version % 1000000) // 10000,
                        (version % 10000) // 100,
                        (version % 100) // 1,
                    ),
                ),
                'bin',
                bin_name,
            )

        if self.bind_to_localhost_only:
            extra_confs = [["bind=127.0.0.1"]] * num_nodes
        else:
            extra_confs = [[]] * num_nodes
        if extra_args is None:
            extra_args = [[]] * num_nodes
        if versions is None:
            versions = [None] * num_nodes
        if binary is None:
            binary = [get_bin_from_version(v, 'gridcoinresearchd', self.options.gridcoind) for v in versions]
        if binary_cli is None:
            binary_cli = [get_bin_from_version(v, 'gridcoin-cli', self.options.gridcoincli) for v in versions]
        assert_equal(len(extra_confs), num_nodes)
        assert_equal(len(extra_args), num_nodes)
        assert_equal(len(versions), num_nodes)
        assert_equal(len(binary), num_nodes)
        assert_equal(len(binary_cli), num_nodes)
        for i in range(num_nodes):
            test_node_i = TestNode(
                i,
                get_datadir_path(self.options.tmpdir, i),
                chain=self.chain,
                rpchost=rpchost,
                timewait=self.rpc_timeout,
                timeout_factor=self.options.timeout_factor,
                gridcoind=binary[i],
                gridcoin_cli=binary_cli[i],
                version=versions[i],
                coverage_dir=self.options.coveragedir,
                cwd=self.options.tmpdir,
                extra_conf=extra_confs[i],
                extra_args=extra_args[i],
                use_cli=self.options.usecli,
                start_perf=self.options.perf,
                use_valgrind=self.options.valgrind,
            )
            # Regression guard: every node must inherit the (already
            # timeout_factor-scaled) self.rpc_timeout. A historical flake had nodes
            # starting with the unscaled 60s default under --ci, so RPC-startup
            # timeouts fired 4x too early; assert the scaled value reaches the node.
            assert_equal(test_node_i.rpc_timeout, self.rpc_timeout)
            self.nodes.append(test_node_i)
            if not test_node_i.version_is_at_least(170000):
                # adjust conf for pre 17
                conf_file = test_node_i.gridcoinconf
                with open(conf_file, 'r', encoding='utf8') as conf:
                    conf_data = conf.read()
                with open(conf_file, 'w', encoding='utf8') as conf:
                    conf.write(conf_data.replace('[regtest]', ''))

    def start_node(self, i, *args, **kwargs):
        """Start a gridcoinresearchd"""

        node = self.nodes[i]

        node.start(*args, **kwargs)
        node.wait_for_rpc_connection()

        if self.options.coveragedir is not None:
            coverage.write_all_rpc_commands(self.options.coveragedir, node.rpc)

    def start_nodes(self, extra_args=None, *args, **kwargs):
        """Start multiple gridcoinresearchds"""

        if extra_args is None:
            extra_args = [None] * self.num_nodes
        assert_equal(len(extra_args), self.num_nodes)
        try:
            for i, node in enumerate(self.nodes):
                node.start(extra_args[i], *args, **kwargs)
            for node in self.nodes:
                node.wait_for_rpc_connection()
        except BaseException:
            # If one node failed to start, stop the others
            try:
                self.stop_nodes()
            except Exception:
                self.log.exception("stop_nodes() failed while cleaning up after a start failure")
            raise

        if self.options.coveragedir is not None:
            for node in self.nodes:
                coverage.write_all_rpc_commands(self.options.coveragedir, node.rpc)

    def stop_node(self, i, expected_stderr='', wait=0):
        """Stop a gridcoinresearchd test node"""
        self.nodes[i].stop_node(expected_stderr, wait=wait)
        self.nodes[i].wait_until_stopped()

    def stop_nodes(self, wait=0):
        """Stop multiple gridcoinresearchd test nodes.

        A failure on one node's stop RPC or wait_until_stopped() must not
        abort the loop — the remaining nodes would be left running and
        their resources would leak. Per-node try/except guards each call;
        the first error is recorded and re-raised after the sweep so
        callers still see a failure indication.
        """
        first_exc = None
        for node in self.nodes:
            try:
                # Issue RPC to stop nodes
                node.stop_node(wait=wait)
            except Exception as e:
                self.log.exception("stop_node raised for node %s: %s",
                                   getattr(node, 'index', '?'), e)
                if first_exc is None:
                    first_exc = e

        for node in self.nodes:
            try:
                # Wait for nodes to stop
                node.wait_until_stopped()
            except Exception as e:
                self.log.exception("wait_until_stopped raised for node %s: %s",
                                   getattr(node, 'index', '?'), e)
                if first_exc is None:
                    first_exc = e

        if first_exc is not None:
            raise first_exc

    def restart_node(self, i, extra_args=None):
        """Stop and start a test node"""
        self.stop_node(i)
        self.start_node(i, extra_args)

    def wait_for_node_exit(self, i, timeout):
        self.nodes[i].process.wait(timeout)

    def connect_nodes(self, a, b):
        def connect_nodes_helper(from_connection, node_num):
            ip_port = "127.0.0.1:" + str(p2p_port(node_num))

            # A "onetry" connect races the target node's P2P listener coming up:
            # if that node's daemon is still binding its port when we get here,
            # the connect is refused immediately and the daemon throws
            # RPC_CLIENT_NODE_ALREADY_ADDED (-23) with "Node connection failed"
            # (rpc/net.cpp). Under host saturation (seen intermittently on the
            # Sanitizers CI job, where the SUT builds run slow) this is a
            # transient startup race, not a real failure, so retry the onetry
            # until it is accepted. A genuinely unreachable peer still surfaces:
            # wait_until_helper raises once its timeout elapses.
            def issue_onetry():
                try:
                    from_connection.addnode(ip_port, "onetry")
                    return True
                except JSONRPCException as e:
                    if e.error['code'] == -23 and 'Node connection failed' in e.error['message']:
                        return False
                    raise
            wait_until_helper(issue_onetry)

            # Poll until the version handshake has produced a peer with a
            # negotiated protocol version. Gridcoin's getpeerinfo does not
            # expose Bitcoin Core's per-message byte counters (bytesrecv_per_msg),
            # so we cannot key on the verack byte count; requiring a non-empty
            # peer list with version != 0 avoids the vacuous-true on an empty
            # list and is sufficient before sync_blocks (which polls with its
            # own timeout).
            wait_until_helper(lambda: len(from_connection.getpeerinfo()) > 0
                              and all(peer['version'] != 0 for peer in from_connection.getpeerinfo()))

        connect_nodes_helper(self.nodes[a], b)

    def disconnect_nodes(self, a, b):
        """Disconnect every P2P link between nodes a and b and wait for both
        sides of each link the helper disconnected itself to drop it.

        Bitcoin Core's helper tags each node with -uacomment=testnode<n> and
        picks peers out of getpeerinfo by subver; this daemon does not take
        -uacomment, so the link is found from the address the dialing side
        connected to instead. connect_nodes(x, y) makes x dial
        127.0.0.1:<p2p_port(y)>, and x's getpeerinfo reports exactly that
        string as "addr". The accepting side only sees an ephemeral port, so
        the disconnect is issued from whichever side dialed. The RPC server
        takes positional params only, so nodeid is passed with an empty
        address in front of it.

        Re-dialing a node within 5 s of its last inbound accept from the same
        IP is dropped by the daemon's inbound rate limit (and scored as
        misbehaviour), so a test that disconnects and reconnects must move the
        accepting node's clock forward with setmocktime, or wait, in between.

        Completion is detected by the captured peer ids disappearing from the
        dialing sides' getpeerinfo, plus, for each accepting side, enough of
        the INBOUND peers it had before the disconnect disappearing to account
        for the links this helper disconnected itself. An accepted link cannot
        be identified by address (the acceptor sees an ephemeral port), but it
        is always inbound on the acceptor and in that snapshot unless it
        dropped before the snapshot was read, while a peer arriving during the
        wait is not -- so an arrival cannot hold the wait open, and no outbound
        peer of the acceptor can be counted by leaving. This arm is still a
        bound, not an identification: a pre-existing inbound peer of the
        acceptor leaving during the wait satisfies it early, as it did the
        connection-count bound this replaces.

        A captured link whose disconnectnode answers
        RPC_CLIENT_NODE_NOT_CONNECTED had already dropped on its dialer, and
        the wait does not count it: it may have dropped before the acceptor's
        snapshot was read, and then no departure from that snapshot can ever
        account for it. When some link answered so, the helper then polls both
        nodes' getpeerinfo at most int(20 * min(timeout_factor, 10)) times,
        0.05 s apart (20 polls at the default factor, 80 under --ci, never
        more than 200), until each acceptor has lost as many snapshot peers as
        links it accepted, so that an acceptor that still lists such a link
        gets time to drop it. That loop stops at the first poll that sees the
        full count. When the link was never in the acceptor's snapshot, the
        full count is reached only if an inbound peer in that snapshot that is
        not one of these links has left as well, before the loop or during it;
        otherwise the loop spends its whole bound. It has no timeout of its
        own: when its bound runs out it returns without raising (unlike
        wait_until_helper, which raises AssertionError) and logs nothing. An
        error from one of its getpeerinfo calls reaches the caller, an RPC
        timeout (JSONRPCException -344) included.

        Two residuals remain. If the acceptor dropped a link before its
        snapshot was read while the dialer still listed it at the disconnect,
        the link is counted, and the wait times out unless an unrelated
        inbound peer in that snapshot leaves. If the dialer dropped a link
        while the acceptor still lists it, and the acceptor needs longer than
        the loop's bound to erase the peer, the helper returns while the
        acceptor still counts it. That is rare: the dialer's socket thread
        erases the peer and closes its socket in the same "Disconnect flagged
        nodes" block, so the acceptor normally reads the close on its next
        pass and erases the peer on the pass after. A test that reads the
        acceptor's connection count or peer list straight after this helper
        would see such a peer.

        Do not use this helper to tear down links that the mock clock has just
        doomed. Once a node's mock clock runs more than TIMEOUT_INTERVAL (20
        minutes) past a link's last message sent or received, that node drops
        the link by itself. One setmocktime jump does this, and so do several
        shorter ones with nothing crossing the link. If the acceptor drops it
        first, that is the first residual above. Wait for
        getconnectioncount() == 0 on both nodes instead.
        """
        def dialed_peer_ids(node, target_num):
            target = "127.0.0.1:" + str(p2p_port(target_num))
            return [peer['id'] for peer in node.getpeerinfo() if peer['addr'] == target]

        node_a, node_b = self.nodes[a], self.nodes[b]
        ids_a = dialed_peer_ids(node_a, b)
        ids_b = dialed_peer_ids(node_b, a)
        links = len(ids_a) + len(ids_b)
        if links == 0:
            self.log.warning("disconnect_nodes: {} and {} were not connected".format(a, b))
            return

        # Every INBOUND peer each side has now. A link the other side dialed is
        # inbound here, so the accepted links are among these unless a link
        # dropped between the id reads above and this snapshot (see
        # links_gone), and an outbound peer of this side leaving can never
        # stand in for one. Peer ids come from a per-node counter that is never
        # reused, so an arrival after this point can never be mistaken for one
        # of these either.
        before_in_a = {p['id'] for p in node_a.getpeerinfo() if p['inbound']}
        before_in_b = {p['id'] for p in node_b.getpeerinfo() if p['inbound']}

        # The links each dialing side disconnected itself. A captured id whose
        # disconnect answers RPC_CLIENT_NODE_NOT_CONNECTED is no longer in its
        # dialer's peer list: the link had already dropped, possibly before the
        # acceptor's snapshot above was read, so it is left out of held_a or
        # held_b and the wait below does not count it.
        held_a, held_b = [], []
        for node, ids, held in ((node_a, ids_a, held_a), (node_b, ids_b, held_b)):
            for peer_id in ids:
                try:
                    node.disconnectnode("", peer_id)
                except JSONRPCException as e:
                    if e.error['code'] != -29:  # RPC_CLIENT_NODE_NOT_CONNECTED
                        raise
                else:
                    held.append(peer_id)

        def gone_counts():
            live_a = {p['id'] for p in node_a.getpeerinfo()}
            live_b = {p['id'] for p in node_b.getpeerinfo()}
            dialers_clear = not ((set(ids_a) & live_a) or (set(ids_b) & live_b))
            return dialers_clear, len(before_in_a - live_a), len(before_in_b - live_b)

        # Two-part completion check. The dialing side of each link is waited on
        # by peer id. The ACCEPTING side of a dialed link cannot be identified
        # by address (it sees an ephemeral source port), so that side is
        # waited on by elimination: at least as many of its pre-disconnect
        # INBOUND peers must have gone as links this helper disconnected itself
        # (a captured link whose disconnectnode answered -29 had already
        # dropped, and is not counted). A connection-count bound would be held
        # open by any peer arriving during the wait, and an all-peers snapshot
        # could be satisfied by an unrelated outbound peer leaving; an
        # inbound-id snapshot is neither.
        def links_gone():
            dialers_clear, gone_a, gone_b = gone_counts()
            return dialers_clear and gone_a >= len(held_b) and gone_b >= len(held_a)

        wait_until_helper(links_gone, timeout=5,
                          timeout_factor=self.options.timeout_factor)

        # Settle loop. A link that answered -29 may still be listed by its
        # acceptor, whose socket thread reads the close on one pass and erases
        # the peer on the pass after. Give it a bounded number of polls to
        # reach the full count: at most int(20 * min(timeout_factor, 10)),
        # 0.05 s apart.
        # The cap keeps --timeout-factor 0 (taken as 99999) from polling for a
        # day. When the link was never in the acceptor's snapshot, the full
        # count holds only if another inbound peer in that snapshot leaves;
        # otherwise the loop spends its whole bound. When its bound runs out
        # it returns without raising and logs nothing. There is no try here,
        # so an error from a getpeerinfo call reaches the caller, an RPC
        # timeout included.
        if len(held_a) < len(ids_a) or len(held_b) < len(ids_b):
            for _ in range(int(20 * min(self.options.timeout_factor, 10))):
                _, gone_a, gone_b = gone_counts()
                if gone_a >= len(ids_b) and gone_b >= len(ids_a):
                    break
                time.sleep(0.05)

    def split_network(self):
        """
        Split the network of four nodes into nodes 0/1 and 2/3.
        """
        self.disconnect_nodes(1, 2)
        self.sync_all(self.nodes[:2])
        self.sync_all(self.nodes[2:])

    def join_network(self):
        """
        Join the (previously split) network halves together.
        """
        self.connect_nodes(1, 2)
        self.sync_all()

    def sync_blocks(self, nodes=None, wait=1, timeout=60):
        """
        Wait until everybody has the same tip.
        sync_blocks needs to be called with an rpc_connections set that has least
        one node already synced to the latest, stable tip, otherwise there's a
        chance it might return before all nodes are stably synced.
        """
        rpc_connections = nodes or self.nodes
        timeout = int(timeout * self.options.timeout_factor)
        stop_time = time.time() + timeout
        while time.time() <= stop_time:
            best_hash = [x.getbestblockhash() for x in rpc_connections]
            if best_hash.count(best_hash[0]) == len(rpc_connections):
                # Everyone agrees on the tip; also bring every node's clock up
                # to it, so nodes that merely synced the blocks do not stamp
                # their next transactions behind the chain (issue #3165).
                self.sync_clocks(rpc_connections)
                return
            # Check that each peer has at least one connection
            assert (all([len(x.getpeerinfo()) for x in rpc_connections]))
            time.sleep(wait)
        raise AssertionError("Block sync timed out after {}s:{}".format(
            timeout,
            "".join("\n  {!r}".format(b) for b in best_hash),
        ))

    def sync_mempools(self, nodes=None, wait=1, timeout=60, flush_scheduler=True):
        """
        Wait until everybody has the same transactions in their memory
        pools
        """
        rpc_connections = nodes or self.nodes
        timeout = int(timeout * self.options.timeout_factor)
        stop_time = time.time() + timeout
        while time.time() <= stop_time:
            pool = [set(r.getrawmempool()) for r in rpc_connections]
            if pool.count(pool[0]) == len(rpc_connections):
                if flush_scheduler:
                    for r in rpc_connections:
                        r.syncwithvalidationinterfacequeue()
                return
            # Check that each peer has at least one connection
            assert (all([len(x.getpeerinfo()) for x in rpc_connections]))
            time.sleep(wait)
        raise AssertionError("Mempool sync timed out after {}s:{}".format(
            timeout,
            "".join("\n  {!r}".format(m) for m in pool),
        ))

    def sync_all(self, nodes=None):
        self.sync_blocks(nodes)
        self.sync_mempools(nodes)

    def wait_until(self, test_function, timeout=60):
        return wait_until_helper(test_function, timeout=timeout, timeout_factor=self.options.timeout_factor)

    def sync_clocks(self, nodes=None):
        """Advance every node's mock clock to its own chain tip's time.

        Forward-only: a no-op for a node whose clock is not behind its tip,
        and skipped for nodes that opted out via setmocktime(0). PR #3161's
        generatetoaddress shadow keeps the MINING node's adjusted time in step
        with the blocks it produces, but a node that merely syncs those blocks
        over P2P keeps a lagging clock and stamps its next transactions behind
        the chain, tripping the coinstake input-timestamp consensus rule
        ("transaction timestamp earlier than input transaction") as an
        intermittent -22 send failure (issue #3165). Called automatically from
        sync_blocks once tips agree; also callable standalone — e.g. after
        restart_node, which resets the daemon's mock clock while the tip may
        still sit ahead of real time.

        Nodes still at genesis are skipped: the genesis timestamp is in the
        distant past (nothing to advance to), and getblock crashes the daemon
        on the genesis block (blockToJSON; pre-existing bug, reported
        separately)."""
        for node in (nodes or self.nodes):
            if node.getblockcount() == 0:
                continue
            node.advance_mocktime_to(node.getblock(node.getbestblockhash())['time'])

    def advance_to_next_stake_slot(self, nodes=None):
        """Advance every node's mock clock to the next 16-second coinstake slot
        boundary and return that timestamp.

        The miner excludes mempool transactions with nTime > block.nTime and
        stamps blocks on STAKE_TIMESTAMP_MASK slot boundaries, so a transaction
        sent mid-slot is only guaranteed into the next mined block once the
        clock has crossed the next boundary. This replaces the old wall-clock
        wait (time.sleep(16 - now % 16 + 1)), which stops working the moment
        mock time engages. Every pending transaction was stamped <= now <
        target, the target is itself slot-aligned, and the target is ahead of
        every tip, so the next mined block — at the target slot or a later
        miner retry slot — includes the pending transactions.

        Lockstep assumption: a node that opted out via setmocktime(0) cannot
        be advanced and is skipped with a warning; a block stamped more than
        128 seconds past such a node's real clock would be rejected there."""
        nodes = nodes or self.nodes
        slot = STAKE_TIMESTAMP_MASK + 1
        # Nodes at genesis contribute only their clock: the genesis timestamp
        # is far in the past, and getblock crashes the daemon on the genesis
        # block (blockToJSON; pre-existing bug, reported separately).
        now = max(max(node.mock_now(),
                      node.getblock(node.getbestblockhash())['time']
                      if node.getblockcount() else 0)
                  for node in nodes)
        target = (now // slot + 1) * slot
        for node in nodes:
            if node._mocktime_off:
                self.log.warning("advance_to_next_stake_slot: node%d opted out "
                                 "of mock time; not advanced", node.index)
                continue
            node.advance_mocktime_to(target)
        return target

    def add_p2p_connection_spaced(self, node, peer, spacing=6):
        """add_p2p_connection with the daemon's inbound rate limit respected:
        at most one inbound connection per 5 seconds per IP (net.cpp
        AcceptConnection), and every scripted peer is 127.0.0.1. The limit
        compares integer-second deltas of GetAdjustedTime() — mock-affected —
        so the spacing is applied to the mock clocks (of ALL nodes, keeping
        lockstep); spacing must be >= 6 because advancing exactly 5 can land
        two connects in the same second boundary (delta 4) and get the second
        one dropped and misbehavior-scored.

        The peer's version handshake is stamped from the node's own clock:
        the daemon disconnects a peer whose version.nTime is more than 480
        seconds from its adjusted time, and the mock clock legitimately runs
        ahead of the real clock the default stamp uses.

        Fallback when the target node opted out via setmocktime(0): sleep on
        the REAL clock — but long enough for real time to clear the highest
        mock time ever pinned (the daemon's rate-limit map may hold an accept
        timestamp from when the clock ran ahead), not just `spacing` seconds."""
        # Enforce the >= 6 constraint the docstring relies on: a smaller spacing
        # can leave two connects in the same integer-second boundary (delta 4),
        # tripping the daemon's inbound rate limit and reintroducing the exact
        # intermittent connect-drop this helper exists to prevent.
        assert spacing >= 6, "add_p2p_connection_spaced spacing must be >= 6 (daemon 5s inbound rate limit)"
        if node._mocktime_off:
            time.sleep(max(spacing, node._mocktime_high + spacing - int(time.time())))
        else:
            target = max(n.mock_now() for n in self.nodes) + spacing
            for n in self.nodes:
                n.advance_mocktime_to(target)
        peer.version_time = node.mock_now()
        return node.add_p2p_connection(peer)

    def newest_coinstake_utxo(self, node, fee=Decimal("1.0")):
        """Return (utxo, spend_amount) for the most-recently-staked output.

        Several tests independently did:

            u = min(node.listunspent(0), key=lambda x: x["confirmations"])
            amount = u["amount"] - 1

        The output with the fewest confirmations is a coinstake, which is
        tx-indexed -- never the height-0 premine coinbase, which the wallet
        refuses to spend. None of those call sites checked that `amount` stayed
        positive.

        It is positive today only because sidestaking is off by default. Stake
        splitting cannot drive it negative: MIN_STAKE_SPLIT_VALUE_GRC
        (src/amount.h) is a hard 800 GRC clamp applied with max() in
        src/miner.cpp, so every split output is at least 800 GRC. Sidestake
        outputs have no such floor -- src/miner.cpp computes `allocation *
        nReward` with no clamp, and the regtest constant block reward is 10 GRC
        (src/chainparams.cpp) -- so `-enablesidestaking=1 -sidestake=<addr>,5`
        puts a 0.5 GRC output at the same confirmation depth and `amount - fee`
        goes negative.

        Assert rather than silently build a negative-value transaction.
        """
        utxo = min(node.listunspent(0), key=lambda u: u["confirmations"])
        amount = utxo["amount"] - fee
        assert amount > 0, (
            f"newest coinstake output {utxo['txid']}:{utxo['vout']} holds "
            f"{utxo['amount']} GRC, which cannot cover a {fee} GRC fee. "
            f"If this node runs with -enablesidestaking, a sidestake output "
            f"shares the coinstake's confirmation count and has no minimum size."
        )
        return utxo, amount

    def grow_utxo_universe(self, funder, count=48, *, agree_with=None, confirm_on=None):
        """Fan one mature premine UTXO on `funder` into `count` ordinary,
        consensus-agreed outputs so a test's mature-UTXO funding scan never runs
        dry.

        Regtest starts with only a handful of large premine outputs, and a
        node's own PoS staking churns them, so on slow / concurrent CI the pool
        of usable mature outputs can momentarily empty and a funding helper that
        indexes ``listunspent(...)[0]`` (or gates on it) fails. Fanning one UTXO
        into many small outputs removes the scarcity; abundance -- not
        pristineness -- is what makes it robust.

        The outputs are ordinary (non-coinstake), spendable at 1 confirmation, so
        a single confirming block suffices (mining more would over-mine the
        shared premine pool -> "CreateCoinStake: no stake found"). The split is a
        *raw* transaction so that it depends on no wallet-level send policy at
        all; three of this helper's five callers never passed -devbuild=override
        even when the cripple still applied on regtest.

        Args:
          funder: node whose premine UTXO is fanned out; the outputs go to
            `funder`'s own addresses (only it holds their keys).
          count: number of output slots to create.
          agree_with: optional second node. When given, the chosen source must be
            unspent in BOTH nodes' consensus view (testmempoolaccept) and the
            nodes are synced around the split. Omit for single-node tests.
          confirm_on: node that mines the single confirming block; defaults to
            `funder`. Pass the OTHER node when `funder` itself mines the test's
            funding-confirmation blocks, so the split confirmation does not eat
            `funder`'s stake budget -- the split is confirmed on whichever node
            does NOT mine the funding confirmations, spreading the staking load.
        """
        confirm_on = confirm_on or funder
        assert count > 0, "universe count must be positive"
        if agree_with is not None:
            self.sync_blocks()

        # Lockstep removes the clock-skew failure modes but not the supply
        # one: kernel selection is random per run, so the staker can have
        # churned every mature output right when we scan (empty scan), and the
        # confirm block's own coinstake can race the very source the split
        # spends. Both are absorbed by a bounded retry; final failure keeps
        # the original diagnostic (plus the last miner error, if any).
        tried = set()
        last_error = None
        for _ in range(3):
            # Pick a mature source UTXO unspent in every consensus view.
            src = None
            for cand in funder.listunspent(11):
                if (cand["txid"], cand["vout"]) in tried:
                    continue
                # Amount math stays in Decimal end to end (authproxy parses
                # amounts as Decimal), exact at 1e-8 (satoshi) granularity, and
                # is handed straight to createrawtransaction: a Decimal
                # serializes to a JSON string, which AmountFromValue now parses
                # exactly to the satoshi (issue #3148). No float() round-trip,
                # so no double-rounding.
                amount = cand["amount"] - Decimal("1.0")  # ~1 GRC fee
                if amount <= 0:
                    continue
                probe = funder.signrawtransactionwithwallet(
                    funder.createrawtransaction(
                        [{"txid": cand["txid"], "vout": cand["vout"]}],
                        {funder.getnewaddress(): amount}))
                if not probe.get("complete"):
                    continue
                if not funder.testmempoolaccept([probe["hex"]])[0]["allowed"]:
                    continue
                if agree_with is not None and not agree_with.testmempoolaccept([probe["hex"]])[0]["allowed"]:
                    continue
                src = cand
                break

            if src is None:
                # Supply starved: mine one block on funder to mature another
                # coinstake into listunspent(11) range, then rescan. The refill
                # mine can itself fail while starved ("CreateCoinStake: no
                # stake found") — treat that as a failed attempt, not a crash.
                try:
                    self.advance_to_next_stake_slot()
                    funder.generatetoaddress(1, funder.getnewaddress())
                    if agree_with is not None:
                        self.sync_blocks()
                except JSONRPCException as e:
                    last_error = e
                continue
            tried.add((src["txid"], src["vout"]))

            # ROUND_DOWN to the satoshi so count * per_out never exceeds the
            # input (rounding up could make the outputs sum > the source,
            # invalidating the tx). Decimal at 1e-8 is the exact int64_t
            # CAmount in GRC units.
            per_out = ((src["amount"] - Decimal("1.0")) / count).quantize(
                Decimal("0.00000001"), rounding=ROUND_DOWN)  # ~1 GRC total fee
            assert per_out > 0, "source UTXO too small to fan out into `count` outputs"
            outputs = {funder.getnewaddress(): per_out for _ in range(count)}
            signed = funder.signrawtransactionwithwallet(
                funder.createrawtransaction(
                    [{"txid": src["txid"], "vout": src["vout"]}], outputs))
            assert signed.get("complete"), "failed to sign the universe split transaction"
            split_txid = funder.sendrawtransaction(signed["hex"])

            # Confirm in a single block. If confirming on a different node,
            # wait for the split tx to propagate there first. Advance to the
            # next 16-second STAKE_TIMESTAMP_MASK slot either way: the miner
            # excludes txs with nTime > block.nTime, so mining too early would
            # leave the split out.
            if confirm_on is not funder:
                self.wait_until(lambda: split_txid in confirm_on.getrawmempool())
            self.advance_to_next_stake_slot()
            try:
                confirm_on.generatetoaddress(1, confirm_on.getnewaddress())
            except JSONRPCException as e:
                # The confirm block's coinstake can pick the very UTXO the
                # pending split spends (the wallet does not track raw spends):
                # the block then double-spends its own transaction and is
                # rejected — "ConnectInputs(): prev tx already used" — which
                # surfaces here as an RPC error after the miner's retries.
                # Retry with a different source.
                last_error = e
                continue
            if agree_with is not None:
                self.sync_blocks()

            # The coinstake race can also confirm quietly AGAINST the split
            # (the split simply vanishes as a double-spend loser), so declare
            # success only once the split itself is buried.
            try:
                if funder.getrawtransaction(split_txid, True).get("confirmations", 0) >= 1:
                    return
            except JSONRPCException:
                pass
        raise AssertionError(
            "no spendable consensus-unspent UTXO to seed the universe"
            + (" (last mining error: %s)" % (last_error,) if last_error else ""))

    def fan_largest_outputs(self, node, sources, count):
        """Fan `node`'s `sources` largest outputs into `count` equal outputs to
        new addresses, confirmed in one block; return the per-output amount.

        A coinstake spends one output, so at least `count` - B of the new
        outputs survive any B later blocks however the kernels fall. Unlike
        grow_utxo_universe, which needs a source 11 blocks deep -- one a node
        whose coinstakes keep restaking its few large outputs may not have --
        this takes its sources at one confirmation, which regtest allows (it
        skips coinbase and coinstake maturity).

        The clock first moves to the next stake slot, past the tip, so the
        fan's time is not earlier than any input's (a coinstake input carries
        its block's time) and the block mined at that slot takes the fan. The
        wallet marks the fan's inputs spent once it is pooled, so that block's
        coinstake cannot take one of them.

        Args:
          node: node whose outputs are fanned; the new outputs are its own.
          sources: number of largest outputs spent.
          count: number of equal outputs created.
        """
        largest = sorted(node.listunspent(1), key=lambda u: u["amount"], reverse=True)[:sources]
        assert_equal(len(largest), sources)
        self.advance_to_next_stake_slot()
        # ROUND_DOWN to the satoshi so the outputs never exceed the inputs; ~1 GRC total fee.
        per_out = ((sum(u["amount"] for u in largest) - Decimal("1.0")) / count).quantize(
            Decimal("0.00000001"), rounding=ROUND_DOWN)
        signed = node.signrawtransactionwithwallet(node.createrawtransaction(
            [{"txid": u["txid"], "vout": u["vout"]} for u in largest],
            {node.getnewaddress(): per_out for _ in range(count)}))
        assert signed.get("complete"), "failed to sign the fan transaction"
        txid = node.sendrawtransaction(signed["hex"])
        node.generatetoaddress(1, node.getnewaddress())
        assert_equal(node.gettransaction(txid)["confirmations"], 1)
        return per_out

    # Private helper methods. These should not be accessed by the subclass test scripts.

    def _start_logging(self):
        # Add logger and logging handlers
        self.log = logging.getLogger('TestFramework')
        self.log.setLevel(logging.DEBUG)
        # Create file handler to log all messages
        fh = logging.FileHandler(self.options.tmpdir + '/test_framework.log', encoding='utf-8')
        fh.setLevel(logging.DEBUG)
        # Create console handler to log messages to stderr. By default this logs only error messages, but can be configured with --loglevel.
        ch = logging.StreamHandler(sys.stdout)
        # User can provide log level as a number or string (eg DEBUG). loglevel was caught as a string, so try to convert it to an int
        ll = int(self.options.loglevel) if self.options.loglevel.isdigit() else self.options.loglevel.upper()
        ch.setLevel(ll)
        # Format logs the same as gridcoinresearchd's debug.log with microprecision (so log files can be concatenated and sorted)
        formatter = logging.Formatter(fmt='%(asctime)s.%(msecs)03d000Z %(name)s (%(levelname)s): %(message)s', datefmt='%Y-%m-%dT%H:%M:%S')
        formatter.converter = time.gmtime
        fh.setFormatter(formatter)
        ch.setFormatter(formatter)
        # add the handlers to the logger
        self.log.addHandler(fh)
        self.log.addHandler(ch)

        if self.options.trace_rpc:
            rpc_logger = logging.getLogger("GridcoinRPC")
            rpc_logger.setLevel(logging.DEBUG)
            rpc_handler = logging.StreamHandler(sys.stdout)
            rpc_handler.setLevel(logging.DEBUG)
            rpc_logger.addHandler(rpc_handler)

    def _initialize_chain(self):
        """Initialize a pre-mined blockchain for use by the test.

        Create a cache of a 199-block-long chain
        Afterward, create num_nodes copies from the cache."""

        CACHE_NODE_ID = 0  # Use node 0 to create the cache for all other nodes
        cache_node_dir = get_datadir_path(self.options.cachedir, CACHE_NODE_ID)
        assert self.num_nodes <= MAX_NODES

        if not os.path.isdir(cache_node_dir):
            self.log.debug("Creating cache directory {}".format(cache_node_dir))

            initialize_datadir(self.options.cachedir, CACHE_NODE_ID, self.chain)
            self.nodes.append(
                TestNode(
                    CACHE_NODE_ID,
                    cache_node_dir,
                    chain=self.chain,
                    extra_conf=["bind=127.0.0.1"],
                    extra_args=['-disablewallet'],
                    rpchost=None,
                    timewait=self.rpc_timeout,
                    timeout_factor=self.options.timeout_factor,
                    gridcoind=self.options.gridcoind,
                    gridcoin_cli=self.options.gridcoincli,
                    coverage_dir=None,
                    cwd=self.options.tmpdir,
                ))
            self.start_node(CACHE_NODE_ID)
            cache_node = self.nodes[CACHE_NODE_ID]

            # Wait for RPC connections to be ready
            cache_node.wait_for_rpc_connection()

            # Set a time in the past, so that blocks don't end up in the future
            cache_node.setmocktime(cache_node.getblockheader(cache_node.getbestblockhash())['time'])

            # Create a 199-block-long chain; each of the 4 first nodes
            # gets 25 mature blocks and 25 immature.
            # The 4th node gets only 24 immature blocks so that the very last
            # block in the cache does not age too much (have an old tip age).
            # This is needed so that we are out of IBD when the test starts,
            # see the tip age check in IsInitialBlockDownload().
            for i in range(8):
                cache_node.generatetoaddress(
                    nblocks=25 if i != 7 else 24,
                    address=TestNode.PRIV_KEYS[i % 4].address,
                )

            assert_equal(cache_node.getblockchaininfo()["blocks"], 199)

            # Shut it down, and clean up cache directories:
            self.stop_nodes()
            self.nodes = []

            def cache_path(*paths):
                return os.path.join(cache_node_dir, chain_subdir(self.chain), *paths)

            os.rmdir(cache_path('wallets'))  # Remove empty wallets dir
            for entry in os.listdir(cache_path()):
                if entry not in ['chainstate', 'blocks']:  # Only keep chainstate and blocks folder
                    os.remove(cache_path(entry))

        for i in range(self.num_nodes):
            self.log.debug("Copy cache directory {} to node {}".format(cache_node_dir, i))
            to_dir = get_datadir_path(self.options.tmpdir, i)
            shutil.copytree(cache_node_dir, to_dir)
            initialize_datadir(self.options.tmpdir, i, self.chain)  # Overwrite port/rpcport in gridcoinresearch.conf

    def _initialize_chain_clean(self):
        """Initialize empty blockchain for use by the test.

        Create an empty blockchain and num_nodes wallets.
        Useful if a test case wants complete control over initialization."""
        for i in range(self.num_nodes):
            initialize_datadir(self.options.tmpdir, i, self.chain)

    def skip_if_no_py3_zmq(self):
        """Attempt to import the zmq package and skip the test if the import fails."""
        try:
            import zmq  # noqa
        except ImportError:
            raise SkipTest("python3-zmq module not available.")

    def skip_if_no_gridcoinresearchd_zmq(self):
        """Skip the running test if gridcoinresearchd has not been compiled with zmq support."""
        if not self.is_zmq_compiled():
            raise SkipTest("gridcoinresearchd has not been built with zmq enabled.")

    def skip_if_no_wallet(self):
        """Skip the running test if wallet has not been compiled."""
        if not self.is_wallet_compiled():
            raise SkipTest("wallet has not been compiled.")

    def skip_if_no_cli(self):
        """Skip the running test if gridcoin-cli has not been compiled."""
        if not self.is_cli_compiled():
            raise SkipTest("gridcoin-cli has not been compiled.")

    def skip_if_no_previous_releases(self):
        """Skip the running test if previous releases are not available."""
        if not self.has_previous_releases():
            raise SkipTest("previous releases not available or disabled")

    def has_previous_releases(self):
        """Checks whether previous releases are present and enabled."""
        if not os.path.isdir(self.options.previous_releases_path):
            if self.options.prev_releases:
                raise AssertionError("Force test of previous releases but releases missing: {}".format(
                    self.options.previous_releases_path))
        return self.options.prev_releases

    def is_cli_compiled(self):
        """Checks whether gridcoin-cli was compiled."""
        return self.config["components"].getboolean("ENABLE_CLI")

    def is_wallet_compiled(self):
        """Checks whether the wallet module was compiled."""
        return self.config["components"].getboolean("ENABLE_WALLET")

    def is_zmq_compiled(self):
        """Checks whether the zmq module was compiled."""
        return self.config["components"].getboolean("ENABLE_ZMQ")


class TestGridcoinTestFramework(unittest.TestCase):
    """Regression tests for GridcoinTestFramework.shutdown() stop_nodes() handling."""

    def _make_framework(self, tmpdir, nodes, success=TestStatus.PASSED):
        fw = GridcoinTestFramework.__new__(GridcoinTestFramework)
        fw.options = argparse.Namespace(
            pdbonfailure=False,
            noshutdown=False,
            nocleanup=False,
            perf=False,
            tmpdir=tmpdir,
        )
        logger = logging.getLogger("TestFramework.unit.{}".format(id(fw)))
        logger.setLevel(logging.DEBUG)
        logger.propagate = False
        fw.log = logger
        fw.network_thread = None
        fw.nodes = list(nodes)
        fw.config = {"environment": {"PACKAGE_BUGREPORT": "https://example.invalid"}}
        fw.success = success
        return fw

    def _make_node(self, tmpdir, index, stop_error=None, wait_error=None):
        node = mock.Mock()
        node.index = index
        node.debug_log_path = os.path.join(tmpdir, "node{}.log".format(index))
        if stop_error is not None:
            node.stop_node.side_effect = stop_error
        if wait_error is not None:
            node.wait_until_stopped.side_effect = wait_error
        return node

    def _assert_shutdown_reports_stop_failure(self, stop_error=None, wait_error=None):
        with tempfile.TemporaryDirectory() as tmpdir:
            node = self._make_node(tmpdir, 0, stop_error=stop_error, wait_error=wait_error)
            fw = self._make_framework(tmpdir, [node])
            with mock.patch.object(fw, "_check_lock_order_reports", wraps=fw._check_lock_order_reports) as check_lock_order:
                with self.assertLogs(fw.log, level="ERROR") as logs:
                    exit_code = fw.shutdown()

            self.assertEqual(exit_code, TEST_EXIT_FAILED)
            self.assertEqual(fw.success, TestStatus.FAILED)
            check_lock_order.assert_called_once_with()
            node.stop_node.assert_called_once_with(wait=0)
            node.wait_until_stopped.assert_called_once_with()
            log_text = "\n".join(logs.output)
            self.assertIn("stop_nodes() failed during shutdown", log_text)
            self.assertIn("Test failed. Test logging available at", log_text)
            self.assertEqual(fw.nodes, [])
            self.assertTrue(os.path.isdir(tmpdir))

    def test_shutdown_catches_stop_node_exception(self):
        self._assert_shutdown_reports_stop_failure(
            stop_error=ConnectionError("no RPC connection"),
        )

    def test_shutdown_catches_wait_until_stopped_exception(self):
        self._assert_shutdown_reports_stop_failure(
            wait_error=AssertionError("Node returned non-zero exit code (1) when stopping"),
        )


class TestFrameworkDisconnectNodes(unittest.TestCase):
    """Which links disconnect_nodes waits for, against two scripted nodes.

    Each case calls GridcoinTestFramework.disconnect_nodes on a stub holding
    two fake nodes, a logger and a timeout factor. time.sleep and time.time
    run on a fake clock that only the patched sleep advances, so a wait makes
    exactly timeout / 0.05 polls and a timeout comes back at once. The helper
    reads node_a and node_b (the dialed ids), then node_a and node_b again
    (the inbound snapshots), disconnects, and then polls node_a and node_b in
    turn: first in links_gone, then in the settle loop.
    """

    # The address an acceptor reports for an inbound peer: an ephemeral port.
    EPHEMERAL = "127.0.0.1:54321"

    class FakeNode:
        """A node whose getpeerinfo follows a script of peer lists.

        Call n returns script[n - 1], and every call after the script ends
        returns its last entry. disconnectnode raises disconnect_error, when
        one is given, for every id; otherwise it raises
        RPC_CLIENT_NODE_NOT_CONNECTED for an id the last response did not
        list, and after a successful one the id is left out of every later
        response, unless the node keeps disconnected ids listed: then the id
        stays listed for keep_listed further getpeerinfo calls, or for every
        call when keep_listed is FOREVER. A node given raise_on, a pair of a
        call number and an exception, raises that exception on that
        getpeerinfo call, which still counts as a call. The node records its
        call count, each disconnect's outcome, and the ids of its second
        response (the helper's snapshot read, every peer, inbound or not) and
        of its last one.
        """

        FOREVER = float("inf")

        def __init__(self, script, disconnect_error=None, keep_listed=0, raise_on=None):
            self.script = script
            self.disconnect_error = disconnect_error
            self.keep_listed = keep_listed
            self.raise_on = raise_on
            self.calls = 0
            # Each disconnected id, with the call count at its disconnect.
            self.removed = {}
            self.disconnects = []
            self.snapshot = None
            self.last = None

        def listed(self, peer_id):
            return peer_id not in self.removed or self.calls - self.removed[peer_id] <= self.keep_listed

        def getpeerinfo(self):
            self.calls += 1
            if self.raise_on is not None and self.calls == self.raise_on[0]:
                raise self.raise_on[1]
            peers = [p for p in self.script[min(self.calls, len(self.script)) - 1]
                     if self.listed(p['id'])]
            self.last = [p['id'] for p in peers]
            if self.calls == 2:
                self.snapshot = self.last
            return peers

        def disconnectnode(self, address, peer_id):
            if self.disconnect_error is not None:
                self.disconnects.append((peer_id, self.disconnect_error['code']))
                raise JSONRPCException(self.disconnect_error)
            if peer_id not in self.last:
                self.disconnects.append((peer_id, -29))
                raise JSONRPCException({'code': -29, 'message': 'Node not found in connected nodes'})
            self.removed[peer_id] = self.calls
            self.disconnects.append((peer_id, 'ok'))

    def setUp(self):
        self.clock_us = 0

        def fake_sleep(seconds):
            self.clock_us += round(seconds * 1000000)

        def fake_time():
            return self.clock_us / 1000000

        for name, fake in (("sleep", fake_sleep), ("time", fake_time)):
            patcher = mock.patch.object(time, name, fake)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.addCleanup(setattr, PortSeed, "n", PortSeed.n)
        PortSeed.n = 1

    def dialed(self, peer_id, target_num):
        """A peer the node dialed: listed under the target's listen address."""
        return {'id': peer_id, 'addr': "127.0.0.1:" + str(p2p_port(target_num)), 'inbound': False}

    def accepted(self, peer_id):
        """A peer the node accepted."""
        return {'id': peer_id, 'addr': self.EPHEMERAL, 'inbound': True}

    def disconnect(self, node_a, node_b, factor):
        """Run disconnect_nodes(0, 1) on the two fakes at the given timeout
        factor. Returns the (node_a, node_b) call counts at each return of the
        helper's wait_until_helper."""
        self.clock_us = 0
        stub = argparse.Namespace(nodes=[node_a, node_b],
                                  log=logging.getLogger("TestFramework.unit"),
                                  options=argparse.Namespace(timeout_factor=factor))
        real_wait = wait_until_helper
        wait_ends = []

        def recorded_wait(*args, **kwargs):
            real_wait(*args, **kwargs)
            wait_ends.append((node_a.calls, node_b.calls))

        with mock.patch(__name__ + ".wait_until_helper", side_effect=recorded_wait):
            GridcoinTestFramework.disconnect_nodes(stub, 0, 1)
        return wait_ends

    def assert_times_out(self, node_a, node_b):
        with self.assertLogs("TestFramework.utils", level="ERROR"):
            with self.assertRaises(AssertionError):
                self.disconnect(node_a, node_b, 0.02)

    def test_held_link_waits_for_the_acceptor(self):
        # Node a dials node b (a's peer 7, b's inbound peer 3), and the
        # disconnect succeeds.
        with self.subTest("the acceptor drops the link"):
            node_a = self.FakeNode([[self.dialed(7, 1)]])
            # Gone on node_b's 5th call, its 3rd inside links_gone.
            node_b = self.FakeNode([[self.accepted(3)]] * 4 + [[]])
            wait_ends = self.disconnect(node_a, node_b, 1.0)
            self.assertGreaterEqual(wait_ends[0][1], 2 + 3)
            # The id read, the snapshot and three links_gone polls, each: no
            # disconnect answered -29, so the settle loop makes no poll.
            self.assertEqual((node_a.calls, node_b.calls), (2 + 3, 2 + 3))
        with self.subTest("the acceptor never drops the link"):
            node_a = self.FakeNode([[self.dialed(7, 1)]])
            node_b = self.FakeNode([[self.accepted(3)]])
            self.assert_times_out(node_a, node_b)
            self.assertNotIn(7, node_a.last)

    def test_link_that_dropped_before_its_disconnect_is_not_waited_for(self):
        # Node a dials node b; the link leaves both nodes after node_a's 1st
        # call and before node_b's 2nd (its inbound snapshot).
        node_a = self.FakeNode([[self.dialed(7, 1)], []])
        node_b = self.FakeNode([[self.accepted(3)], []])
        # Logger.error itself is patched, so an error() call on any logger is
        # seen: wait_until_helper's and the helper's own.
        with mock.patch.object(logging.Logger, "error") as err:
            self.disconnect(node_a, node_b, 1.0)
        self.assertNotIn(3, node_b.snapshot)
        self.assertEqual(node_a.disconnects, [(7, -29)])
        err.assert_not_called()

    def test_link_the_other_side_dialed_that_dropped_is_not_waited_for(self):
        # The mirror: node b dials node a (b's peer 8, a's inbound peer 4); the
        # link leaves both nodes after node_b's 1st call and before node_a's
        # 2nd (its inbound snapshot).
        node_a = self.FakeNode([[self.accepted(4)], []])
        node_b = self.FakeNode([[self.dialed(8, 0)], []])
        with mock.patch.object(logging.Logger, "error") as err:
            self.disconnect(node_a, node_b, 1.0)
        self.assertNotIn(4, node_a.snapshot)
        self.assertEqual(node_b.disconnects, [(8, -29)])
        err.assert_not_called()
        # Node a, the acceptor, never listed the link in its snapshot, so
        # the settle loop runs out its bound: one links_gone poll, then 20
        # settle polls at factor 1.
        self.assertEqual(node_a.calls - 2, 1 + 20)

    def test_one_held_and_one_dropped_link_needs_one_departure(self):
        # One link each way: a dials b (a's peer 7, b's inbound peer 3) and b
        # dials a (b's peer 8, a's inbound peer 4). The a -> b link leaves both
        # nodes after node_a's 1st call and before node_b's 2nd; the b -> a
        # link is still up when node_b disconnects it.
        def node_b_fake():
            return self.FakeNode([[self.accepted(3), self.dialed(8, 0)], [self.dialed(8, 0)]])

        def check_links(node_a, node_b):
            self.assertNotIn(3, node_b.snapshot)
            self.assertEqual(node_a.disconnects, [(7, -29)])
            self.assertEqual(node_b.disconnects, [(8, 'ok')])

        with self.subTest("node a loses its inbound peer"):
            # Gone on node_a's 5th call, its 3rd inside links_gone; node b
            # loses no inbound peer.
            node_a = self.FakeNode([[self.dialed(7, 1), self.accepted(4)]]
                                   + [[self.accepted(4)]] * 3 + [[]])
            node_b = node_b_fake()
            wait_ends = self.disconnect(node_a, node_b, 1.0)
            check_links(node_a, node_b)
            self.assertGreaterEqual(wait_ends[0][0], 2 + 3)
        with self.subTest("node a loses no inbound peer"):
            node_a = self.FakeNode([[self.dialed(7, 1), self.accepted(4)], [self.accepted(4)]])
            node_b = node_b_fake()
            self.assert_times_out(node_a, node_b)
            check_links(node_a, node_b)
            self.assertNotIn(7, node_a.last)
            self.assertNotIn(8, node_b.last)

    def test_other_rpc_errors_propagate(self):
        node_a = self.FakeNode([[self.dialed(7, 1)]],
                               disconnect_error={'code': -1, 'message': 'another failure'})
        node_b = self.FakeNode([[self.accepted(3)]])
        with self.assertRaises(JSONRPCException) as raised:
            self.disconnect(node_a, node_b, 1.0)
        self.assertEqual(raised.exception.error['code'], -1)

    def test_acceptor_of_a_link_the_dialer_dropped_gets_time_to_drop_it(self):
        # Node a dials node b. The dialer drops the link after its 1st call, so
        # its disconnect answers -29, while the acceptor still lists the link
        # in its snapshot and drops it on its 3rd call after the snapshot.
        node_a = self.FakeNode([[self.dialed(7, 1)], []])
        node_b = self.FakeNode([[self.accepted(3)]] * 4 + [[]])
        self.disconnect(node_a, node_b, 1.0)
        self.assertIn(3, node_b.snapshot)
        self.assertEqual(node_a.disconnects, [(7, -29)])
        self.assertEqual(node_b.calls, 2 + 3)
        self.assertNotIn(3, node_b.last)

    def settle_polls_when_the_acceptor_keeps_the_link(self, factor):
        """The dialer drops the link after its 1st call, as in the case above,
        and the acceptor never drops it: the helper returns without raising
        or logging. Returns the acceptor's calls after its snapshot."""
        node_a = self.FakeNode([[self.dialed(7, 1)], []])
        node_b = self.FakeNode([[self.accepted(3)]])
        with mock.patch.object(logging.Logger, "error") as err:
            self.disconnect(node_a, node_b, factor)
        self.assertIn(3, node_b.snapshot)
        self.assertEqual(node_a.disconnects, [(7, -29)])
        err.assert_not_called()
        # Every poll the loop makes waits 0.05 s on the fake clock.
        self.assertEqual(self.clock_us, (node_b.calls - 3) * 50000)
        return node_b.calls - 2

    def test_settle_loop_gives_up_after_its_bound(self):
        self.assertEqual(self.settle_polls_when_the_acceptor_keeps_the_link(1.0), 1 + 20)

    def test_settle_loop_bound_is_capped(self):
        self.assertEqual(self.settle_polls_when_the_acceptor_keeps_the_link(20), 1 + 200)

    def test_error_on_a_settle_poll_reaches_the_caller(self):
        # Node a dials node b. The dialer drops the link after its 1st call,
        # so its disconnect answers -29, and the acceptor keeps listing it but
        # raises on its 4th getpeerinfo call. Calls 1 to 3 are the id read,
        # the snapshot and the one links_gone poll, which returns because no
        # link is held, so call 4 is the settle loop's first poll.
        errors = (
            ("a transport error", ConnectionError("rpc transport failed")),
            ("an RPC timeout", JSONRPCException({'code': -344, 'message': 'RPC took longer than 30.000000 seconds'})),
        )
        for name, error in errors:
            with self.subTest(name):
                node_a = self.FakeNode([[self.dialed(7, 1)], []])
                node_b = self.FakeNode([[self.accepted(3)]], raise_on=(4, error))
                with self.assertRaises(type(error)) as raised:
                    self.disconnect(node_a, node_b, 1.0)
                self.assertIs(raised.exception, error)
                self.assertEqual(node_a.disconnects, [(7, -29)])
                self.assertEqual(node_b.calls, 4)

    def test_wait_holds_while_the_dialer_still_lists_the_link(self):
        # The disconnect succeeds and the acceptor drops its inbound peer on
        # its first call after the snapshot, so only the dialer's peer list
        # can hold the wait open.
        with self.subTest("node a dials and lists the link for two more calls"):
            # Node a dials node b (a's peer 7, b's inbound peer 3).
            node_a = self.FakeNode([[self.dialed(7, 1)]], keep_listed=2)
            node_b = self.FakeNode([[self.accepted(3)]] * 2 + [[]])
            self.disconnect(node_a, node_b, 1.0)
            self.assertEqual(node_a.disconnects, [(7, 'ok')])
            # The id read, the snapshot and three links_gone polls, each.
            self.assertEqual((node_a.calls, node_b.calls), (2 + 3, 2 + 3))
        with self.subTest("node a dials and lists the link for ever"):
            node_a = self.FakeNode([[self.dialed(7, 1)]], keep_listed=self.FakeNode.FOREVER)
            node_b = self.FakeNode([[self.accepted(3)]] * 2 + [[]])
            self.assert_times_out(node_a, node_b)
            # The acceptor's count is met and the dialer still lists the id,
            # so the timeout comes from the dialer arm alone.
            self.assertNotIn(3, node_b.last)
            self.assertIn(7, node_a.last)
        with self.subTest("node b dials and lists the link for two more calls"):
            # Node b dials node a (b's peer 8, a's inbound peer 4).
            node_a = self.FakeNode([[self.accepted(4)]] * 2 + [[]])
            node_b = self.FakeNode([[self.dialed(8, 0)]], keep_listed=2)
            self.disconnect(node_a, node_b, 1.0)
            self.assertEqual(node_b.disconnects, [(8, 'ok')])
            self.assertEqual((node_a.calls, node_b.calls), (2 + 3, 2 + 3))

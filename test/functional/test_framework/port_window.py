#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Reserve the port window a test_runner.py run uses.

Every run uses the ports [PORT_MIN, PORT_MIN + 2 * PORT_RANGE) (see util.py), and
every run hands out portseeds from 0, so two runs on one window use the same
ports. Before it starts any script, test_runner.py locks the window with flock(2)
on lock files in /tmp, one per 1000 ports, so that two windows that overlap
always share a lock file. Holding the lock, it then tries to bind every port of
the window. A window that another run holds, or that has a port in use, is refused.

With TEST_RUNNER_PORT_MIN set, that window is the only one tried. Without it, the
default window is tried first and then the other windows in SEARCH_START to
SEARCH_END that leave out Gridcoin's default ports, and the first free one is used.

The lock releases when the test_runner.py process exits, however it exits. A
script run by hand, or a test_runner.py without this module, takes no lock.
"""

import errno
import os
import socket
import stat
import tempfile
import unittest
from unittest import mock

from .util import PORT_MIN_DEFAULT, PORT_RANGE

try:
    import fcntl
    HAVE_FLOCK = True
except ImportError:  # Windows: no flock; the window is used without a reservation.
    HAVE_FLOCK = False

LOCK_DIR = "/tmp"
LOCK_BUCKET = 1000
# Windows that test_runner.py picks by itself lie in [SEARCH_START, SEARCH_END):
# above most well-known service ports and below the Linux (32768-60999) and
# macOS/Windows (49152-65535) ephemeral port ranges.
SEARCH_START = 10000
SEARCH_END = 32768
# Main RPC, testnet RPC and the main / testnet / regtest P2P ports, which a
# developer's own nodes may hold at any time.
GRIDCOIN_DEFAULT_PORTS = (15715, 25715, 32747, 32748, 32749)
# The nodes listen on the wildcard addresses (P2P) and on loopback (RPC).
PROBE_ADDRESSES = ((socket.AF_INET, "127.0.0.1"), (socket.AF_INET, "0.0.0.0"),
                   (socket.AF_INET6, "::1"), (socket.AF_INET6, "::"))


class PortWindowUnavailable(Exception):
    pass


def window_end(port_min):
    return port_min + 2 * PORT_RANGE


def port_in_use(port):
    """True if a TCP socket listens on, or otherwise holds, the port.

    SO_REUSEADDR, which the nodes set too, keeps connections in TIME_WAIT from a
    previous run from counting. Only EADDRINUSE and EACCES count: an address
    family or address the host does not have, or may not bind, is skipped, as a
    node skips it."""
    for family, address in PROBE_ADDRESSES:
        try:
            sock = socket.socket(family, socket.SOCK_STREAM)
        except OSError:
            continue
        with sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if family == socket.AF_INET6:
                sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
            try:
                sock.bind((address, port))
            except OSError as e:
                if e.errno in (errno.EADDRINUSE, errno.EACCES):
                    return True
    return False


def first_port_in_use(port_min):
    return next((port for port in range(port_min, window_end(port_min)) if port_in_use(port)), None)


def _open_lock_file(path):
    """Returns the descriptor, and whether this process may write its PID to it.
    Never follows a symlink, and never opens anything but a regular file."""
    nofollow = getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_EXCL | nofollow, 0o666)
    except FileExistsError:
        pass
    else:
        # The umask would otherwise decide whether other users can open the
        # file, and so whether they can lock this window once the run ends.
        os.fchmod(fd, 0o666)
        return fd, True
    # Without O_CREAT, so that fs.protected_regular does not refuse another
    # user's file in /tmp, and with O_NONBLOCK, so that a FIFO put in its place
    # cannot block the open.
    flags = nofollow | os.O_NONBLOCK
    try:
        fd, writable = os.open(path, os.O_RDWR | flags), True
    except PermissionError:
        # flock(2) needs only a read descriptor.
        fd, writable = os.open(path, os.O_RDONLY | flags), False
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise OSError(errno.EINVAL, "not a regular file", path)
    return fd, writable


def _holder(fd):
    # Anyone can write the file, so only a PID goes into the message.
    try:
        pid = os.pread(fd, 32, 0).decode("ascii", errors="replace").strip()
    except OSError:
        return "unknown"
    return pid if pid.isdigit() else "unknown"


def lock_window(port_min, lock_dir=LOCK_DIR):
    """Lock every 1000-port bucket the window touches. Returns the descriptors,
    which hold the lock until they are closed or the process exits; raises
    PortWindowUnavailable naming the holder's PID if another process holds one."""
    fds = []
    try:
        for bucket in range(port_min // LOCK_BUCKET, (window_end(port_min) - 1) // LOCK_BUCKET + 1):
            fd, writable = _open_lock_file(os.path.join(lock_dir, "gridcoin_test_ports_{}.lock".format(bucket * LOCK_BUCKET)))
            fds.append(fd)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                raise PortWindowUnavailable("another test run (pid {}) holds ports {}-{}".format(
                    _holder(fd), bucket * LOCK_BUCKET, (bucket + 1) * LOCK_BUCKET - 1))
            if writable:
                os.ftruncate(fd, 0)
                os.pwrite(fd, "{}\n".format(os.getpid()).encode(), 0)
    except BaseException:
        release_window(fds)
        raise
    return fds


def release_window(fds):
    for fd in fds:
        os.close(fd)


def candidate_windows(explicit_port_min):
    if explicit_port_min is not None:
        return [explicit_port_min]
    others = [port_min for port_min in range(SEARCH_START, SEARCH_END - 2 * PORT_RANGE + 1, LOCK_BUCKET)
              if port_min != PORT_MIN_DEFAULT
              and not any(port_min <= port < window_end(port_min) for port in GRIDCOIN_DEFAULT_PORTS)]
    # Search upward from the default first, then the windows below it.
    return [PORT_MIN_DEFAULT] + [p for p in others if p > PORT_MIN_DEFAULT] + [p for p in others if p < PORT_MIN_DEFAULT]


def reserve_port_window(explicit_port_min, lock_dir=LOCK_DIR, in_use=first_port_in_use):
    """Returns (port_min, descriptors, refusals): the window reserved, the lock
    descriptors to keep open for the whole run, and why each window tried before
    it was refused. Raises PortWindowUnavailable if no window is free."""
    refusals = []
    for port_min in candidate_windows(explicit_port_min):
        span = "{}-{}".format(port_min, window_end(port_min) - 1)
        if port_min < 1024 or window_end(port_min) > 65536:
            refusals.append("{}: outside the unprivileged ports 1024-65535".format(span))
            continue
        try:
            fds = lock_window(port_min, lock_dir)
        except PortWindowUnavailable as e:
            refusals.append("{}: {}".format(span, e))
            continue
        except OSError as e:
            refusals.append("{}: cannot use its lock file: {}".format(span, e))
            continue
        port = in_use(port_min)
        if port is None:
            return port_min, fds, refusals
        release_window(fds)
        refusals.append("{}: port {} is in use".format(span, port))
    raise PortWindowUnavailable("; ".join(refusals))


class TestPortWindow(unittest.TestCase):
    def setUp(self):
        if not HAVE_FLOCK:
            self.skipTest("no flock on this platform; test_runner.py reserves no window")
        self.lock_dir = self.new_lock_dir()

    def new_lock_dir(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        return d.name

    def hold(self, port_min):
        fds = lock_window(port_min, self.lock_dir)
        self.addCleanup(release_window, fds)

    def test_overlapping_windows_share_a_lock(self):
        self.hold(21000)
        with self.assertRaisesRegex(PortWindowUnavailable, "pid {}".format(os.getpid())):
            lock_window(24000, self.lock_dir)
        release_window(lock_window(25000, self.lock_dir))

    def test_lock_files_open_to_other_users_whatever_the_umask(self):
        umask = os.umask(0o077)
        try:
            self.hold(21000)
        finally:
            os.umask(umask)
        names = sorted(os.listdir(self.lock_dir))
        self.assertEqual(len(names), 4)
        for name in names:
            self.assertEqual(os.stat(os.path.join(self.lock_dir, name)).st_mode & 0o777, 0o666)

    def test_symlink_lock_file_is_refused(self):
        target = os.path.join(self.lock_dir, "target")
        with open(target, "w", encoding="ascii") as f:
            f.write("keep\n")
        os.symlink(target, os.path.join(self.lock_dir, "gridcoin_test_ports_21000.lock"))
        with self.assertRaisesRegex(PortWindowUnavailable, "21000-24999: cannot use its lock file"):
            reserve_port_window(21000, self.lock_dir, in_use=lambda port_min: None)
        with open(target, encoding="ascii") as f:
            self.assertEqual(f.read(), "keep\n")

    def test_fifo_lock_file_is_refused(self):
        os.mkfifo(os.path.join(self.lock_dir, "gridcoin_test_ports_21000.lock"), 0o444)
        with self.assertRaisesRegex(PortWindowUnavailable, "21000-24999: cannot use its lock file"):
            reserve_port_window(21000, self.lock_dir, in_use=lambda port_min: None)

    def test_holder_message_shows_only_a_pid(self):
        self.hold(21000)
        with open(os.path.join(self.lock_dir, "gridcoin_test_ports_21000.lock"), "w", encoding="ascii") as f:
            f.write("\x1b[2J12\n")
        with self.assertRaisesRegex(PortWindowUnavailable, r"\(pid unknown\)"):
            lock_window(21000, self.lock_dir)

    def test_explicit_window_is_the_only_one_tried(self):
        self.hold(21000)
        with self.assertRaisesRegex(PortWindowUnavailable, "21000-24999: another test run"):
            reserve_port_window(21000, self.lock_dir, in_use=lambda port_min: None)
        with self.assertRaisesRegex(PortWindowUnavailable, "21000-24999: port 21005 is in use"):
            reserve_port_window(21000, self.new_lock_dir(), in_use=lambda port_min: 21005)

    def test_window_outside_the_port_range_is_refused(self):
        with self.assertRaisesRegex(PortWindowUnavailable, "64000-67999: outside"):
            reserve_port_window(64000, self.lock_dir, in_use=lambda port_min: None)

    def test_lock_file_error_is_a_refusal(self):
        missing = os.path.join(self.lock_dir, "missing")
        with self.assertRaisesRegex(PortWindowUnavailable, "21000-24999: cannot use its lock file"):
            reserve_port_window(21000, missing, in_use=lambda port_min: None)

    def test_search_skips_held_and_busy_windows(self):
        self.hold(PORT_MIN_DEFAULT)
        busy_min = PORT_MIN_DEFAULT + 4 * LOCK_BUCKET
        port_min, fds, refusals = reserve_port_window(None, self.lock_dir, in_use=lambda m: busy_min + 48 if m == busy_min else None)
        release_window(fds)
        # The default window is held, the next three share its lock files, and
        # the one after has a port in use.
        self.assertEqual(port_min, busy_min + LOCK_BUCKET)
        self.assertEqual(len(refusals), 5)
        self.assertIn("port {} is in use".format(busy_min + 48), refusals[-1])

    def test_search_leaves_out_default_ports(self):
        for port_min in candidate_windows(None)[1:]:
            self.assertTrue(SEARCH_START <= port_min and window_end(port_min) <= SEARCH_END)
            for port in GRIDCOIN_DEFAULT_PORTS:
                self.assertFalse(port_min <= port < window_end(port_min))

    def test_listener_is_seen(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            self.assertTrue(port_in_use(listener.getsockname()[1]))

    def probe(self, errors, ipv6=True):
        """port_in_use() against stand-in sockets: bind() raises the errno that
        errors gives for its address. Another process on a shared host may hold
        any real port, so a free port can only be shown this way. Returns the
        result and the addresses tried."""
        tried = []
        test = self

        class FakeSocket:
            def __init__(self, family, kind):
                if family == socket.AF_INET6 and not ipv6:
                    raise OSError(errno.EAFNOSUPPORT, "no IPv6")
                self.family, self.options = family, set()

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return False

            def setsockopt(self, level, option, value):
                self.options.add(option)

            def bind(self, address):
                test.assertIn(socket.SO_REUSEADDR, self.options)
                if self.family == socket.AF_INET6:
                    test.assertIn(socket.IPV6_V6ONLY, self.options)
                tried.append(address[0])
                if address[0] in errors:
                    raise OSError(errors[address[0]], os.strerror(errors[address[0]]))

        with mock.patch.object(socket, "socket", FakeSocket):
            return port_in_use(21000), tried

    def test_probe_counts_only_ports_held_or_refused(self):
        self.assertEqual(self.probe({}), (False, ["127.0.0.1", "0.0.0.0", "::1", "::"]))
        self.assertEqual(self.probe({}, ipv6=False), (False, ["127.0.0.1", "0.0.0.0"]))
        self.assertFalse(self.probe({"::1": errno.EADDRNOTAVAIL})[0])
        self.assertTrue(self.probe({"::": errno.EADDRINUSE})[0])
        self.assertTrue(self.probe({"0.0.0.0": errno.EACCES})[0])

#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Key identifiers and addresses of the post-quantum forms (block version 16).

Worked out here from their definitions, apart from the node's code, so that a
test which builds an address or a signature section by hand also checks the
node's own bytes against a second derivation.

Every hash here is a tagged hash: SHA-256 over the SHA-256 of the tag, twice,
and then the message. The message begins with the network's name, the four
bytes that start its peer messages, so that a key identifier or an address of
one network is none on another.
"""

import hashlib
import unittest

from .messages import MAGIC_BYTES

# Algorithm tags (src/sigscheme.h).
SLH_DSA_SHA2_128S = 1
ML_DSA_44 = 2

# The staker part of a two-part address that names no staker.
NO_STAKER = bytes(32)


def tagged_hash(tag, message):
    tag_hash = hashlib.sha256(tag.encode()).digest()
    return hashlib.sha256(tag_hash + tag_hash + message).digest()


def key_identifier(chain, algorithm, public_key):
    """The 32-byte identifier of a key of an algorithm on a chain."""
    return tagged_hash("Gridcoin/key", MAGIC_BYTES[chain] + bytes([algorithm]) + public_key)


def two_part_address_hash(chain, owner_key_id, staker_part=NO_STAKER):
    """The 32 bytes an output at a two-part address carries."""
    assert len(owner_key_id) == 32 and len(staker_part) == 32
    return tagged_hash("Gridcoin/address/two-part", MAGIC_BYTES[chain] + owner_key_id + staker_part)


def script_address_hash(chain, script):
    """The 32 bytes an output at a script address carries."""
    return tagged_hash("Gridcoin/address/script", MAGIC_BYTES[chain] + script)


def two_part_script(address_hash):
    """The output script of a two-part address: OP_1 and a push of its hash."""
    assert len(address_hash) == 32
    return b"\x51\x20" + address_hash


def script_address_script(address_hash):
    """The output script of a script address: OP_2 and a push of its hash."""
    assert len(address_hash) == 32
    return b"\x52\x20" + address_hash


class TestFrameworkPq(unittest.TestCase):
    """The derivations give the vectors the node's unit suite holds
    (src/test/key_io_tests.cpp): a hash-based key of thirty-two bytes 0x11, a
    lattice key of 1,312 bytes 0x22, and a pay-to-key-hash script of twenty
    bytes 0x33."""

    OWNER_KEY = bytes([0x11]) * 32
    STAKING_KEY = bytes([0x22]) * 1312
    SCRIPT = bytes.fromhex("76a914" + "33" * 20 + "88ac")

    def test_regtest_vectors(self):
        owner = key_identifier("regtest", SLH_DSA_SHA2_128S, self.OWNER_KEY)
        staker = key_identifier("regtest", ML_DSA_44, self.STAKING_KEY)
        self.assertEqual(two_part_address_hash("regtest", owner, staker).hex(),
                         "544fa278d674c15de550cd6a796f5c370ea02b17123fc80e78b2479c18bb4250")
        self.assertEqual(script_address_hash("regtest", self.SCRIPT).hex(),
                         "8276a52f10dea34553b6ebdd052c9177dc3b7ab96856b94c0bb9fab06df4163d")

    def test_a_network_and_an_algorithm_are_in_the_identifier(self):
        on_regtest = key_identifier("regtest", SLH_DSA_SHA2_128S, self.OWNER_KEY)
        self.assertNotEqual(on_regtest, key_identifier("main", SLH_DSA_SHA2_128S, self.OWNER_KEY))
        self.assertNotEqual(on_regtest, key_identifier("regtest", ML_DSA_44, self.OWNER_KEY))
        self.assertNotEqual(two_part_address_hash("regtest", on_regtest),
                            two_part_address_hash("regtest", on_regtest, on_regtest))

    def test_scripts(self):
        address_hash = bytes(range(32))
        self.assertEqual(two_part_script(address_hash), bytes([0x51, 32]) + address_hash)
        self.assertEqual(script_address_script(address_hash), bytes([0x52, 32]) + address_hash)

#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""The raw records of a regtest wallet file, through the walletrecord RPC.

A record key starts with its type as a length-prefixed string. What follows
the type depends on it: a public key for key, ckey and keymeta, nothing for
hdchain and minversion.
"""

from collections import Counter


def record_type(key):
    """The record type at the front of a record key (bytes), or None."""
    if not key or key[0] >= 253 or len(key) < 1 + key[0]:
        return None
    try:
        return key[1:1 + key[0]].decode("ascii")
    except UnicodeDecodeError:
        return None


def records(node):
    """Every record of the wallet file as (type, key, value), key and value in bytes."""
    result = []
    for entry in node.walletrecord("list"):
        key = bytes.fromhex(entry["key"])
        result.append((record_type(key), key, bytes.fromhex(entry["value"])))
    return result


def record_counts(node):
    """How many records the wallet file has of each type."""
    return Counter(kind for kind, _, _ in records(node))


def records_of(node, kind):
    """The (key, value) pairs of one record type, in the order of the database."""
    return [(key, value) for found, key, value in records(node) if found == kind]

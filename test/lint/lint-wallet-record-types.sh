#!/usr/bin/env bash
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
#
# Every wallet record type has a salvage class. See lint-wallet-record-types.py.

export LC_ALL=C
exec python3 "$(dirname "$0")/lint-wallet-record-types.py" "$@"

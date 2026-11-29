#!/usr/bin/env bash
#
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
#
# No official build may enable the QML front end before the cut-over. Only a
# bare OFF passes: a release build configuration that gives ENABLE_QML any
# other value (NO, FALSE, 0, a quoted "OFF", OFF followed by more text) fails.
# build_targets.sh has three exceptions: its default, which must be exactly
# false, its argument parser's assignment, and the ON line of the branch of
# its mapping that runs when ENABLE_QML is true.
# See lint-qml-release.py for what is checked and the form each reader accepts.

export LC_ALL=C

exec python3 "$(dirname "$0")/lint-qml-release.py"

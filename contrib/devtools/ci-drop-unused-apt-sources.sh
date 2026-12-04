#!/usr/bin/env bash
#
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT/X11 software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
#
# Remove the apt sources that point at packages.microsoft.com.
#
# Usage: ci-drop-unused-apt-sources.sh [<sources-dir>]
#
# For CI runners. The GitHub-hosted Ubuntu image ships a package source for
# packages.microsoft.com. No job installs a package from it, but
# `apt-get update` fetches its index, and the update fails, and the job with
# it, when that server refuses the request. Run this before the first package
# command of a job.
#
# The directory defaults to /etc/apt/sources.list.d. Without an argument the
# script only runs on a GitHub Actions runner, so that running it by mistake
# leaves the sources of a developer's own machine alone.
#
# A file is read for its URIs: every word, on a line that is not a comment,
# that begins with a URI scheme and a colon once a deb822 field name is
# dropped. That covers the URI of a one-line "deb" or "deb-src" entry and each
# value of a deb822 "URIs:" field. A URL in a trailing comment counts too, so
# a trailing comment that names another host keeps the file. A file is removed
# when at least one of its URIs is on that host and none is anywhere else. A
# file that also names another location is kept, with a warning, because
# removing it would take a source the job may need.
#
# Finding nothing to remove is not an error: the image may stop shipping the
# source.

export LC_ALL=C
set -euo pipefail

if [ "$#" -eq 0 ] && [ "${GITHUB_ACTIONS:-}" != "true" ]; then
    echo "ci-drop-unused-apt-sources: not on a GitHub Actions runner; pass the sources directory to run it anyway." >&2
    exit 1
fi

SOURCES_DIR="${1:-/etc/apt/sources.list.d}"
# Anchored at the URI's scheme, so a URI that names the host later in its path
# (a proxy's, say) is not on the host.
UNUSED_HOST='^[A-Za-z][A-Za-z0-9+.-]*://packages\.microsoft\.com([/:]|$)'
REMOVED=0

# Print the URIs of a source file, one per line: drop the comment lines and
# the deb822 field names, split the rest into words, and keep the words that
# begin with a scheme and a colon.
list_uris() {
    sed -E -e '/^[[:space:]]*#/d' -e 's/^[A-Za-z0-9-]+:[[:space:]]*//' -- "$1" \
        | tr -s '[:space:]' '\n' \
        | grep -E '^[A-Za-z][A-Za-z0-9+.-]*:.' || true
}

for SOURCE_FILE in "${SOURCES_DIR}"/*.list "${SOURCES_DIR}"/*.sources; do
    [ -f "${SOURCE_FILE}" ] || continue
    URIS=$(list_uris "${SOURCE_FILE}")
    UNUSED_URIS=$(printf '%s\n' "${URIS}" | grep -c -i -E "${UNUSED_HOST}" || true)
    OTHER_URIS=$(printf '%s\n' "${URIS}" | grep -v -i -E "${UNUSED_HOST}" | grep -c . || true)
    if [ "${UNUSED_URIS}" -eq 0 ]; then
        continue
    fi
    if [ "${OTHER_URIS}" -ne 0 ]; then
        echo "::warning::Kept mixed package source: ${SOURCE_FILE}"
        continue
    fi
    if [ -w "${SOURCES_DIR}" ]; then
        rm -f -- "${SOURCE_FILE}"
    else
        sudo rm -f -- "${SOURCE_FILE}"
    fi
    echo "Removed package source: ${SOURCE_FILE}"
    REMOVED=$((REMOVED + 1))
done

echo "Package sources removed: ${REMOVED}"

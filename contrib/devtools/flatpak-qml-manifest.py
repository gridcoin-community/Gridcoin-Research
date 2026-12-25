#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""
Writes the manifest of the QML test Flatpak from the default manifest.

The variant builds with ENABLE_QML=ON, starts gridcoinresearch-qml and has an
app id of its own, so it installs beside the default Flatpak and has its own
data. The file it writes is not tracked. Build the variant with:

    contrib/devtools/flatpak-qml-manifest.py
    GRC_FLATPAK_MANIFEST=contrib/flatpak/us.gridcoin.GridcoinResearch.qml.yml \\
    GRC_FLATPAK_APP_ID=us.gridcoin.GridcoinResearch.qml \\
    GRC_FLATPAK_BUNDLE_NAME=gridcoin-qml.flatpak contrib/flatpak/build-flatpak.sh

Each default line it changes must occur exactly once, or nothing is written and
the manifest of an earlier run is removed.
"""

import pathlib
import sys

DEFAULT_ID = "us.gridcoin.GridcoinResearch"
QML_ID = DEFAULT_ID + ".qml"
DIRECTORY = pathlib.Path(__file__).resolve().parents[1] / "flatpak"

# flatpak-builder renames the desktop file itself (rename-desktop-file). The
# Testnet action has an Exec line of its own, so every one is changed.
POST_INSTALL = f"""\
    post-install:
      - >-
        sed -i
        -e '/^Exec=/s/gridcoinresearch/gridcoinresearch-qml/'
        -e 's/^StartupWMClass=.*/StartupWMClass=gridcoinresearch-qml/'
        -e 's/^Name=Gridcoin$/Name=Gridcoin (QML)/'
        /app/share/applications/gridcoinresearch.desktop
      - >-
        sed
        -e 's|<id>{DEFAULT_ID}</id>|<id>{QML_ID}</id>|'
        -e 's|<name>Gridcoin Research</name>|<name>Gridcoin Research (QML)</name>|'
        -e 's|>{DEFAULT_ID}.desktop<|>{QML_ID}.desktop<|'
        -e 's|<binary>gridcoinresearch</binary>|<binary>gridcoinresearch-qml</binary>|'
        /app/share/metainfo/{DEFAULT_ID}.metainfo.xml
        > /app/share/metainfo/{QML_ID}.metainfo.xml
      - rm /app/share/metainfo/{DEFAULT_ID}.metainfo.xml
"""

CHANGES = (
    (f"app-id: {DEFAULT_ID}\n", f"app-id: {QML_ID}\n"),
    ("command: gridcoinresearch\n", "command: gridcoinresearch-qml\n"),
    ("      - -DENABLE_GUI=ON\n", "      - -DENABLE_GUI=ON\n      - -DENABLE_QML=ON\n"),
    ("  - name: gridcoin\n    buildsystem: cmake-ninja\n",
     "  - name: gridcoin\n    buildsystem: cmake-ninja\n" + POST_INSTALL),
)


def main():
    target = DIRECTORY / f"{QML_ID}.yml"
    target.unlink(missing_ok=True)
    source = DIRECTORY / f"{DEFAULT_ID}.yml"
    text = source.read_text(encoding="utf-8")
    for old, new in CHANGES:
        # Whole lines only: a longer line that ends the same way is no match.
        count = ("\n" + text).count("\n" + old)
        if count != 1:
            print(f"{source}: found {count} times, expected once: {old.splitlines()[0]!r}", file=sys.stderr)
            return 1
        text = ("\n" + text).replace("\n" + old, "\n" + new)[1:]
    target.write_text(text, encoding="utf-8")
    print(target)
    return 0


if __name__ == "__main__":
    sys.exit(main())

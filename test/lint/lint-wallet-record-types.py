#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Every wallet record type has a salvage class.

A salvage writes a record of the wallet file back only if the table
SALVAGE_RECORD_CLASSES in src/wallet/walletdb.cpp says what to do with its
type. A type the table does not have is left out, which is how the seed
phrase records were lost to a salvage for a time. This check fails when the
wallet database code reads or writes a record type that has no row, and when
a row names a type the code no longer has.
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCES = ["src/wallet/walletdb.h", "src/wallet/walletdb.cpp", "src/wallet/db.h", "src/wallet/db.cpp"]

# A record type is the string at the front of a record key. The database code
# names it in three ways: compared against the type just read, as the key of a
# Read/Write/Erase/Exists call, or as the first half of such a key.
PATTERNS = [
    re.compile(r'strType\s*==\s*"([A-Za-z0-9_]+)"'),
    re.compile(r'\b(?:Read|Write|Erase|Exists)\(\s*\(string\)"([A-Za-z0-9_]+)"'),
    re.compile(r'\b(?:Read|Write|Erase|Exists)\(\s*(?:std::)?string\("([A-Za-z0-9_]+)"\)'),
    re.compile(r'\b(?:std::)?make_pair\(\s*(?:std::)?string\("([A-Za-z0-9_]+)"\)'),
    re.compile(r'\b(?:std::)?make_pair\(\s*\(string\)"([A-Za-z0-9_]+)"'),
    re.compile(r'\bstd::pair<std::string,\s*[A-Za-z0-9_:<> ]+>\(\s*"([A-Za-z0-9_]+)"'),
]


def table_types():
    text = (ROOT / "src/wallet/walletdb.cpp").read_text(encoding="utf-8")
    begin = text.index("// SALVAGE-RECORD-CLASSES-BEGIN")
    end = text.index("// SALVAGE-RECORD-CLASSES-END")
    return re.findall(r'\{"([A-Za-z0-9_]+)",\s*SalvageClass::(?:KEEP|KEEP_HELD|REBUILD)\}', text[begin:end])


def used_types():
    found = {}
    for source in SOURCES:
        text = (ROOT / source).read_text(encoding="utf-8")
        begin = text.find("// SALVAGE-RECORD-CLASSES-BEGIN")
        if begin != -1:
            end = text.index("// SALVAGE-RECORD-CLASSES-END")
            text = text[:begin] + text[end:]
        for pattern in PATTERNS:
            for match in pattern.finditer(text):
                found.setdefault(match.group(1), source)
    return found


def main():
    table = table_types()
    used = used_types()
    failed = False

    repeated = sorted({name for name in table if table.count(name) > 1})
    for name in repeated:
        print(f'lint-wallet-record-types: "{name}" has more than one row in SALVAGE_RECORD_CLASSES')
        failed = True

    for name, source in sorted(used.items()):
        if name not in table:
            print(f'lint-wallet-record-types: {source} uses the record type "{name}", which has no salvage class. '
                  'Add a row to SALVAGE_RECORD_CLASSES in src/wallet/walletdb.cpp: KEEP for key material and '
                  'what describes it and for data of the user that is in no other place, KEEP_HELD for such data '
                  'that the wallet also deletes on purpose, REBUILD for what the node makes again.')
            failed = True

    for name in table:
        if name not in used:
            print(f'lint-wallet-record-types: SALVAGE_RECORD_CLASSES has a row for "{name}", which the wallet '
                  'database code no longer reads or writes')
            failed = True

    if failed:
        return 1

    print(f"lint-wallet-record-types: OK: {len(table)} record types classed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

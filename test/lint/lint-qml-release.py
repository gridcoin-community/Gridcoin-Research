#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.

"""Fail when a release build configuration enables the QML front end.

No official binary is a QML build until the QML front end's checklist is
drained, so every release build configuration must leave ENABLE_QML off.
The lint checks values, not mentions: a line fails when it gives ENABLE_QML
a value other than a literal off (OFF, FALSE or 0, in any case) in a -D
definition, set(), option(), a shell or make assignment, or a YAML or JSON
key. An indirect value, such as a variable or a workflow expression, cannot
be proved off, so it fails as well. The top-level CMakeLists.txt must hold
exactly one option(), defaulting to OFF, and a cmake_dependent_option()
fails whatever its value. A whole-line comment is skipped; a setting in a
trailing comment is still read.

The files read are the tracked files under CHECKED_PATHSPECS, less vendored
code (VENDORED) and prose (PROSE). The paths in REQUIRED must be tracked and
present, and any other checked file that is tracked but cannot be read is
reported the same way. debian/rules and debian-testnet/rules are built by
OBS and by no CI job, so nothing else would notice a QML-on line there.

In build_targets.sh, ENABLE_QML may be assigned only by its one top-level
default, which must be false (none or two fail the lint), and by the
argument parser; a -DENABLE_QML other than off may appear only on the ON
line of the ENABLE_QML=true branch of the mapping, and an off -D passes
anywhere.

cmake_qml.yml (QML_WORKFLOW) is the QML module's own CI workflow, which
builds with -DENABLE_QML=ON. It is not read: the change that makes it
publish anything is reviewed on its own.

The QML variants of the packaging (VARIANT_FILES) are not read, provided the
two rules files include rules.qml only inside RULES_GUARD, no other workflow,
build_targets.sh, packaging or debian file names a variant, and none of these
files adds qml to DEB_BUILD_OPTIONS.

When the QML build is ready to ship, one file is lifted by adding its path,
and its variant's, to LIFTED; at the cut-over this lint is deleted.

What it cannot see: settings outside the repository, such as an OBS project
configuration (prjconf) or a Launchpad recipe that sets
DEB_BUILD_OPTIONS=qml or extra CMake flags; a release workflow that calls
cmake_qml.yml or collects its artifacts; and two in-repo spellings the
per-line matchers miss: a JSON key with no blank after its colon
("ENABLE_QML":"ON") and a set( call split before the variable name. The
variant-name and DEB_BUILD_OPTIONS checks do not read the CMake files
outside depends, or CMake presets. The lint guards against accidental
workflow changes; it is not a security boundary.

There is no override marker: lifting a file is an edit of LIFTED.
"""

import os
import re
import subprocess
import sys

REQUIRED = (
    "CMakeLists.txt",
    "build_targets.sh",
    "depends/toolchain.cmake.in",
    "contrib/flatpak/us.gridcoin.GridcoinResearch.yml",
    "debian/rules",
    "debian-testnet/rules",
    ".github/workflows/cmake_production.yml",
)
QML_WORKFLOW = ".github/workflows/cmake_qml.yml"
QML_FLATPAK_MANIFEST = "contrib/flatpak/us.gridcoin.GridcoinResearch.qml.yml"
VARIANT_FILES = (
    "debian/rules.qml",
    "debian-testnet/rules.qml",
    QML_FLATPAK_MANIFEST,
)
RULES_FILES = ("debian/rules", "debian-testnet/rules")
RULES_GUARD = "ifneq (,$(filter qml,$(DEB_BUILD_OPTIONS)))"
LIFTED = ()
VENDORED = (
    ":!src/leveldb/",
    ":!src/secp256k1/",
    ":!src/univalue/",
    ":!src/bdb53/",
    ":!src/crc32c/",
    ":!src/ipc/libmultiprocess/",
)
PROSE = (":!*.md", ":!*/changelog", ":!*/copyright")
CHECKED_PATHSPECS = (
    ".github/workflows/*.yml",
    ".github/workflows/*.yaml",
    "build_targets.sh",
    "CMakeLists.txt",
    "**/CMakeLists.txt",
    "*.cmake",
    "*.cmake.in",
    "depends/",
    "contrib/flatpak/",
    "contrib/obs/",
    "debian/",
    "debian-testnet/",
    "CMakePresets.json",
    "CMakeUserPresets.json",
)
OFF_VALUES = {"off", "false", "0"}
DFLAG_RE = re.compile(r"-D\s*ENABLE_QML(?::\w+)?\s*=")
SET_RE = re.compile(r"\bset\s*\(\s*ENABLE_QML\b\s*")
OPTION_RE = re.compile(r'\boption\s*\(\s*ENABLE_QML\s+"[^"]*"\s*')
DEPENDENT_OPTION_RE = re.compile(
    r"\bcmake_dependent_option\s*\(\s*ENABLE_QML\b"
)
ASSIGN_RE = re.compile(r"(?<![\w$-])ENABLE_QML(?::\w+)?\s*[:?+]?=(?!=)")
KEY_RE = re.compile(r"""(?<![\w$-])["']?ENABLE_QML["']?\s*:(?=\s|$)""")
DEB_OPTS_RE = re.compile(r"DEB_BUILD_OPTIONS\s*[:+?]?=.*\bqml\b")
BT_DEFAULT_RE = re.compile(r"^ENABLE_QML=")
BT_ECHO_RE = re.compile(r'^\s*(echo|printf)\s+"[^"$`]*"\s*(>&2)?\s*$')
BT_NOEQ_SET_RE = re.compile(
    r"\bunset\s+(-v\s+)?ENABLE_QML\b|\bprintf\s+-v\s*ENABLE_QML\b"
    r"|\bread\b[^;&|]*\bENABLE_QML\b|\bdeclare\s+-n\b.*\bENABLE_QML\b"
)
BT_PARSER_PATTERN = "ENABLE_QML=*)"
BT_PARSER_ASSIGN = 'ENABLE_QML="${arg#*=}"'
BT_GUARD_LINE = 'if [ "$ENABLE_QML" = "true" ]; then'
BT_MAPPING_LINE = 'QML_CMAKE_FLAG="-DENABLE_QML=ON"'


def git(*args):
    """Run git with the given arguments and return its standard output."""
    result = subprocess.run(["git", *args], capture_output=True)
    if result.returncode != 0:
        print("lint-qml-release: git {} failed (exit {})".format(
            " ".join(args), result.returncode))
        sys.exit(1)
    return result.stdout


def not_read():
    """The paths the lint never reads: the variants, cmake_qml.yml and the
    lifted files."""
    return set(VARIANT_FILES) | {QML_WORKFLOW} | set(LIFTED)


def _names(out):
    """The paths of a git ls-files -z listing."""
    listed = set(out.decode("utf8", errors="replace").split("\0"))
    listed.discard("")
    return listed


def tracked_files():
    """The checked set: tracked files under the pathspecs, less not_read()."""
    out = git("ls-files", "-z", "--", *CHECKED_PATHSPECS, *VENDORED, *PROSE)
    return sorted(_names(out) - not_read())


def _add(problems, path, number, rank, text):
    """Record a problem at a line, or at the file when number is None (after
    the file's line problems).

    On one line the problems print by rank: the value rules (0), then the
    variant rules (1 to 3)."""
    line_key = float("inf") if number is None else number
    where = path if number is None else "{}:{}".format(path, number)
    key = (1, path, line_key, rank, len(problems))
    problems.append((key, "lint-qml-release: {}: {}".format(where, text)))


def _missing(problems, path):
    """Record a missing file once per path, ahead of every other problem."""
    text = "lint-qml-release: {}: missing; the checked set is out of date".format(path)
    if any(entry[1] == text for entry in problems):
        return
    order = REQUIRED.index(path) if path in REQUIRED else len(REQUIRED)
    problems.append(((0, order, path), text))


def read_lines(path, problems):
    """The file's lines, or None for a binary or unreadable file."""
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError:
        _missing(problems, path)
        return None
    if b"\0" in data[:8192]:
        return None
    return data.decode("utf8", errors="replace").replace("\r", "").split("\n")


def is_comment(line):
    """True when the first non-blank character is a hash."""
    return line.lstrip().startswith("#")


def value_after(line, end):
    """The value after position end: a quoted string or a bare word."""
    rest = line[end:].lstrip()
    if rest[:1] in ('"', "'"):
        close = rest.find(rest[0], 1)
        return rest[1:] if close < 0 else rest[1:close]
    return re.match(r"""[^\s\\)\]},;"']*""", rest).group(0)


def is_off(value):
    """True only for a literal off: OFF, FALSE or 0, in any case."""
    return value.casefold() in OFF_VALUES


def _shown(value):
    """The value as a message prints it."""
    return value if value else "(empty)"


def _blank(text, matches):
    """The text with each match's span replaced by spaces of the same length."""
    for match in matches:
        start, end = match.span()
        text = text[:start] + " " * (end - start) + text[end:]
    return text


def check_generic(path, lines, problems):
    """The value forms, applied in order, each span blanked before the next."""
    forms = (DFLAG_RE, SET_RE, OPTION_RE, DEPENDENT_OPTION_RE, ASSIGN_RE, KEY_RE)
    options = 0
    for number, line in enumerate(lines, 1):
        if is_comment(line):
            continue
        work = line
        for form in forms:
            matches = list(form.finditer(work))
            for match in matches:
                value = value_after(line, match.end())
                if form is DEPENDENT_OPTION_RE:
                    _add(problems, path, number, 0,
                         "ENABLE_QML declared with cmake_dependent_option "
                         "(must be a plain option(... OFF))")
                elif form is OPTION_RE:
                    options += 1
                    if not is_off(value):
                        _add(problems, path, number, 0,
                             "option(ENABLE_QML) defaults to {} "
                             "(must be OFF)".format(_shown(value)))
                elif not is_off(value):
                    _add(problems, path, number, 0,
                         "ENABLE_QML set to {}; a release build configuration "
                         "must leave it OFF".format(_shown(value)))
            work = _blank(work, matches)
    if path == "CMakeLists.txt" and options != 1:
        _add(problems, path, None, 0,
             'expected one option(ENABLE_QML "..." OFF), found {}'.format(options))


def _parser_lines(lines):
    """The indexes of the allowed parser pair of build_targets.sh: the first
    pattern line, and the next non-blank line when it is the assignment."""
    for index, line in enumerate(lines):
        if line.strip() != BT_PARSER_PATTERN:
            continue
        for following in range(index + 1, len(lines)):
            if lines[following].strip():
                if lines[following].strip() == BT_PARSER_ASSIGN:
                    return index, following
                return index, None
        return index, None
    return None, None


def check_build_targets(lines, problems):
    """The default, the argument parser and the mapping of build_targets.sh."""
    path = "build_targets.sh"
    pattern_at, assign_at = _parser_lines(lines)
    defaults = 0
    mapping_seen = False
    previous = ""
    for index, line in enumerate(lines):
        number = index + 1
        if is_comment(line):
            continue
        prior = previous
        if line.strip():
            previous = line.strip()
        if BT_ECHO_RE.match(line):
            continue
        flags = list(DFLAG_RE.finditer(line))
        for match in flags:
            value = value_after(line, match.end())
            if is_off(value):
                continue
            if (
                line.strip() == BT_MAPPING_LINE
                and prior == BT_GUARD_LINE
                and not mapping_seen
            ):
                mapping_seen = True
                continue
            _add(problems, path, number, 0,
                 "-DENABLE_QML={} outside the ENABLE_QML=true branch of the "
                 "mapping".format(_shown(value)))
        reassigned = False
        for match in ASSIGN_RE.finditer(_blank(line, flags)):
            if match.start() == 0 and BT_DEFAULT_RE.match(line):
                defaults += 1
                value = value_after(line, match.end())
                if not is_off(value):
                    _add(problems, path, number, 0,
                         "ENABLE_QML defaults to {} (must be false)".format(_shown(value)))
            elif index not in (pattern_at, assign_at):
                reassigned = True
        if BT_NOEQ_SET_RE.search(line):
            reassigned = True
        if reassigned:
            _add(problems, path, number, 0,
                 "ENABLE_QML assigned outside its default and the argument parser")
    if defaults != 1:
        _add(problems, path, None, 0,
             "expected one top-level ENABLE_QML default, found {}".format(defaults))


def check_rules_guard(path, lines, problems):
    """A rules file includes rules.qml only inside RULES_GUARD, and not in its
    else branch."""
    stack = []
    for number, line in enumerate(lines, 1):
        if is_comment(line):
            continue
        text = line.strip()
        if "rules.qml" in text:
            if not stack or stack[-1][0] != RULES_GUARD or stack[-1][1]:
                _add(problems, path, number, 1,
                     'rules.qml referenced outside an "{}" block'.format(RULES_GUARD))
        if text.startswith(("ifeq", "ifneq", "ifdef", "ifndef")):
            stack.append([text, False])
        elif text == "else" or text.startswith("else "):
            if stack:
                stack[-1][1] = True
        elif text.split(None, 1)[:1] == ["endif"]:
            if stack:
                stack.pop()


def check_variant_refs(path, lines, problems):
    """No workflow but cmake_qml.yml, and no build_targets.sh, packaging or
    debian file but the two rules files, names a QML variant file."""
    manifest = os.path.basename(QML_FLATPAK_MANIFEST)
    for number, line in enumerate(lines, 1):
        if is_comment(line):
            continue
        for name in ("rules.qml", manifest):
            if name in line:
                _add(problems, path, number, 2,
                     "references the QML variant file {}".format(name))
                break


def check_deb_options(path, lines, problems):
    """No workflow but cmake_qml.yml, and no build_targets.sh, packaging or
    debian file, adds qml to DEB_BUILD_OPTIONS."""
    for number, line in enumerate(lines, 1):
        if is_comment(line):
            continue
        if DEB_OPTS_RE.search(line):
            _add(problems, path, number, 3, "adds qml to DEB_BUILD_OPTIONS")


def main():
    top = git("rev-parse", "--show-toplevel")
    os.chdir(top.decode("utf8", errors="replace").strip())
    files = tracked_files()
    problems = []
    listed = set(files) | set(LIFTED)
    for path in REQUIRED:
        if path not in listed or not os.path.isfile(path):
            _missing(problems, path)
    checked = 0
    for path in files:
        lines = read_lines(path, problems)
        if lines is None:
            continue
        checked += 1
        workflow = path.startswith(".github/workflows/")
        targets = path == "build_targets.sh"
        packaging = path.startswith(("depends/", "contrib/flatpak/", "contrib/obs/"))
        debian = path.startswith(("debian/", "debian-testnet/"))
        if targets:
            check_build_targets(lines, problems)
        else:
            check_generic(path, lines, problems)
        if path in RULES_FILES:
            check_rules_guard(path, lines, problems)
        elif workflow or targets or packaging or debian:
            check_variant_refs(path, lines, problems)
        if workflow or targets or packaging or debian:
            check_deb_options(path, lines, problems)
    if problems:
        for _key, text in sorted(problems, key=lambda entry: entry[0]):
            print(text)
        print("lint-qml-release: {} problem(s); no official build may enable "
              "QML before the cut-over".format(len(problems)))
        return 1
    print("lint-qml-release: OK ({} files checked)".format(checked))
    return 0


if __name__ == "__main__":
    sys.exit(main())

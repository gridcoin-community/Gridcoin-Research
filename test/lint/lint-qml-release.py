#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.

r"""Fail when a release build configuration enables the QML front end.

No official binary is a QML build until the QML front end's checklist is
drained, so every release build configuration must leave ENABLE_QML off.

Only a bare OFF passes, outside the three build_targets.sh exceptions stated
below. Wherever else the lint reads a value for ENABLE_QML (a -D definition,
set(), option(), a shell or make assignment, a YAML or JSON key, a CMake
preset cache variable), the line passes only when the value is exactly the
word OFF, in capitals (OFF_CASE_INSENSITIVE is False), standing alone, and
fails on anything else. CMake's other false values (off, Off, NO, FALSE, 0,
N, IGNORE, NOTFOUND, an empty value) fail, and so do a quoted OFF and an OFF
with more text after it. Each message names the form that passes.

What "standing alone" means for each reader (off_at):
- -D: OFF is followed by a blank or the end of the line, or a ) in a CMake
  file. A -D argument quoted as a whole ("-DENABLE_QML=OFF") passes when its
  quote opens right before the -D and closes right after OFF. In the
  Flatpak manifest a -D that starts a list item is the whole item, so OFF
  must end its line (a comment after a blank is allowed).
- set(): set(ENABLE_QML OFF), on one line, nothing else before the ).
- option(): option(ENABLE_QML "<help>" OFF), on one line, with a
  double-quoted help string. The top-level CMakeLists.txt must hold exactly
  one option(), and a cmake_dependent_option() that names ENABLE_QML bare
  fails whatever its value.
- a shell assignment: ENABLE_QML=OFF, followed by a blank or the end of the
  line. In a make file, outside a recipe, ENABLE_QML = OFF (or :=, ::=,
  :::=) followed only by blanks and a comment. +=, ?= and != never pass.
- a YAML key: ENABLE_QML: OFF, followed only by a comment after a blank; in
  a JSON file (a CMake preset) "ENABLE_QML": "OFF", followed by a comma, a
  closing brace or the end of the line. An object value fails.
A line whose first non-blank character is # is skipped in every file, also
where its reader does not take it as a comment: inside a CMake quoted or
bracket argument, a shell or YAML quote or a here-document opened on an
earlier line, or after a backslash-newline that joins it to a word (cmake
-DA=1\, then #x -DENABLE_QML=ON). A setting in a trailing comment is still
read, and fails unless its value is a bare OFF; in build_targets.sh an
assignment there fails, whatever value it sets, and in the top-level
CMakeLists.txt an option() there counts toward the one required. In a CMake
file a message() call that is the whole line, with no parenthesis outside
its quoted arguments, is text and is skipped wherever it stands, also inside
an argument list or a quoted or bracket argument opened on an earlier line:
set(ARGS, then message( -DENABLE_QML=ON ), then ), passes, and so does an
ExternalProject_Add( call whose CMAKE_ARGS run on over lines, one of them
message(-DENABLE_QML=ON). A message() that spans lines, or is followed by a
comment, is read. The DEB_BUILD_OPTIONS and variant rules still read a
whole-line message() in the CMake files they check, such as those under
depends/.

The lint reads each line as text, not as its file's syntax, so a line that
only mentions a setting fails as the setting would. Outside build_targets.sh
that is the name ENABLE_QML (not part of a longer name, not after a $ or a -)
followed by = (not ==), also with a :TYPE or one of :, ::, :::, ?, + or !
before the =, or by a : before a blank or the end of the line; the name in
quotes followed by a : ('ENABLE_QML':, "ENABLE_QML":); a -D of it; or a set(,
option( or cmake_dependent_option( of it, in any case; wherever it stands on
a line that is not a whole-line comment or, in a CMake file, a whole-line
message(), unless a bare OFF follows, standing alone as above (a
cmake_dependent_option() fails whatever follows): in a quoted string, a step
name or a description, a grep pattern, a URL or a file name, a line of a
CMake bracket comment or a YAML block scalar, a compile definition
(ENABLE_QML=1), a make $(info) or a recipe echo, a comparison written with !=
(if: env.ENABLE_QML != 'ON'), and a line that prints the value (echo
"ENABLE_QML=OFF", where a quote follows OFF). A set(ENABLE_QML or
cmake_dependent_option(ENABLE_QML in a string is read as that call. An
option(ENABLE_QML inside a string is read as an option() too, and counts
toward the one option() of the top-level CMakeLists.txt.

The files read are the tracked files under CHECKED_PATHSPECS, less vendored
code (VENDORED), Markdown, changelog and copyright files (PROSE) and issue
templates (TEMPLATES), and less the files not_read() names. Other prose under
these paths is read (debian/control, a README without .md, a NEWS file), and
a sentence there that mentions a setting fails as the setting would. The
paths in REQUIRED must be tracked and present, and any other checked file
that is tracked but cannot be read is reported the same way. A checked file
with a NUL byte in its first 8 KiB is skipped without a message and not
counted. contrib/docker/ is read as every other file is, so a -D for
ENABLE_QML in a Dockerfile RUN line fails on the same terms even where it
does not turn QML on (-DENABLE_QML=FALSE). debian/rules and
debian-testnet/rules are built by OBS and by no CI job, so nothing else would
notice a QML-on line there. A CMake preset, at any depth, that has an include
key fails: the lint does not follow includes.

In build_targets.sh, ENABLE_QML may be assigned only by its one top-level
default, which must be exactly false, quoted or not, with nothing but blanks
after it on its line, not even a comment or a ; (BT_DEFAULTS; none or two
fail the lint), and by the argument parser; a -DENABLE_QML other than a bare
OFF may appear only on the ON line of the ENABLE_QML=true branch of the
mapping. In build_targets.sh the lint reads ENABLE_QML only from -D flags and
from these settings of it: an assignment, read, unset ENABLE_QML, unset -v
ENABLE_QML, printf -v ENABLE_QML and declare -n, the last four only as
written here: the bare name right after unset, unset -v or printf -v, and -n
right after declare as a word of its own. A line that only mentions one of
these fails as an assignment too: the word read before the name with no ;, &
or | between them (echo "QML (read from the arguments): $ENABLE_QML"), unset
ENABLE_QML or printf -v ENABLE_QML in a string, declare -n anywhere before
the name, and the name followed by = in any text (a usage line, a grep
pattern, [[ "$arg" == ENABLE_QML=* ]], echo "ENABLE_QML=$ENABLE_QML"), which
at the start of a line is counted as a second default. Only an echo or printf
line that is one double-quoted string with no $ or backquote, alone on its
line or followed by >&2, is left unread for these.

cmake_qml.yml (QML_WORKFLOW) is the QML module's own CI workflow, which
builds with -DENABLE_QML=ON. It is not read: the change that makes it
publish anything is reviewed on its own.

The QML variants of the packaging (VARIANT_FILES) are not read, provided the
two rules files include rules.qml only inside RULES_GUARD (a literal name, a
computed include or a computed variant name outside it fails), no other
workflow, build_targets.sh, packaging or debian file names a variant,
literally or by a computed name, and none of these files names qml together
with DEB_BUILD_OPTIONS (DEB_RE) on any line but the guard line of a rules
file. A DEB_BUILD_OPTIONS line that ends in a backslash, or a
DEB_BUILD_OPTIONS key that opens a YAML block scalar, fails as well. Inside
RULES_GUARD means directly inside it: in its else branch, or in another
conditional nested within it, a literal rules.qml name, a computed include or
a computed variant name fails too. These rules match text too. A variant is
named by any text that holds rules.qml or, outside the two rules files, the
manifest's file name (debian/rules.qml.bak, src/qt/quick/qml/rules.qml), and
a computed name is rules. or GridcoinResearch. followed by $, *, ?, [ or %
(GridcoinResearch.$ARCH.flatpak, us.gridcoin.GridcoinResearch.*.png). In the
two rules files only rules.qml is matched literally, so the manifest's file
name written out there passes. DEB_BUILD_OPTIONS followed by a colon and a >
or | fails as a block scalar would, in a shell command too (echo
DEB_BUILD_OPTIONS: >> "$GITHUB_STEP_SUMMARY"). The RULES_GUARD line must be
written exactly so, with nothing but blanks around it: with a trailing
comment it is not taken as the guard, and it and the include under it fail.
Inside RULES_GUARD, a line that is the word else, or starts with else and a
space, a shell else in a recipe too, starts its else branch.

When the QML build is ready to ship, one file is lifted by adding its path,
and its variant's, to LIFTED; at the cut-over this lint is deleted.

What it cannot see: settings outside the repository, such as an OBS project
configuration (prjconf) or a Launchpad recipe that sets DEB_BUILD_OPTIONS=qml
or extra CMake flags; a release workflow that calls cmake_qml.yml or collects
its artifacts; a set( call split before the variable name; a CMake setter
other than set(), option() and cmake_dependent_option() (list(APPEND
ENABLE_QML ON), string(APPEND ...), math(EXPR ...), set_property(CACHE
ENABLE_QML PROPERTY VALUE ON)), or an option() whose arguments are joined by
; (option(ENABLE_QML;Help;ON)); in build_targets.sh, a setting written in
another reader's form (a here-document that writes set(ENABLE_QML ON) to a
file), made by another shell command (for or select ENABLE_QML in true,
getopts, mapfile, readarray, a nameref made with local -n or typeset -n), by
a declare whose -n is joined to or follows another flag (declare -gn, declare
-g -n), by a printf -v or unset of the quoted name, or by an unset that names
another variable first (printf -v "ENABLE_QML", unset X ENABLE_QML), or
written inside a double-quoted echo or printf line whose output a later
command runs (echo "ENABLE_QML=true" read by eval "$(f)" or source <(f)); a
value YAML continues on a later line: a DEB_BUILD_OPTIONS plain value on the
line after its key, or a plain value on a more-indented line (ENABLE_QML:
OFF, then ON; a Flatpak item -DENABLE_QML=OFF, then ON; DEB_BUILD_OPTIONS:
nocheck, then qml), or a value inside a { or [ flow left open on its line, or
opened on an earlier line and continued on the next; a DEB_BUILD_OPTIONS
value built from or brought in through another variable (q${E}ml, $(X)) or a
YAML alias (*name), whose qml the shell or make joins from pieces (q""ml,
q''ml, q\ml, q$''ml, q$()ml), spelled with shell escapes ($'\x71'ml), printf
escapes (DEB_BUILD_\x4fPTIONS) or YAML escapes ("\x71ml"), in a shell or YAML
quote that runs on to a later line holding qml, or in a make recipe that
.ONESHELL, .RECIPEPREFIX or a define body carries on, or carried on to a
later line by a $( or ${, a backquote, a here-document, an arithmetic context
or YAML's folding of a scalar (printf -v DEB_BUILD_OPTIONS, then %s qml); a
DEB_BUILD_OPTIONS<<EOF value written to GITHUB_ENV; an ENABLE_QML name split
by quotes, quoted as a whole in a -D, set(), option() or
cmake_dependent_option() (-D"ENABLE_QML"=ON, set("ENABLE_QML" ON),
set([[ENABLE_QML]] ON), option("ENABLE_QML" "<help>" ON),
cmake_dependent_option("ENABLE_QML" ...)), spelled with escapes
(-DENABLE_QML'='ON, "ENABLE_\u0051ML" in a preset) or taken from a variable
(-D"$E"=ON); an echoed option(ENABLE_QML "<help>" OFF) that a later command
or an escaped newline turns into another setting; a preset include key
spelled with an escape, or a preset key whose colon starts the next line; a
-D OFF followed by a ) inside a CMake quoted or bracket argument, on one line
or over several (set(ARGS "a -DENABLE_QML=OFF) b")); an $(eval) in a rules
file; a variant name assembled from parts; and a -D OFF followed by a second
word inside a make or YAML value that a later reader passes to CMake as one
quoted argument.
The lint guards against accidental changes; it is not a security boundary.

There is no override marker: lifting a file is an edit of LIFTED.
"""

import os
import posixpath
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
FLATPAK_MANIFEST = "contrib/flatpak/us.gridcoin.GridcoinResearch.yml"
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
TEMPLATES = (":!.github/ISSUE_TEMPLATE/",)
CHECKED_PATHSPECS = (
    ".github/",
    "build_targets.sh",
    "CMakeLists.txt",
    "**/CMakeLists.txt",
    "*.cmake",
    "*.cmake.in",
    "depends/",
    "contrib/docker/",
    "contrib/flatpak/",
    "contrib/obs/",
    "debian/",
    "debian-testnet/",
    "CMakePresets.json",
    "*/CMakePresets.json",
    "CMakeUserPresets.json",
    "*/CMakeUserPresets.json",
)
PRESET_NAMES = ("CMakePresets.json", "CMakeUserPresets.json")
OFF_CASE_INSENSITIVE = False
OFF_WORD = "(?i:OFF)" if OFF_CASE_INSENSITIVE else "OFF"
DFLAG_RE = re.compile(r"-D\s*ENABLE_QML(?::\w+)?\s*=")
SET_RE = re.compile(r"\b(?i:set)\s*\(\s*ENABLE_QML\b\s*")
OPTION_RE = re.compile(r"""\b(?i:option)\s*\(\s*ENABLE_QML(?=[\s"\[#]|$)""")
DEPENDENT_OPTION_RE = re.compile(
    r"\b(?i:cmake_dependent_option)\s*\(\s*ENABLE_QML\b"
)
ASSIGN_RE = re.compile(
    r"(?<![\w$-])ENABLE_QML(?::\w+)?\s*(?P<op>:{1,3}|[?+!])?=(?!=)"
)
KEY_RE = re.compile(
    r"""(?<![\w$-])(?:["']ENABLE_QML["']\s*:|ENABLE_QML\s*:(?=\s|$))"""
)
MESSAGE_RE = re.compile(r'^\s*(?i:message)\s*\((?:"(?:[^"\\]|\\.)*"|[^"()])*\)\s*$')
HELP_RE = re.compile(r'[ \t]+"(?:[^"\\]|\\.)*"')
SET_OFF_RE = re.compile(OFF_WORD + r"[ \t]*\)")
OPTION_OFF_RE = re.compile(r"[ \t]+" + OFF_WORD + r"[ \t]*\)")
KEY_OFF_RE = re.compile(r"[ \t]+" + OFF_WORD + r"(?:[ \t]+#.*)?[ \t]*$")
JSON_OFF_RE = re.compile(r'[ \t]*"' + OFF_WORD + r'"[ \t]*(?:[,}]|$)')
MAKE_OFF_RE = re.compile(r"[ \t]*" + OFF_WORD + r"[ \t]*(?:#.*)?$")
WORD_END = r"(?=[ \t]|$)"
CMAKE_WORD_END = r"(?=[ \t)]|$)"
ARGV_END = r"(?:[ \t]+#.*)?[ \t]*$"
ARGV_START_RE = re.compile(r"""(?:^\s*-|[\[,])\s*["']?$""")
SHOWN_RE = re.compile(r"\S*")
DEB_RE = re.compile(
    r"""DEB_BUILD_OPTIONS.*(?:\bqml\b|\\$)|\bqml\b.*DEB_BUILD_OPTIONS"""
    r"""|DEB_BUILD_OPTIONS["']?\s*:\s*[|>]"""
)
INCLUDE_RE = re.compile(r"^\s*(?:-|s)?include\s+(\S.*)$")
COMPUTED_RE = re.compile(r"[$*?\[%]")
VARIANT_COMPUTED_RE = re.compile(r"(?:rules|GridcoinResearch)\.[$*?\[%]")
PRESET_INCLUDE_RE = re.compile(r'"include"\s*:')
BT_DEFAULT_RE = re.compile(r"^ENABLE_QML=")
BT_DEFAULTS = ("false", '"false"', "'false'")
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
    out = git("ls-files", "-z", "--", *CHECKED_PATHSPECS, *VENDORED, *PROSE, *TEMPLATES)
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


def is_cmake(path):
    """True for a CMake file: a CMakeLists.txt, a .cmake or a .cmake.in."""
    return posixpath.basename(path) == "CMakeLists.txt" or path.endswith((".cmake", ".cmake.in"))


def is_make(path):
    """True for a make file: a Makefile, a rules file or a .mk."""
    return posixpath.basename(path) in ("Makefile", "rules") or path.endswith(".mk")


def _help_end(line, index):
    """The index after option()'s double-quoted help string, or None."""
    match = HELP_RE.match(line, index)
    return match.end() if match else None


def _opener(line, start):
    """The quote just before a -D at start when it opens the argument (an
    even number of the same quote before it), else ""."""
    before = line[start - 1:start]
    if before in ('"', "'") and line[:start - 1].count(before) % 2 == 0:
        return before
    return ""


def _argv(path, line, start):
    """True for a -D that starts a list item of the Flatpak manifest."""
    return path == FLATPAK_MANIFEST and bool(ARGV_START_RE.search(line[:start]))


def off_at(path, line, match, form):
    """True when the value the match reads is a bare OFF standing alone, as
    the module docstring states it for each reader."""
    end = match.end()
    if form is SET_RE:
        return bool(SET_OFF_RE.match(line, end))
    if form is OPTION_RE:
        help_end = _help_end(line, end)
        return help_end is not None and bool(OPTION_OFF_RE.match(line, help_end))
    if form is KEY_RE:
        pattern = JSON_OFF_RE if path.endswith(".json") else KEY_OFF_RE
        return bool(pattern.match(line, end))
    if form is ASSIGN_RE:
        if match.group("op") in ("+", "?", "!"):
            return False
        if is_make(path) and not line.startswith("\t"):
            return bool(MAKE_OFF_RE.match(line, end))
        return bool(re.match(OFF_WORD + WORD_END, line[end:]))
    start = match.start()
    if _argv(path, line, start):
        tail = ARGV_END
    else:
        tail = CMAKE_WORD_END if is_cmake(path) else WORD_END
    return bool(re.match(OFF_WORD + re.escape(_opener(line, start)) + tail, line[end:]))


def _shown(path, form, line, start, end):
    """The value as a message prints it: to the call's ) for set() and
    option(), to the closing quote for a -D quoted as a whole (past it, to
    the next blank, when the quoted value is OFF and text follows the
    quote), the rest of the line for a key, a make value or a manifest list
    item, else the word at end."""
    rest = line[end:]
    quote = _opener(line, start) if form is DFLAG_RE else ""
    make = form is ASSIGN_RE and is_make(path) and not line.startswith("\t")
    if form in (SET_RE, OPTION_RE):
        text = rest.split(")", 1)[0]
    elif quote:
        head, closed, after = rest.partition(quote)
        glued = closed and re.fullmatch(OFF_WORD, head) and SHOWN_RE.match(after).group(0)
        text = head + closed + glued if glued else head
    elif form is KEY_RE or make or (form is DFLAG_RE and _argv(path, line, start)):
        text = rest
    else:
        text = SHOWN_RE.match(rest.lstrip() if form is ASSIGN_RE else rest).group(0)
    shown = text.strip() or "(empty)"
    operator = form is ASSIGN_RE and _match_op(line, start)
    return "{}= {}".format(operator, shown) if operator in ("+", "?", "!") else shown


def _match_op(line, start):
    """The operator character before = of the ASSIGN_RE match at start."""
    match = ASSIGN_RE.match(line, start)
    return match.group("op") if match else None


def _accepted(path, line, form):
    """The form that passes, for a value message."""
    if form is SET_RE:
        return "set(ENABLE_QML OFF), on one line"
    if form is KEY_RE:
        return '"ENABLE_QML": "OFF"' if path.endswith(".json") else "ENABLE_QML: OFF"
    if form is ASSIGN_RE:
        return "ENABLE_QML := OFF" if is_make(path) and not line.startswith("\t") else "ENABLE_QML=OFF"
    return "-DENABLE_QML=OFF"


def _blank(text, spans):
    """The text with each (start, end) span replaced by spaces."""
    for start, end in spans:
        text = text[:start] + " " * (end - start) + text[end:]
    return text


def check_generic(path, lines, problems):
    """The value forms, applied in order, each span blanked before the next;
    an option() is blanked to the end of its help string."""
    forms = (DFLAG_RE, SET_RE, OPTION_RE, DEPENDENT_OPTION_RE, ASSIGN_RE, KEY_RE)
    cmake = is_cmake(path)
    options = 0
    for number, line in enumerate(lines, 1):
        if is_comment(line) or (cmake and MESSAGE_RE.match(line)):
            continue
        work = line
        for form in forms:
            spans = []
            for match in form.finditer(work):
                end = match.end()
                if form is OPTION_RE:
                    options += 1
                    end = _help_end(line, end) or end
                spans.append((match.start(), end))
                if form is DEPENDENT_OPTION_RE:
                    _add(problems, path, number, 0,
                         "ENABLE_QML declared with cmake_dependent_option "
                         "(must be a plain option(... OFF))")
                elif off_at(path, line, match, form):
                    pass
                elif form is OPTION_RE:
                    _add(problems, path, number, 0,
                         "option(ENABLE_QML) defaults to {}; only a bare OFF passes, as in "
                         'option(ENABLE_QML "<help>" OFF), on one line'.format(
                             _shown(path, form, line, match.start(), end)))
                else:
                    _add(problems, path, number, 0,
                         "ENABLE_QML set to {}; only a bare OFF passes, as in {}".format(
                             _shown(path, form, line, match.start(), end),
                             _accepted(path, line, form)))
            work = _blank(work, spans)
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
        flags = list(DFLAG_RE.finditer(line))
        for match in flags:
            if off_at(path, line, match, DFLAG_RE):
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
                 "mapping; elsewhere only a bare OFF passes, as in "
                 "-DENABLE_QML=OFF".format(_shown(path, DFLAG_RE, line, match.start(), match.end())))
        if BT_ECHO_RE.match(line):
            continue
        reassigned = False
        for match in ASSIGN_RE.finditer(_blank(line, [flag.span() for flag in flags])):
            if match.start() == 0 and BT_DEFAULT_RE.match(line):
                defaults += 1
                value = line[match.end():].strip()
                if value not in BT_DEFAULTS:
                    _add(problems, path, number, 0,
                         'ENABLE_QML defaults to {}; only false passes, as in '
                         'ENABLE_QML="false"'.format(value or "(empty)"))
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


def check_preset_include(path, lines, problems):
    """A CMake preset sets its values itself: an include key fails."""
    for number, line in enumerate(lines, 1):
        if PRESET_INCLUDE_RE.search(line):
            _add(problems, path, number, 0,
                 "uses include, which this lint does not follow; a preset must "
                 "set its values itself")


def check_rules_guard(path, lines, problems):
    """A rules file includes rules.qml only directly inside RULES_GUARD, not
    in its else branch or in a conditional nested within it; elsewhere a
    computed include or a computed variant name fails too, one problem per
    line."""
    stack = []
    for number, line in enumerate(lines, 1):
        if is_comment(line):
            continue
        text = line.strip()
        if not stack or stack[-1][0] != RULES_GUARD or stack[-1][1]:
            include = INCLUDE_RE.match(line)
            if "rules.qml" in text:
                _add(problems, path, number, 1,
                     'rules.qml referenced outside an "{}" block'.format(RULES_GUARD))
            elif include and COMPUTED_RE.search(include.group(1)):
                _add(problems, path, number, 1,
                     'includes a computed path ({}) outside an "{}" block'.format(
                         include.group(1).strip(), RULES_GUARD))
            elif VARIANT_COMPUTED_RE.search(text):
                _add(problems, path, number, 1,
                     'names a QML variant by a computed name outside an "{}" '
                     'block'.format(RULES_GUARD))
        if text.startswith(("ifeq", "ifneq", "ifdef", "ifndef")):
            stack.append([text, False])
        elif text == "else" or text.startswith("else "):
            if stack:
                stack[-1][1] = True
        elif text.split(None, 1)[:1] == ["endif"]:
            if stack:
                stack.pop()


def check_variant_refs(path, lines, problems):
    """No workflow, and no build_targets.sh, packaging or debian file but the
    two rules files, names a QML variant file, literally or by a computed
    name."""
    manifest = posixpath.basename(QML_FLATPAK_MANIFEST)
    for number, line in enumerate(lines, 1):
        if is_comment(line):
            continue
        for name in ("rules.qml", manifest):
            if name in line:
                _add(problems, path, number, 2,
                     "references the QML variant file {}".format(name))
                break
        else:
            computed = VARIANT_COMPUTED_RE.search(line)
            if computed:
                _add(problems, path, number, 2,
                     "references a QML variant file by a computed name "
                     "({})".format(computed.group(0)))


def check_deb_options(path, lines, problems):
    """No workflow, build_targets.sh, packaging or debian file names qml with
    DEB_BUILD_OPTIONS, ends a DEB_BUILD_OPTIONS line in a backslash or opens
    a YAML block scalar on its key, but the guard line of a rules file."""
    for number, line in enumerate(lines, 1):
        if is_comment(line) or (path in RULES_FILES and line.strip() == RULES_GUARD):
            continue
        if DEB_RE.search(line):
            _add(problems, path, number, 3,
                 "names qml with DEB_BUILD_OPTIONS, or continues its value on "
                 "another line; only the guard line of a rules file may, as in "
                 '"{}"'.format(RULES_GUARD))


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
        workflow = path.startswith(".github/")
        targets = path == "build_targets.sh"
        packaging = path.startswith(("depends/", "contrib/docker/", "contrib/flatpak/", "contrib/obs/"))
        debian = path.startswith(("debian/", "debian-testnet/"))
        if targets:
            check_build_targets(lines, problems)
        else:
            check_generic(path, lines, problems)
        if posixpath.basename(path) in PRESET_NAMES:
            check_preset_include(path, lines, problems)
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

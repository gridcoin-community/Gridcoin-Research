Developer Notes
===============

<!-- markdown-toc start -->
**Table of Contents**

- [Developer Notes](#developer-notes)
    - [Coding Style (General)](#coding-style-general)
    - [Coding Style (C++)](#coding-style-c)
    - [Coding Style (Python)](#coding-style-python)
    - [Coding Style (Doxygen-compatible comments)](#coding-style-doxygen-compatible-comments)
      - [Generating Documentation](#generating-documentation)
    - [Development tips and tricks](#development-tips-and-tricks)
        - [Compiling for debugging](#compiling-for-debugging)
        - [Running the node under a debugger](#running-the-node-under-a-debugger)
        - [Compiling for gprof profiling](#compiling-for-gprof-profiling)
        - [`debug.log`](#debuglog)
        - [Testnet mode](#testnet-mode)
        - [DEBUG_LOCKORDER](#debug_lockorder)
        - [Assertions and Checks](#assertions-and-checks)
        - [Valgrind suppressions file](#valgrind-suppressions-file)
        - [Compiling for test coverage](#compiling-for-test-coverage)
        - [Performance profiling with perf](#performance-profiling-with-perf)
        - [Stopwatch timing with MilliTimer](#stopwatch-timing-with-millitimer)
        - [Sanitizers](#sanitizers)
    - [Locking/mutex usage notes](#lockingmutex-usage-notes)
    - [Threads](#threads)
    - [Ignoring IDE/editor files](#ignoring-ideeditor-files)
- [Development guidelines](#development-guidelines)
    - [General Gridcoin Core](#general-gridcoin-core)
    - [Wallet](#wallet)
    - [General C++](#general-c)
    - [C++ data structures](#c-data-structures)
    - [Strings and formatting](#strings-and-formatting)
    - [Shadowing](#shadowing)
    - [Signed and unsigned comparisons](#signed-and-unsigned-comparisons)
    - [Threads and synchronization](#threads-and-synchronization)
    - [Scripts](#scripts)
        - [Shebang](#shebang)
    - [Source code organization](#source-code-organization)
    - [GUI](#gui)
    - [Subtrees](#subtrees)
    - [Upgrading LevelDB](#upgrading-leveldb)
      - [File Descriptor Counts](#file-descriptor-counts)
      - [Consensus Compatibility](#consensus-compatibility)
    - [Scripted diffs](#scripted-diffs)
        - [Suggestions and examples](#suggestions-and-examples)
    - [Release notes](#release-notes)
    - [RPC interface guidelines](#rpc-interface-guidelines)
      - [RPC heritage ledger (backport hygiene)](#rpc-heritage-ledger-backport-hygiene)

<!-- markdown-toc end -->

Coding Style (General)
----------------------

Various coding styles have been used during the history of the codebase,
and the result is not very consistent. However, we're now trying to converge to
a single style, which is specified below. The following guidelines apply:

- **New code and new modules** should follow the style guide below.
- **Modifying legacy code:** be consistent with the surrounding scope. Avoid
  gratuitous style churn in otherwise focused patches.
- **Don't mix cosmetic/style changes with domain changes** in the same commit.
  If style cleanup is needed, do it in a separate commit (scripted-diff is
  preferred for large-scale reformatting).
- **New scopes within legacy code** (e.g. a new function in an old file) may
  follow the style guide.
- **Upstream (subtree) code** should not have its style modified in-tree. Send
  style changes upstream.

Coding Style (C++)
------------------

- **Indentation and whitespace rules** as specified in
[src/.clang-format](/src/.clang-format). You can use the provided
[clang-format-diff script](/contrib/devtools/README.md#clang-format-diffpy)
tool to clean up patches automatically before submission.
  - Braces on new lines for classes, functions, methods.
  - Braces on the same line for everything else.
  - 4 space indentation (no tabs) for every block except namespaces.
  - No indentation for `public`/`protected`/`private` or for `namespace`.
  - No extra spaces inside parenthesis; don't do `( this )`.
  - No space after function names; one space after `if`, `for` and `while`.
  - If an `if` only has a single-statement `then`-clause, it can appear
    on the same line as the `if`, without braces. In every other case,
    braces are required, and the `then` and `else` clauses must appear
    correctly indented on a new line.
  - There's no hard limit on line width, but prefer to keep lines to <100
    characters if doing so does not decrease readability. Break up long
    function declarations over multiple lines using the Clang Format
    [AlignAfterOpenBracket](https://clang.llvm.org/docs/ClangFormatStyleOptions.html)
    style option.

- **Symbol naming conventions**. These are preferred in new code, but are not
required when doing so would need changes to significant pieces of existing
code.
  - Variable (including function arguments) and namespace names are all lowercase and may use `_` to
    separate words (snake_case).
    - Class member variables have a `m_` prefix.
    - Global variables have a `g_` prefix.
  - Compile-time constant names are all uppercase, and use `_` to separate words.
  - Class names, function names, and method names are UpperCamelCase
    (PascalCase). Do not prefix class names with `C`.
  - Test suite naming convention: The Boost test suite in file
    `src/test/foo_tests.cpp` should be named `foo_tests`. Test suite names
    must be unique.

  - **Legacy conventions:** Older code uses Hungarian notation for variable
    names (`nCount`, `strName`, `fEnabled`, `vItems`, `mapEntries`,
    `pPointer`) and the `C` class prefix (`CBlock`, `CWallet`). The modern
    conventions above (snake_case, `m_` prefix, no `C` prefix) are preferred
    for new code, but existing conventions should be respected per the general
    style guidance above.

- **Miscellaneous**
  - `++i` is preferred over `i++`.
  - `nullptr` is preferred over `NULL` or `(void*)0`.
  - `static_assert` is preferred over `assert` where possible. Generally; compile-time checking is preferred over run-time checking.

Block style example:
```c++
int g_count = 0;

namespace foo {
class Class
{
    std::string m_name;

public:
    bool Function(const std::string& s, int n)
    {
        // Comment summarising what this section of code does
        for (int i = 0; i < n; ++i) {
            int total_sum = 0;
            // When something fails, return early
            if (!Something()) return false;
            ...
            if (SomethingElse(i)) {
                total_sum += ComputeSomething(g_count);
            } else {
                DoSomething(m_name, total_sum);
            }
        }

        // Success return is usually at the end
        return true;
    }
}
} // namespace foo
```

Coding Style (Python)
---------------------

Adhere to [PEP8](https://www.python.org/dev/peps/pep-0008/).

Coding Style (Doxygen-compatible comments)
------------------------------------------

Gridcoin Core uses [Doxygen](https://www.doxygen.nl/) to generate its official documentation.

Use Doxygen-compatible comment blocks for functions, methods, and fields.

For example, to describe a function use:

```c++
/**
 * ... Description ...
 *
 * @param[in]  arg1 input description...
 * @param[in]  arg2 input description...
 * @param[out] arg3 output description...
 * @return Return cases...
 * @throws Error type and cases...
 * @pre  Pre-condition for function...
 * @post Post-condition for function...
 */
bool function(int arg1, const char *arg2, std::string& arg3)
```

A complete list of `@xxx` commands can be found at https://www.doxygen.nl/manual/commands.html.
As Doxygen recognizes the comments by the delimiters (`/**` and `*/` in this case), you don't
*need* to provide any commands for a comment to be valid; just a description text is fine.

To describe a class, use the same construct above the class definition:
```c++
/**
 * Alerts are for notifying old versions if they become too obsolete and
 * need to upgrade. The message is displayed in the status bar.
 * @see GetWarnings()
 */
class CAlert
```

To describe a member or variable use:
```c++
//! Description before the member
int var;
```

or
```c++
int var; //!< Description after the member
```

Also OK:
```c++
///
/// ... Description ...
///
bool function2(int arg1, const char *arg2)
```

Not picked up by Doxygen:
```c++
//
// ... Description ...
//
```

Also not picked up by Doxygen:
```c++
/*
 * ... Description ...
 */
```

A full list of comment syntaxes picked up by Doxygen can be found at
https://www.doxygen.nl/manual/docblocks.html, but the above styles are favored.

Recommendations:

- Avoiding duplicating type and input/output information in function
  descriptions.

- Use backticks (&#96;&#96;) to refer to `argument` names in function and
  parameter descriptions.

- Backticks aren't required when referring to functions Doxygen already knows
  about; it will build hyperlinks for these automatically. See
  https://www.doxygen.nl/manual/autolink.html for complete info.

- Avoid linking to external documentation; links can break.

- Javadoc and all valid Doxygen comments are stripped from Doxygen source code
  previews (`STRIP_CODE_COMMENTS = YES` in [Doxyfile.in](Doxyfile.in)). If
  you want a comment to be preserved, it must instead use `//` or `/* */`.

### Generating Documentation

The documentation can be generated with CMake:

```shell
cmake -B build -DENABLE_DOCS=ON
cmake --build build --target docs
# Output: build/doc/doxygen/html/index.html
```

Before building the docs, you'll need to install these dependencies:

Linux: `sudo apt install doxygen graphviz`

MacOS: `brew install doxygen graphviz`

Development tips and tricks
---------------------------

### Compiling for debugging

Configure with `-DCMAKE_BUILD_TYPE=Debug` to produce debugging builds:

```shell
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j $(nproc)
```

Note: The default build type `RelWithDebInfo` provides debug symbols with
optimizations enabled, which is sufficient for most debugging with `gdb`.

### Running the node under a debugger

On Linux the node (`gridcoinresearchd`) and the GUI (`gridcoinresearch`) mark themselves non-dumpable as
the first thing `main` does, so other programs of the same user cannot attach a debugger to them or read
their memory, and no core dump is written. For the same reason each refuses to start when a debugger or
tracer is already attached (`TracerPid` in `/proc/self/status` is not 0).

To run under `gdb` or `strace`, pass `-debugallowtracer` on the command line:

```shell
gdb --args build/bin/gridcoinresearchd -regtest -datadir=<scratch> -debugallowtracer
```

The option lets the process start under a tracer and makes it dumpable again, which a tracer needs to
read the process's memory after the first non-dumpable call. The process logs a warning at startup.
Never use it with a wallet you care about.

### Compiling for gprof profiling

gprof is not currently supported as a dedicated option in the CMake build
system. Use `perf` instead (see [Performance profiling with
perf](#performance-profiling-with-perf) below), which is the preferred modern
approach and does not require recompilation.

### `debug.log`

If the code is behaving strangely, take a look in the `debug.log` file in the
data directory. Error and debugging messages are written there.

The `-debug=<category>` command-line option controls debugging. Multiple options
can be specified. While running the application, logging can be dynamically
changed with the logging rpc call. -debug=VERBOSE corresponds to the most common
needs for debugging, while -debug=NOISY results in extensive debugging entries.

The Qt code routes `qDebug()` output to `debug.log` under category "qt": run
with `-debug=qt` to see it.

Multiprocess (split GUI/node) IPC bookkeeping logs under category "ipc": run with
`-debug=ipc` to see the per-request libmultiprocess traffic, proxy create/destroy
and post-disconnect notices. That category carries informational traffic only --
IPC warnings and errors are deliberately uncategorised (`LogPrintf("WARN: ...")`
and `error(...)`) so they are always logged rather than hidden behind a debug
switch. Note "ipc" occupies the bit Bitcoin Core assigns to "cmpctblock", which
Gridcoin does not implement; see the comment on `BCLog::IPC` in `logging.h`.

### Testnet mode

If you are testing multi-machine code that needs to operate across the internet,
you can run with the `-testnet` config option to test with "play Gridcoins" on
the test network. Specify `org=<identifier>` in your config file when using
testnet so that your nodes can be identified.

### DEBUG_LOCKORDER

Gridcoin is a multi-threaded application, and deadlocks or other
multi-threading bugs can be very difficult to track down. `DEBUG_LOCKORDER`
inserts run-time checks to keep track of which locks are held, adds
warnings to the `debug.log` file if inconsistencies are detected, and aborts
when a thread locks a non-recursive mutex it already holds. A `Debug` build
defines it, along with `ABORT_ON_FAILED_ASSUME`, as Bitcoin Core's Debug
builds do; `-DENABLE_DEBUG_LOCKORDER=ON` adds it to any other build type.

### Assertions and Checks

The util file `src/util/check.h` offers helpers to protect against coding and
internal logic bugs. They must never be used to validate user, network or any
other input.

* `assert` or `Assert` should be used to document assumptions when any
  violation would mean that it is not safe to continue program execution. The
  code is always compiled with assertions enabled.
   - For example, a nullptr dereference or any other logic bug in validation
     code means the program code is faulty and must terminate immediately.
* `CHECK_NONFATAL` should be used for recoverable internal logic bugs. On
  failure, it will throw an exception, which can be caught to recover from the
  error.
   - For example, a nullptr dereference or any other logic bug in RPC code
     means that the RPC code is faulty and can not be executed. However, the
     logic bug can be shown to the user and the program can continue to run.
* `Assume` should be used to document assumptions when program execution can
  safely continue even if the assumption is violated. In debug builds it
  behaves like `Assert`/`assert` to notify developers and testers about
  nonfatal errors. In production it doesn't warn or log anything, though the
  expression is always evaluated.
   - For example it can be assumed that a variable is only initialized once,
     but a failed assumption does not result in a fatal bug. A failed
     assumption may or may not result in a slightly degraded user experience,
     but it is safe to continue program execution.

### Valgrind suppressions file

Valgrind is a programming tool for memory debugging, memory leak detection, and
profiling. The repo contains a Valgrind suppressions file
([`valgrind.supp`](https://github.com/gridcoin-community/Gridcoin-Research/tree/master/contrib/valgrind.supp))
which includes known Valgrind warnings in our dependencies that cannot be fixed
in-tree. Example use:

```shell
$ valgrind --suppressions=contrib/valgrind.supp build/src/test/test_gridcoin
$ valgrind --suppressions=contrib/valgrind.supp --leak-check=full \
      --show-leak-kinds=all build/src/test/test_gridcoin --log_level=test_suite
$ valgrind -v --leak-check=full build/bin/gridcoinresearchd -printtoconsole
```

The Valgrind CI job builds with Clang, `RelWithDebInfo`, and runs the unit
suite as in the first line, then the functional suite with `--valgrind`, which
runs every node under memcheck and stops it at its first error:

```shell
$ GRIDCOIND=$PWD/build/bin/gridcoinresearchd GRIDCOINCLI=$PWD/build/bin/gridcoinresearchd \
      test/functional/test_runner.py --configfile=$PWD/build/test/config.ini \
      --valgrind --timeout-factor=10
```

Valgrind reports what ASan does not: reads of uninitialised memory. Expect the
unit suite to take about nine times as long as it does natively.

### Compiling for test coverage

Dedicated lcov/coverage support is not yet integrated into the CMake build
system. See [`doc/cmake-options.md`](cmake-options.md) for current build
options. In the meantime, coverage can be achieved manually by adding
`--coverage` to `CMAKE_CXX_FLAGS` and `CMAKE_EXE_LINKER_FLAGS`:

```shell
cmake -B build_cov \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="--coverage" \
  -DCMAKE_EXE_LINKER_FLAGS="--coverage"
cmake --build build_cov -j $(nproc)
ctest --test-dir build_cov --output-on-failure

# Generate report with lcov (install the `lcov` package on Debian/Ubuntu):
lcov --capture --directory build_cov --output-file coverage.info
genhtml coverage.info --output-directory coverage_report
# Open coverage_report/index.html to view.
```

### Performance profiling with perf

Profiling is a good way to get a precise idea of where time is being spent in
code. One tool for doing profiling on Linux platforms is called
[`perf`](http://www.brendangregg.com/perf.html). Perf can observe a running
process and sample (at some frequency) where its execution is.

Perf installation is contingent on which kernel version you're running; see
[this thread](https://askubuntu.com/questions/50145/how-to-install-perf-monitoring-tool)
for specific instructions.

Certain kernel parameters may need to be set for perf to be able to inspect the
running process's stack.

```sh
$ sudo sysctl -w kernel.perf_event_paranoid=-1
$ sudo sysctl -w kernel.kptr_restrict=0
```

Make sure you [understand the security
trade-offs](https://lwn.net/Articles/420403/) of setting these kernel
parameters.

To profile a running gridcoinresearchd process for 60 seconds, you could use an
invocation of `perf record` like this:

```sh
$ perf record \
    -g --call-graph dwarf --per-thread -F 140 \
    -p `pidof -s gridcoinresearchd` -- sleep 60
```

You could then analyze the results by running:

```sh
perf report --stdio | c++filt | less
```

or using a graphical tool like [Hotspot](https://github.com/KDAB/hotspot).

To profile specific tests or other commands, run them under `perf record` using
similar options to those shown above.

### Stopwatch timing with MilliTimer

For measuring elapsed time within the application itself, Gridcoin provides the
`MilliTimer` class ([`src/util/time.h`](/src/util/time.h)). It implements a
thread-safe stopwatch-style timer with "lap time" support, useful for profiling
code paths that span multiple functions or stages. A global instance `g_timer`
is available throughout the codebase.

Key methods:

- `InitTimer(label, log)` — Start a new named timer. If `log` is true, lap
  times are written to `debug.log` automatically.
- `GetTimes(log_string, label)` — Return a `timer` struct with `elapsed_time`
  (since init) and `time_since_last_check` (since last call). If logging is
  enabled, emits the times to `debug.log` prefixed with `log_string`.
- `GetElapsedTime(log_string, label)` — Convenience wrapper returning only the
  elapsed time.
- `DeleteTimer(label)` — Remove a timer from the map.

Example — timing stages of the miner loop:

```c++
#include <util/time.h>

extern MilliTimer g_timer;

void ThreadStakeMiner(...)
{
    std::string function = __func__ + std::string(": ");

    // Init the "miner" timer; enable logging if MISC category is active
    g_timer.InitTimer("miner", LogInstance().WillLogCategory(BCLog::LogFlags::MISC));

    // ... do work ...
    g_timer.GetTimes(function + "SelectCoinsForStaking", "miner");

    // ... do more work ...
    g_timer.GetTimes(function + "CreateCoinStake", "miner");

    // ... etc ...
    g_timer.GetTimes(function + "ProcessBlock", "miner");
}
```

With logging enabled, each `GetTimes` call emits a line like:

```
INFO: GetTimes: timer miner: ThreadStakeMiner: CreateCoinStake: elapsed time: 1234 ms, time since last check: 56 ms.
```

The `g_timer` instance is also used during initialization
([`src/init.cpp`](/src/init.cpp)) to measure startup phases. For simple
single-point timings, using `GetTimeMillis()` directly is lighter weight than
constructing a `MilliTimer`.

#### Where to create the label

**Create a timer at the outermost function of the operation being timed, in the
same translation unit as the code that reads it. If a second caller can reach the
readers without passing through the creator, the label is in the wrong place.**

This is the one recurring hazard of the class, and it comes from an asymmetry that
is easy to miss: the label's lifetime is scoped by *control flow*, while the
`GetTimes` calls that consume it are placed by *lexical* convenience. Nothing ties
the two together, so an entirely reasonable-looking pair of edits can leave readers
running on paths where the label was never created. `GetTimes` then returns a zeroed
timer and warns — the measurement is silently useless and `debug.log` fills at
default level, because the warning is a `LogPrintf` rather than a category.

Two real instances, both fixed:

- The `"miner"` label is created inside `StakeMiner()`'s loop, but
  `SelectCoinsForStaking()` and `AvailableCoinsForStaking()` in
  [`src/wallet/wallet.cpp`](/src/wallet/wallet.cpp) read it — and they are also
  called from the staking-difficulty path, which the GUI polls. Every poll warned.
  Fixed by honouring the `fMiner` flag those functions already take, so the reads
  only happen on the staking path.
- The `"buildPollTable"` label was created by `PollResultToJson()` in
  [`src/rpc/voting.cpp`](/src/rpc/voting.cpp), an RPC that never reads it, while all
  ten readers live in the vote-resolution engine
  ([`src/gridcoin/voting/result.cpp`](/src/gridcoin/voting/result.cpp)). The
  poll-result cache and the GUI reach that engine without the RPC, so every phase of
  every poll resolution warned. Fixed by creating the label in
  `PollResult::BuildFor()`, the engine's outermost entry.

`"default"` is read from four files and is nonetheless safe, but only because it is
created in `main()` and therefore lives for the whole process. Do not treat that as
the pattern to copy — it is the exception that a process-lifetime owner buys.

The warning names both the label and the log string, so a recurrence identifies its
own culprit rather than requiring every call site to be enumerated by hand. Note
that a missing timer is deliberately *not* auto-created on read: that would turn a
loud bug into a quietly meaningless first measurement, which is worse in a tool
whose only job is measurement.

### Sanitizers

Gridcoin Core can be compiled with various "sanitizers" enabled, which add
instrumentation for issues regarding things like memory safety, thread race
conditions, or undefined behavior. These sanitizers have runtime overhead,
so they are most useful when testing changes or producing debugging builds.
Sanitizers are actively used in CI (see `.github/workflows/cmake_quality.yml`).

To build with AddressSanitizer (ASan) and UndefinedBehaviorSanitizer (UBSan)
the way the CI sanitizer job does, pass the flags via `CMAKE_C_FLAGS`,
`CMAKE_CXX_FLAGS` and the linker flags:

```bash
SAN="-fsanitize=address,float-divide-by-zero,integer,undefined -fno-omit-frame-pointer -ftrivial-auto-var-init=pattern"
cmake -B build_asan \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_GUI=ON -DUSE_QT6=ON -DENABLE_MULTIPROCESS=ON -DENABLE_TESTS=ON \
  -DUSE_ASM=OFF \
  -DCMAKE_C_FLAGS="$SAN" \
  -DCMAKE_CXX_FLAGS="$SAN -DARENA_DEBUG" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,float-divide-by-zero,integer,undefined" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,float-divide-by-zero,integer,undefined"
cmake --build build_asan -j $(nproc)

# Run the tests with the options and suppression files CI uses:
build_asan/test/with_sanitizer_env.py ctest --test-dir build_asan --output-on-failure
```

`with_sanitizer_env.py` is generated into every build with tests. It runs its
arguments with the sanitizer options and suppression files the CI jobs use,
leak checking included, and any option already in the environment wins, e.g.
`ASAN_OPTIONS=detect_leaks=0 build_asan/test/with_sanitizer_env.py ctest ...`.
It also works for running a single binary or a daemon by hand. Do not set
`malloc_context_size=0`: it removes the allocation and free stacks from every
use-after-free report, and it stops LeakSanitizer from reporting anything.

A Debug build defines `DEBUG_LOCKORDER`, so the runtime lock checks run too, as
in the CI job.

`integer` is a Clang sanitizer, so the recipe selects Clang, as the CI job does.
It reports behaviour that is defined but usually unintended: unsigned
wrap-around, and implicit conversions that change a value. The places that
mean it, mostly hash arithmetic and dependencies, are listed in
`test/sanitizer_suppressions/ubsan`. A new report is a finding: fix the code, or
add a suppression that names the function and says why the wrap is intended.

To build with ThreadSanitizer (TSan) instead:

```bash
cmake -B build_tsan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DENABLE_MULTIPROCESS=ON -DENABLE_TESTS=ON \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=thread"
cmake --build build_tsan -j $(nproc)

build_tsan/test/with_sanitizer_env.py ctest --test-dir build_tsan --output-on-failure
```

This is what the ThreadSanitizer CI job builds. Do not build TSan as Debug, and
do not add `ENABLE_DEBUG_LOCKORDER`: the lock-order checker records every lock
acquisition under one global mutex, so any two threads that take a lock are
ordered through it, and TSan treats their unsynchronised accesses as ordered
and does not report them.

Suppression files for known issues in dependencies are located in
`test/sanitizer_suppressions/` (lsan, tsan, ubsan).

Notes:
- `-DUSE_ASM=OFF` is recommended when using ASan, as the hand-written assembly
  can produce false positives. This also disables `USE_ASM_SCRYPT` (scrypt
  assembly). See `doc/cmake-options.md` for details on these flags.
- If you are compiling with GCC you will typically need to install corresponding
  "san" libraries, e.g. `libasan` for ASan, `libtsan` for TSan, and `libubsan`
  for UBSan.
- ASan and TSan are mutually incompatible and cannot be enabled at the same
  time. Refer to your compiler manual for details.

Additional resources:

 * [AddressSanitizer](https://clang.llvm.org/docs/AddressSanitizer.html)
 * [LeakSanitizer](https://clang.llvm.org/docs/LeakSanitizer.html)
 * [MemorySanitizer](https://clang.llvm.org/docs/MemorySanitizer.html)
 * [ThreadSanitizer](https://clang.llvm.org/docs/ThreadSanitizer.html)
 * [UndefinedBehaviorSanitizer](https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html)
 * [GCC Instrumentation Options](https://gcc.gnu.org/onlinedocs/gcc/Instrumentation-Options.html)
 * [Google Sanitizers Wiki](https://github.com/google/sanitizers/wiki)

Locking/mutex usage notes
-------------------------

The code is multi-threaded and uses mutexes and the
`LOCK` and `TRY_LOCK` macros to protect data structures.

Deadlocks due to inconsistent lock ordering (thread 1 locks `cs_main` and then
`cs_wallet`, while thread 2 locks them in the opposite order: result, deadlock
as each waits for the other to release its lock) are a problem. Compile with
`-DENABLE_DEBUG_LOCKORDER=ON` to get lock order inconsistencies reported in the
`debug.log` file.

### Lock macros

- **`LOCK(cs)`** — Acquires a single lock.
- **`LOCK2(cs1, cs2)`** — Acquires two locks **sequentially in argument order**
  (cs1 first, then cs2). Bitcoin Core later reimplemented `LOCK2` using
  `std::lock()` to provide deadlock avoidance regardless of argument order.
  This codebase does not use that approach — `LOCK2` is simply two sequential
  lock acquisitions. This means **argument order matters**: callers must list
  locks in the canonical order to prevent deadlocks. For example, always write
  `LOCK2(cs_main, cs_wallet)`, never `LOCK2(cs_wallet, cs_main)`.
- **`TRY_LOCK(cs, name)`** — Non-blocking lock attempt. It stays in the lock
  hierarchy on purpose: `DEBUG_LOCKORDER` records and checks its order like a
  blocking lock's, even though a try-lock cannot wait. With the canonical order
  applied throughout, a try-lock should never be *needed* to avoid a deadlock
  (upstream's position, bitcoin/bitcoin#9674, and the goal here), so a
  `TRY_LOCK` in the reverse order is usually a lock-order inversion compensated
  by a try, and whether its author knew that is exactly what the report exists
  to ask.
- **`TRY_LOCK_ORDER_EXEMPT(cs, name)`** — A non-blocking attempt that
  `DEBUG_LOCKORDER` leaves out of the hierarchy: no order is recorded into it
  and none is checked, while a blocking lock taken while it is held is still
  ordered against it. Use it only for a try-lock that gives up on the spot when
  it fails, never for one that retries until it succeeds (that waits after all),
  and say why at the site. The point of the split is that the exemption is
  explicit and reviewed: a `TRY_LOCK` reached for by someone unsure of the
  canonical order is still caught. The only sites that carry it are the net
  layer's per-node probes, and they carry it because the refactor that removes
  the need for them (per-node message queues in place of the scanning loops)
  has not happened yet, not because a try-lock is an acceptable way to live
  with an inversion. See "Known DEBUG_LOCKORDER reports that are not deadlocks"
  below for those sites and the argument behind each.

### Canonical lock ordering

When multiple locks must be held simultaneously, acquire them in the following
order to prevent deadlocks:

1. `cs_main` (blockchain state)
2. `cs_wallet` (wallet operations)
3. Subsystem-specific locks (e.g. `cs_poll_registry`, `cs_ScraperGlobals`)

`CWallet::m_capability_mutex`, which guards the wallet's issued capabilities
and its IPC capability slot, is a leaf: it may be taken under any of the locks
above, `cs_KeyStore` included, but no other lock is taken and nothing is called
out to while it is held. `CWallet::m_passphrase_turn_mutex`, which guards the
order in which passphrase attempts are checked, is a leaf too: no other lock is
taken under it, and nothing is called but lock-free reads of the shutdown flag
and the attempt's cancel token. A passphrase attempt waits for its turn on it,
so it is never taken under `cs_main` or `cs_wallet`.

This ordering applies regardless of whether you use `LOCK2` or separate `LOCK`
statements. The `DEBUG_LOCKORDER` build flag will detect violations at runtime
and report them in `debug.log`.

### Reading DEBUG_LOCKORDER output

When a lock ordering violation is detected, the output looks like this:

```
POTENTIAL DEADLOCK DETECTED
Conflict: 'cs_main' and 'cs_poll_registry' acquired in inconsistent orders.
  Current:    'cs_main' -> 'cs_poll_registry'
  Historical: 'cs_poll_registry' -> 'cs_main'

Historical lock stack (where the reverse order was first seen):
  #1 'cs_main' in src/main.cpp:200 (in thread 'main')  <--
  #2 'cs_poll_registry' in src/gridcoin/voting/registry.cpp:1057 (in thread 'main')  <--
  #3 'cs_main' in src/main.cpp:736 (in thread 'main')  (re-entrant, already held above)

Current lock stack (triggering this warning):
  #1 'cs_main' in src/gridcoin/gridcoin.cpp:636 (in thread '')  <--
  #2 'cs_poll_registry' in src/gridcoin/gridcoin.cpp:636 (in thread '')  <--
```

Key elements:
- **Conflict summary**: Names both locks and shows the two orderings that conflict.
- **Stack entries**: Numbered by acquisition order. `<--` marks the first occurrence of each conflicting lock.
- **Re-entrant flag**: When a lock appears as "already held above", the apparent
  inversion may be a false positive — the lock was already held higher in the stack,
  so the re-acquisition is harmless. This is common with `CCriticalSection`
  (recursive mutex) when a function that takes `LOCK(cs_main)` is called from code
  that already holds `cs_main`.

A thread that locks a non-recursive mutex (`Mutex`) it already holds, a double
lock, gets its own report: the banner `DOUBLE LOCK DETECTED`, then `Lock order:`
and the thread's lock stack, with ` (*)` before each entry of that mutex. A
recursive mutex (`RecursiveMutex`, `CCriticalSection`) may be locked again by
the thread that holds it and is not reported. A double lock never goes on: a
blocking lock would deadlock, and a try-lock of a `std::mutex` the thread holds
is undefined behaviour. The checker has two flags, the throw flag
(`SetLockOrderDebugThrowException`) and the abort flag
(`SetLockOrderDebugAbort`). On a double lock it aborts unless the throw flag is
set and the abort flag is not (as sync_tests' ThrowOnReport sets them); neither
the ASan step's lock-order check nor the functional log scan looks for this
banner, so in CI it fails through the abort, not through a log check. Before it
aborts it prints `Assertion failed: detected double lock for <entry>, details
in debug log.` on stderr.

### Known DEBUG_LOCKORDER reports that are not deadlocks

The checker records a `TRY_LOCK` acquisition in the lock-order graph exactly as
it records a blocking one: `push_lock()` in `src/sync.cpp` never consults the
try flag, which only decorates the printed stack with `(TRY)`. An ordering
whose second step is always a try-lock is therefore reported as a potential
deadlock even though the thread holding the first lock never waits for the
second, and a deadlock needs every thread in the cycle to wait.

This is the checker's oldest known limitation, not a discovery. Bitcoin Core's
checker, which this one descends from, exempted a try-lock as the second lock
from December 2014 (bitcoin/bitcoin#5515) and removed that exemption in
February 2017 (bitcoin/bitcoin#9674, "Always enforce strict lock ordering (try
or not)") as a discipline choice: upstream's code was by then close to using
the canonical order inside try-locks as well, so a try-lock in the reverse
order is reported as a violation of the hierarchy, not because it can wait.
Upstream still reports them that way, and so does this tree. Gridcoin's #779
(December 2017) is this very report on the same locks under their pre-CConnman
names, `cs_vNodes`, `pto->cs_vSend (TRY)` and `cs_main (TRY)`; it aborted the
client under `--enable-debug` for two years and is why the checker here was
changed in 2021 (594658bb0) to report and continue rather than assert.

The net layer produced three such reports on a `DEBUG_LOCKORDER` daemon as soon
as it exchanged messages with a peer, so they showed up in any functional test
that connected two nodes, until the socket handler's probes were marked
`TRY_LOCK_ORDER_EXEMPT` (see the end of this section). They never reach CI: the Sanitizers job runs the
functional suite too (`ctest` registers it for every native build with Python
3) under the same checker, but a daemon writes its reports to its own
`debug.log`, in a directory the harness removes when the test passes, and the
job's gate reads the `ctest` log, where only the unit binary's reports appear.
The reports are:

```
Conflict: 'm_nodes_mutex' and 'pnode->cs_vRecvMsg' acquired in inconsistent orders.
Conflict: 'pnode->cs_vSend' and 'pnode->cs_vRecvMsg' acquired in inconsistent orders.
Conflict: 'm_nodes_mutex' and 'cs_vRecvMsg' acquired in inconsistent orders.
```

The two sides are the socket handler (`grc-net`) and the message handler
(`grc-msghand`) in `src/net.cpp`:

- The socket handler holds `m_nodes_mutex` while it decides whether a
  disconnected node can be deleted, and takes that node's `cs_vSend`,
  `cs_vRecvMsg` and `cs_inventory` with `TRY_LOCK`, skipping the node if any is
  contended. Its receive and send passes run on a snapshot of the node list with
  `m_nodes_mutex` released and again only `TRY_LOCK` the per-node locks;
  `CNode::CloseSocketDisconnect()` try-locks `cs_vRecvMsg` to drain the buffer.
  Every `(TRY)` entry in the reports' "Current" stacks is one of these.
- The message handler try-locks `cs_vRecvMsg` and then, inside
  `ProcessMessages()`, takes `cs_main`, `m_nodes_mutex` (through the `CConnman`
  node-access API: `CheckIncomingNonce`, `ForEachNode`, `GetNodeCount`,
  `RelayAddress`) and `cs_vSend` (through `PushMessage`) with blocking locks.
  That is the "Historical" order in the reports, and it is the one that can
  wait. It then try-locks `cs_main` and, only if that succeeded, try-locks
  `cs_vSend` around `SendMessages()`.

No cycle can close, because of two invariants the net code keeps:

1. **A thread that holds `m_nodes_mutex` or `cs_main` takes `cs_vRecvMsg` only
   with `TRY_LOCK`.** There is no blocking `LOCK(cs_vRecvMsg)` in the tree. The
   message handlers in `src/net_processing.cpp` that need it run inside
   `ProcessMessages()`, which is entered with the lock held, and are annotated
   as requiring it.
2. **A thread that holds `cs_vSend` never waits for `m_nodes_mutex` or
   `cs_main`.** `SendMessages()` and `SocketSendData()` take neither, and
   `PushMessage()` holds `cs_vSend` only around the message framing. The
   message handler acquires `cs_main` by `TRY_LOCK` *before* `cs_vSend`, which
   is what retired the old `sendalert` deadlock: the RPC thread blocks on
   `cs_vSend` in `CAlert::RelayTo()` while holding `m_nodes_mutex`, and the
   handler no longer holds `cs_vSend` while waiting for `cs_main`.

   The handler does wait for one lock under `cs_vSend`: `SendMessages()`'s
   wallet lookup takes `cs_wallet`. So `cs_vSend` is not a leaf. A fan-out
   that blocks on `cs_vSend` under `m_nodes_mutex` would close
   `cs_wallet` -> `m_nodes_mutex` -> `cs_vSend` -> `cs_wallet` with any thread
   relaying a transaction under `cs_wallet`. Every such fan-out therefore
   holds `cs_main`, which excludes the handler, and goes through
   `ForEachNodeUnderLock`, which requires it. The lock rule on
   `CConnman::ForEachNode` states this for callbacks.

The blocking nestings that do exist, `cs_vSend` under `cs_main` plus
`m_nodes_mutex` in the alert relays and in the getblocks fan-out of
`src/node/chainman.cpp`, are therefore one-directional: nothing holds
`cs_vSend` and waits for `m_nodes_mutex` or `cs_main`. Keep both invariants
when touching the net code; a change that turns one of the socket handler's `TRY_LOCK`s into a
`LOCK`, or takes `m_nodes_mutex` from inside `SendMessages()`, creates the
deadlock the reports describe.

The five socket-handler probes, the three in the delete-disconnected pass, the
one in event registration and the drain in `CloseSocketDisconnect()`, carry
`TRY_LOCK_ORDER_EXEMPT`, so the checker records no order into them and these
reports no longer appear. That is the whole of the exemption: plain `TRY_LOCK`
stays in the hierarchy, so a try-lock added in the reverse order anywhere else
is still reported (that is the case worth catching: an inversion compensated
by an uncontrolled try, by someone who has not read this far), and so is a
blocking lock taken while one of the marked probes is held. The message handler's own try-locks need no mark, since nothing
is held before them and no reverse edge exists. The two invariants above are
still what keeps the blocking nestings one-directional, and the probes are the
only sites that meet the keyword's contract: each gives up on the spot. The
scanning loops themselves last until the net refactor (the CConnman and
PeerManager backport line that #2558 started) replaces them with per-node
message queues. A report between these locks whose "Current" stack shows a
blocking or a plain `(TRY)` acquisition, rather than `(TRY, order-exempt)`, is a
real finding.

Re-architecting the core code so there are better-defined interfaces
between the various components is a goal, with any necessary locking
done by the components (e.g. see the self-contained `CKeyStore` class (in `src/keystore.h`)
and its `cs_KeyStore` lock for example).

### Clang thread-safety analysis

Clang ships a static thread-safety analyzer that checks the `GUARDED_BY`,
`EXCLUSIVE_LOCKS_REQUIRED` and related annotations at compile time — it
verifies that a guarded variable is only touched while the right lock is
held, and that a function annotated as requiring a lock is only called with
that lock held. It is complementary to `DEBUG_LOCKORDER`: that flag checks
lock *ordering* at runtime, the analyzer checks lock *coverage* at compile
time.

The analyzer only runs under Clang (and Apple Clang). **gcc ignores the
annotations entirely**, so a gcc-only build never exercises them — a missing
or stale annotation compiles cleanly. The build system auto-enables
`-Wthread-safety` whenever the compiler supports it; by default the
diagnostics are warning-only.

**Do a Clang build before opening a PR** so the analyzer runs against your
changes. `build_targets.sh` honors the `CC` / `CXX` environment variables:

```bash
CC=clang CXX=clang++ ./build_targets.sh TARGET=native BUILD_TYPE=RelWithDebInfo
```

The `Thread Safety (Clang)` job in `.github/workflows/cmake_quality.yml`
builds with `-DWERROR_THREAD_SAFETY=ON`, which promotes the thread-safety
diagnostics to hard errors — a PR that introduces an annotation violation
fails CI. To reproduce that gate locally, pass the same option to CMake:

```bash
cmake -B build -DCMAKE_CXX_COMPILER=clang++ -DWERROR_THREAD_SAFETY=ON ...
```

Threads
--------

Gridcoin is a multi-threaded application. Key threads include:

| Thread | Source | Description |
|--------|--------|-------------|
| `ThreadStakeMiner` | `src/miner.cpp` | Proof-of-stake block creation (calls `StakeMiner()`); launched from `AppInit2`, joined in `Shutdown()` before the block-file flush |
| `ThreadScraper` | `src/gridcoin/gridcoin.cpp` | Active scraper: downloads BOINC project stats and publishes signed manifests (mutually exclusive with subscriber) |
| `ThreadScraperSubscriber` | `src/gridcoin/gridcoin.cpp` | Subscriber: receives scraper manifests and runs convergence to build superblocks (mutually exclusive with scraper) |
| `ThreadSocketHandler` | `src/net.cpp` | Low-level socket I/O for P2P connections |
| `ThreadMessageHandler` | `src/net.cpp` | Processes incoming P2P messages |
| `ThreadOpenConnections` | `src/net.cpp` | Manages outbound peer connections |
| `ThreadDNSAddressSeed` | `src/net.cpp` | Resolves DNS seeds to bootstrap peer discovery |
| `ThreadDumpAddress` | `src/net.cpp` | Periodically dumps known peer addresses to `peers.dat` |
| RPC threads | `src/rpc/server.cpp` | Thread pool serving JSON-RPC requests |
| `grc-guistate` | `src/node/gui_cache.cpp` | The GUI state cache's timer thread: computes the state the GUI needs (under `cs_main`, on this thread) and pushes it to the subscribed GUI; runs only while a GUI is subscribed |
| Scheduler | `src/scheduler.cpp` | Runs deferred and periodic tasks |

Ignoring IDE/editor files
--------------------------

In closed-source environments in which everyone uses the same IDE, it is common
to add temporary files it produces to the project-wide `.gitignore` file.

However, in open source software such as Gridcoin Core, where everyone uses
their own editors/IDE/tools, it is less common. Only you know what files your
editor produces and this may change from version to version. The canonical way
to do this is thus to create your local gitignore. Add this to `~/.gitconfig`:

```
[core]
        excludesfile = /home/.../.gitignore_global
```

(alternatively, type the command `git config --global core.excludesfile ~/.gitignore_global`
on a terminal)

Then put your favourite tool's temporary filenames in that file, e.g.
```
# NetBeans
nbproject/
```

Another option is to create a per-repository excludes file `.git/info/exclude`.
These are not committed but apply only to one repository.

If a set of tools is used by the build system or scripts in the repository (for
example, lcov) it is perfectly acceptable to add its files to `.gitignore`
and commit them.

Development guidelines
============================

A few non-style-related recommendations for developers, as well as points to
pay attention to for reviewers of Gridcoin Core code.

General Gridcoin Core
----------------------

- New features should be exposed on RPC first, then can be made available in the GUI.

  - *Rationale*: RPC allows for better automatic testing. The test suite for
    the GUI is very limited.

- Make sure pull requests pass CI before merging.

  - *Rationale*: Makes sure that they pass thorough testing, and that the tester will keep passing
     on the master branch. Otherwise, all new pull requests will start failing the tests, resulting in
     confusion and mayhem.

  - *Explanation*: If the test suite is to be updated for a change, this has to
    be done first.

Wallet
-------

- Make sure that no crashes happen with run-time option `-disablewallet`.

- Include `db_cxx.h` (BerkeleyDB header) only when `ENABLE_WALLET` is set.

  - *Rationale*: Otherwise compilation of the disable-wallet build will fail in environments without BerkeleyDB.

General C++
-------------

For general C++ guidelines, you may refer to the [C++ Core
Guidelines](https://isocpp.github.io/CppCoreGuidelines/).

Common misconceptions are clarified in those sections:

- Passing (non-)fundamental types in the [C++ Core
  Guideline](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#Rf-conventional).

- Assertions should not have side-effects.

  - *Rationale*: Even though the source code is set to refuse to compile
    with assertions disabled, having side-effects in assertions is unexpected and
    makes the code harder to understand.

- If you use the `.h`, you must link the `.cpp`.

  - *Rationale*: Include files define the interface for the code in implementation files. Including one but
      not linking the other is confusing. Please avoid that. Moving functions from
      the `.h` to the `.cpp` should not result in build errors.

- Use the RAII (Resource Acquisition Is Initialization) paradigm where possible. For example, by using
  `unique_ptr` for allocations in a function.

  - *Rationale*: This avoids memory and resource leaks, and ensures exception safety.

C++ data structures
--------------------

- Never use the `std::map []` syntax when reading from a map, but instead use `.find()`.

  - *Rationale*: `[]` does an insert (of the default element) if the item doesn't
    exist in the map yet. This has resulted in memory leaks in the past, as well as
    race conditions (expecting read-read behavior). Using `[]` is fine for *writing* to a map.

- Do not compare an iterator from one data structure with an iterator of
  another data structure (even if of the same type).

  - *Rationale*: Behavior is undefined. In C++ parlor this means "may reformat
    the universe", in practice this has resulted in at least one hard-to-debug crash bug.

- Watch out for out-of-bounds vector access. `&vch[vch.size()]` is illegal,
  including `&vch[0]` for an empty vector. Use `vch.data()` and `vch.data() +
  vch.size()` instead.

- Vector bounds checking is only enabled in debug mode. Do not rely on it.

- Initialize all non-static class members where they are defined.
  If this is skipped for a good reason (i.e., optimization on the critical
  path), add an explicit comment about this.

  - *Rationale*: Ensure determinism by avoiding accidental use of uninitialized
    values. Also, static analyzers balk about this.
    Initializing the members in the declaration makes it easy to
    spot uninitialized ones.

```cpp
class A
{
    uint32_t m_count{0};
}
```

- By default, declare constructors `explicit`.

  - *Rationale*: This is a precaution to avoid unintended
    [conversions](https://en.cppreference.com/w/cpp/language/converting_constructor).

- Use explicitly signed or unsigned `char`s, or even better `uint8_t` and
  `int8_t`. Do not use bare `char` unless it is to pass to a third-party API.
  This type can be signed or unsigned depending on the architecture, which can
  lead to interoperability problems or dangerous conditions such as
  out-of-bounds array accesses.

- Prefer explicit constructions over implicit ones that rely on 'magical' C++ behavior.

  - *Rationale*: Easier to understand what is happening, thus easier to spot mistakes, even for those
  that are not language lawyers.

- Use `Span` as function argument when it can operate on any range-like container.

  - *Rationale*: Compared to `Foo(const vector<int>&)` this avoids the need for a (potentially expensive)
    conversion to vector if the caller happens to have the input stored in another type of container.
    However, be aware of the pitfalls documented in [span.h](../src/span.h).

```cpp
void Foo(Span<const int> data);

std::vector<int> vec{1,2,3};
Foo(vec);
```

- Prefer `enum class` (scoped enumerations) over `enum` (traditional enumerations) where possible.

  - *Rationale*: Scoped enumerations avoid two potential pitfalls/problems with traditional C++ enumerations: implicit conversions to `int`, and name clashes due to enumerators being exported to the surrounding scope.

- `switch` statement on an enumeration example:

```cpp
enum class Tabs {
    INFO,
    CONSOLE,
    GRAPH,
    PEERS
};

int GetInt(Tabs tab)
{
    switch (tab) {
    case Tabs::INFO: return 0;
    case Tabs::CONSOLE: return 1;
    case Tabs::GRAPH: return 2;
    case Tabs::PEERS: return 3;
    } // no default case, so the compiler can warn about missing cases
    assert(false);
}
```

*Rationale*: The comment documents skipping `default:` label, and it complies with `clang-format` rules. The assertion prevents firing of `-Wreturn-type` warning on some compilers.

Strings and formatting
------------------------

- Be careful of `LogPrint` versus `LogPrintf`. `LogPrint` takes a `category` argument, `LogPrintf` does not.

  - *Rationale*: Confusion of these can result in runtime exceptions due to
    formatting mismatch, and it is easy to get wrong because of subtly similar naming.

- Every log call (`LogPrintf`, `LogPrint`, `error`) writes exactly one line; the logger appends the
  newline. Do not end a format string with `\n`: it leaves a blank line in `debug.log`.

  - *Rationale*: This differs from Bitcoin Core on purpose. There the caller must append the `\n`,
    and a call that forgets it runs the next message, from whichever thread logs next, onto the same
    line without its timestamp, so two unrelated messages read as one. Starting a new line is the
    logger's job, not every caller's. When porting from Bitcoin Core, drop the trailing `\n` from its
    log calls.

- Use `std::string`, avoid C string manipulation functions.

  - *Rationale*: C++ string handling is marginally safer, less scope for
    buffer overflows, and surprises with `\0` characters. Also, some C string manipulations
    tend to act differently depending on platform, or even the user locale.

- Use `ParseInt32`, `ParseInt64`, `ParseUInt32`, `ParseUInt64`, `ParseDouble` from `util/strencodings.h` for number parsing.

  - *Rationale*: These functions do overflow checking and avoid pesky locale issues.

- Avoid using locale dependent functions if possible. You can use the provided
  [`lint-locale-dependence.sh`](/test/lint/lint-locale-dependence.sh)
  to check for accidental use of locale dependent functions.

  - *Rationale*: Unnecessary locale dependence can cause bugs that are very tricky to isolate and fix.

  - These functions are known to be locale dependent:
    `alphasort`, `asctime`, `asprintf`, `atof`, `atoi`, `atol`, `atoll`, `atoq`,
    `btowc`, `ctime`, `dprintf`, `fgetwc`, `fgetws`, `fprintf`, `fputwc`,
    `fputws`, `fscanf`, `fwprintf`, `getdate`, `getwc`, `getwchar`, `isalnum`,
    `isalpha`, `isblank`, `iscntrl`, `isdigit`, `isgraph`, `islower`, `isprint`,
    `ispunct`, `isspace`, `isupper`, `iswalnum`, `iswalpha`, `iswblank`,
    `iswcntrl`, `iswctype`, `iswdigit`, `iswgraph`, `iswlower`, `iswprint`,
    `iswpunct`, `iswspace`, `iswupper`, `iswxdigit`, `isxdigit`, `mblen`,
    `mbrlen`, `mbrtowc`, `mbsinit`, `mbsnrtowcs`, `mbsrtowcs`, `mbstowcs`,
    `mbtowc`, `mktime`, `putwc`, `putwchar`, `scanf`, `snprintf`, `sprintf`,
    `sscanf`, `stoi`, `stol`, `stoll`, `strcasecmp`, `strcasestr`, `strcoll`,
    `strfmon`, `strftime`, `strncasecmp`, `strptime`, `strtod`, `strtof`,
    `strtoimax`, `strtol`, `strtold`, `strtoll`, `strtoq`, `strtoul`,
    `strtoull`, `strtoumax`, `strtouq`, `strxfrm`, `swprintf`, `tolower`,
    `toupper`, `towctrans`, `towlower`, `towupper`, `ungetwc`, `vasprintf`,
    `vdprintf`, `versionsort`, `vfprintf`, `vfscanf`, `vfwprintf`, `vprintf`,
    `vscanf`, `vsnprintf`, `vsprintf`, `vsscanf`, `vswprintf`, `vwprintf`,
    `wcrtomb`, `wcscasecmp`, `wcscoll`, `wcsftime`, `wcsncasecmp`, `wcsnrtombs`,
    `wcsrtombs`, `wcstod`, `wcstof`, `wcstoimax`, `wcstol`, `wcstold`,
    `wcstoll`, `wcstombs`, `wcstoul`, `wcstoull`, `wcstoumax`, `wcswidth`,
    `wcsxfrm`, `wctob`, `wctomb`, `wctrans`, `wctype`, `wcwidth`, `wprintf`

- For `strprintf`, `LogPrint`, `LogPrintf` formatting characters don't need size specifiers.

  - *Rationale*: Gridcoin Core uses tinyformat, which is type safe. Leave them out to avoid confusion.

- Use `.c_str()` sparingly. Its only valid use is to pass C++ strings to C functions that take NULL-terminated
  strings.

  - Do not use it when passing a sized array (so along with `.size()`). Use `.data()` instead to get a pointer
    to the raw data.

    - *Rationale*: Although this is guaranteed to be safe starting with C++11, `.data()` communicates the intent better.

  - Do not use it when passing strings to `tfm::format`, `strprintf`, `LogPrint[f]`.

    - *Rationale*: This is redundant. Tinyformat handles strings.

  - Do not use it to convert to `QString`. Use `QString::fromStdString()`.

    - *Rationale*: Qt has built-in functionality for converting their string
      type from/to C++. No need to roll your own.

  - In cases where do you call `.c_str()`, you might want to additionally check that the string does not contain embedded '\0' characters, because
    it will (necessarily) truncate the string. This might be used to hide parts of the string from logging or to circumvent
    checks. If a use of strings is sensitive to this, take care to check the string for embedded NULL characters first
    and reject it if there are any (see `ParsePrechecks` in `strencodings.cpp` for an example).

Shadowing
--------------

Although the shadowing warning (`-Wshadow`) is not enabled by default (it prevents issues arising
from using a different variable with the same name),
please name variables so that their names do not shadow variables defined in the source code.

When using nested cycles, do not name the inner cycle variable the same as in
the upper cycle, etc.

Signed and unsigned comparisons
-------------------------------

Comparing a signed value with an unsigned one converts the signed value to
unsigned, so a negative value becomes a very large one and the comparison can
give the wrong answer. `-Wsign-compare` reports these. The answer is always to
fix the code, never to silence the warning.

- Evaluate the comparison by hand and make sure the signed side cannot be
  negative there. This matters most for `<`, `<=`, `>` and `>=`, where a
  negative value converted to unsigned reverses the result.
- Then convert the signed side to the unsigned type explicitly: a `static_cast`
  for a variable or an expression, a `U` suffix for a literal.
- Comment every such comparison, literals included, saying why the signed side
  cannot be negative, so that it is plain the comparison was checked:

  ```cpp
  // sign-compare checked: size() is size_t; 1U is a non-negative literal, so both sides are unsigned.
  BOOST_CHECK_EQUAL(entries.size(), 1U);
  ```

- A value that cannot be negative, such as a count, a size or a bit width,
  should have an unsigned type in the first place. `Fraction::BitWidth()`
  returns `unsigned int` for this reason. Fixing the type removes the mixed
  comparison instead of casting at it.

The compiler does not report every such comparison: it stays silent when the
signed side is a constant it can see is non-negative, as in `i < 63` with an
unsigned `i`. Apply the same rule there in code you write or change.

`BOOST_CHECK_EQUAL` and its relatives compare their two sides inside Boost.Test's
own templates, so a mixed-sign check is reported from a Boost.Test header. The
test build therefore compiles Boost.Test's headers as user headers, not system
headers, on every platform (see `src/test/CMakeLists.txt`), and they must stay
that way: as system headers they would hide these warnings. Warnings in
Boost.Test's own declarations, which are Boost's code, are silenced in
`src/test/boost_test_prelude.h` and nowhere else.

Threads and synchronization
----------------------------

- Prefer `Mutex` type to `RecursiveMutex` one

- Consistently use [Clang Thread Safety Analysis](https://clang.llvm.org/docs/ThreadSafetyAnalysis.html) annotations to
  get compile-time warnings about potential race conditions in code. A function states the locks it needs with an
  annotation on its declaration, not with a run-time assert:

  - In functions that are declared separately from where they are defined, the
    annotation goes on the declaration, in the header or the class. The
    analysis checks a call only against the annotations it can see at that
    call, so an annotation that is only on the definition in a .cpp file leaves
    every caller in another file, and every caller above the definition,
    unchecked. The definition may repeat it.

  - Do not use `AssertLockHeld`. It checks only at run time, only in a
    `-DENABLE_DEBUG_LOCKORDER=ON` build and only on the paths a test happens to
    run, and it aborts the node when it fires; the annotation is checked by
    every Clang build.

  - Where the analysis cannot follow a call, as through `std::function` or a
    boost::signals2 dispatch, annotate the callee (the lambda or the handler)
    and exempt only the shim that dispatches to it with
    `NO_THREAD_SAFETY_ANALYSIS`.

  - Where a function needs a lock on only some of its paths, take the lock on
    those paths. Taking a recursive lock the caller already holds does not
    block and adds no lock order.

  `test/lint/lint-lock-annotations.sh` checks the first two rules.

```C++
// miner.h
bool CreateGridcoinReward(CMutableTransaction& mtxCoinbase, CMutableTransaction& mtxCoinstake,
                          CBlock &blocknew, CBlockIndex* pindexPrev, int64_t &nReward,
                          GRC::Claim& claim) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

// miner.cpp
bool CreateGridcoinReward(
        CMutableTransaction& mtxCoinbase,
        CMutableTransaction& mtxCoinstake,
        CBlock &blocknew,
        CBlockIndex* pindexPrev,
        int64_t &nReward,
        GRC::Claim& claim)
{
    ...
}
```

```C++
// Example: a function that acquires cs_main internally
// validation.h
bool GetTransaction(const uint256& hash, CTransaction& tx, uint256& hashBlock);

// validation.cpp
bool GetTransaction(const uint256& hash, CTransaction& tx, uint256& hashBlock)
{
    LOCK(cs_main);
    ...
}
```

- Build and run tests with `-DENABLE_DEBUG_LOCKORDER=ON` to verify that no
  potential deadlocks are introduced.

- When using `LOCK`/`TRY_LOCK` be aware that the lock exists in the context of
  the current scope, so surround the statement and the code that needs the lock
  with braces.

  OK:
```c++
{
    TRY_LOCK(cs_vNodes, lockNodes);
    ...
}
```

  Wrong:
```c++
TRY_LOCK(cs_vNodes, lockNodes);
{
    ...
}
```

Scripts
--------------------------

### Shebang

- Use `#!/usr/bin/env bash` instead of obsolete `#!/bin/bash`.

  - [*Rationale*](https://github.com/dylanaraps/pure-bash-bible#shebang):

    `#!/bin/bash` assumes it is always installed to /bin/ which can cause issues;

    `#!/usr/bin/env bash` searches the user's PATH to find the bash binary.

  OK:
```bash
#!/usr/bin/env bash
```

  Wrong:
```bash
#!/bin/bash
```

Source code organization
--------------------------

- Implementation code should go into the `.cpp` file and not the `.h`, unless
  necessary due to template usage or when performance due to inlining is
  critical.

  - *Rationale*: Shorter and simpler header files are easier to read and reduce
    compile time.

- Use only the lowercase alphanumerics (`a-z0-9`), underscore (`_`) and hyphen
  (`-`) in source code filenames.

  - *Rationale*: `grep`:ing and auto-completing filenames is easier when using a
    consistent naming pattern. Potential problems when building on case-
    insensitive filesystems are avoided when using only lowercase characters in
    source code filenames.

- Every `.cpp` and `.h` file should `#include` every header file it directly
  uses classes, functions or other definitions from, even if those headers are
  already included indirectly through other headers.

  - *Rationale*: Excluding headers because they are already indirectly included
    results in compilation failures when those indirect dependencies change.
    Furthermore, it obscures what the real code dependencies are.

- Don't import anything into the global namespace (`using namespace ...`). Use
  fully specified types such as `std::string`.

  - *Rationale*: Avoids symbol conflicts.

- Terminate namespaces with a comment (`// namespace mynamespace`). The comment
  should be placed on the same line as the brace closing the namespace, e.g.

```c++
namespace mynamespace {
...
} // namespace mynamespace

namespace {
...
} // namespace
```

  - *Rationale*: Avoids confusion about the namespace context.

- Use `#include <primitives/transaction.h>` bracket syntax instead of
  `#include "primitives/transactions.h"` quote syntax.

  - *Rationale*: Bracket syntax is less ambiguous because the preprocessor
    searches a fixed list of include directories without taking location of the
    source file into account. This allows quoted includes to stand out more when
    the location of the source file actually is relevant.

- Use include guards to avoid the problem of double inclusion. Two conventions
  are in use:
  - Bitcoin-inherited headers retain the `BITCOIN_` prefix for upstream
    compatibility: `foo/bar.h` uses `BITCOIN_FOO_BAR_H`.
  - Gridcoin-specific headers use the `GRIDCOIN_` prefix: `gridcoin/foo.h`
    uses `GRIDCOIN_FOO_H`.

```c++
#ifndef GRIDCOIN_FOO_H
#define GRIDCOIN_FOO_H
...
#endif // GRIDCOIN_FOO_H
```

GUI
-----

- Do not display or manipulate dialogs in model code (classes `*Model`).

  - *Rationale*: Model classes pass through events and data from the core, they
    should not interact with the user. That's where View classes come in. The
    converse also holds: try to not directly access core data structures from
    Views.

- Avoid adding slow or blocking code in the GUI thread.

  Prefer to offload work from the GUI thread to worker threads (see
  `RPCExecutor` in console code as an example) or take other steps (see
  https://doc.qt.io/archives/qq/qq27-responsive-guis.html) to keep the GUI
  responsive.

  - *Rationale*: Blocking the GUI thread can increase latency, and lead to
    hangs and deadlocks.

- The GUI does not take `cs_main`. The core computes the state and pushes it.

  The rule, in jco's words: "Look blockchain and state machine stuff that
  requires cs_main should be done by the core at all times AND PUSHED to the
  GUI. The only exceptions are actions INITIATED BY THE USER, such as a spend,
  and similar that REQUIRE a momentary canonical lock on the core to complete
  the action properly. (The lock is taken in the core after the IPC boundary.)"

  What follows from it:

  - The GUI never takes `cs_main`, directly or through an `interfaces::` method
    that takes it. It reads the copy the core pushed (`GuiState` and the other
    pushed parts), which is held under a leaf lock and costs the GUI thread no
    wait on block connection.
  - A user action (a spend, a vote, an MRC submission) is the one exception.
    The lock is taken in the core, after the IPC boundary, for the action only.
    The action re-checks the state in the core and does not trust what the GUI
    last showed.
  - A push is computed by the core, never by the GUI: in SetBestChain's scope
    under the `cs_main` it already holds, or on the cache's own thread, which
    takes `cs_main` first. Updates triggered by blocks are at least four seconds
    apart, so a catch-up makes a few pushes and not one per block.
  - The GUI thread never blocks, even on a user action: the action runs off the
    GUI thread and reports back.
  - A rare race is never fixed with a lock that makes a freeze certain for
    every user who is syncing.

  In a monolithic build with `ENABLE_DEBUG_LOCKORDER`, the Qt main thread is
  marked, and taking `cs_main` on it logs a `GUI-THREAD-CS_MAIN` line with the
  file and line. The check only logs: it never aborts. Every such line is a
  place that still breaks the rule and is to be fixed, not silenced. A
  `-multiprocess` GUI is not marked, because it has no `cs_main`.

  - *Rationale*: Block connection holds `cs_main`, so a GUI thread that waits
    for it waits for the block in flight, and every click queued behind it
    stalls.

Subtrees
----------

Several parts of the repository are subtrees of software maintained elsewhere.

Some of these are maintained by active developers of Gridcoin Core, in which case changes should probably go
directly upstream without being PRed directly against the project. They will be merged back in the next
subtree merge.

Others are external projects without a tight relationship with our project. Changes to these should also
be sent upstream, but bugfixes may also be prudent to PR against Gridcoin Core so that they can be integrated
quickly. Cosmetic changes should be purely taken upstream.

There is a tool in `test/lint/git-subtree-check.sh` ([instructions](../test/lint#git-subtree-checksh)) to check a subtree directory for consistency with
its upstream repository.

Current subtrees include:

- src/leveldb
  - Upstream at https://github.com/google/leveldb ; Maintained by Google, but
    open important PRs to Core to avoid delay.
  - **Note**: Follow the instructions in [Upgrading LevelDB](#upgrading-leveldb) when
    merging upstream changes to the LevelDB subtree.

- src/crc32c
  - Used by leveldb for hardware acceleration of CRC32C checksums for data integrity.
  - Upstream at https://github.com/google/crc32c ; Maintained by Google.

- src/secp256k1
  - Upstream at https://github.com/bitcoin-core/secp256k1/ ; actively maintained by Core contributors.

- src/crypto/ctaes
  - Upstream at https://github.com/bitcoin-core/ctaes ; actively maintained by Core contributors.

- src/univalue
  - Upstream at https://github.com/bitcoin-core/univalue ; actively maintained by Core contributors, deviates from upstream https://github.com/jgarzik/univalue

Upgrading LevelDB
---------------------

Extra care must be taken when upgrading LevelDB. This section explains issues
you must be aware of.

### File Descriptor Counts

In most configurations, we use the default LevelDB value for `max_open_files`,
which is 1000 at the time of this writing. If LevelDB actually uses this many
file descriptors, it will cause problems with Gridcoin's `select()` loop, because
it may cause new sockets to be created where the fd value is >= 1024. For this
reason, on 64-bit Unix systems, we rely on an internal LevelDB optimization that
uses `mmap()` + `close()` to open table files without actually retaining
references to the table file descriptors. If you are upgrading LevelDB, you must
sanity check the changes to make sure that this assumption remains valid.

In addition to reviewing the upstream changes in `env_posix.cc`, you can use `lsof` to
check this. For example, on Linux this command will show open `.ldb` file counts:

```bash
$ lsof -p $(pidof gridcoinresearchd) |\
    awk 'BEGIN { fd=0; mem=0; } /ldb$/ { if ($4 == "mem") mem++; else fd++ } END { printf "mem = %s, fd = %s\n", mem, fd}'
mem = 119, fd = 0
```

The `mem` value shows how many files are mmap'ed, and the `fd` value shows you
many file descriptors these files are using. You should check that `fd` is a
small number (usually 0 on 64-bit hosts).

### Consensus Compatibility

It is possible for LevelDB changes to inadvertently change consensus
compatibility between nodes. When upgrading LevelDB, you should review the
upstream changes to check for issues affecting consensus compatibility.

For example, if LevelDB had a bug that accidentally prevented a key from being
returned in an edge case, and that bug was fixed upstream, the bug "fix" would
be an incompatible consensus change. In this situation, the correct behavior
would be to revert the upstream fix before applying the updates to Gridcoin's
copy of LevelDB. In general, you should be wary of any upstream changes affecting
what data is returned from LevelDB queries.

Scripted diffs
--------------

For reformatting and refactoring commits where the changes can be easily automated using a bash script, we use
scripted-diff commits. The bash script is included in the commit message and our CI job checks that
the result of the script is identical to the commit. This aids reviewers since they can verify that the script
does exactly what it is supposed to do. It is also helpful for rebasing (since the same script can just be re-run
on the new master commit).

To create a scripted-diff:

- start the commit message with `scripted-diff:` (and then a description of the diff on the same line)
- in the commit message include the bash script between lines containing just the following text:
    - `-BEGIN VERIFY SCRIPT-`
    - `-END VERIFY SCRIPT-`

The scripted-diff is verified by the tool `test/lint/commit-script-check.sh`. The tool's default behavior, when supplied
with a commit is to verify all scripted-diffs from the beginning of time up to said commit. Internally, the tool passes
the first supplied argument to `git rev-list --reverse` to determine which commits to verify script-diffs for, ignoring
commits that don't conform to the commit message format described above.

For development, it might be more convenient to verify all scripted-diffs in a range `A..B`, for example:

```bash
test/lint/commit-script-check.sh origin/master..HEAD
```

### Suggestions and examples

If you need to replace in multiple files, prefer `git ls-files` to `find` or globbing, and `git grep` to `grep`, to
avoid changing files that are not under version control.

For efficient replacement scripts, reduce the selection to the files that potentially need to be modified, so for
example, instead of a blanket `git ls-files src | xargs sed -i s/apple/orange/`, use
`git grep -l apple src | xargs sed -i s/apple/orange/`.

Also, it is good to keep the selection of files as specific as possible — for example, replace only in directories where
you expect replacements — because it reduces the risk that a rebase of your commit by re-running the script will
introduce accidental changes.

Some good examples of scripted-diff:

- [scripted-diff: Rename InitInterfaces to NodeContext](https://github.com/bitcoin/bitcoin/commit/301bd41a2e6765b185bd55f4c541f9e27aeea29d)
uses an elegant script to replace occurrences of multiple terms in all source files.

- [scripted-diff: Remove g_connman, g_banman globals](https://github.com/bitcoin/bitcoin/commit/8922d7f6b751a3e6b3b9f6fb7961c442877fb65a)
replaces specific terms in a list of specific source files.

- [scripted-diff: Replace fprintf with tfm::format](https://github.com/bitcoin/bitcoin/commit/fac03ec43a15ad547161e37e53ea82482cc508f9)
does a global replacement but excludes certain directories.

To find all previous uses of scripted diffs in the repository, do:

```
git log --grep="-BEGIN VERIFY SCRIPT-"
```

Release notes
-------------

Release notes should be written for any PR that:

- introduces a notable new feature
- fixes a significant bug
- changes an API or configuration model
- makes any other visible change to the end-user experience.

Release notes should be added to a PR-specific release note file at
`/doc/release-notes-<PR number>.md` to avoid conflicts between multiple PRs.
All `release-notes*` files are merged into a single
[/doc/release-notes.md](/doc/release-notes.md) file prior to the release.

RPC interface guidelines
--------------------------

A few guidelines for introducing and reviewing new RPC interfaces:

- Method naming: use consecutive lower-case names such as `getrawtransaction` and `submitblock`.

  - *Rationale*: Consistency with the existing interface.

- Argument naming: use snake case `fee_delta` (and not, e.g. camel case `feeDelta`)

  - *Rationale*: Consistency with the existing interface.

- Use the JSON parser for parsing, don't manually parse integers or strings from
  arguments unless absolutely necessary.

  - *Rationale*: Introduces hand-rolled string manipulation code at both the caller and callee sites,
    which is error-prone, and it is easy to get things such as escaping wrong.
    JSON already supports nested data structures, no need to re-invent the wheel.

  - *Exception*: AmountFromValue can parse amounts as string. This was introduced because many JSON
    parsers and formatters hard-code handling decimal numbers as floating-point
    values, resulting in potential loss of precision. This is unacceptable for
    monetary values. **Always** use `AmountFromValue` and `ValueFromAmount` when
    inputting or outputting monetary values. The only exceptions to this are
    `prioritisetransaction` and `getblocktemplate` because their interface
    is specified as-is in BIP22.

- Missing arguments and 'null' should be treated the same: as default values. If there is no
  default value, both cases should fail in the same way. The easiest way to follow this
  guideline is to detect unspecified arguments with `params[x].isNull()` instead of
  `params.size() <= x`. The former returns true if the argument is either null or missing,
  while the latter returns true if it is missing, and false if it is null.

  - *Rationale*: Avoids surprises when switching to name-based arguments. Missing name-based arguments
  are passed as 'null'.

- Try not to overload methods on argument type. E.g. don't make `getblock(true)` and `getblock("hash")`
  do different things.

  - *Rationale*: This is impossible to use with `gridcoinresearchd`, and can be surprising to users.

  - *Exception*: Some RPC calls can take both an `int` and `bool`, most notably when a bool was switched
    to a multi-value, or due to other historical reasons. **Always** have false map to 0 and
    true to 1 in this case.

- Don't forget to fill in the argument names correctly in the RPC command table.

  - *Rationale*: If not, the call can not be used with name-based arguments.

- Add every non-string RPC argument `(method, idx, name)` to the table `vRPCConvertParams` in `rpc/client.cpp`.

  - *Rationale*: `gridcoinresearchd` and the GUI debug console use this table to determine how to
    convert a plaintext command line to JSON. If the types don't match, the method can be unusable
    from there.

- An RPC method must either be a wallet method or a non-wallet method. Do not
  introduce new methods that differ in behavior based on the presence of a wallet.

  - *Rationale*: As well as complicating the implementation and interfering
    with the introduction of multi-wallet, wallet and non-wallet code should be
    separated to avoid introducing circular dependencies between code units.

- Try to make the RPC response a JSON object.

  - *Rationale*: If an RPC response is not a JSON object, then it is harder to avoid API breakage if
    new data in the response is needed.

- Be aware of RPC method aliases and generally avoid registering the same
  callback function pointer for different RPCs.

  - *Rationale*: RPC methods registered with the same function pointer will be
    considered aliases and only the first method name will show up in the
    `help` RPC command list.

  - *Exception*: Using RPC method aliases may be appropriate in cases where a
    new RPC is replacing a deprecated RPC, to avoid both RPCs confusingly
    showing up in the command list.

- Use clearly invalid Base58Check addresses for `RPCExamples` help
  documentation.

  - *Rationale*: Prevent accidental transactions by users.

- Use the `UNIX_EPOCH_TIME` constant when describing UNIX epoch time or
  timestamps in the documentation.

  - *Rationale*: User-facing consistency.

### RPC heritage ledger (backport hygiene)

Gridcoin's RPC layer began as a port of Bitcoin Core's. Years of divergence later,
"is this RPC the same as upstream?" no longer has a yes/no answer at the folder level —
some RPCs are faithful ports, some share upstream's name and argument list but have a
Gridcoin-specific wrinkle inside, and many have no upstream analogue at all. To make that
relationship explicit and *enforced* (rather than a comforting fiction of separation),
every registered RPC carries its classification as a **column on its `vRPCCommands[]` row**
in `src/rpc/server.cpp` — `{ "name", &impl, cat, &help, heritage_<bucket>, "<fp>", access_<class> }`. The
`CRPCCommand` constructor makes all fields mandatory, so a command cannot be registered
without a bucket or an access class (classify-at-birth, compiler-enforced). `test/lint/lint-rpc-heritage.py`
(run by `lint-all.sh`) reads that column — the same table the dispatcher reads — and
re-checks the surface fingerprint. The human-readable roll-up is
[`doc/rpc-heritage.md`](rpc-heritage.md) (issue #3069; this supersedes the folder-isolation
goal of the old issue #1142, which was found to be artificial and to provide false comfort).

**Four buckets:**

- `pure-upstream` — behaviorally faithful to current upstream; an upstream change can be
  taken with normal care. Any difference is a *rote* Gridcoin substitution (e.g.
  `GRC::BlockFinder::FindByHeight(h)` where upstream writes `active_chain[h]`) or purely
  cosmetic (e.g. `getblockhash`'s arg is named `index`, upstream's `height` — same
  contract). Fingerprint-tracked.
- `mixed` — shares upstream's name/surface but has a real divergence a naive backport will
  trip over: a retained API upstream deleted, a Gridcoin-only output field, a forked helper.
  Carries a prose `-- diverges:` note describing the hazard. Fingerprint-tracked. Example:
  `setban` keeps the `BanReason` enum upstream removed (and serializes it to `banlist.dat`),
  so copying an upstream `setban` patch verbatim won't compile and would change the on-disk
  format.
- `removed-upstream` — upstream-derived, but current upstream has **deleted** the RPC
  (legacy/BDB-wallet sunset: `dumpprivkey`/`importwallet`/`sethdseed`/…; the `CAlert` system;
  the legacy account family; the `signrawtransaction` split). No *current* backport target
  exists, so it isn't `mixed` — but it's a frozen Bitcoin-lineage fork, not Gridcoin-native, so
  it isn't `pure-gridcoin` either. **Fingerprint-tracked**, a sibling of `mixed`: the point is
  that we may still be *behind* the last valid pre-removal upstream version, and a deliberate
  pull up to that version (if we choose to keep maintaining the RPC rather than retire it as
  upstream did) must be a **controlled, re-confirmed** change — exactly what the tripwire
  enforces. Carries a `-- diverges:` note (e.g. `dumpprivkey` is *extended* beyond its legacy
  upstream: extra `dump_hex` arg + object output vs upstream's bare WIF string).
- `pure-gridcoin` — no current upstream analogue *by function* (beacon, superblock, scraper,
  MRC, voting, sidestake, …). **Not** fingerprinted — there is nothing upstream to drift from.
  A pure-gridcoin RPC whose *name* nonetheless collides with an unrelated upstream RPC (e.g.
  `getblockstats`, `generate`, the `getmininginfo` alias) carries a prominent "do NOT port"
  name-collision note, so a same-named upstream change is never mistakenly applied here.

**The classification rule — rote substitution vs. decision:** an RPC is `pure-upstream` if
porting an upstream change to it requires only substitutions a Gridcoin dev makes
reflexively; it is `mixed` if the divergence forces a *non-obvious decision* (what to do
with a retained enum, a forked formatter, an extra output key). When in doubt, `mixed` —
under-stating a divergence is the dangerous direction.

**The surface fingerprint:** `fp = sha256("ARGS:" + args[in RPCHelpMan declaration order] +
"|KEYS:" + sorted(result pushKV keys, gathered by cycle-safe recursive descent through
called result-builder helpers))[:12]`. The recursive descent means **nested schemas are
captured**: a transaction RPC that renders a Gridcoin contract payload inherits the
contract's keys (`cpid`, `magnitude`, `choices`, …), so the fingerprint reflects the full
observable surface, not just the top level. Any fingerprinted RPC (pure-upstream, mixed, or
removed-upstream) whose output the literal-key capture cannot represent — a dynamically-keyed object (e.g.
`logging`'s `pushKV(category, active)`) or a positional array of scalars (e.g.
`getrawmempool`) — uses `fp=manual` instead, and its drift is reviewed by hand. The
JSON-RPC error envelope (`JSONRPCError`'s `code`/`message`) is deliberately excluded from
the captured surface — it is reached from nearly every RPC via `throw` and is not part of
any success result.

**Why we "freeze-dry" the `pure-upstream` bucket.** We are *not* continuously chasing
upstream. A `pure-upstream` RPC is deliberately pinned in its current — often stale —
state, and the fingerprint freeze-dries that surface as it stands today. The value is
realized the moment someone *modernizes* one toward upstream: the surface changes, the
fingerprint drifts, and the heritage lint fails. **That failure is the point.** It forces
the modernizer through a mindful re-classification: is the RPC still a faithful port (just
re-stamp the fp), or did the act of modernizing introduce a Gridcoin-specific wrinkle that
makes it `mixed` (re-bucket and write a `diverges` note)? Without the freeze-dry, an RPC
could silently slide from "faithful port" to "quietly forked" with nobody noticing until a
future backport broke in a surprising way. The lint converts that silent drift into a
required, documented decision.

**Responding to a heritage-lint failure:**

- *"surface fingerprint drift (row heritage_fp=X, recomputed Y)"* — you changed an RPC's
  input args or output keys. **Do not** just paste `Y` over `X` to silence it; that throws
  away the whole mechanism. Instead: (1) re-confirm the bucket — did the change keep the RPC
  faithful to upstream, or introduce/remove a Gridcoin divergence? (2) if the bucket changed,
  update the row's `heritage_<bucket>` and, for `mixed`/`removed-upstream`, refresh the
  `diverges` note in `doc/rpc-heritage.md`. (3) update the row's `heritage_fp` to the
  recomputed value **and** the matching row in `doc/rpc-heritage.md` (the lint checks the two
  agree, per-row).
- *new RPC won't compile* — `CRPCCommand` requires a `heritage_<bucket>`, a `heritage_fp` and an
  `access_<class>` on the row; that's classify-at-birth. Pick the access class (`access_elevate` if
  the RPC signs, reveals or writes keys, moves or redirects value or widens exposure; see the RPC
  Heritage Ledger section of `CLAUDE.md`), pick the bucket, run the lint to get the fingerprint, fill
  both in, and add a `doc/rpc-heritage.md` row (`pure-gridcoin` takes an empty `heritage_fp`).
- *"result-builder reachable from an RPC only at depth N > MAX_DESCENT"* — a contract-payload
  builder chain grew deeper than the descent cap; raise `MAX_DESCENT` in the lint so the
  fingerprint stops truncating that surface.
- *"command row did not parse into the heritage table"* — a `vRPCCommands[]` row's shape
  doesn't match `ROW_RE` (e.g. a malformed `heritage_fp`); fix the row, or update `ROW_RE` in
  the lint if the table format itself changed, so no RPC is silently unenforced.

### Entry-point access classes

`src/rpc/entry_point_classes.json` gives every RPC row and every capnp interface method
(keyed `Interface.method`) an access class and an effect. `test/lint/lint-entry-point-classes.py`,
run by `lint-all.sh` and as the CTest case `lint_entry_point_classes`, checks the file against
`src/rpc/server.cpp`, the schemas in `src/ipc/capnp/` and the IPC method bodies, and
`rpc_tests/every_rpc_row_matches_the_classification_file` checks it against the running RPC table.

Each entry is `{"class": C, "effect": E}` with the optional fields `kind` (the `CapabilityKind`
an Elevate IPC method opens), `authority`, `path` (`true` when the entry takes a path from the
caller), `minted_by` and `note`. The file is kept exactly as
`json.dumps(data, indent=2, sort_keys=True)` plus a newline; the lint rejects any other layout.

| Class | Meaning | Enforced by |
|---|---|---|
| `read_only` | Changes no core state, takes no caller path, reveals no key. | nothing to enforce |
| `free` | Changes core state that neither moves nor redirects value, nor widens who can reach the node or run code on it, nor moves secrets out. | nothing to enforce |
| `elevate` | Signs or reveals keys, writes key material, moves or redirects value (spend, fee, side stake, change address), widens network exposure, deletes or exports wallet files. Needs a capability or a standing full unlock. | RPC: the `CRPCTable::execute` gate. IPC: `CapabilityScope(..., <kind>)` in the method body. |
| `elevate` + `authority: passphrase_argument` | The entry verifies a wallet passphrase given as its own argument (unlock, passphrase change, `beginElevation`). | RPC column `access_elevate_inband`: the dispatcher does not gate it; the method verifies. IPC: no kind. |
| `elevate` + `authority: unencrypted_only` | Acts only on an unencrypted wallet, which always has its keys. | RPC column `access_elevate_unencrypted`: the dispatcher does not gate it, its help has no passphrase line, and the method refuses an encrypted wallet itself (`RPC_WALLET_WRONG_ENC_STATE`). IPC: no kind. |
| `settings` | `changesettings` and `Node.changeSettings`: the class of each setting applies. | `ChangeSettings()`, per setting |
| `dispatch` | `Node.executeRpcConsoleCommand`, and `Node.executeRpcConsoleSecretCommand` for the RPCs with passphrase parameters: the class of the RPC row carried applies. | the `CRPCTable::execute` gate (`CRPCTable::admit`, which the passphrase call runs before the method) |
| `elevated_handle` | A method of an object that only Elevate methods make (`FileSource`, `FileSink`). `minted_by` lists exactly the capnp methods that return that interface, as a result or in a `List` result, each of class `elevate`; while none does yet it is `[]`, and the entry's `note` says why. A result type the lint cannot resolve, or a struct result that carries an interface, fails it, so no handle is returned unseen. | the minting method's capability |
| `refuse` | Never performed: `Wallet.elevateWallet`, `Wallet.backupWallet` and `Wallet.backupConfigFile`, which always return false (`Wallet.beginBackup` streams a backup instead). | the method itself |

The effects are `read_only`, `state`, `value`, `keys` and `key_writer`. An effect of `value`,
`keys` or `key_writer` needs class `elevate`, `settings`, `dispatch`, `elevated_handle` or
`refuse`; an effect of `read_only` needs class `read_only`, or `free` with `"path": true`; and
class `read_only` needs effect `read_only` and no `path`.

**The baseline rule.** The plain GUI runs no RPC server, so `free` is limited to what a program
of the desktop account can already do, without the passphrase, to a monolithic wallet unlocked
for staking only (edit the config or settings file and restart, stop the node, lock the wallet,
manage peers), and to node-operator housekeeping that a restart or the owner can undo.
Everything else that changes state is `elevate`. The gate lives in `CRPCTable::execute` and in
the IPC method bodies, so HTTP RPC, the IPC console and the plain GUI with `-server=1` get the
same answer.

**Checklist:**

- A new RPC row takes `access_<class>` as its seventh field and an entry under `"rpc"` whose
  class matches it (`access_elevate_inband` is `elevate` with `"authority": "passphrase_argument"`;
  `access_elevate_unencrypted` is `elevate` with `"authority": "unencrypted_only"`;
  `access_elevate` is any other `elevate`). The help of an `access_elevate` row gains the line
  "Needs the wallet passphrase." from `CRPCTable`, so its description need not say so.
- A new capnp method takes an entry under `"ipc"`. An Elevate one without an authority names
  its `kind`, and its method body passes `CapabilityKind::<kind>` as an argument of the
  capability it opens: a `CapabilityScope` declaration, an `emplace()` into a
  `std::optional<CapabilityScope>`, or `RunUnderIpcCapability()`. The lint looks for the one
  definition of the method in the implementing class; a second definition of the same name there
  (an overload) needs an `EXEMPT` entry with the reason. A method on an interface that is not
  yet in the lint's `IMPLEMENTATIONS` map needs a line there naming the file and class that
  implement the interface.
- A new argument goes into one list of `init_tests/every_registered_argument_has_its_settings_class`,
  takes `ArgsManager::SETTING_FREE` if it is Free, and, if it is Refuse (any command, path, URL,
  RPC/IPC or process-mode option), gets a pattern in `share/gridcoin/refused-setting-keys.txt`.
  A `COMMAND_LINE_ONLY` argument must match a pattern.
- Every RPC and IPC method that `src/test/data/key_entry_points.json` lists as reaching the
  wallet's keys must be of class `elevate`, or `dispatch` for a console method, which reaches
  the keys only through the RPC it carries (that RPC's own row is `elevate`). The lint fails
  when that list is missing. Conversely, an entry here whose effect is `keys` or `key_writer`
  (other than an `elevated_handle`) must appear in that list, as a row the staking-only test
  drives or as a `*_not_rows` entry with its reason.
- When unsure of a class, choose `elevate`.

Functional tests
----------------

In addition to the C++ Boost unit tests under `src/test/`, there is a Python
end-to-end functional-test framework under `test/functional/` that starts real
`gridcoinresearchd` nodes in `-regtest` mode and drives them over JSON-RPC and
P2P. It is ported from Bitcoin Core v0.21.2 and adapted for Gridcoin's
proof-of-stake + premine model.

- How to run, environment variables, and regtest gotchas:
  [`test/functional/README.md`](../test/functional/README.md).
- Regtest mode itself (premine, ports, instant staking): [`doc/regtest.md`](regtest.md).
- Build with `-DENABLE_TESTS=ON` and run `ctest -R functional_tests`, or
  `cmake --build build --target check-functional`.

Conventions when adding a test:

- Name it by area prefix (`feature_`, `wallet_`, `mempool_`, `rpc_`, `p2p_`) and
  register it in `BASE_SCRIPTS` in `test/functional/test_runner.py`.
- Subclass `GridcoinTestFramework`; set `self.chain = "regtest"` and
  `self.setup_clean_chain = True`, and override `setup_network()` to bypass the
  base `createwallet` path (Gridcoin has a single default wallet). See
  `feature_regtest_staking.py` as the canonical template.
- Keep each test small and deterministic (pass `-staking=0` and advance the
  chain with explicit `generatetoaddress` calls).
- Strip unused function parameters/locals: the lint gate runs `vulture
  --min-confidence 100` over all tracked `*.py` and will fail on dead code.

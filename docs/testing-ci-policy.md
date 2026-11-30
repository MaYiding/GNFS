# Testing and CI Policy

This document is the source of truth for GNFS test timing tiers, CI selection, and timeout rules.

## Timing Baseline

The current baseline was measured on 2026-06-02 with AppleClang on macOS arm64, `GNFS_ENABLE_NATIVE_ARCH=OFF`, and separate Debug and Release CMake build directories.

| Build | Command | Result |
|---|---|---|
| Debug | `ctest --test-dir build-timing-debug --output-on-failure --parallel <cpu>` | 143 passed, 4 timeout-only failures, 2 disabled |
| Debug timeout rerun | `ctest --test-dir build-timing-debug --tests-regex "^(DistributedSieve\|Integration\|BucketPrefetch\|API)$" --parallel 1 --timeout 900` | 4 passed |
| Release | `ctest --test-dir build-timing-release --output-on-failure --parallel <cpu>` | 147 passed, 2 disabled |

The Debug failures were not assertion failures. They were timeout mismatches caused by high parallel CTest contention and hard per-test `TIMEOUT` properties. The affected tests passed when rerun individually:

| Test | Debug single-run | Release parallel | New tier |
|---|---:|---:|---|
| `DistributedSieve` | 16.98s | 5.07s | `fast` |
| `Integration` | 5.70s | 3.52s | `fast` |
| `BucketPrefetch` | 11.73s | 4.13s | `fast` |
| `API` | 71.01s | 11.90s | `slow` |

Longest measured enabled tests:

| Test | Debug | Release | Tier |
|---|---:|---:|---|
| `FactorWithKleinjung` | 282.40s | 94.93s | `slow` |
| `Kleinjung` | 238.53s | 60.85s | `slow` |
| `RegressionGate` | 92.45s | 23.01s | `gate` |
| `KleinjungLarge` | 75.55s | 18.99s | `heavy` |
| `GNFS_E2E` | 46.60s | 3.64s | `slow` |

## Tier Rules

| Tier | Definition | CI placement |
|---|---|---|
| `instant` | Isolated unit or helper correctness tests. Single-run target is under 5s on Debug. | Cross-platform PR matrix, ASan/UBSan, coverage; selected concurrency tests under TSan |
| `fast` | Medium integration or resource-sensitive helper tests. Single-run target is under 30s on Debug. | Release PR matrix on Linux, macOS, and Windows |
| `gate` | Multi-size correctness gate, especially 17/27/40/81-bit pipeline coverage. | Linux Release deep gate |
| `slow` | Real GNFS or API pipeline tests. Debug may take 30s to 5min. | Linux Release deep gate, targeted platform-specific PR lanes, nightly, local pre-merge |
| `heavy` | Long algorithmic or size-sensitive tests. | Manual, the nightly GNFS evidence ladder, never required PR |
| `bench` | Informational benchmark tests. | Benchmark workflow only, non-blocking |
| `stress` | 50/60-digit stress tests. | Manual, the non-blocking 50-digit evidence job of a manual nightly run, or a dedicated long-run workflow |

Do not classify a test from Release timing alone. Debug, sanitizer, coverage, Windows, and high CTest parallelism can change runtime by an order of magnitude.

One test is a documented exception to the `fast` definition. `SchirokauerPrecisionE2E` is a complete forced-GNFS factorization of an 81-bit semiprime through `Pipeline::run()`, which the table places in `slow` by kind. It carries the `fast` label on purpose, so that all four Release PR lanes run it: Linux gcc on Ubuntu 24.04 and 22.04, macOS clang, and Windows MSVC. A `slow` test without its own platform lane reaches the PR workflow only through the Linux Release deep gate. The exception is confined to that placement. CTest runs `fast` on Release builds only, so CI never exercises the Debug target of the tier on it, and a local `./scripts/test.sh module linalg` or `changed` run, which builds Debug by default, pays the Debug cost of the pipeline inside the 180-second budget. Keep the exception to this one test: a new real-pipeline test belongs in `slow` unless a cross-platform PR lane is its point, and then it needs a paragraph here.

The four GNFS evidence ladder CTests also carry the `ladder` label, which is
not a tier. `unit` and `full` select every CTest with `ctest -R '.*'` and pass
`--label-exclude ladder`, so the ladder runs only where a job selects it by
name.

`HarnessHooks` aggregates isolated hook and runner CLI contracts, including
fresh interpreter, fixture, and reporting processes. It retains the `instant`
label so the existing Debug, sanitizer, coverage, and platform lanes still
execute every contract. CTest allows 60 seconds for the aggregate so the shell
and Python processes can finish when other tests share the runner.

`MarkdownLinkCheckerSelfTest` is the `instant` script contract for the
Markdown link checker. It runs `scripts/ci/check_markdown_links.py
--self-test` over a temporary directory, so it needs no build product, and
CTest allows it 10 seconds. `scripts/test.sh` maps the checker to `util`, so
`changed` runs the contract after an edit to the checker. Docs Integrity and
Script Checks run the same self-test, and Docs Integrity also scans the
tracked Markdown.

`HeaderReachabilityCheckerSelfTest` is the `instant` script contract for the
header reachability checker. It runs
`scripts/ci/check_header_reachability.py --self-test` over a temporary tree
and a Git checkout of it, so it needs no build product, and CTest allows it 10
seconds. Script Checks also run the real check: starting from every C and C++
source outside `tests/` and `bench/` and from each `/FI` forced include, it
follows `#include` lines and lists the headers under `include/gnfs` that
nothing reaches. `scripts/ci/production-unreachable-headers.txt` pins that
list with the gate that guards each header, so the check fails when an
unreachable header is not listed and when a listed header is reached, moved,
or deleted. A new header therefore goes into production, or into the list with
a comment that names its gate. `scripts/test.sh` maps the checker and the list
to `util`.

### Local Change Selection

The local `scripts/test.sh gate --quick` builds the binaries in
`scripts/test-catalog/smoke.txt` and the
process supervisor used by their timeout wrapper and CTest contract. The full
local `gate` also builds and runs `test_regression_gate`. CMake builds the
dependencies of the selected targets. `--no-build` uses existing binaries.

`scripts/test.sh changed --deep` adds mapped module dependencies and the API
contract to applicable change selections. It also selects `test_siqs_e2e` once
when a changed path maps directly to the `siqs` module, including
`tests/test_siqs_e2e.cpp`. Reaching SIQS only through another module's dependency
list does not select this E2E test. Ordinary `changed` and `smoke` keep their
existing selection.

The runner resolves the changed paths before building the selected module tests,
their CTest companions and any applicable E2E or 50-digit contract. It also
compiles default test executables whose CMake source list contains a directly
changed file. Both names of a renamed file participate in selection. When a
directly changed source belongs to an executable marked `EXCLUDE_FROM_ALL`,
the runner requests the native default build so the generator decides whether
another target requires it. Test execution follows the usual module or smoke
selection. Clean trees and unmapped paths use the smoke build target.
`--no-build` uses the binaries
already present in the selected build directory. The runner and CMake share the
module test lists and one-level dependency map in
`scripts/test-catalog/modules.txt` (`module|tests|downstream modules`).

`module` builds the selected CMake module groups and the process supervisor.
Only `--slow` adds the module's slow binaries. CMake handles each group's
platform exclusions and CTest companions. The runner refreshes configuration
before filtering any additional Windows-unavailable binaries; only generated
`WIN32=1` metadata permits their exclusion. Repeated module requests retain
their test execution and report entries while build targets are deduplicated.
`watch module` and `watch changed` build the current selection directly, without
a preceding default build. Configuration or build failures stop that iteration
before tests execute.

The `changed` mode and its `diff` alias accept only one optional `--deep` mode
argument. Unsupported or repeated arguments fail before CMake configuration.
`--slow` belongs to `module`; passing it to `changed` is an error.

The SIQS E2E includes a native attempt with a 600-second budget; its runner and
CTest timeout remains 700 seconds to accommodate the other cases and setup.
Use `scripts/test.sh run test_siqs_e2e` or `scripts/test.sh module siqs --slow`
for an explicit selection. Local `changed --deep` does not enable every slow,
heavy, benchmark, or stress test. The Linux Release deep gate uses the separate
CI label selection described below.

### Release-active correctness checks

Release builds define `NDEBUG`, so the standard `assert()` macro is not a
correctness oracle in CI. New or modified correctness tests must use a check
that remains active in Release builds. The first migrated mathematical chain is
`Integer`, `IntPolynomial`, `LinearAlgebra`, and `SquareRoot`; these tests use
`GNFS_TEST_CHECK` from `tests/support/test_check.hpp` in every build type.
`IntegerScratchPool` also uses this check without undefining `NDEBUG`. It
verifies that warmed GMP limb storage survives a zero reset before refill,
alongside arithmetic parity and handle ownership.
The `HalfGCD`, `PolyKaratsuba`, `DivremSubquadratic`, `PolyNTT`, and
`PolySquare` arithmetic contracts also keep their exact parity, dispatch,
boundary, and environment-parsing checks active in Release builds.
The `SafeMath` contract keeps its runtime checks for full-width signed
absolute values and non-finite conversion active under `NDEBUG`; its
saturation-boundary and other compile-time `static_assert` checks remain
unchanged.
The `KrylovSequenceMmap` persistence, handle-lifecycle, and size-boundary
contract uses the same Release-active check and exercises the real Win32
file-mapping path on Windows instead of a platform stub. Arithmetic or native
file-offset sizes that cannot be represented must fail before creating or
truncating the requested path.
The `BWKrylovMmapIntegration` contract requires every returned dependency to
be valid and preserves bit-for-bit results across memory, mmap, and mmap+zip
storage. Its trace assertions prove that neither on-disk route fell back to the
scalar solver and that compressed scratch data was reopened, copied, and
removed.
The `LinearAlgebra` contract keeps Schirokauer Hensel lifts active in Release
at small and large accepted moduli, including `2^62` and `5^27`. Exact Integer
convolution checks the lifted factors independently, and public-map tests cover
odd-prime configurations separately from the GF(2) matrix prime policy.
Its non-monic cases use cubics whose leading coefficient is congruent to 3
modulo 4: one is unsplit modulo 2, the other splits into a linear and a
quadratic factor. Companion-matrix reference values and hard-coded columns
check both, and a matrix-builder case pins the counts of degenerate
Schirokauer rows and precision fallbacks at the default precision.
Two further matrix-builder cases cover the non-monic constraints. One checks
the pair-parity column for leading coefficients 3, 7, and 12, its absence for
1, 4, 9, and 36, the row value of merged relations, and that a merged row is
still the XOR of its constituents in every column. The other checks that an
even leading coefficient yields no Schirokauer column while the compensated
quadratic-character count stays in place, with odd leading coefficients as
controls. Both compare the in-memory and streaming builds.
`SchirokauerNonMonicE2E` is a `slow` end-to-end contract on the same two
polynomials. Each one must factor the 27-bit semiprime 100160063 through sieve,
filtering, matrix, dependencies, and square root. The Linux Release deep gate
runs it.
`NonMonicMatrixConstraintsE2E` is a `slow` end-to-end contract for the same
constraints. The even quadratic `2x^2 + x + 1` with `m = 14` must factor 407,
and the odd non-square cubic `7x^3 + 58x^2 + 213x + 143` with `m = 240` must
factor 100160063. Each matrix must carry the pair-parity column, and the even
fixture must also have no Schirokauer column. The Linux Release deep gate runs
it.
`SchirokauerPrecision` is an instant contract for the Schirokauer columns at
the default exponent, `k = 40`. One exact `Integer` reference lifts the root
of a linear factor to modulo 2^64 by Newton iteration and reads bit v+1 of
a - b·r directly, with v = v₂(a - b·r). Another takes the companion-matrix
power over exact integers for the unsplit path and for factors of degree two
or more, on a quadratic and on a cubic factor; the lifted factors that serve
as moduli are certified by an exact product first. Pairs that cover every
valuation from 0 to 38, the range in which the default exponent is exact, must
match the references with zero precision fallbacks, and a pair with v ≥ 39
must report one fallback with a zero column at the default exponent while the
reference column is 1 for half of them. The former default `k = 8` must report
one fallback for every pair with v ≥ 7 while the reference column is 1 for
half of them, pairs without a fallback must carry identical columns at both
exponents, the unsplit columns hard-coded in `LinearAlgebra` for `k = 8` must
hold unchanged, and stripping on the unsplit path must be exact up to 2^38 at
the default exponent.
`SchirokauerPrecisionE2E` is a `fast` end-to-end contract on the 25-digit
semiprime 1869045589843040925386929, whose selected polynomial has a linear
factor modulo 2. It is the one exception to the `fast` definition, recorded
under Tier Rules. `Pipeline::run()` must recover both primes, select a
polynomial with exactly one linear factor modulo 2, and report zero precision
fallbacks. The test also prints the degenerate-row count of the matrix phase.
The `KrylovCompressor` byte-codec and cross-platform
`KrylovSequenceCompressed` contracts use Release-active checks for exact copy
round trips, hostile header and index rejection, deterministic cache eviction,
Unicode paths, exact-length publication, and terminal failure handling. The
required Windows row executes the real Win32 positioned-I/O backend instead of
a platform stub.
The `NativeRandomAccessFile` instant contract exercises exact positioned I/O,
range rejection, high-offset reads, Unicode paths, and move-only ownership. It
runs the Win32 overlapped path in the required Windows row and `pread`/`pwrite`
on POSIX; it is not a pathname-identity or durable-publication contract.
The `ThreadPool` instant contract keeps task results, completion barriers,
exception propagation, and bounded concurrent-submit stress checks active in
Release builds.
The `LinalgLaunchFailure` instant contract covers a later `submit` that fails
after a `ThreadPool` already accepted tasks. The binary replaces `operator new`
and arms injection only on the calling thread. One check sweeps main-thread
allocation failures across the parallel Gaussian branch, whose fixture keeps
more than 2000 rows and eliminates more rows than the dynamic threshold, and
compares every same-process retry with the fault-free dependencies. Another
check scans allocation ordinals until the pool accepts the first transpose
task, which parks inside a test `MatrixView`. The next submit fails at that
ordinal, and `spmv_transpose` must wait for the parked task. The public
`gnfs::util::FutureLaunchGuard` contract is checked directly. A host with one
hardware thread still covers allocation failure and retry, but the solver
takes its serial branch there. The test stays out of smoke because the sweep
cost grows with the solver thread count.
The `Logger` instant contract keeps concurrent-output integrity and file-open
failure propagation checks active in Release builds. Its level-toggle and
output-lock concurrency paths also run in the narrow ThreadSanitizer lane.
The `SmallVector` instant contract keeps inline and heap transitions,
move-construction source reset, iteration, emplacement, clear, and resize
checks active in Release builds.
The `Primes` instant contract keeps modular multiplication and exponentiation,
32-bit and 64-bit primality, integer square-root, and next-prime boundary
checks active in Release builds.
The `Timer` instant contract keeps lifecycle, accumulation, unit conversion,
scoped ownership, and stopwatch restart checks active in Release builds; its
`noexcept` contract remains compile-time checked.
The `MpzPowmParallel` instant contract keeps invalid environment-value fallback
and empty-batch return-path checks active in Release builds.
The `MpzInvertParallel` instant contract keeps environment parsing, inverse
values, success flags, and zero-modulus rejection active in Release builds.
An empty batch leaves outputs unchanged even with a zero modulus; a nonempty
batch rejects zero before output resizing or dispatch.
The `MpzModParallel` instant contract keeps invalid environment-value fallback,
empty-batch return paths, resolver boundaries, and known modular residues active
in Release builds.
The `MpzGcdParallel` instant contract keeps invalid environment-value fallback,
empty-batch and resolver boundaries, and fixed small-value GCD checks active in
Release builds.
The `MpzMulParallel` instant contract keeps invalid environment-value fallback,
empty-batch and resolver boundaries, and fixed small-value product checks active
in Release builds.
The `FactorBaseSieveLaunchFailure` fast contract sweeps main-thread allocation
failures in the segmented prime sieve and checks same-process retry results
against the sequential sieve. It retains Release-active checks and exercises
partial worker startup when the host supplies multiple workers. A single-worker
host still tests allocation failure recovery but cannot prove the partial-startup
case. This resource-sensitive test is excluded from smoke; allocation injection
does not claim direct coverage of operating-system thread-creation errors.

The `HenselProductWorkerFailure` fast contract reaches inner product workers
through the public square-root API with outer prime parallelism disabled. Its
factor count clears the two gates that keep a product tree on the calling
thread: the 50 factors per thread of `compute_product_mod_parallel()` and the
work bound of a level in `compute_product_mod_tree()`. It injects one worker
allocation failure, requires propagation to the caller, and checks a
same-instance retry against a known square modulo 65. Its checks stay active in
Release. A single-worker host verifies the healthy arithmetic result but cannot
exercise the worker failure. The `JoiningThread` contract separately covers
indexed launch failures in the reused joined-worker primitive.

The `HenselProductTree` instant contract pins the balanced product tree of the
Hensel lift to the sequential accumulation it replaced. It compares the tree, on
one thread and on up to 12 workers, with a sequential reference that calls the
same `poly_mul_mod` and with an independent schoolbook oracle, for several
primes, prime-power moduli, degrees, and factor counts from zero to 300. A
third case does the same for the small-coefficient path of the tree, in degrees
two to five and for the monic leading coefficient and the composite leading
coefficients 12 and 60: the tree with its default bound, the all-modular tree
with a bound of zero, and the reference agree bit for bit, and the level
statistics show where each tree switches to full-size residues. The worker-path
case runs at 10240 factors, the size at which its bottom four levels reach the
work bound and run on workers. Its checks stay active in Release. A
single-worker host skips only the worker-path comparison. The binary also runs
in the narrow ThreadSanitizer lane, which reports a race between the workers of
one level no matter how the threads are scheduled; the value comparison alone
only exposes such a race when the scheduling happens to show it.
The `SieveIntegration` fast contract keeps polynomial selection and context
verification, non-empty special-Q and candidate flow, candidate lattice and
coprimality invariants, relation classification, and degenerate-region
no-crash paths active in Release builds.
The `Resultant` instant contract keeps Bareiss determinant identity, pivot,
sign, singular, and large-value checks, plus resultant shared-root and
discriminant identities, active in Release builds.
The `LPBloom` instant contract keeps environment parsing and clamping, exact
unique-count parity, no-false-negative membership, bounded false-positive
rate, and constructor and storage boundaries active in Release builds.
The `LadderDiagnostics` instant contract keeps the helpers behind the
diagnostics of the GNFS evidence ladder active in Release builds: the F2
polynomial classification, which an exhaustive sweep of every monic
polynomial of degree 1 through 8 compares with brute-force references; the
classification of the square-root failure logs on the texts that the pipeline
and the square root emit; the parsing of the log line that ends each
square-root attempt with the time of its steps; the parsing of the summary
logs of the sieve stage, of its cofactorization, and of the linear algebra
phase; the tracking of the attempts that fail without a log; the comparison
of two polynomial selections; and the UTF-8 cut of a message sample.

Do not remove `NDEBUG` globally. Fresh-process probes and performance campaigns
deliberately exercise the optimized Release contract. Migrate legacy unit tests
to release-active checks in bounded batches instead.

The unit tests under `tests/` use `TEST_ASSERT` from
`tests/support/test_assert.hpp` for the same reason. It throws
`gnfs::test::AssertionFailure`, a `std::runtime_error` that names the
expression, file, and line, in every build type. A test `main()` can wrap
each case in `gnfs::test::run_case()`, which prints the exception and returns
`false`, so a failed check ends only that case, one run lists every failing
case, and the binary still exits nonzero. An unwrapped failure terminates the
process with the same message. `GNFS_TEST_CHECK` from
`tests/support/test_check.hpp` remains the Release-active check of the
migrated chains above. Script Checks runs `scripts/ci/check_test_asserts.py`,
which rejects `assert()` and `<cassert>` under `tests/`.

## CI Policy

The PR CI intentionally has three layers:

1. Cross-platform quick matrix:
   - Linux Release runs `instant|fast`.
   - Linux Debug runs `instant`.
   - macOS Release runs `instant|fast` and the targeted
     `test_distributed_sieve_worker_cleanup_tail` slow contract. That extra
     invocation is the CI witness for the Apple-only same-OFD lock, fork
     rejection, and cleanup-intent conversion path; unsupported hosts execute
     only the platform stub.
   - macOS Release also runs the three Apple-only shards of
     `test_distributed_sieve_wave_merge_commit` (`--suite core`,
     `--suite commit-crash`, and `--suite protection`) as targeted
     `scripts/test.sh run` steps. They are `slow` entries, so the label filter
     does not select them.
   - macOS Release also passes a thin link-time optimization (ThinLTO) cache
     directory to the linker and caches it with `actions/cache`, because the
     ThinLTO links of the 279 executables still take about seven and a half
     minutes when ccache answers every compile.
   - Windows Release runs `instant` and `fast`. The fast tier includes the
     targeted fast `BWKrylovMmapIntegration` contract. This required end-to-end
     witness exercises the real Win32 raw-mapping and compressed positioned-I/O
     paths through Block Wiedemann.
   - Windows Release also runs `scripts/release_smoke.py` on the `gnfs.exe`
     it builds, with the same three cases as Release Readiness below. With
     MSVC, `gnfs.exe` is the only executable linked with `/LTCG`, because the
     tests link plain objects. Among the tests that keep LTO with GCC and
     Clang, the `instant` and `fast` tiers hold only `test_gnfs_progressive`.
     The `instant` CLI contract launches
     `gnfs.exe` only with small inputs for protocol checks, so the smoke
     step is the only CI run that takes the MSVC product binary through SIQS
     and GNFS.
   - Windows Release builds with the Ninja generator inside the environment
     that `vcvarsall.bat` sets up, and every matrix row compiles through
     ccache. The Windows row installs ccache with Chocolatey and passes it as
     `CMAKE_CXX_COMPILER_LAUNCHER`. The Visual Studio generators do not read
     that variable, so ccache can wrap `cl.exe` only from a Makefile or Ninja
     build. CI therefore no longer exercises the Visual Studio generator. The
     release workflow builds the Windows package with its own MinGW Ninja
     build.
   - Linux arm64 runs `instant` as an experimental public-runner signal.
   - Required glibc Linux rows set `GNFS_TEST_REQUIRE_AUTHENTICATED_LINUX=1`, so the sealed-image, same-object, descriptor-closure, and parent-death tests cannot silently skip a disabled authenticated transport.
2. Linux Release deep gate:
   - Runs `gate|slow`, excluding `heavy|stress|bench`.
   - Uses `--parallel 1` because these tests compete for the same integer-heavy hot paths and can falsely timeout under high parallelism.
3. Required Alpine Linux 3.21 musl transport-boundary lane:
   - Runs inside Docker on an Ubuntu host with the checkout mounted read-only at `/src`.
   - Installs only `build-base`, `cmake`, `gmp-dev`, and `linux-headers`.
   - Copies the checkout into a root-owned, mode-0700, container-native `/gnfs-src` test workspace because the journal-store test deliberately requires a trusted writable working directory.
   - Keeps the build directory and `TMPDIR` in the container-native `/tmp`; the host checkout remains read-only.
   - Configures `GNFS_BUILD_TESTS=ON`, `GNFS_BUILD_FUZZERS=OFF`, and `GNFS_ENABLE_NATIVE_ARCH=OFF`, then builds only the bounded-child and SIQS campaign-journal-store targets.
   - Uses a 240-second CTest default for the targeted invocation. The explicit
     CMake timeouts remain 30 seconds for `BoundedChildProcess` and 240 seconds
     for `SiqsShadowProofRssCampaignJournalStore`. This outer watchdog covers
     its 80-child durable-publication campaign without changing child deadlines
     or the `fast` tier.
   - Proves that the ordinary POSIX path transport builds and runs on musl, while production campaign admission rejects the unavailable authenticated profile without creating the journal lock, header, artifact entries, or launch marker.

Every cache step of `.github/workflows/ci.yml` is an `actions/cache/restore` step that runs on every ref, followed by an `actions/cache/save` step with the same key and path that runs on `main` alone (`github.ref == 'refs/heads/main'`). A pull request therefore restores the newest entry of the default branch, through its exact key or the `restore-keys` prefix, and writes no entry. The repository shares one 10 GB cache quota, from which GitHub evicts the least recently used entry, and an entry under `refs/pull/<number>/merge` serves only that pull request. A pull request used to save about 2.6 GB per CI round (the ccache directories, the vcpkg binary cache, and the ThinLTO cache), so three pull requests running at the same time exceeded the quota, evicted the entries of `main`, and left the next pull request with a cold build: the Windows row of PR #455 answered 0 of 390 compiles from ccache and built for 23 minutes, against 1 minute and 22 seconds for a job with a warm cache (2026-11-29). A push to `dev` restores the entries of `main` in the same way and saves none.

To measure a warm cache in the scope of `main` itself, run the workflow on `main` twice in a row:

```bash
gh workflow run ci.yml --ref main
```

The first run restores the newest entries of `main` and saves entries for the current source hash, and the second run hits those keys exactly. The run of a pull request shows a different state: it restores the newest entry of `main` by the `restore-keys` prefix whenever its sources differ, so its hit counts describe the entries of `main`, and it adds nothing to the quota.

Test checks are active in Release builds as well: tests use `TEST_ASSERT` or `GNFS_TEST_CHECK` instead of `assert()`, so every Release row above verifies the same conditions as a Debug run of the same test.

ASan/UBSan and coverage run only `instant` tests. They already multiply test cost through instrumentation, and they should not duplicate the Release deep gate. TSan uses the narrower lane below because its purpose is to exercise explicit concurrency boundaries, not to repeat every isolated helper.

`CLIEventStream` is an `instant` real-process contract. It launches the selected
`gnfs` target with successful, verbose, invalid, and incompatible invocations;
then it validates JSON Lines framing, event order, terminal status, and process
exit status. The cross-platform quick matrix runs it on Windows as well as POSIX
hosts, so `CreateProcess`, runtime DLL lookup, complete child-environment
replacement, and executable-path handling remain covered. A directory named in
CJK ideographs also covers the UTF-8 argument conversion and the `--config` and
`--output` paths. The test is also in the project smoke set because each
invocation uses a deterministic small input.

`ProcessSupervisor` is the cross-platform `instant` contract for the compiled
test-runner supervisor. It freezes ambient-environment and Unicode argument
forwarding, exact nonzero and POSIX signal exit propagation, output-file
initialization failure, separate output files, spawn-time combined-stream
ordering, and timeout cleanup of a finite self-exec descendant. The fixture
publishes a ready marker before the deadline and would publish a second delayed
marker if cleanup left it alive. `test_bounded_child_process` also holds a
killed POSIX descendant as an unreaped group member for 350 milliseconds, so a
successful cleanup must prove group disappearance rather than only signal
delivery. On every POSIX row, the same binary holds low and high regular-file
sentinels with both inheritable and close-on-exec flags, then identifies actual
leaks by file identity rather than descriptor number. The parent identities and
flags must remain unchanged, and a registered `pthread_atfork` prepare hook must
not run during the launch. Linux deterministically forces the `/proc/self/fd`
fallback and separately proves that an unavailable close-all mechanism fails
closed before exec. Windows 10 / Server 2016 and newer use the atomic Job-list
creation attribute; unsupported systems fail before starting a child. Required
Windows MSVC runs the `instant` and `fast` contracts, and release readiness separately
builds and runs it with the pinned MSYS2 UCRT64 MinGW toolchain. The `fast`
`HarnessProcessTreeTimeout` contract adds the POSIX zsh integration witness for
both generic wrapper modes and for HUP, INT, and TERM cancellation after
descendant readiness. Both contracts use
bounded, self-expiring fixtures, so a failed assertion cannot create a permanent
orphan. Generic runner capture is limited to 16 MiB per stream; overflow is a
Harness failure rather than a truncated test result. The manual 50-digit
campaign retains its separately validated process-group and signal protocol.

The `Format` job runs clang-format 18 on every C or C++ file a pull request changes. A file that drifted earlier fails as soon as a change touches it, so reformat the whole file rather than only the new lines. `scripts/ci/format_changed.sh` runs the same check on the current branch: set `CLANG_FORMAT` to a clang-format 18 binary, add `--fix` to reformat the changed files in place, and omit it to only report differences. On 2026-11-29 a tree-wide pass with clang-format 18.1.3 reformatted every tracked C or C++ file, so the job's full scan (`workflow_dispatch`, where `full_scan` defaults to `true`) can pass.

## Nightly and Release Qualification

The scheduled nightly workflow and the verify-only release phase call the same
reusable qualification workflow. This keeps expensive coverage outside the
default pull request matrix while preventing the release path from drifting
away from nightly evidence. The nightly run adds jobs of its own, the GNFS
evidence ladder described at the end of this section: the scheduled run adds
the three-rung ladder, and a manual run adds the 50-digit evidence job as well
when its `run_50d` input is selected. The reusable workflow runs three
independent Release jobs: the repository `thorough` mode, the structured
120-bit route gate, and the bounded four-special-Q 50-digit legacy/structured
route comparison. The bounded comparison uses a 900-second timeout for each
route; it is not a complete 50-digit factorization claim. Successful probes
retain the permanent zero-byte OOC coordination locks required by the store
contract. The Harness removes the private test directory only after a
no-following, directory-relative check proves that its entries are exactly the
raw lock and, for the structured route, one precisely named structured-output
lock. Extra, renamed, linked, symlinked, or nonempty residue remains a release
failure.

Release publication also requires every workflow that was triggered by the
exact main push to finish successfully. A fixed set of release-critical jobs
is verified against both the Actions workflow-run API and the commit check-run
API. The complete publication procedure and artifact contract are documented
in [releasing.md](releasing.md).

Workflows that supply those fixed release-critical jobs run on every `main`
push without `paths` or `paths-ignore`, while pull-request path filters may
remain. The release workflow source checker enforces that distinction. A docs-
only or packaging-only main commit must therefore produce fresh static,
script, workflow-security, and platform evidence at its own exact SHA instead
of inheriting an older successful run.

Workflows that combine branch, scheduled, and manual triggers include the
event name in their concurrency group. A newer run may supersede an older run
only for the same event and ref; a delayed scheduled or manual run must not
cancel exact-SHA push or pull-request evidence.

`Release Readiness` is a required lane for every pull request and `main` push.
It deliberately has no path filter. Its Ubuntu 20.04 container job installs the
release toolchain through the same versioned installer as the publication
workflow. That installer uses an isolated temporary GnuPG home, verifies the
Ubuntu Toolchain PPA's full fingerprint and Deb822 `Signed-By` boundary, and
checks amd64, glibc 2.31, and GCC/G++ major version 12. The job then installs
the exact CMake 3.31.6 wheel through pip hash-checking mode, binds GCC 12's
matching `gcc-ar`, `gcc-nm`, and `gcc-ranlib` wrappers, and performs the same
Release/LTO project build used by Linux packaging. That packaging-equivalent
tree keeps `GNFS_BUILD_TESTS=OFF`. The same container and pinned toolchain also
configure an independent `build-bcp` tree with tests enabled, fuzzers disabled,
and native-architecture tuning disabled; that tree builds only
`test_bounded_child_process` and runs the exact `BoundedChildProcess` CTest.
This separately proves the ordinary child transport on the published glibc
2.31 floor without changing the release artifact closure. Its Windows 2022 job
installs the digest-pinned UCRT64
compiler, build tools, and their complete package dependency closure. A clean
UCRT64 package set and a repository-free `pacman -U` transaction prevent rolling
bootstrap packages from replacing the runtime pins. It configures the build with
`GNFS_ENABLE_NTL=OFF`, derives the four-DLL closure with `ldd`, launches the
packaged CLI with `/ucrt64/bin` removed from `PATH`, creates the deterministic
ZIP, and validates its package, license, DLL, and corresponding-source
manifest. Both jobs then run `scripts/release_smoke.py`, which performs three
real factorizations with the release-configured binary: `360` with
`--complete`, a 30-digit semiprime that the default route factors with SIQS,
and a 25-digit semiprime forced through the GNFS pipeline. The Windows run
starts the packaged `gnfs.exe` with `PATH` limited to the Windows system
directories. These jobs are distinct from ordinary platform test rows: they prove
release distribution and toolchain boundaries rather than duplicating unit-
test selection.

The authenticated Linux profile requires modern glibc plus its complete
syscall and macro surface. On unsupported libcs, store admission reports
`platform_unavailable` before opening the journal namespace, and direct
authentication reports the same error before opening or otherwise accessing
the executable path. Pure input-shape validation still precedes that platform
decision. A runtime capability rejection that is classified as unavailable on
an otherwise supported build retains its native cause in `native_error`. The
musl lane does not add an authenticated launch implementation and does not
change the authenticated transport ID.

### Nightly GNFS Evidence Ladder

The nightly workflow defines two further jobs beside the reusable qualification
jobs. Each one checks out `github.sha`, builds only `test_gnfs_e2e_ladder` in
Release with `GNFS_ENABLE_NATIVE_ARCH=OFF`, and selects its CTests by name. The
weekly schedule runs the first only; the second runs only in a manual run that
selects `run_50d`. Pull-request CI compiles the binary but excludes the `heavy`
and `stress` labels, so the rungs never run there.

- `gnfs-e2e-ladder` proves that a complete GNFS factorization still succeeds
  above the 25-digit regression level. It runs `GNFS_E2E_Ladder30`,
  `GNFS_E2E_Ladder35`, and `GNFS_E2E_Ladder40`, each with a 1800-second CTest
  timeout, and a failed rung fails the nightly run. It also uploads
  `build/Testing/Temporary/` on every outcome as
  `gnfs-ladder-logs-<run id>-<run attempt>`. The record carries the step
  timings of each square-root attempt, but the per-level time of the Hensel
  product trees and the breakdown of `HenselSqrt::compute()` go to stderr, so
  `LastTest.log` is the only place that keeps them.
- `gnfs-50d-evidence` collects experimental evidence for one 50-digit
  semiprime through the structured route (`GNFS_E2E_50d`, 14400 seconds). It
  runs only when a manual nightly run selects the `run_50d` input, which
  defaults to false; the weekly schedule leaves it out. The job sets
  `continue-on-error`, so a timeout, an out-of-memory kill, or a failed
  factorization is recorded but does not turn the run red. It uploads
  `build/Testing/Temporary/` on every outcome, and its step summary names the
  outcome, including a timeout, and reprints the last heartbeat line.

All four CTests are enabled and also carry the `ladder` label, because
`ctest` offers no option to run a test that is marked `DISABLED` and the jobs
select the rungs by name. The `unit` and `full` modes of `scripts/test.sh` run
`ctest -R '.*'` and exclude that label, so they do not run the ladder.

`test_gnfs_e2e_ladder` factors one fixture per process through
`Pipeline::run()`. It sets `GNFS_DISABLE_SIQS=1` and calls
`Config::set_method(FactorizationMethod::GNFS)`, so neither the automatic SIQS
route nor the 30-second SIQS probe can supply the answer. The 30-, 35-, and
40-digit fixtures take the default reduction route, which leaves
`GNFS_STRUCTURED_FILTER` unset. The 50-digit fixture sets
`GNFS_STRUCTURED_FILTER=1` and `GNFS_OOC_RELATIONS=1`. Every other process
variable copies the isolation set of `tests/test_structured_ooc_50d_probe.cpp`,
which keeps resume, distributed workers, the V3 cascade, V0 BFS, 3LP, the
adaptive lattice, and the lattice skew off.

The test passes only when all of the following hold:

- the published statistics name `gnfs` as the executed algorithm and never
  list `siqs`;
- both factors are nontrivial and multiply back to N;
- the factors equal the two expected primes from `--expect`, in either order;
- the structured-filter log records appear exactly when the structured route
  was requested.

A run prints one line on stdout: `GNFS_E2E_LADDER ` followed by one JSON
object. Both jobs copy these lines from `Testing/Temporary/LastTest.log` into
the step summary, and the `gnfs-e2e-ladder` mode reprints the record of each
passing rung. Each of them parses the record first, so a line that is not one
JSON object fails the step or counts as a failed rung. The object carries:

- `digits`, `n_bits`, `route`, `n`, `factors`, `executed_algorithm`,
  `algorithms_executed`, and `status` (`pass` or `fail`) with the `error` text
  of a failed run;
- `wall_total_seconds` and one `stages` entry per stage, each with the
  `start_seconds` offset of its first progress event and its attributed
  `wall_seconds`: `polynomial_selection`, `factor_base`, `sieve_collect`,
  `filter_reduction`, `matrix`, `linear_algebra`, `square_root`, and `other`;
- `relations` (raw relations collected), `relations_after_filter`,
  `sieve_rounds_completed`, `sieve_stop_reason`, `matrix_rows`,
  `matrix_cols`, `matrix_nonzeros`, `matrix_excess`, `dependencies_found`,
  `dependencies_tried`, and the lifetime `peak_rss_bytes`;
- `sqrt_failure_counts` with `sqrt_failure_samples` (the `Warn` and `Error`
  logs of the square root stage counted by category, with up to 20 distinct
  message texts, and the attempts that ended without a failure log),
  `sqrt_attempt_timings` (the wall-clock time of each step of every attempt of
  the factor extraction), `polynomial_mod2` (the type of the selected
  polynomial modulo 2), and `pairwise_xor_attempted`,
  `pairwise_xor_dependencies_tried`, and
  `dependencies_succeeded_before_pairwise_xor`. They exist to diagnose the
  dependencies that fail in the square root: a record shows which step
  rejected each failed dependency, where each attempt spent its time, or that
  the pipeline logged no failure for it, how the polynomial factors modulo 2,
  and whether one dependency or an XOR pair produced the factors;
- `sieve_timings`, `cofactor_timings`, and `linalg_timings` (the step
  timings of the sieve stage, with the geometry of its sieve region, of its
  cofactorization, and of the linear algebra phase). They exist to show which
  step of each stage takes the time and how large the sieve sieved.
`test_ladder_diagnostics` checks the helpers behind them on every pull
request; the ladder itself asserts nothing about them.

The failure categories overlap. `algebraic_sqrt_failed` and
`rational_sqrt_failed` count every failed square root, while
`ideal_parity_precheck_failed`, `rational_parity_failed`, `couveignes_failed`,
and `hensel_related` count the reasons. `gcd_trivial` counts the attempts
whose square roots both succeeded but whose GCDs all returned a trivial
factor; `Pipeline::extract_factors` logs each of them as one `Warn` whose
text starts with `Square roots succeeded but both gcds are trivial`. The
outcome is inherent to the square root, and each valid dependency ends this
way with probability 1/2 for a semiprime, so a nonzero count is no defect.
Any other `Warn` or `Error` of that stage counts as `other_square_root`.
`unlogged_failure` counts the attempts for which the pipeline logs no failure,
which are the dependencies that fail their verification before either square
root runs. The record derives it from the progress events, because the next
attempt, or the end of a run without factors, follows such an attempt without
a failure log in between. Every attempt before the successful one is
therefore either matched to a category or counted as `unlogged_failure`.
`hensel_related` includes every Couveignes failure of a run that does not set
`GNFS_FORCE_COUVEIGNES=1`, because the algebraic square root reaches
Couveignes only after Hensel lifting returns no root.

`sqrt_attempt_timings` lists the attempts of the factor extraction in the
order in which they ended, the successful one included.
`Pipeline::extract_factors` ends every attempt with one `Info` log, whether
or not it yielded factors:

```text
Square root timings for <label>: verify=<ms>ms materialize=<ms>ms rational=<ms>ms algebraic=<ms>ms gcd=<ms>ms
```

Each entry holds `label` (`dependency <i>/<n>` for a single dependency or
`XOR dependency <k>` for a pair) and a wall-clock time in milliseconds for
each step: `verify_ms` for the verification of the dependency against the
matrix, `materialize_ms` for the relations that the structured route
selects (zero on the default route, which materializes nothing),
`rational_ms` for the rational square root, `algebraic_ms` for the whole
algebraic square root call with its parity pre-check and Hensel lifting, and
`gcd_ms` for the two GCD attempts. A step that an attempt never reached
reports zero, and an attempt that throws leaves no entry.

`sieve_timings` summarizes the sieve stage of the local route from the two
`Info` logs that `Pipeline::sieve_and_collect` emits after its `done:` line:

```text
Sieve timings for <sq_count> special-q: generation=<s>s cofactor=<s>s
Sieve thread-time: basis=<ms>ms lattice_params=<ms>ms init=<ms>ms small_primes=<ms>ms large_primes=<ms>ms collect=<ms>ms retries=<n> bucket_phase0=<ms>ms bucket_scatter=<ms>ms bucket_apply=<ms>ms row_phase0=<ms>ms row_prefill=<ms>ms row_apply=<ms>ms region_i=<n> region_j=<n> small_primes=<n> large_primes=<n> bucket_entries=<n>
```

The object holds `special_q` (the number of special-q that the stage processed)
and, in seconds with three decimals, `generation_s` and `cofactor_s`, the
wall-clock time of candidate generation and of candidate cofactorization over
every batch. The lattice sieve steps follow in milliseconds, added over every
batch worker: `thread_basis_ms` for the initial lattice basis of every
special-q and the basis of every adaptive retry,
`thread_lattice_params_ms` for the lattice parameters of the factor-base
primes, `thread_init_ms` for zeroing the sieve array,
`thread_small_primes_ms` for the row sieve of the small primes,
`thread_large_primes_ms` for the sieve of the large primes,
`thread_collect_ms` for collecting the candidates, and `retries` for the
adaptive retries. Each batch worker measures the steps on its own clock, so
the six `thread_*` sums are wall-clock times per worker added together, and
they can exceed the `wall_seconds` of `sieve_collect`. A stage that sieved
nothing reports zeros. The field is `null` when the run logged only one of
the two lines or none.

The same object splits the row sieve and the bucket sieve into three steps
each, added over the batch workers in the same way:
`thread_bucket_phase0_ms`, `thread_bucket_scatter_ms`, and
`thread_bucket_apply_ms` for the global hits, the scatter, and the apply of
the bucket sieve, and `thread_row_phase0_ms`, `thread_row_prefill_ms`, and
`thread_row_apply_ms` for the global hits, the bucket prefill, and the row
processing of the row sieve. Every step truncates to whole milliseconds on
its own, so the three steps of a sieve never add up to more than the time of
that sieve, and a step shorter than a millisecond reports zero. The object
ends with the geometry of the sieve region: `region_i` and `region_j` for its
width and height, `small_primes` and `large_primes` for the primes that the
special-q sieved below the region width and at or above it, and
`bucket_entries` for the entries that the sieve wrote into its buckets over
every special-q. The four geometry keys hold the one geometry of the stage
and are `null` when the log named none or more than one; `bucket_entries` is
`null` when the log named none. A log of the earlier shape, which ends at
`retries`, leaves the six step sums `null`.

`cofactor_timings` summarizes the cofactorization of the same stage from the
`Info` log that `Pipeline::sieve_and_collect` emits right after the two lines
above:

```text
Cofactor timings for <total> candidates: rational_norm=<ms>ms rational_division=<ms>ms rational_classify=<ms>ms algebraic_norm=<ms>ms algebraic_division=<ms>ms algebraic_classify=<ms>ms build=<ms>ms rejects=gcd:<n>,special_q:<n>,rational_fast:<n>,rational_classify:<n>,algebraic:<n> accepted=<n> fb_rational=<n> fb_algebraic=<n> lp_bound=<n> classify_prime_ms=<ms>ms classify_power_ms=<ms>ms classify_trial_ms=<ms>ms classify_squfof_ms=<ms>ms squfof_calls=<n> squfof_fail=<n> squfof_iters=<n> classify_brent_ms=<ms>ms brent_fail=<n> classify_rho_ms=<ms>ms rho_fail=<n> classify_ecm_ms=<ms>ms ecm_calls=<n>
```

The object holds `total`, the number of candidates that the stage verified,
and a wall-clock time in milliseconds for each step of `Cofactorizer::verify()`
added over every candidate worker: `thread_rational_norm_ms` for the rational
norm with its gcd with N, `thread_rational_division_ms` for the rational trial
division, `thread_rational_classify_ms` for the fast rejection of the rational
cofactor and its classification, `thread_algebraic_norm_ms` for the algebraic
norm with the pre-division by the special-q prime,
`thread_algebraic_division_ms` for the algebraic trial division,
`thread_algebraic_classify_ms` for the fast rejection of the algebraic
cofactor and its classification, and `thread_build_ms` for the construction
of the relation. The seven `thread_*` sums are wall-clock times per worker
added together, like those of `sieve_timings`. The candidates that did not
return a relation follow by the step that turned them down, `gcd_rejects`,
`special_q_rejects`, `rational_fast_rejects`, `rational_classify_rejects`,
and `algebraic_rejects`, with `accepted`; they add up to `total`, because a
candidate of the lattice sieve always has a valid (a, b) pair and a matching
special-Q root. `fb_rational`, `fb_algebraic`, and `lp_bound` are the factor
base and the large-prime bound that the workers verified against. A stage
that cofactorized nothing reports zeros. The field is `null` when the run
logged no such line.

The object ends with the steps of the uint64 classification of both sides,
under the names of the log line. They split part of the two
`thread_*_classify_ms` sums. `classify_prime_ms`, `classify_power_ms`,
`classify_trial_ms`, `classify_squfof_ms`, `classify_brent_ms`,
`classify_rho_ms`, and `classify_ecm_ms` are the thread times, added over
every candidate worker like the seven sums, of the primality test, of the
perfect-power test, of the trial division by the primes up to 97 and, below
2^32, by the primes up to 65521, of SQUFOF, of the seeded Brent stage, of the
legacy Pollard rho, and of the ECM fallback, each in whole milliseconds.
`squfof_calls` and `squfof_fail` count the SQUFOF calls and those that
returned no factor, `squfof_iters` the forward iterations of every multiplier
that SQUFOF attempted, `brent_fail` and `rho_fail` the calls of the two rho
stages that returned no factor, and `ecm_calls` the calls of ECM. The 3LP
window and the arbitrary-precision path count nothing.

`linalg_timings` summarizes the latest solve of the linear algebra phase from
the `Info` log that `Pipeline::matrix_phase` emits before it returns the
dependencies:

```text
Linear algebra timings: build=<ms>ms trim=<ms>ms sge=<ms>ms block_lanczos=<ms>ms block_wiedemann=<ms>ms expand=<ms>ms rows=<n> cols=<n>
```

It holds a wall-clock time in milliseconds for each step: `build_ms` for the
matrix build with its statistics and diagnostics, `trim_ms` for the rebuild
from the rows that survive the trim of the excess, `sge_ms` for structured
Gaussian elimination (SGE) with its diagnostics, `block_lanczos_ms` for the
call to `BlockLanczos::find_dependencies()`, `block_wiedemann_ms` for the
block Wiedemann call of the phase, and `expand_ms` for the validation of the
dependencies and their expansion to the rows of the built matrix.
`BlockLanczos::find_dependencies()` runs the dense Gaussian elimination under
a historical class name, and it calls `BlockWiedemann::find_dependencies()`
itself when the augmented m x (m + n) matrix exceeds 4 GiB, so for such a
matrix `block_lanczos_ms` holds block Wiedemann time and `block_wiedemann_ms`
is zero when that call found the dependencies. A step that the phase skipped
reports zero: a matrix with little excess skips the trim, a thin
SGE-reduced matrix skips the call to `BlockLanczos::find_dependencies()`,
and a call that finds dependencies skips the block Wiedemann of the phase.
`GNFS_LINALG_SOLVER=wiedemann` puts block Wiedemann first for every shape, so
`block_lanczos_ms` is zero; a matrix with fewer than 5000 rows and fewer than
5000 columns then goes from the in-memory Block Wiedemann entry point back to
the dense elimination, and that time lands in `block_wiedemann_ms`. `sge_rows`
and `sge_cols` are the dimensions of the SGE-reduced matrix, while
`matrix_rows` and `matrix_cols` are those of the matrix before SGE. The field
is `null` when no solve logged the line.

A run with several sieve stages or solves keeps the latest summary of each.

`polynomial_mod2` describes the polynomial that the rung selected. Its values
come from a second `select_polynomial()` call with the `Config` of the run,
made before the measured interval:

- `m` is the root of the polynomial as decimal text, and `degree` is the
  degree of the integer polynomial.
- `mod2_degree` and `coefficients` are the degree and the coefficients after
  the reduction modulo 2, from the constant term upwards. An even leading
  coefficient lowers `mod2_degree` below `degree`.
- `integer_coefficients` lists the coefficients of the integer polynomial,
  from the constant term upwards, as decimal text.
- `squarefree` is `true` when no irreducible factor repeats. `linear_factors`
  counts the factors x and x + 1 with multiplicity. `perfect_power` is `true`
  when the polynomial is the power of a polynomial of lower degree.
  `irreducible` is `true` when the reduced polynomial does not factor
  modulo 2.
- `matches_run` is `true` only when `Pipeline::run()` logged the same root and
  published the same degree.

When the two selections differ, the properties are `null` and `m` is the
root that `Pipeline::run()` logged. A failed selection, or a polynomial whose
degree drops below one modulo 2, adds an `error` key, which is absent
otherwise.

`dependencies_succeeded_before_pairwise_xor` is `false` when an XOR pair
produced the factors and `null` when GNFS produced none.

Statistics are `null` when `Pipeline::run()` threw before it published them;
the stage timings, the structured-route counts, the square-root evidence, the
sieve and linear algebra summaries that the pipeline logged before the throw,
and the peak RSS stay in the record. A timeout kills the process before it
prints, so a missing line means that the rung never finished. While
`Pipeline::run()` is in progress, a heartbeat thread therefore prints one line
on stderr per minute:

```text
GNFS_E2E_HEARTBEAT elapsed=<seconds> phase=<stage> progress=<percent>% last_log=<summary>
```

`phase` is the stage that the latest progress event announced, under the names
of the `stages` object. `progress` is the percent of the latest event that
estimated one, or `-`. `last_log` is the latest log message on one line, cut
to 160 bytes at a character boundary. `ctest` prints the stderr of a test that
it kills at its `TIMEOUT`, so the lines time the stages of a run that never
reaches its record. The progress and log callbacks only store that state; the
heartbeat thread prints it. `test_ladder_diagnostics` starts the thread with a
short interval on every pull request, reads its lines back, and checks that a
stop joins it.

The `TIMEOUT` property of each CTest is the effective budget; `ctest --timeout`
does not override it. The time budgets are provisional until the first nightly
runs report stage wall times. Nightly run `46157249917` of 2026-11-28 is the
evidence for the 50-digit rung so far. Sieving collected 618,194 raw relations
with `lp_bits` 23. The structured reduction took 258 seconds and produced
255,611 rows. The matrix had 211,865 rows and 189,838 columns with 17,029,058
nonzeros and an excess of 22,027, and structured Gaussian elimination (SGE)
reduced it to 99,103 rows and 75,096 columns. The run was in the square-root
stage when the 14400-second timeout ended it: the last line of its log is the
`[Nguyen]` line of the algebraic square root, a stage that starts only after
the dependency solver returned. The log carried no timestamps, so the share of
the stages in those four hours is unknown. The 14400-second budget is
therefore too small for this route, which is why the job runs only on request
and why the heartbeat exists.

To add a rung, append the fixture to `kFixtures` in
`tests/test_gnfs_e2e_ladder.cpp`, register its CTest with its tier, the
`ladder` label, and `TIMEOUT`, and add it to the nightly job that should run
it. A CTest with arguments or a `heavy` or `stress` label stays inside the
protected CMake boundary, so the registration also moves the boundary digest
in `scripts/check_distributed_sieve_policy.py`. The expected primes live in
the CTest command and in the `gnfs-e2e-ladder` mode of `scripts/test.sh`,
which runs the 30-, 35-, and 40-digit rungs locally and defaults to a Release
build.

## ThreadSanitizer Lane

Run the supported utility, candidate, structured-relation, SIQS shadow, and
Hensel product-tree targets under the race detector with:

```bash
./scripts/test.sh tsan-relation
```

The runner uses a dedicated `build-tsan-relation` Debug directory, disables native-architecture tuning, enables `GNFS_ENABLE_TSAN`, and builds only these targets:

- `test_logger`
- `test_thread_pool`
- `test_joining_thread`
- `test_ordered_parallel_map`
- `test_fixed_slot_executor`
- `test_candidate_batch`
- `test_relation_collector`
- `test_relation_reduction_engine`
- `test_structured_parallel_prepare`
- `test_structured_batch_commit`
- `test_structured_parallel_driver`
- `test_structured_parallel_failures`
- `test_structured_incidence_builder`
- `test_siqs_shadow_linear_algebra`
- `test_siqs_shadow_proof_runner`
- `test_siqs_shadow_proof_observe`
- `test_hensel_product_tree`

The binaries run serially with a default 120-second timeout per binary. An explicit `--timeout` overrides that default. The Linux CI job has a separate 20-minute outer timeout, so configuration or compilation cannot leave the lane unbounded.

The runner supports Linux and macOS. On any other host it prints an explicit unsupported message, records the lane as skipped, and exits successfully. On Linux or macOS, CMake requires a Clang or GNU toolchain that can compile and link the ThreadSanitizer runtime; configuration fails instead of silently executing uninstrumented binaries when that contract is not met. `--no-build` likewise refuses a cache unless it records `GNFS_ENABLE_TSAN=ON`.

## SIQS Shadow Matrix Gate

Run the bounded SIQS shadow correctness and benchmark-schema gate with:

```bash
./scripts/test.sh gate-siqs-shadow
```

The mode always uses one Release/NDEBUG build for the current tree and rejects
`--no-build`, non-Release `-t`, and automatic `--retry`. It then runs the
cross-size constructed corpus, the explicit-prefer legacy-fallback route, a
50-digit-shaped public solve with workers `1,2,4`, and a crossover-shaped
kernel comparison with workers `1,4`. The solve case uses 1,601 factor-base
entries and 1,701 rows. The kernel case uses 4,000 entries and 4,100 rows.
Each case uses an odd weight of 20, zero warmups, one repetition, and a
parallel threshold of zero. The configuration record and every result must
report those parameters. The runner also checks the complete set of requested
workers and implementations, ordered timing statistics, and a shared result
digest within each case.

The gate does not promote the shadow route, enable 2LP collection, or assert a
wall-time budget. It emits one closed
`GNFS_SIQS_SHADOW_MATRIX_GATE_V1` summary with `promotion=false`; timing values
remain diagnostic evidence. The mode is intentionally a script-level gate,
not a CTest entry, because the benchmark executable is Release-only and its
measurements must come from the same build as the correctness checks.

## Resource Measurement Lanes

`test_process_memory` is an `instant` cross-platform contract test. It checks
byte normalization and process high-water-mark monotonicity without requiring a
fixed allocation delta. `test_structured_ooc_50d_probe` is a disabled `stress`
target because it builds a real 50-digit factor base and runs the production
sieve. Run it only through `./scripts/test.sh probe-50d-structured-ooc`,
`compare-50d-bounded-routes`, `compare-50d-first-round`,
`campaign-50d-first-round`, or `probe-50d-special-q-workers`. These modes supply
a hard special-Q cap, a bounded outer-worker configuration, a local sieve
compute-lane budget, fresh processes, and isolated artifact directories. The
worker mode runs settings 1, 2, and 4 under one fixed compute-lane budget; the
route modes compare legacy and structured production paths. Every mode uses the
closed `GNFS_EXPERIMENT_V2` source-record validator. The pair and worker modes
treat timing and RSS as measurements rather than assertions; the manual
campaign applies the directional budgets below.

`campaign-50d-first-round` is a manual Release-only lane. It builds once, rejects
automatic retry and build reuse, and runs an `ABBA/BAAB` prefix with two to nine
samples per route. Its independent `GNFS_50D_ROUTE_CAMPAIGN_V1` artifact binds
the clean source commit and tree, the binary SHA-256, all 51 raw-identity fields,
and 13 within-route stability fields. The campaign applies broad directional
wall, RSS, matrix-nonzero, and positive-excess budgets, but it always reports
`promotion=false`. It invalidates the canonical artifact before work, publishes
only a rebuilt and revalidated pass after successful staging cleanup. Failures
after source/artifact preflight and run-directory creation stay solely as
`diagnostic.json` in that exclusive directory with `artifact_published=false`;
earlier preflight failures guarantee only an absent canonical and one fresh test
report. SIGINT, SIGTERM, and polling exceptions terminate,
then bounded-wait and kill the active POSIX process group before the failure
escapes. Real campaign execution is Linux/macOS-only because process-group
reaping and exact directory-fd cleanup are part of the contract; unsupported
platforms fail before the Release build and still replace the one logical test
report. The outer runner re-reads and closed-validates the canonical artifact
against its exact stdout summary before counting a pass. Routine CI never starts
its real 50-digit slots. The canonical leaf never resolves a final symlink;
the containing build namespace is a trusted local parent, not an attacker-owned
symlink tree.

The only supported real-campaign entry is
`./scripts/test.sh campaign-50d-first-round`. The Python `run` subcommand is an
internal helper: it holds no shell flock, does not publish the closed one-test
report, and must not be used as a standalone or concurrent publication entry.

The entire same-`BUILD_DIR` manual mode holds a nonblocking `zsh/system` flock
on the persistent `.complete_first_round_abba_v1.lock` inode through canonical
and atomic report publication. A contender fails before touching either shared
output; the persistent leaf is not an ownership marker and must not be removed
between runs. The owner fd is close-on-exec and is released on every return and
signal path. The shell captures runner stdout in an exclusive file instead of a
command substitution. HUP, INT, or TERM sent only to the top-level zsh is
forwarded to the recorded Python PID, and the shell waits for Python to reap its
probe process group before it invalidates evidence, writes the one-test failure
report, and unlocks. The report itself uses same-directory temp validation,
fsync, atomic replace, parent sync, and a closed final re-read. Report publication
failure removes any post-replace report and invalidates the canonical artifact.
Direct Python execution additionally requires the executable's single-link
`CMakeCache.txt` to bind `CMAKE_BUILD_TYPE:STRING=Release`.
Until a closed terminal report is committed, the top-level EXIT trap remains
armed: any unexpected shell exit invalidates canonical and uncommitted report
state, removes the stdout capture, and best-effort publishes one
`shell_unexpected_exit` failure while still holding the lock. Only terminal
commit disarms that trap. A passing standalone summary also enforces the stated
1.20x wall, 1.60x RSS, and 30x matrix-nonzero ceilings directly.

`StructuredOOC50dContract` is a `fast` CTest that runs
`./scripts/test.sh --no-build check-50d-contracts`. It never enters the real
50-digit pipeline. It exercises all CLI rejection/help cases, asks the probe
emitter for one deterministic `GNFS_EXPERIMENT_FIXTURE_V2` pass fixture, rejects
any production-evidence prefix in that fixture, then runs the closed schema and
its synthetic negative mutations against it. The same emitted structured fixture
and its validated legacy counterpart drive the campaign V1 self-test, so its
109-field source parser cannot drift behind an independent fake record. That
self-test covers fixed ordering and command-option multiplicity, closed artifact,
diagnostic, and summary schemas, record/field and derived identity/stability/budget
mutation, raw-byte cardinality, timeout and nonzero children, stale-artifact
invalidation, interrupted descendant-group cleanup, pass-only publication,
canonical re-read, and a validator that rejects the serialized temp on its
second pre-replace validation.
It also covers every sample count from two through nine, strict JSON bool/integer
separation, canonical non-reversed UTC timestamps, an exited leader with a live
descendant, shell flock contention/reacquisition, and top-level-PID-only TERM
forwarding through a fake runner to its child.
The shell fixture additionally places synthetic pass files after lock
acquisition and exits before terminal commit, proving that the real top-level
EXIT trap removes canonical/capture state, publishes only the one-test failure
report, and releases the lock.
The TERM fixture invokes the production signal handler rather than a duplicate
wrapper, checks runner/child reaping and the same terminal evidence, and the
process fixture forces the TERM-ignore/KILL fallback. Route negatives freeze the
production candidate chunk at 256 and reject structured `not_started`; a positive
case preserves the valid lifecycle where structured emitted rows exceed final
reduction output rows.
Failure-diagnostic mutations also enforce the fail-fast slot prefix: at most one
failed final slot, exact failure-ordinal binding, and no pass after failure. An
all-pass prefix may bind only the next unexecuted slot (or no slot for a
post-run failure). Standalone summary local-thread and timeout values share the
CLI/artifact uint32 ceiling.
CMake passes the selected target's
exact `$<TARGET_FILE:...>` and Python executable into the runner, so non-default
and multi-config build trees cannot accidentally validate a stale root
`build/` binary. This keeps CLI/schema drift in routine CTest without weakening
the disabled stress boundary above.

`test_relation_corpus_sha256` is the `instant` semantic-digest contract for
relation-corpus SHA-256 V1. Fixed vectors cover the defined zero-row digest,
one and two ordered rows, row-order sensitivity, every encoded relation field,
invalid relation shape, and terminal accumulator behavior. The encoding is
independent of host object layout and filesystem container bytes, so a worker
handoff can bind the decoded relation sequence reproducibly across platforms.

`test_ooc_durable_handoff` is split into two `instant` CTest entries. The core
suite fixes the canonical generic-handoff V1 and authorized-cleanup-marker V2
encodings, sealing, round-trip, zero-row, phase-kind separation, optional
duplicate-pending snapshot, and 64-KiB opaque-payload boundary. The negative
suite mutates every durable binding class and rejects malformed lengths,
versions, marker kinds, identities, extents, digests, truncation, trailing
bytes, and V1/V2 reinterpretation. This target is a pure protocol test: it
performs no filesystem mutation and grants no adoption or cleanup authority.

`test_ooc_cleanup_transaction` has five cross-platform CTest entries and three
additional macOS entries for the authorized V2 cleanup tail.
`OOCCleanupTransactionCore` is an `instant` ownership and state-machine
contract covering move-only receipt consumption, repairable pending
publication, exact finalized expectations, a production writer/reader fixture,
SHA-256 marker corruption, ordered namespace states, injected rename/unlink
and parent-sync failures, foreign replacement, symlink/hardlink rejection,
reserved-name isolation, raw V2 rejection by the unchanged V1 runtime, and real
self-exec lock contention.
`OOCCleanupTransactionCrash` is a `fast` self-exec matrix that terminates the
child process at every canonical durable intent, quarantine,
delete-authorization, unlink, and intent-consumption boundary, then completes
recovery in the parent and reuses the same base. Pending-marker interruption
is tested in-process because an unspent ownership receipt is deliberately
non-serializable. After that process exits, pending-only state does not grant
recovery or fresh-reuse authority; a future durable ownership-token design must
close that boundary. The core suite also verifies that fresh writer creation
rejects every live, pending, canonical, staged, and quarantine namespace leaf.
RelationSink lease coverage verifies that the removable directory and every
pair transaction share one persistent external lock, that a real
cross-process contender reports `Busy`, and that the same base is reusable
without replacing that lock after a completed lease removal. It also replaces
an owned empty lease with a different live directory and verifies that the old
identity-bound receipt rejects the ABA target. The no-argument binary runs all
suites. On macOS that serial aggregate includes all eight logical suites, so
`scripts/test.sh` catalogs the physical binary as `slow` with a five-minute
timeout. CTest retains the narrower per-suite tiers and timeouts above.
`OOCCleanupAuthorityUnion` is an `instant` pure-policy suite from the same
binary. It exhaustively reduces all 60,025 combinations of four cleanup-marker
leaf states and two generic-handoff leaf states, plus namespace-foreign
dominance over the complete matrix. Foreign evidence precedes malformed or
wrong-role markers, which precede role-correct V2 records,
platform-limited handoff observations, and mixed legacy authorities. Every
V2-family or platform-limited observation rejects all current entry groups;
only an unblocked state delegates to the existing V1/C1 runtime. This suite
also freezes the pending-only `LegacyPendingCandidate` state: it carries no
cleanup authority and is valid only in the two pending slots. Raw filesystem
integration is covered separately by the observer, core, and private-lease
crash suites.

`OOCCleanupAuthorityObserver` is an `instant` raw-filesystem suite from the
same binary. It proves that exact canonical leaf spelling is required on every
platform. On macOS, it also replaces a byte-identical cleanup leaf after the
initial inventory and after all six logical reads, replaces the named private
directory at both boundaries, and supplies invalid hard-link metadata. It
exercises both cleanup-marker and generic-handoff inode replacement. Per-slot
handoff cases cover corrupt bytes, invalid canonical or pending link metadata,
wrong-context canonical bytes beside a valid preactive pending record, and two
individually valid but inconsistent records. The valid companion retains its
own exact fact while rejected leaves are foreign and a decoded pair conflict is
malformed; without the exact preactive reservation, a duplicate foreign
pending record remains foreign. A corrupt lease context beside already-foreign
handoff metadata, a known inventory replacement, or an exact byte conflict
also proves that diagnostic refinement cannot override foreign-first
precedence. The observer either reduces the changed inventory to foreign
evidence or rejects the directory ABA before returning. The macOS production
path reads all four
cleanup markers and both generic-handoff leaves through one held no-follow
directory handle, with complete 11-slot inventories before and after. Linux
and Windows retain the explicit path-limited adapter; nonempty deterministic
observation hooks are unsupported there. The returned raw facts contain no
handle or record snapshot, are accepted by no mutator, and are not an
authority permit.

The macOS-only `OOCAuthorizedV2CleanupCore` entry is an `instant` contract for
the cold authorized-cleanup executor. It covers direct canonical completion,
parent-durable absence evidence, the deliberately unspent pending-only
conversion boundary, and canonical-intent identity retention. Intent
reconciliation accepts only pending-only, canonical-only, or canonical plus
one exact duplicate pending record. Canonical confirmation failures retain the
fresh receipt; the duplicate-pending unlink boundary spends it and requires a
fresh cold receipt after any uncertain outcome. Failure-only hooks cover the
canonical confirmation and post-unlink directory-sync barriers, while
same-byte inode and metadata replacement tests prove zero additional mutation
before either spend boundary. Core also covers markerless and staged cold
tails, foreign inventory, and exact-successor drift injected at both the
unspent permit seam and a spent artifact seam. The two `fast` entries,
`OOCAuthorizedV2CleanupArtifactCrash` and
`OOCAuthorizedV2CleanupLeaseCrash`, partition the complete ordered fault-point
catalog. Each entry checks in-process interruption and also forks a child that
calls `_Exit` at every assigned durable boundary. The parent verifies the
resulting legal prefix and completes cold recovery with a fresh process-local
authorization receipt. Artifact recovery also exits after exact duplicate
pending removal but before its directory sync, then proves canonical-only cold
convergence. Together the entries cover all durable intent, handoff,
quarantine, staged publication, artifact unlink, owner, private-directory,
external `OWNED`, parent-sync, and final evidence boundaries. Other platforms
retain the explicit mutation-free unsupported contract until an equivalent
held-handle implementation exists. Replacement sandwiches are deterministic
checks inside the cooperating `BaseLock` domain; as elsewhere in the cleanup
protocol, an adversarial same-UID mutator racing the final snapshot and the
name-based `unlinkat` is outside the portable threat model.

The platform-limited metadata adapter is exercised directly for missing,
policy-compatible regular, invalid-mode POSIX, directory, hard-link, and
symlink leaves; it never reports `Exact`.
Those tests snapshot the complete test namespace and prove that role-correct
V2 records, malformed markers, foreign handoffs, exact handoff/V1 conflicts,
and partial V2 magic prefixes leave no namespace mutation. A dedicated C1
regression also proves that a rejected generic-handoff leaf retains
foreign-preservation precedence when legacy V1 markers coexist. Static entry
placement keeps the preflight before sync, rename, rewrite, reconciliation, or
unlink. The deferred-writer integration additionally snapshots an open pair
and V2 leaf around rejection, proving its fail-early cleanup-handoff preflight
runs before `finalize()` changes pair bytes. That observation never authorizes
publication across finalization.
The current runtime adapter combines all six logical leaf facts before
reduction. Recovery now receives a production-only, move-only,
`RecoverPrivateLease`-bound permit that retains the union observation and C1
witness through the complete action. Direct permit tests cover blocked
admission, wrong action and frozen paths, moved-from and repeated consumption,
C1 single consumption, and POSIX fork-child rejection. A public interruption
test proves that `RecoveryPermitAcquired` returns `Interrupted` without changing
the namespace and that a later recovery remains possible. A cross-platform
post-acquisition test inserts a previously absent handoff leaf and proves that
the macOS held-handle witness or Linux/Windows path-limited raw re-observation
rejects it without mutation beyond the injected namespace snapshot. The
stronger macOS-only regression replaces an exact pending handoff with a
byte-identical new inode and proves the same preservation result.
`RemovePrivateLease` has a separate permit and retained C1 consumer; its tests
prove its exact receipt generation is bound before C1 mutation, pre-mutation
interruption is namespace-neutral and retryable, a post-acquisition handoff
insertion is preserved on every platform, a macOS byte-identical pending
replacement is rejected, and a matching pending leaf is reconciled
successfully. An exact pending-to-rollback-tombstone fixture separately proves
that `remove_private_lease` returns `ForeignReplacementPreserved`, leaves its
receipt unspent, and changes no namespace leaf. The proof also binds both
external lease-pending siblings; tests cover pre-existing foreign siblings and
a post-acquisition byte-identical inode replacement before C1. Two macOS
stale-generation cases preserve the full new-generation snapshot for
pending-only and canonical-plus-duplicate C1 states. Malformed cleanup-marker
precedence remains `IntentCorrupt`, and only successful completion consumes
the lease receipt. The blocker-precedence test pairs that malformed marker
with deliberately mismatched generation inputs, so generation validation
cannot mask the retained union result. `RunLegacyCleanup` now has a separate
source-private permit for public begin and resume. Its first C1 consumer is
observation-only, and only an absent retained C1 state may advance to a
first-mutation gate. The gate revalidates the retained witness and binds every
authorization to the creator process, frozen paths, and exact `BaseLock`;
wrong consumers, cross-executor reuse, and failed revalidation are sticky.
Direct tests cover repeat use, wrong-action consumption, path/lock confusion,
and parent-authorized fork-child rejection. Public tests cover pre-mutation
interruption, post-permit and post-operation C1 insertion, exact intent/staged
pending markers, marker-rename failure and receipt retry, delete-authorized
and staged-only tails, empty-pair receipt commitment, unspent begin receipts,
and macOS byte-identical C1 replacement. The Linux and Windows policy branch
shares canonical/pending
begin and resume coverage. Nested Recover/Remove execution and the deferred
writer's publication-only path remain under their distinct action contracts.
Publication now mints a source-private permit only after the pair is durably
final. It binds the retained union, exact lease generation, exact finalized
pair, creator process, frozen paths, and a strong reference to the inherited
`BaseLock`. A per-lock logical-action claim rejects nested Remove on the same
live lock. Nested Recover opens a distinct lock and is rejected by the
existing OS lock. Both return `Busy` without minting a second permit.

The writer escrows its pair receipt for the complete publication attempt.
Tests observe it as unavailable in permit, pending, and canonical callbacks;
pre-canonical interruption restores it. The same exact durable canonical proof
commits the spend before duplicate-pending cleanup, final audit, and the
post-canonical callback. Later failures never restore the receipt. Receipt
extraction and reentrant publication are rejected during escrow.

The publication gate revalidates at pending preparation, binds the exact
durable pending inode before the pending callback, saves the exact successor,
and proves that only the expected intent slot changes before canonical rename.
After sticky canonical commitment, it revalidates the canonical successor
before duplicate-pending removal and successful return. Tests cover valid
staged sibling injection at pending and operation hooks, cross-platform
same-byte pending replacement at rename and unlink seams, duplicate-pending
unlink and parent-sync failures, nested actions, canonical interruption, claim
release, `DestinationExists` convergence, and a POSIX fork-copy publisher.
Every failure comparison uses a complete namespace snapshot.

Fresh private-lease construction now uses three independent action permits.
`ReservePrivateLease` is minted only after legacy recovery has finished and
released its permit. It retains exact marker and directory successors through
`RESERVED`, staging-owner, `OWNED`, and final-directory publication.
`ValidateFreshWriter` retains a separate permit across both `O_EXCL`
reservations, exact zero-byte pre-header states, paired V3 header validation,
and cleanup-receipt capture. The permit ends before
`ActivateFreshLease` is minted. Activation binds the exact preactive lease
generation and pair receipt, then treats durable `RESERVED` removal as the
sticky capability commit point.

The lease-crash suite interrupts all three permits before their first
mutation. Reservation and fresh-writer interruption preserve the complete
pre-action namespace and permit retry. Activation interruption occurs after
Fresh has ended, so it preserves the exact preactive pair for explicit
lease-receipt recovery rather than recreating Fresh rollback authority. The
suite also covers marker and directory phase prefixes, same-identity size
drift before header validation, post-phase foreign insertion, process
termination, and recovery of every retained prefix. Linux and Windows keep
the path-limited union observer and reject a present generic handoff as
unsupported before mutation.

`OOCCleanupPrivateLeaseCrash` is a `fast` self-exec suite from the same
binary. It terminates children at each durable private-lease marker, rename,
and teardown boundary. It also covers writer termination after the first and
second `O_EXCL`, header validation, cleanup-receipt capture, and activation
commit. Preactivation recovery is interrupted after whole-directory
quarantine, both pair-leaf removals, owner and directory removal, and both
external marker removals. The suite verifies that links and unknown children
remain preserved, while a crash after activation keeps the live pair. The
suite also covers deferred worker cleanup handoff, pending-intent rollback,
canonical-intent cleanup, canonical intent with an unknown sibling, creator-PID
enforcement, and the POSIX fork rule that closing the parent receipt does not
unlock a still-running child. On macOS it also self-executes publisher and
adopter owner-death cases for exact private-handoff adoption, including
zero-row and partial-publication prefixes. Every adoption interruption and
namespace-replacement case checks fail-closed status, descriptor release, and
preservation of the no-delete handoff. It also proves that fork-inherited
adoption receipts and reader owners fail their current-process checks, that a
fork inside adoption cannot mint a second valid capability, and that the
parent capability remains valid. The generic-handoff classifier itself is
zero-mutation and accepts no cleanup flag; inspect, ordinary resume, and
pair-reuse checks preserve an exact duplicate pending leaf. Only the explicit
legacy lease recovery/removal transition may converge that exact duplicate or
discard an exact still-preactive pending-only publication. Other platforms
verify that adoption returns unsupported before observing or changing the
filesystem. The broader
`RelationReductionEngine`
integration target is `fast`: it repeatedly
creates and removes durable OOC leases, so its Debug single-run cost includes
the required file and parent-directory barriers.

The same binary freezes the source-private handoff-publication resume
authority. A raw `PrivateHandoffPublicationObservedPermitV1` cannot construct
`PrivateHandoffPublicationValidatedPermitV1` or enter reconciliation. The
move-only typed validator has no public constructor; validation consumes it on
every path, invokes it only on a fresh exact relation witness, and recaptures
that witness before minting the validated permit. macOS tests reject same-byte
pending replacement both before and after validation and reject tombstone
replacement after validation. They exercise the complete pending-to-tombstone
directory-sync matrix and terminate child reconcilers at every inner pair,
directory, and marker durability boundary. Each parent then proves fresh
`PendingRollback` acquisition, exact replay, and last-step tombstone removal.
Replacement and residual-marker cases preserve the attacked namespace without
permitting the next deletion.

Fork tests cover acquisition before and after process creation. The child
cannot use an inherited permit, clear the parent's logical action claim, or
reacquire through an inherited open-file-description. Resource-failure policy
also freezes the order in which a fully constructed permit state takes the
sole lock and then disarms the action-claim guard. Non-Apple tests require
`PlatformUnsupported` before lock creation or filesystem observation,
preserve a complete namespace snapshot, and then prove that a normal lock and
action claim can be acquired and released. They do not claim evidence for the
Apple cross-directory rename durability contract.

The macOS lease-crash branch also freezes consumed-canonical handoff adoption.
Only a validated permit whose reconciliation committed a complete canonical
terminal witness may enter the bridge. The returned reader retains the
original permit `State` and aliases its exact `BaseLock`; no descriptor
duplication, lock-path reopen, second lock object, or second logical-action
claim is permitted. Tests cover canonical-terminal and identical-dual
convergence, lock lifetime through reader destruction, unreconciled,
rolled-back, interrupted, failed, moved-from, and fork-inherited permits, and
a byte-identical canonical replacement immediately before receipt commit.
The last case must return `ForeignReplacementPreserved` without changing the
attacked namespace.

Windows Release also runs a native sharing-violation retry branch; non-Windows
execution cannot substitute for that platform evidence.

`test_distributed_sieve` is the `fast` integration contract for the POSIX
worker pool. Its checks remain active under `NDEBUG`. In addition to serial
relation-set equivalence and chunk splitting, it verifies parent-numbered
attempts, first-attempt failure, cleanup-intent pending failure, corrupted
completion-descriptor and relation-sequence-receipt rejection, retry
exhaustion, full private-directory and external lease-marker removal, and
preservation of legacy raw worker leaves.
A worker becomes successful only after a confirmed `waitpid()`, complete OOC
descriptor-bound read, and exact lease cleanup. The suite validates the fixed
completion report's actual special-Q and persisted-relation counts separately
from post-merge rows. The parent recomputes the complete relation-sequence
receipt after its descriptor-bound read. The test does not claim that a
completed worker can be adopted after a master crash; the current contract
invalidates and recomputes the whole distributed wave.

`test_distributed_sieve_worker_process` is the `instant` source-private
self-exec transport contract. A dedicated helper image proves exact argument
transfer, a prewritten bounded bootstrap frame on standard input, a report on
standard output, an empty environment, and closure of the batch's foreign
pipe endpoints plus the caller's explicit descriptor inventory. The parent
also covers partial `posix_spawn()` failure without invalidating earlier
tokens. Every batch result states `spawn_loop_entered` and
`child_set_complete` explicitly. A global validation or portability refusal
returns `false/false` with an empty child set. A staging or spawn-attribute
failure after result allocation returns `false/true` with a complete
zero-process slot set. A normal or slot-local partial spawn returns
`true/true` with the complete fixed-slot result set. Callers do not infer
either fact from vector size. Tokens are move-only, transfer the report
descriptor only after a confirmed terminal reap, cache the first non-`EINTR`
wait observation, and preserve uncertainty for stopped, mismatched, and
`ECHILD` observations. Windows exercises the explicit
unavailable result without claiming process-transport coverage.

The same binary covers the exact-role capability transport. It freezes child
descriptors `0..6` as bootstrap, report, standard-error snapshot, wave-root
directory, permanent WaveStore lock, attempt `BaseLock`, and anonymous
work-package file. Collision cases prove that the complete batch's child-side
sources are pre-staged at descriptor `7` or above before mapping. Closure
checks cover staged sources, foreign slots, and the platform close-from floor.
The generic spawn API remains authority-free. The repository policy checker
permits the exact-role source type and spawn entry point only in the
source-private process header, its implementation, the receipt-gated launcher
implementation, and this dedicated test. This binary does not claim
start-receipt consumption, WaveStore launcher integration, writer-authority
rehydration, or named-residue reconciliation.

`test_distributed_sieve_work_identity_codec` is the `instant` canonical
work-preimage contract. It compares the shared allocation-free field emitter
against an independent little-endian oracle, freezes the existing V1 work
digest, and proves decode/re-encode identity. Exact-prefix truncation,
trailing-byte, schema, tag, string/count bound, wire-ordinal, and semantic
corruption cases fail closed before the decoded value can be used.

`test_distributed_sieve_work_package_codec` is the `instant` immutable
work-envelope contract. It freezes the 80-byte little-endian header, exact
canonical identity body, and 32-byte domain-separated trailer against an
independent envelope oracle. Preparation and streaming emission recompute the
work binding on both passes; sink failure, size drift, or digest drift cannot
produce a trailer, and a longer second pass cannot write past the prepared
body boundary. Decoding proves the declared and actual extent plus both
digests before invoking the identity decoder, so integrity-unbound counts
cannot trigger destination allocation. Sink coverage includes partial
short-write prefixes at the header, body, and trailer boundaries.

`test_distributed_sieve_worker_cleanup_codec` is an `instant`, cross-platform,
authority-free worker-cleanup protocol contract. It seals and round-trips the
handoff projection, retained authorization, relation binding, and completion
record, then rejects source, identity, path, snapshot, and absence-evidence
drift. Windows runs the same matrix with its native absolute-path value; the
suite performs no filesystem I/O and does not claim cleanup authority.

On macOS and Linux, `test_distributed_sieve_worker_work_package_file` is the
`instant` anonymous
work-package capability contract. The injected operation matrix covers the
64KiB buffered writer, `EINTR`, short and zero writes, directory and file
policy drift, exact-once close diagnostics, fixed-leaf conflicts, and package
decode binding. Native macOS and Linux cases prove exclusive creation below a
borrowed owner-only directory descriptor, read-only same-inode reopen,
unlink-to-`nlink == 0`, directory synchronization, move-only token ownership,
and retained-descriptor revalidation. Windows does not build the native worker
entry, writer, or anonymous work-package capability graph. The repository
policy checker
permits the token and production factory only in their definition boundary and
this dedicated test, plus their first production composition inside the
receipt-gated launcher.

On macOS and Linux, `test_distributed_sieve_resume` is a split protocol and
WaveStore contract.
`DistributedSieveResumeCore` remains an `instant` pure record, dependency, and
compile-boundary test. It also compiles the source-private cleanup-authorization
passkey and receipt traits. The passkey and receipt have no production or test
mint route, so those checks freeze only the inaccessible capability surface
and are not evidence of cleanup authority.

The `DistributedSieveWaveStore*` CTest entries split the durable ownership
contract into ordered `fast` shards. The shards create and reopen the
source-private store, check exact manifest identity injection and bytes,
recover every durable publication prefix, reject noncanonical or symlinked
ancestor paths, detect ACL and namespace drift, and reject native-identity
replacement. Fork-and-pipe probes cover hook-time PID separation, concurrent
exclusion, and inherited-open-description lock lifetime. POSIX builds register
21 shards. Merge reservation, start publication, the three reconciliation
matrices, and cursor preparation use six separate shards so the combined
merge-start matrix does not exceed the `fast` single-run target. The first 20
shards use 60-second timeouts, and the process-launcher shard uses a 90-second
timeout. Windows excludes these native authority targets and instead runs
`DistributedSieveWaveStoreWindows` as an `instant`, 10-second file-level stub
contract. It proves that invalid shapes fail before the platform decision,
valid create/open and cleanup requests return `platform_unsupported` with no
result arm, hooks remain uncalled, and no requested namespace is created. The
same test target exits with the CTest convention code 77 on non-Windows hosts;
CTest and `scripts/test.sh` both record that result as a skip.

The shard union preserves the original WaveStore case order. CTest does not
register the aggregate because that would duplicate the complete matrix in
routine test selection. The compatibility selector `--suite wave-store` still
runs every WaveStore shard, and the no-argument binary still runs the core,
WaveStore, coordinator, and MergePrepared-protection suites. The script runner
continues to catalog that physical no-argument binary as `slow`, with a bounded
seven-minute timeout. CTest therefore reports the isolated fast shards, while
the script runner retains the single-process slow aggregate until it gains
logical suite aliases.

`DistributedSieveMergePreparedProtection` is a separate `fast` entry from the
same binary. It creates real finalized private OOC generations and exercises
both cold open and live root-claim classification for every legal prepared
publication prefix. Live claims remain read-only and return
`reconciliation_required`. Cold open rolls back an exact pending generation or
converges canonical and identical-dual publication prefixes, then opens the
strict manifest-bound store. The suite preserves the canonical
`MergeStartedV1` and all worker handoffs, proves that a pending rollback
advances to the next merge ordinal, proves that canonical prepared generations
do not expose a repeat ordinal, and repeats cold open with no mutation. A
bridge-hook lock probe must observe every canonical worker `BaseLock` as busy
while the target permit is held and must acquire it after the recovery round
releases locks. Malformed kind and predecessor bindings still fail closed with
complete wave-root and private-directory snapshots unchanged. The suite is
filesystem integration rather than an `instant` helper contract.

The M4b-P2b-P0b recovery contract extends that cold-open matrix. A ready
`DistributedSieveWaveStoreOpenResult` must satisfy a closed XOR: ordinary
reopen returns only `store`, while a terminal canonical prepared generation
returns only a valid `prepared_admission`. The terminal branch must retain the
permanent `WaveLock`, coordinator claim, manifest-ordered worker readers, and
merged target reader. Its release order is target, workers in reverse manifest
order, coordinator, then WaveStore. Fresh and recovered paths must expose the
same move-only `DistributedSieveMergePreparedAdmissionV1`, with no raw writer,
path, descriptor, cleanup receipt, or root-action capability.

`test_distributed_sieve_merge_writer` is the `instant` authority-free
manifest-order merge contract. It streams small finalized OOC fixtures through
the production first-`ABPair` writer, including an empty chunk and a valid
zero-row handoff, without constructing a WaveStore or private-lease
capability. The suite freezes first-payload preservation, a historical
packed-key collision, exact global and per-chunk receipts, and deterministic
output sequence and corpus digests. Same-count reader substitution,
sequence/corpus receipt drift, unsupported semantic versions, corrupt input,
and nonfresh output writers must fail before a result receipt can escape.
This test does not claim merge-generation finalization, prepared-record
publication, recovery, or cleanup authority.

On macOS, `test_distributed_sieve_merge_writer_authority` is the `fast`
real-filesystem transaction contract for a fresh merge generation. It consumes
a live coordinator admission once, creates only the exact deferred generation
writer, streams authenticated worker readers, finalizes through retained
handles, and publishes the typed `MergePreparedV1` payload. The suite covers
cross-chunk deduplication, the historical packed-key collision, zero-row
inputs, moved authority rejection, and real pending and canonical-promoted
publication prefixes. It also forks after the first relation remains in the
exact writer's stdio buffer: the child must fail on its next creator-process
check without flushing inherited bytes, while the parent still publishes the
exact expected corpus. On other platforms, the binary performs compile-time
API contract checks and skips the runtime transaction; production returns
`platform_unsupported` before minting or namespace mutation. Live claims must
protect interrupted typed prefixes with `reconciliation_required`. Cold open
now rolls back exact pending prepared prefixes and converges canonical or
identical-dual prefixes before ordinary manifest validation.
The relation-layer lease-crash suite also covers the lvalue transactional
reader adoption used by recovered prepared admission. It requires three trusted
aggregate callbacks: after the terminal match, inside the relation exact ->
callback -> exact receipt sandwich, and after reader construction under a final
exact sandwich. Callback rejection or a late injected interruption must leave
the consumed permit held, keep a competing independent adoption busy, and allow
an exact retry through that same permit. Fork-inherited and moved-from authority
must remain unusable without weakening the parent lifetime.

The MergePrepared protection shard exercises the aggregate boundary in the
real WaveStore path. Same-byte `MergeStartedV1` replacement immediately before
the target's final reader callback must fail as `namespace_conflict`. An
interruption at a later worker's receipt callback must observe every target and
worker lock held, unwind every partially adopted reader, leave no next-merge
branch, and permit an exact hook-free retry.

This evidence closes M4b-P2b-P0b. M4b-P2b-P1 adds a second recovery boundary
to `test_distributed_sieve_merge_writer_authority`. Cold open must observe four
real no-handoff writer residues without mutating them: empty, partial, and
complete `INCOMPLETE` pairs, plus a `FINAL` pair whose typed payload was built
before handoff publication. Explicit merge preparation then rolls the exact
latest canonical `MergeStartedV1` lease back to P0 while preserving the start
record, worker inputs, and absent successor namespace.

The same binary interrupts all eight raw-recovery boundaries from action-permit
admission through durable `OWNED` removal. Each prefix must cold-reopen and
converge to P0. Same-byte index and data inode replacements must fail as
`namespace_conflict` without deleting either the replacement or displaced
object. A competing process must observe `lock_busy`; after it exits, cold
reopen and recovery must succeed. This authority binary stops at the common
prepared admission. The separately cataloged merge-commit test owns every
positive `WaveMergeCommitV1` consumer claim.

`test_distributed_sieve_wave_merge_commit` is the dedicated real-filesystem
contract for the first `WaveMergeCommitV1` consumer slice. On macOS, its `core`
suite first commits a fresh prepared admission, then byte-compares that commit
with a cold reopen of the resulting committed tail. A separate case cold-opens
and consumes a canonical prepared admission. Both paths use a three-slot wave
containing an ordinary handoff, a zero-row handoff, and an empty chunk, and
prove that commit publication never removes worker artifacts. The suite also
rejects a moved admission replay without rewriting the canonical commit. The
`commit-crash` suite re-executes after pending durability, canonical promotion,
and canonical durability, then requires cold recovery to reopen the exact same
commit and merged corpus without repeating merge work. The `protection` suite
replaces the canonical commit with a byte-identical new inode between its first
and final successor validation and requires fail-closed rejection. It repeats
the replacement after a committed-tail admission exists and requires that live
tail to become invalid. The suite also rejects a competing permanent wave-lock
owner without mutation. Unsupported platforms register only the `platform`
suite.
That suite freezes the inaccessible admission and committed-tail type surface
and confirms that its compile-time-only probe leaves a candidate namespace
absent. It does not forge a prepared admission or call the consumer, so this
suite makes no runtime consumer claim. The repository policy checker separately
freezes the consumer order: admission validation, the non-Apple pre-mutation
return, then Apple-only context construction and publication.

The macOS suites start as `slow` entries until isolated Debug measurements
justify a narrower tier. Their timeouts bound each logical shard rather than
classify its expected duration. CTest does not register the aggregate because
that would duplicate the complete matrix. The script runner catalogs the
physical no-argument binary as `slow` with a five-minute timeout; the aggregate
runs all supported-host shards for direct changed-file validation. The macOS
Release CI row runs the three Apple shards as separate targeted steps, each
through `scripts/test.sh run` with its `--suite` argument, because the
cross-platform label filter excludes `slow`.

`test_distributed_sieve_resume` is also the dedicated M2j-A receipt-gated
launcher contract.
macOS and supported Linux/glibc hosts run its positive launcher matrix. Every
non-Windows host runs the close-all-unavailable case: supported hosts use the
trusted force-unavailable hook, while musl, older glibc, and other unsupported
hosts exercise the real capability query. The source-private WaveStore member
derives each bootstrap frame from the canonical `AttemptStartedV1` record
rather than accepting caller-supplied bytes. It reruns live bound-work
validation, consumes the start receipt, creates and unlinks the immutable
package, revalidates the receipt, and supplies the exact descriptor `3..6`
capability set before the first child can start. The launcher rejects a host
without an atomic close-all spawn primitive before process preparation.

All result storage, receipt anchors, bootstrap and argument views, package
storage, capability storage, and transport staging complete before the first
spawn. They do not all precede the one-shot receipt gate. A failure after that
gate can therefore return `armed_no_child` while still proving that it started
zero children. Once the lower transport enters its spawn loop, a later slot
may fail after earlier slots have started, and the result reports that partial
batch without discarding successful composites.

The launcher consumes the transport's explicit spawn-loop and complete-child-
set facts. A closed global refusal and a complete zero-process slot set remain
proven zero-child outcomes. A complete, internally consistent per-slot set
maps to `armed_no_child`, `partial`, or `all` by its process count. Any entered
or otherwise ambiguous result without such a set maps to `indeterminate` and
quarantines every receipt rather than guessing which `BaseLock` may protect a
live child.

Ten launcher cases freeze the current boundary. The non-Windows unavailable
case proves `failed_before_gate`, `process_preparation`, zero spawn, normal
receipt release, and a ready store. The other nine are successful self-exec,
live-binding mismatch before the receipt gate, invalid initial receipt after
the gate, post-carrier fixed-leaf residue, a later-slot hook rebuilding an
earlier slot's fixed leaf, post-carrier directory replacement, second-slot
namespace conflict, three-slot partial spawn, and abandoned composite
quarantine. Those nine are registered and executed only when the host reports
atomic fixed-capability close-all support; unsupported non-Windows hosts do
not execute nine no-op cases. The happy and partial children decode the
canonical `AttemptStartedV1` bootstrap, bind descriptor `3` to the exact
manifest, and bind descriptor `6` to the expected work digest. They also
verify all four capability descriptors, same-open-file-description lock
inheritance, the anonymous package's `0400` mode and zero link count, and
absence of descriptor `7` or above. The partial case keeps the successful
slots' `BaseLock` objects busy and releases the failed slot's lock.

The quarantine case runs in a forked supervisor. Its self-exec child validates
the launch, closes and proves descriptor `5` absent, emits one report frame,
and remains alive. Destroying the unreaped composite does not wait or kill;
it deliberately quarantines the receipt, WaveStore state, and `BaseLock` for
the rest of the supervisor process. The lock remains busy both while the child
is alive and after an external terminal reap. The supervisor boundary prevents
that intentional leak from accumulating in the test process.

Carrier diagnostics with `named_may_remain` stop the batch and set
`reconciliation_required`; the launcher never blindly unlinks the fixed leaf.
After carrier success, one batch-wide absence gate remains armed across every
slot. It is released only after the complete receipt set, every exact held
attempt-directory binding, and every fixed package leaf's absence have all
been revalidated after the last carrier hook. Any earlier return sets the same
flag while preserving the primary WaveStore status. The cross-slot case
rebuilds slot 0's fixed leaf from slot 1's hook and proves that the final gate
reports slot 0, starts zero children, and preserves the residue. The
directory-replacement case proves that the launcher retains both the displaced
original and the replacement directory.

The launcher boundary is internal and test-only. It does not authenticate the
path-based `posix_spawn()` executable as the same object bound by the
manifest, run the sieve, publish a no-delete handoff, or delete a named package
residue after restart. The policy checker admits launcher composition only
inside the exact `launch_worker_process_batch_v1()` function body, with closed
counts for bound work, carrier, package reader, and fixed-capability uses.
Direct launcher test use remains confined to `test_distributed_sieve_resume`
and the worker-entry self-exec contract described below.

The same binary covers the M2j-B B1 read-only restart classifier and B2
identity-bound reconciliation. A canonical `0400`, single-link package residue
can reopen only inside an exact final P8 directory whose owner and owned
markers are canonical. Its `AttemptStartedV1` must be canonical-only, must be
the latest attempt for that chunk, and must bind the same manifest, lease ID,
owner marker, directory, relative stem, and attempt coordinate. The inspector
decodes the complete work identity and authenticates body extent, total
extent, work digest, package digest, native file identity, file extent, and
effective owner. WaveStore stores the compact witness in both inventory
observations.

The positive case first reopens the unchanged no-residue P8 baseline. It then
writes a package through the canonical codec, seals and synchronizes the fixed
leaf, destroys the store, and proves that `open()`, `revalidate()`, the generic
root claim, and the exact attempt claim all succeed after restart. Legacy
private-lease recovery and fresh same-chunk creation still return
`reconciliation_required` without mutation. The sole authorized route is
`reconcile_worker_attempt_started()`: while its attempt `BaseLock` is held, it
revalidates the exact claim, record, directory, and compact witness; expands
the full carrier witness; removes that exact residue or confirms its absence;
and only after a confirmed residue-free successor normalizes the record and
recovers the private lease to P0.

The carrier synchronizes the held attempt directory for both the
residue-present and already-absent paths. Interruptions after unlink and after
directory durability leave the record and P8 lease unchanged; destroying and
reopening the store then replays both prefixes to P0. Selected directory-sync
failures return `durability_failed`, preserve the residue-free successor, and
also replay to P0. Package, directory, record, and `BaseLock` mutation
sandwiches fail closed before later record or lease mutation. A package
inserted after the first residue-free observation is preserved rather than
deleted, and hook-time probes prove that the attempt lock remains held.

Negative matrices preserve every observed leaf. They cover no record, pending
only, identical dual, wrong-coordinate, and historical-attempt bindings;
`0600`, truncated, extended, package-corrupt, valid-wrong-work, symlink,
directory, and hard-linked leaves; and same-byte package, attempt-directory,
record, and `BaseLock` replacements. Publication and normalization hooks add a
valid package immediately before record mutation and prove that full claim
revalidation returns `namespace_conflict` before the publisher runs. A
cross-chunk P3 recovery hook replaces another chunk's package and proves that
the staging directory is not removed.

B1 itself grants no cleanup, launch, or writer authority; B2 adds only the
closed reconciliation transition above. Native cleanup is exercised on macOS
and Linux. Unsupported platforms fail with the explicit platform status, and
the portable threat model still excludes an adversarial same-UID namespace
mutator. The policy checker permits one direct production inspector call in
each of `validate_private_lease_attempt_inventory()` and
`reconcile_worker_attempt_started()`, and one direct production reconciler
call only in the latter. It counts all identifier uses to reject aliases and
duplicates, forbids both `_with_ops` seams in WaveStore, confines fixed-leaf
unlink authority to the carrier, and keeps the legacy runner, launcher,
pipeline, and relation paths isolated.

B2 itself does not grant worker execution or publication authority. The M3a-1
entry boundary below rehydrates descriptors `3..6` into a read-only typed
token, M3a-2a consumes that token into exact-directory append/finalize
authority, and M3a-2b publishes the no-delete handoff. M3a-2c.1 performs one
exact durable worker chunk through those capabilities. M3a-2c.2A now
reconciles exact worker-handoff publication prefixes during a cold
`DistributedSieveWaveStore::open()`. Only missing-only coordination and
adopted/executed disposition reporting remain in M3a-2c.2.

`test_distributed_sieve_worker_entry` is the `fast` source-private M3a-1
exec-image rehydration contract. On supported macOS and Linux hosts, the
self-exec child consumes the canonical `AttemptStartedV1` bootstrap and fixed
descriptors `3..6` exactly once. It stages retained capabilities at descriptor
`7` or above with `FD_CLOEXEC`, closes the fixed inputs, and returns only a
move-only, current-process token with immutable record, manifest, work,
chunk, and package-witness facts. The token exposes no raw descriptor, path,
writer, cleanup, handoff, retry, or completion authority.

Admission recovers and no-follow reopens the exact absolute root, revalidates
its direct-parent policy, and binds the root and manifest identities. It reads
the complete canonical `AttemptStartedV1` predecessor chain, rejects pending,
later, and over-budget attempt residue, then binds the permanent and attempt
`BaseLock` names, final P8 directory, exact `RESERVED`/`OWNER`/`OWNED` markers,
frozen base-path digest, absence of every same-attempt staging candidate, and
the anonymous read-only `0400`, zero-link work package. Each lock uses a
contender-first check followed by retained-descriptor validation, so an
unlocked or freshly reopened same-inode descriptor cannot acquire a lock and
masquerade as the inherited open-file-description. A complete second
validation closes replacement sandwiches before the token becomes usable.

The test matrix covers the happy binding, revalidation, repeated adoption,
fork invalidation with parent-token preservation, every missing fixed
descriptor, package policy drift, fresh-open permanent and attempt locks,
forged predecessor chains, wrong but internally consistent base-path markers,
foreign staging residue, direct-parent policy drift, same-byte manifest,
attempt-record, and `BaseLock` replacement, and private lease marker or
pending-leaf drift. Success and failure paths both prove that standard input
and descriptors `3..6` are closed. Every case preserves the P8 artifacts and
confirms that the entry boundary creates no relation pair, handoff, cleanup
intent, or cleanup authorization. Unsupported platforms exercise the entry
API directly and return an explicit platform status without claiming native
coverage.

`test_distributed_sieve_worker_writer_authority` is the `fast`, source-private
M3a-2a/M3a-2b capability-conversion and terminal-handoff contract. It consumes
a valid M3a-1 token exactly once, adopts the inherited attempt `BaseLock` as the
same open-file-description, and creates only `corpus.relidx` and
`corpus.reldata` relative to the retained P8 directory handle. The narrow
authority is move-only and process-bound. It exposes immutable worker facts,
append, count, and one typed terminal handoff operation; it does not expose a
path, descriptor, store ID, raw `OOCRelationWriter`, generic handoff publisher,
cleanup receipt, cleanup intent, or deletion operation.

The native happy path writes two fixed relations, rejects a post-fork child's
mutators after inheriting a nonempty stdio buffer while preserving the parent
authority, finalizes the exact pair, recomputes its sequence receipt and
semantic corpus SHA-256 through duplicated exact handles, and publishes a
sealed `WorkerHandoffV1`. The test adopts the canonical handoff under the same
private lock, replaces both named files with corrupt same-extent objects,
proves a path-based reader rejects them, and still reads the original pair
through the frozen native handles. A zero-row, nonempty-chunk case fixes the
defined empty digest, exact progress facts, and header-only extents. A
pre-cache allocation failure proves strong retry-cache atomicity. Each of the
four generic publication durability prefixes is injected independently and
its pending/canonical/`RESERVED` shape is observed before retry. A different
but valid completion is rejected without changing the complete namespace
snapshot, while an exact retry converges the same canonical handoff without
creating cleanup intent.

Replacement sandwiches for the P8 directory, attempt `BaseLock`, and
private-lease markers fail after the second validation; post-conversion lock or
marker drift is rejected again at the next append, while post-conversion P8
replacement is rejected independently by the terminal preflight. Wrong
base-path binding and foreign staging residue also fail closed. A failed or
successful conversion burns the entry. Injected fresh-construction failures
preserve the primary cancellation error, distinguish a clean rollback from a
foreign replacement that requires reconciliation, and prove exact-identity
rollback cannot remove that replacement. macOS exercises authoritative
handoff publication and adoption. Linux reaches writer authority but rejects
terminal handoff before finalization or state mutation, preserving append
authority and every namespace leaf. Windows and other unsupported hosts reject
the earlier worker-entry platform gate. Neither fallback claims native
publication coverage.

`test_distributed_sieve_worker_execution` is the `fast`, source-private
M3a-2c.1 runtime-rehydration and real-chunk contract. Its 180-second timeout
covers a bounded real lattice-sieve/cofactorization probe and a self-exec
executable-digest check; it is deterministic and contains no benchmark or
unbounded search. The test rehydrates all canonical execution settings,
reconstructs the polynomial and factor base, and verifies a three-special-Q,
12-relation result twice by row order, sequence receipt, and semantic corpus
digest. It also covers special-Q and soft-relation cap priority, admission
rejection and deduplication rollback, sink failure, projective cursor
normalization, and a resumable projective hole.

The paired `test_distributed_sieve_worker_writer_authority` self-exec case
drives the complete entry-to-writer-to-handoff facade for both zero-row and
positive-row chunks. On macOS it reopens the WaveStore, adopts frozen native
OOC handles, and reads a 72-row corpus produced from one affine special-Q of a
nondegenerate cubic polynomial. Every row is checked independently for the
rational value, algebraic norm, exact factor products, prime-ideal roots,
special-Q divisibility and recording, coprimality, and admission invariants
before both receipts are reproduced. A launch through a symlink hashes the
launched executable bytes. Linux reaches the documented terminal-handoff
unsupported boundary before corpus mutation; Windows and other unsupported
hosts stop at worker entry. Those fallback cases assert fail-early behavior
and do not claim native end-to-end coverage.

`test_distributed_sieve_worker_writer_authority` is the authoritative
writer-to-cold-open entry contract for M3a-2c.2A on macOS. Real writer children
terminate with `_exit()` at pending and canonical publication boundaries. A
fresh WaveStore arms the exact pending handoff as a wave-root rollback
tombstone or converges a canonical or identical-dual prefix. Missing
`RESERVED`, nonidentical duals, pair identity or extent mismatches, and
same-byte pending or canonical replacements remain preserved. A live attempt
`BaseLock` blocks cold open without mutation until release.

`test_ooc_cleanup_transaction` owns the pending-to-tombstone directory-sync
matrix, every inner pair, owner, directory, and marker crash prefix, residual
marker rejection, and same-byte tombstone replacement. It retains the
tombstone through every partial rollback state. The fresh-open tests below own
wrong `AttemptStartedV1` digests, same-byte attempt-record replacement, and
partial-tombstone reopen. Together the three fast binaries prove that only the
matching preactive pair and lease can roll back, while a canonical handoff
revokes only its exact `RESERVED` generation.

`test_distributed_sieve_resume` freezes the complementary live-store and
multi-prefix rules. `revalidate()` observes a stable legal publication prefix
twice, releases all temporary permits, and changes no namespace leaf. It
returns `reconciliation_required` only for a prefix that still needs
mutation. A worker-handoff canonical prefix is ready, but every
chunk-terminal-failure prefix remains `terminal_failure_pending` until the
same-lock typed publisher confirms its durability. Cold `open()` is the
authorized convergence path. It acquires terminal and recoverable attempt
`BaseLock` objects in ascending manifest-chunk and attempt order, retains the
entire set while reconciling the highest nonterminal prefix, releases in LIFO
order, and rebuilds the complete global attempt chain before the next round.
The dual-chunk case observes both locks as busy in each round, observes both
as reacquirable at the round boundary, replaces a lower pending record with a
same-byte new inode, and proves that only a fresh next-round observation can
continue.

`DistributedSieveWorkerCoordinator` is the `fast`, 180-second M3a-2c.2
execution and bounded-retry ownership contract. The coordinator consumes one
WaveStore, retains its whole-round claim, and derives chunk and attempt
coordinates from the frozen manifest. Before reconciling or reserving an
attempt, one pure
`bind_distributed_sieve_work_v1()` call validates the supplied runtime objects
against the manifest work digest. Production reaches process creation only
through one source-private call site to the sealed
`DistributedSieveWaveStore::launch_worker_process_batch_v1()` member. It then
waits through typed launched-attempt owners and adopts terminal corpora through
same-handle readers. The coordinator never receives raw process, cleanup,
unlink, or legacy distributed-sieve authority. Its result owns the WaveStore,
round claim, and readers in close-only destruction order.

The positive coordinator matrix is:

| Scenario | Launch oracle | Manifest-ordered result | Artifact oracle |
|---|---|---|---|
| Fresh wave | One sealed batch contains every nonempty missing chunk | Every launched terminal chunk is `executed` | Every worker handoff remains |
| All handoffs present | Zero launch calls at runtime | Every nonempty chunk is `adopted` | Existing handoffs remain byte-identical |
| Mixed wave | The batch contains only exact missing nonempty chunks | Existing chunks are `adopted`; new terminal chunks are `executed` | Both old and new handoffs remain |
| More chunks than special-Q values | Zero-length chunks never enter the launch batch | Each zero-length chunk is `empty` in its manifest slot | No empty-chunk artifact is created |
| Nonempty zero-row handoff | Zero relaunches for that chunk | The terminal chunk is `adopted` with a zero-row receipt | The zero-row handoff remains readable |
| Failed attempt after cold reopen | The exact quiescent `AttemptStartedV1` is reconciled before one successor enters the batch | The successor is `executed` at ordinal `k+1` | The successor predecessor is the reconciled `A_k` digest |
| Live attempt `BaseLock` | Zero launch calls and no successor namespace | The round returns `retry_busy` for the exact manifest slot | The busy attempt is unchanged; earlier manifest-order attempts may already be normalized idempotently |
| Handoff published after initial observation | The second durable observation converts the exact `A_k` to adoption before any reconcile or launch | The chunk is `adopted` | No `reconciled_attempt` fact or `A_{k+1}` namespace exists |
| Handoff published after retry observation | The typed reconciler observes the terminal witness while holding the exact old-attempt `BaseLock` | Expected same-handle adoption replaces retry | Native marker and artifact snapshots still match; no successor exists |
| Retry budget exhausted | Reconciliation retains the final `BaseLock`, publishes or confirms the terminal record, and starts no chunk, including otherwise missing chunks | The round returns `retry_exhausted` with one `terminal_failed` disposition | Reopening reacquires the exact final admission and confirms the canonical record without launch or adoption |

The launch ledger must match every `executed` result by chunk, attempt ordinal,
lease, and the complete `AttemptStartedV1` record. A successful wait or child
report without the matching durable handoff is a failure, not `executed`.
The busy-late-handoff case uses an explicit process handshake instead of a
timing delay. The self-exec worker blocks `SIGUSR1`, adopts the exact entry and
its `BaseLock`, reports readiness, and waits. The coordinator's busy-observation
hook releases it; a successful terminal wait and exact handoff adoption then
prove publication. Exceptional teardown kills and reaps a still-waiting child.
The child also arms a parent-liveness guard before reporting readiness: Darwin
uses `EVFILT_PROC` and Linux uses `PR_SET_PDEATHSIG`, so an externally killed or
timed-out test process cannot orphan the still-waiting controlled worker or its
`BaseLock`.
Child exit alone never grants retry authority. A retry requires a fresh
durable observation, nonblocking acquisition of the exact old-attempt
`BaseLock`, and `reconcile_worker_attempt_started()` returning either the
immutable record plus its manifest-bounded next ordinal or an exact terminal
handoff witness. The terminal witness includes native marker and artifact
snapshots and can be consumed only by expected same-handle adoption. The
result's `reconciled_attempt` is read-only evidence and grants no launch,
cleanup, or publication capability.

Inventory validation performed while an attempt `BaseLock` is already held
must remain in that open-file-description domain. The source-private relation
bridge accepts one non-exportable borrowed-lock token, validates the parent,
named lock, retained descriptor, identity, ownership, and mode, and duplicates
the descriptor with `F_DUPFD_CLOEXEC`. The adoption receipt receives that
same-open-file-description duplicate and releases it by `close()` only; it
must neither acquire a second independent `flock` nor issue `LOCK_UN`.

Attempt claim permits at most one exact incomplete-to-terminal refresh. A
pre-lock observation may consume it, or the first inventory witness after
target-lock acquisition may consume it. After the post-lock fault boundary,
authority is revalidated and a second held inventory witness must match the
accepted successor exactly; it cannot refresh the baseline again. The
coordinator matrix includes same-byte terminal replacement after target-lock
acquisition and requires `namespace_conflict`, so inode replacement cannot be
laundered as the allowed terminal transition.

The policy checker keeps the coordinator API source-private, count-closes the
single exact attempt-open call, typed reconciler call, and sealed launcher call
site, and fixes their order after bound-work validation. It rejects the generic
lease-recovery shortcut, premature `ChunkTerminalFailureV1` use, lower
transport, cleanup, unlink, legacy entry, or public-header use. Its
`DistributedSievePolicyInventory` CTest is classified as `slow` because the
closed repository scan and self-test matrix can exceed 15 minutes on shared CI
runners and therefore exceed the `fast` budget.

`retry_exhausted` remains the coordinator-round diagnostic, while its
`terminal_failed` chunk disposition carries the durable terminal-wave
evidence. The typed WaveStore publisher retains the reconciler's root claim
and same-open-file-description final-attempt `BaseLock` after P0, then
consumes that move-only admission. It accepts no caller-built terminal record,
reason, digest, confirmation boolean, coordinate, or range. The publisher
internally emits only `attempt_budget_exhausted` with unavailable wait facts.

The canonical root leaf is
`.gnfs-wave-v1.chunk-terminal-failure-cCC`; the pending leaf appends
`.pending`. The wave permits at most one terminal coordinate. Pending-only and
canonical-only prefixes, as well as exact same-coordinate dual prefixes,
require the same retained-admission normalizer. Raw observation treats every
such prefix as structurally valid but unconfirmed because a canonical rename
may be visible before its parent-directory durability barrier. The coordinator
gives the prefix whole-wave priority and stops before process launch or
handoff adoption, but reports the absorbing terminal state only after the
publisher creates, recovers, or confirms the canonical record durably.

The acceptance matrix is:

| Scenario | Required oracle |
|---|---|
| Pending-only recovery | The retained-admission normalizer promotes the exact existing bytes; it does not recompute reason or digest |
| Exact canonical/pending dual | The same normalizer confirms the canonical identity and removes only the exact redundant pending identity |
| Same-byte terminal inode replacement | Replacement after the accepted held witness returns `namespace_conflict`; it cannot refresh the admission baseline |
| Late canonical handoff | Handoff wins under the retained final-attempt `BaseLock`; no terminal leaf is published |
| Busy final-attempt `BaseLock` | Coordinator recovery returns `retry_busy` before publication with zero terminal namespace mutation |
| Second terminal coordinate | Inventory validation preserves both leaves and returns `namespace_conflict` |
| Canonical-only terminal reopen | The coordinator reacquires the exact final admission, confirms the existing record, and returns the terminal wave error with zero launch and zero handoff-adoption calls |
| Initial reason normalization | The sealed record contains `attempt_budget_exhausted` and unavailable wait facts, independent of caller diagnostics |

Same-handle adoption also sandwiches the full corpus read with final exact
checks for both the nested `OWNER` marker and root-level `OWNED` marker. The
coordinator suite replaces each marker with a byte-identical new inode at the
pre-commit boundary and requires `namespace_conflict`; semantic record equality
alone is not sufficient lease authority.

The typed worker envelope must bind the exact canonical attempt digest, lease,
chunk, and ordinal before the relation layer can upgrade an observed permit.
The dedicated generation-bound outer executor retains the tombstone and exact
marker tail but delegates pair, owner, and directory mutation to the shared
preactive rollback core. The policy checker freezes that core, its
owner/index/data-only scanner, the two branches in
`recover_owned_private_lease_locked`, its sole typed call site, and a
repository-wide default deny for other callers. The complete generic recovery
core is exact-frozen so an earlier terminal return cannot bypass validation,
rollback, or marker-tail cleanup. The checker also freezes the complete
code-token bodies of the ordinary `recover_private_lease` and
`remove_private_lease` scopes and rejects raw physical-line splices before
comment or literal masking. Both scopes must pass cleanup-union admission
before the generic executor can run, and a rollback tombstone remains foreign.
Generic and typed rollback use the same preactive fault-point matrix. The
typed runtime matrix inserts both an unknown child and a syntactically valid
cleanup intent after tombstone durability; both must fail before the shared
core's first rename and preserve the complete injected snapshot.
At each relation mutation boundary, the WaveStore bridge revalidates the held
root, permanent lock, manifest, all exact attempt records, ordinary lease
witnesses, and non-current retained handoff permits. Phase-specific inventory
projection removes no unrelated pending, staging, or other-attempt leaf. Root,
lock, manifest, current-attempt, and lower-attempt replacement matrices prove
that the bridge diagnostic takes precedence over a generic interruption and
that no following relation mutation occurs. Non-Apple hosts fail resume
acquisition before lock or filesystem observation and do not claim native
convergence or rename-durability coverage.

`test_local_sieve_thread_budget` is the `instant` contract for balanced lane
allocation, invalid limits, and a bounded property grid. The 64-special-Q probe
remains a manual measurement and does not enter routine CI.

`test_candidate_batch_50d_sweep` is a disabled `bench;stress` CTest target. The
supported `./scripts/test.sh sweep-50d-candidate-batch [repetitions]` mode builds
it in Release, generates one real four-special-Q 50-digit candidate corpus, and
checks all 30 worker/chunk cases against a serial relation oracle. The runner
requires exactly 30 `GNFS_CANDIDATE_SWEEP_CASE_V1` records and one passing
`GNFS_CANDIDATE_SWEEP_SUMMARY_V1` record. Wall times are informational and do
not enter routine CI or a pass threshold.

`test_squfof_strategy_oracle` is a `fast` deterministic policy test. It builds
the fixed 192-case by 11-slot counterfactual matrix, verifies the frozen matrix
and stratified split identities, and solves the train-only exact subset DP.
Its iteration-count promotion gates are deterministic; it does not assert wall
time and does not change the production schedule.

`test_squfof_budget_corpus` is an `instant`, outcome-blind data contract. It
compiles the fixed-seed prospective budget corpus, independently verifies the
prime-factor metadata, and freezes a grouped train/validation/holdout split.
It deliberately neither includes nor calls SQUFOF, so the inputs and split are
committed before a budget policy observes their factor or iteration results.
The paired 3LP rows reproduce caller budgets but are not evidence for the
natural three-prime distribution; promotion claims must name their caller and
corpus scope explicitly.

`test_squfof_budget_oracle` is a `fast` deterministic offline policy gate. It
builds complete case-by-slot-by-cap matrices for the published V1 corpus and
the separately committed prospective corpus, then replays the production
budget, the preregistered absolute-cap candidate, and a train-only exact
fixed-order search. It asserts raw factor identity and integer work counts, not
wall time. Published V2 validation/holdout rows remain retrospective evidence;
only inputs sealed before the candidate's first probe are labeled prospective.
An offline result never changes the production path automatically.

`test_squfof_success_challenge_corpus` is an `instant`, outcome-blind data
contract for the next budget decision. It freezes 192 high-band normal-2LP
semiprimes across three factor-balance profiles, a grouped 2:1:1 split, and the
already selected absolute-cap candidate. It independently validates the known
prime factors and generator identity, but deliberately neither includes nor
calls SQUFOF. The corpus must be committed before either the production budget
or candidate cap is probed; its train split is not a new tuning set.

`test_squfof_success_challenge_oracle` is the paired `fast` two-cap policy
gate. It replays the production multiplier order for cap 20000 and the frozen
candidate 10056, checks every raw factor against independent `factor()` calls,
and aggregates integer work by sealed split and factor-balance profile. It does
not fit another policy or assert wall time. Any changed factor or new failure
is an immediate no-go; insufficient success coverage is reported only when
raw-factor correctness still holds. An offline result does not edit production.

`test_squfof_bench` is a disabled `bench` CTest target. The supported
`./scripts/test.sh bench-squfof [repetitions]` mode builds it in Release and runs
the fixed 50-digit SQUFOF strategy corpus. The runner validates every case,
multiplier, and summary record against one corpus, schedule, factor-result, and
failure-set identity. Wall times remain informational; the mode enforces no
performance threshold and does not enter routine CI.

`test_structured_ooc_scale --rss-case <rows> <workers>` is a manual measurement
mode, not a CTest performance assertion. Each invocation runs one scenario in a
fresh process and emits one `GNFS_RESOURCE_V1` record. The normal no-argument
gate remains a deterministic correctness test and has no timing or RSS
threshold.

`test_structured_ooc_scale --dense-stage-case <1|4>` is the disabled
`bench;stress` cardinality-anchor replay. It fixes 618,449 rows, 576,189 LP
keys, and 1,236,898 incidence entries, then executes the full observed direct
OOC route. The synthetic topology peels 493,601 singleton rows and leaves a
27,744-key degree-9 core above the planner pivot cap. A successful invocation
emits exactly one closed `GNFS_STRUCTURED_OOC_DENSE_STAGE_V1 schema=1` record.
The record makes source-read phases and stage checkpoints auditable, but wall
time and process-lifetime RSS remain observational. Lifecycle fields distinguish
the removed output lease and raw relation pair from persistent cleanup locks.
This case stays disabled in CTest, does not
enter the normal `StructuredOOCScale` gate, and must run through
`./scripts/test.sh structured-ooc-dense-stage <1|4>` in a fresh Release build.

`test_structured_filter_pipeline_120bit` is a `heavy` targeted size-transition
gate. It fixes a 120-bit semiprime and one polynomial/factor-base context, then
runs the production sieve-to-reduction route with a one-lane StandardV0 baseline
and a hardware-bounded structured route using at most four local-sieve and
incidence-building lanes. The test freezes the raw corpus, LP histogram, both
reduction outputs, and each full matrix's shape, NNZ, and canonical digest. It
disables the thin solver after matrix construction, and neither wall time nor
RSS is a pass criterion. The local `nightly` mode and scheduled nightly workflow
run it explicitly; it does not enter pull-request CI.

## Update Checklist

When adding or changing tests:

- Add the CTest entry with `LABELS` and `TIMEOUT`.
- Add the binary to `scripts/test.sh` `ALL_TEST_BINARIES`.
- Add matching entries to `TEST_TIMEOUT` and `TEST_TIER`.
- Put the test in `SMOKE_TESTS` only if it is pure `instant` and does not run a real GNFS pipeline.
- Put real pipeline tests in `MODULE_SLOW_TESTS` or a dedicated mode.
- Put a new digit band that needs a complete GNFS factorization on the
  nightly evidence ladder instead of adding a one-off pipeline test.
- For candidate, structured-relation, or SIQS shadow concurrency changes, run
  `./scripts/test.sh tsan-relation` on a supported toolchain.
- Re-run at least `./scripts/test.sh list`, `ctest --show-only=json-v1`, and the affected local test subset.

## Protected Build Boundary

The distributed-sieve receipt checker preserves the committed build commands that can change protected target sources, dependencies, compiler settings, include search, or generated code. It excludes independent test executables with literal `tests/*.cpp` sources, private links to project libraries or `Threads::Threads`, and ordinary CTest registration. Protected sources and targets, duplicate target or test names, dynamic source paths, and changes to shared build settings remain checked. The test-platform marker is accepted only when its content directly encodes the actual CMake `WIN32` condition. Literal overrides and other generated files remain checked because the runner consumes this marker when deciding which binaries are required.

Adding an ordinary independent test does not require updating the checker. More complex build changes still require reviewing the retained command boundary and the existing target dependency and compiler provenance checks. The boundary digest is derived from the previously accepted build after the same projection; it is not regenerated from each proposed change.

Runner catalog checks count each required binary in its actual binary, module, timeout, tier, and path-mapping declarations. Platform-support metadata may reference the same binary without registering it again. Duplicate declarations, appends, element overrides, and unexpected smoke registration remain failures.

# Contributing to SVKT

Bug reports, fixes and improvements are welcome. Security problems are reported privately: see
[SECURITY.md](SECURITY.md).

SVKT is at version 0.x: the source API may still change between minor versions, and the wire and
file formats are versioned separately ([docs/PROTOCOL.md](docs/PROTOCOL.md), section 10). For a
larger change (a new feature, a protocol or API change, a different design for a component),
please open an issue first, so the approach can be agreed on before you spend time on it.

Where to read up:

* [docs/STATUS.md](docs/STATUS.md): current state, open items and open decisions.
* [docs/PROTOCOL.md](docs/PROTOCOL.md): the wire and file format (normative).
* [docs/DESIGN.md](docs/DESIGN.md): design and rationale of every component. It is long: read the
  section of the component you change.
* [docs/HISTORY.md](docs/HISTORY.md): change log with measurements and investigations.

## Build

Requirements: CMake 3.21 or newer (4.x for Visual Studio 2026), a C++20 compiler (MSVC 2022 or
2026, g++ 11 or newer, clang 18; older clang versions are untested, see
[docs/USER_GUIDE.md](docs/USER_GUIDE.md#platforms-and-toolchains)) and Python 3.8 or newer. CMake fetches GoogleTest, Dear ImGui and GLFW at
configure time.

```bash
# Windows (Visual Studio 2026; for VS 2022: -G "Visual Studio 17 2022")
cmake -S . -B build/<name> -G "Visual Studio 18 2026" -A x64
cmake --build build/<name> --config Release -j 8

# Linux (packages: see docs/USER_GUIDE.md, "Build")
cmake -S . -B build/<name> -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/<name>
```

`-DSVKT_ONLY="src/client;tests/client"` builds only the listed component directories, which is
much faster than the full tree while you work on one component. Keep build directories under
`build/` (it is ignored by git and by the Docker build context).

## Test

```bash
ctest --test-dir build/<name> -C Release -j 8 -LE perf --output-on-failure   # everyday run, parallel
ctest --test-dir build/<name> -C Release -L perf --output-on-failure         # performance gates (serial)
ctest --test-dir build/<name> -C Release -R <test> --output-on-failure       # one test

# Python client (standard library only)
cd python && python -m unittest discover -s tests
cd python && python -m unittest discover -s tests -p "test_tiers.py"         # one module
cd python && python -m unittest discover -s tests -k <part of a test name>   # one test
```

* ctest labels: `perf` marks the performance gates, `integration` the end-to-end scenarios in
  `tests/integration` (they return 77 for "skipped", e.g. the viewer scenario when the viewer is not built or there is
  no display and no `xvfb-run`).
* Tests bind `127.0.0.1` port 0 and use private registry and temporary directories, so ctest runs
  them in parallel. The one exception is `svkt_example_minimal_smoke`, which runs the README's first
  example with its defaults (port 47474, probing the next 15, and the user's registry directory):
  no test may rely on 47474 being free.
* Each client test executable is a separate process on purpose: the library state is
  process-global and `init()` runs at most once per process. Do not merge them.
* The C++ tests use plain GoogleTest. `tests/common/svkt_gtest.hpp` adds the two things it lacks,
  for the sources that need them: a fatal check inside a helper function or lambda is
  `SVKT_THROW_ON_FAILURE(EXPECT_...)` (`ASSERT_*` only returns from the helper), and
  `SVKT_NOTE(...)` prints a measurement. One test: `<binary> --gtest_filter=<Suite>.<Name>`.
* Tests must not depend on the order they run in: a test binary runs all its tests in one process.
  Check a new or changed test by running its binary with `--gtest_shuffle` and a few
  `--gtest_random_seed=N` values, and the test alone with `--gtest_filter=<Suite>.<Name>`.
* Performance gates measure wall time. `SVKT_PERF_EXPECT_LT/LE/GT/GE` (`tests/client/perf_gate.hpp`)
  and the Python `PERF_GATES` (`python/tests/helpers.py`) fail only with `SVKT_PERF_GATES=1`, which
  the `<test>_perf` ctest entries (label `perf`, run serially) set; elsewhere a missed gate is only
  reported. Run them after a change to hot-path, lock or timing code, on an otherwise idle
  machine. A loaded or virtual machine can miss a gate once: rerun the single test
  (`--gtest_filter=<Suite>.<Name>` with `SVKT_PERF_GATES=1`) before calling it a regression.
* A new latency, duty-cycle or promptness threshold goes through `SVKT_PERF_EXPECT_*` in a test
  whose suite name ends in `Perf` (`TEST(PoolPerf, ...)`; the `_perf` entries run
  `--gtest_filter=*Perf.*`), in a binary registered with `svkt_client_perf_test`
  (`tests/client/CMakeLists.txt`). Hang guards with a wide margin stay plain `EXPECT_*`s.
* `SVKT_STRESS_SECONDS=N` lengthens the time-bounded stress loops.
* Soak, stress and sanitizer harnesses are opt-in (`-DSVKT_BUILD_SOAK=ON`,
  `-DSVKT_BUILD_STRESS=ON`): see [tests/soak/README.md](tests/soak/README.md) and
  [tests/stress/README.md](tests/stress/README.md).

### What the tests cover

`ctest` runs, each as its own process: the library tests (`svkt_client_*`: unit, API and macro
patterns, chained calls, tiers, record sizes, chunk pool, fiber metadata, no allocation on the
recording path, streaming server, coroutines, process metrics, version, C API compiled as C,
consumer authentication with its crypto helpers and the shared Ed25519 edge vectors of
`tests/common`), a plugin-DLL unload / process-exit test (Windows), the reader tests (incl.
fuzzing, brute-force LOD checks, private key files and the CLI's output), a CLI smoke test, the
hashes of the vendored code, a program linking both libraries, the viewer unit tests and a GL
self-test, the
example smoke tests, and the end-to-end integration tests in [tests/integration](tests/integration)
(label `integration`; integration tests that cannot run, e.g. without a display, report "skipped"):

| scenario | what it checks |
|---|---|
| `cpp_capture` | C++ example → `svkt capture` → `svkt info` / `convert` → JSON validated |
| `mixed_capture` | Python + C++ producers in one capture: both streams, same clock domain, overlapping |
| `saves` | `svkt::save()`, Python `save()`/JSON, SaveRequest (native + JSON) via the reader's `Connection` |
| `multi_process` | 4 processes captured together: every cross-process flow chain complete and causally ordered |
| `viewer` | `svkt_viewer --open <capture> --screenshot` (Xvfb on headless Linux) |
| `embed_add_subdirectory` | SVKT added to another project with `add_subdirectory`: only the libraries are configured, nothing is downloaded, the parent's build type and output directories stay; a C and a C++ program build and link against `svkt::svkt` |

The entries ending in `_perf` (label `perf`: four client test programs and the reader tests) rerun
the test cases with wall-clock timing gates and enforce them; they run serially and belong on an
idle machine (see above).

### Linux CI in Docker

The Linux CI runs in a container (Ubuntu 24.04, g++ 13 by default, Python 3.12; script:
[docker/ci.sh](docker/ci.sh)). It builds everything, runs ctest without the perf entries and the
Python tests, and fails on any compiler warning outside third-party code. Every mode first checks
that the public headers are ASCII; the other settings are listed at the top of `docker/ci.sh`.

```bash
docker build -t svkt-linux -f docker/Dockerfile .
docker run --rm -v svkt-ccache:/ccache svkt-linux                                   # g++ 13 + cppcheck
docker run --rm -v svkt-ccache:/ccache -e CC=gcc-14 -e CXX=g++-14 svkt-linux        # g++ 14
docker run --rm -v svkt-ccache:/ccache -e CC=gcc-15 -e CXX=g++-15 svkt-linux        # g++ 15
docker run --rm -v svkt-ccache:/ccache -e CC=clang-18 -e CXX=clang++-18 svkt-linux  # clang 18 (libstdc++) + clang-tidy
docker run --rm -v svkt-ccache:/ccache -e PERF=1 svkt-linux      # also the perf gates and svkt_bench (idle machine)
docker run --rm -v svkt-ccache:/ccache -e BUILD_TYPE=Debug svkt-linux
docker run --rm -v svkt-ccache:/ccache -e SANITIZE=asan-ubsan svkt-linux             # ASan + UBSan, serial ctest
```

* The `svkt-ccache` volume keeps the compiler cache between runs; without it every run compiles
  everything again.
* Run all four compilers after a change to the library, the reader or the protocol: each one
  reports warnings the others do not. They may run at the same time (they share the volume), but
  never together with `PERF=1`. A failure seen only in concurrent runs must be reproduced in a
  single run before it is debugged.
* `-e CTEST_ARGS="-R viewer"` limits ctest to the viewer tests (enough for most viewer-only
  changes); the full build, the Python tests and (in a Release build without sanitizers) the
  viewer self-test still run.
* `.dockerignore` is an allowlist: a new top-level source directory must be added to it.

GitHub Actions ([.github/workflows/ci.yml](.github/workflows/ci.yml)) runs for every push to
`master` and every pull request: the full tree on Linux (g++ 13, g++ 14, g++ 15 and clang 18 in
Release, g++ 13 in Debug; Ninja) and Windows (MSVC, Release), failing on compiler warnings; ctest
without the `integration` and `perf` labels (on Windows also without `viewer_selftest`, which
needs OpenGL), a failed test rerun once; the Python tests with Python 3.8 and 3.12 on Linux and
Windows; clang-tidy 18; cppcheck; and the ASCII check of the public headers. It does not run the
perf gates or the integration tests; run those locally. Which platforms and compilers are tested
where: [docs/USER_GUIDE.md](docs/USER_GUIDE.md#platforms-and-toolchains).

### clang-tidy

[tools/clang_tidy.py](tools/clang_tidy.py) (Python 3.8 or later, standard library only) runs
clang-tidy with `.clang-tidy` over the repository's own sources of a build tree in parallel and
fails on any finding. It needs a `compile_commands.json`, so a Ninja configure (nothing has to be
built):

```bash
cmake -S . -B build/tidy -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18
python3 tools/clang_tidy.py -p build/tidy --clang-tidy clang-tidy-18             # everything, as CI
python3 tools/clang_tidy.py -p build/tidy --clang-tidy clang-tidy-18 src/reader  # only files under src/reader
```

* The Docker clang 18 run (`-e CC=clang-18 -e CXX=clang++-18`) runs it after the build; `-e TIDY=0`
  skips it.
* Code inside `#ifdef _WIN32` is only seen by a run with a Windows compile database; CI checks the
  Linux side only.
* Cost: about the time of parsing every source once (on 12 cores ~2 min with clang-tidy 18, under
  1 min with 22). The Clang Static Analyzer (`clang-analyzer-*`) is left out: about 9 times that,
  and it found nothing in this tree.

### Benchmark results of a machine

`svkt_bench` prints the cost per operation, the throughput and the latency of single events.
With `--json FILE` it also writes them as one JSON document that describes where they were
measured: CPU, cores and threads, OS, hypervisor, a container's CPU quota, the compiler, the clock
source and the size of the clock's steps. [bench/bench_report.py](bench/bench_report.py) (Python
3.8 or later, standard library only) collects several runs of a machine into one result file and
renders the result files of any number of machines as Markdown tables, one row per machine:

```bash
python bench/bench_report.py run --exe build/bin/svkt_bench --label my-machine --note "what it is"   # 5 runs -> build/bench-results/my-machine.json
python bench/bench_report.py report build/bench-results/*.json                   # tables on stdout, -o FILE for a file
```

* Run it on an idle machine; `run` warns when its runs disagree by more than 10 %. Look at what
  else runs first (other containers, a build): a steady load gives five equal, wrong results
  and no warning.
* Give every configuration of a machine its own label (`office-windows`, `office-linux-gcc13`):
  the label is the file name and the row name. `--out bench/results` puts the file where the
  published results are ([docs/PERFORMANCE.md](docs/PERFORMANCE.md) is rendered from them).
* A machine without Python (a minimal container): run `svkt_bench --quick --json rN.json` there
  a few times, copy the files back and `python bench/bench_report.py merge r*.json --label NAME`.
* To compare CPUs, run the same binary on them: the `gcp-*` and `home-docker-gcc13` results in
  `bench/results` come from one g++ 13 Release build (no `-march`). A result built on the
  machine itself is as welcome; the file records the compiler.
* After adding or replacing a result file:
  `python bench/bench_report.py report "bench/results/*.json" --into docs/PERFORMANCE.md`, then
  check the text above the tables (and the few numbers in the README and in
  docs/USER_GUIDE.md, "What SVKT does") against them. The ctest entry `bench_report_tests`
  (`bench/test_bench_report.py`) fails while the tables differ from what the result files give.
* Tail latencies (p99.99, max, events above 100 µs) measure the operating system and a
  hypervisor as much as the library: compare them with the noise floor of the same result, and
  do not compare a virtual machine with bare metal.

### cppcheck

[tools/cppcheck.py](tools/cppcheck.py) (Python 3.8 or later, standard library only) runs cppcheck
over the repository's own sources of a build tree and fails on any finding. It needs a
`compile_commands.json`, so a Ninja configure (nothing has to be built):

```bash
cmake -S . -B build/cppcheck -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
python3 tools/cppcheck.py -p build/cppcheck              # everything, as CI
python3 tools/cppcheck.py -p build/cppcheck src/reader   # only files under src/reader
```

* Checks: cppcheck's `error`, `warning` and `portability` classes with its GoogleTest library;
  `style` and `performance` are off. The script's docstring says why, and why each suppressed id
  is suppressed.
* The tree is kept clean with the version [docker/build_cppcheck.sh](docker/build_cppcheck.sh)
  pins, which the Docker image and the GitHub job build from source. Other versions report other
  findings: Ubuntu 24.04's 2.13 has many false positives on this tree.
* The Docker run with the default compiler runs it after the configure (`-e CPPCHECK=0` skips
  it), the GitHub job `cppcheck` on every push and pull request.
* Code inside `#ifdef _WIN32` is only seen by a run with a Windows compile database; CI checks the
  Linux side only.
* Cost: about 26 s on 12 cores, under 2 min on 2 cores. The GitHub job builds the pinned
  cppcheck once (estimated 5-6 min on a 2-core runner) and caches it.
* A false positive is marked where it occurs, with the reason:
  `// cppcheck-suppress <id> ; <reason>` on the line before the finding.

### Vendored code (`third_party/`)

`third_party/monocypher` holds Monocypher 4.0.2 (Ed25519 and SHA-512 for the optional consumer
authentication), unmodified. Its [README](third_party/monocypher/README.md) records where it came
from, the SHA-256 of each file, the facts about it the design relies on, and how to update it.

* The files are never edited, formatted or linted: `.clang-format` there disables formatting,
  `tools/cppcheck.py` and `tools/clang_tidy.py` look only at the repository's own directories, and
  the files are compiled with warnings off (the build is still warning-clean). `.gitattributes`
  marks `third_party/**` as `-text`, so every checkout has upstream's bytes.
* The ctest `svkt_third_party_hashes` compares the files with the README's table; an update
  changes the files and the table together.
* The two `.c` files are compiled as C++ in the namespace `svkt_mc` and linked into both
  `svkt` and `svkt_reader`. `docker/ci.sh` checks with `nm` that neither archive defines an
  unmangled `crypto_` symbol (an application may link its own Monocypher), and the tests
  `svkt_link_both_*` link both libraries into one program in both orders.
* Code shipped in the release binaries: a new vendored library also goes into
  `THIRD_PARTY_NOTICES.md`, `tools/release/README_binaries.md` and the licence expression of
  `tools/release/package.py`.

## Requirements for a change

* **Warning-clean** on every compiler: MSVC `/W4 /permissive-`, g++ and clang
  `-Wall -Wextra -Wpedantic`. CI fails on any warning outside third-party code.
* **clang-tidy-clean** with the checks of `.clang-tidy` (checks that find defects, no style checks;
  the file says why each left-out check is left out). CI runs clang-tidy 18; keep the tree clean
  with clang-tidy 22 (Visual Studio 2026) as well: findings of different versions add up, they do
  not conflict. Mark an intentional exception where it occurs, with the check and the reason:
  `// NOLINT(<check>): <reason>`. See "clang-tidy" below.
* **Formatted** with clang-format **22** and the repository's `.clang-format`
  (`clang-format -i --style=file <files>`). Other versions format differently: check that
  `clang-format --version` says 22. Visual Studio 2026 ships it in `VC\Tools\Llvm\x64\bin`.
  `SortIncludes` is off on purpose (Windows include order).
* **cppcheck-clean** (`tools/cppcheck.py`, the pinned version): see "cppcheck" above.
* **Tests** for every change of behaviour, and for a bug fix a test that fails without the fix.
* **Docs in the same commit** as the code they describe: `README.md`, `docs/USER_GUIDE.md`, `docs/DESIGN.md`,
  `docs/PROTOCOL.md`, `docs/STATUS.md` and `python/README.md` as applicable. `STATUS.md` holds
  only the current state, open items and decisions; when a change closes an item, remove it there
  (its number stays reserved) and add the closing note to the change log in `docs/HISTORY.md`.
* The public headers (`include/`, `src/common/`) stay ASCII.
* Line endings: `.gitattributes` forces LF for `*.sh`, `*.py` and `Dockerfile`.

### Hot-path rules (`src/client`)

Tracing must never stall the traced application. In short:

* The recording path does no heap allocation, no system call and no I/O.
* Locks on the hot path are acceptable only when held briefly (no allocation, system call or I/O
  inside). Simple, briefly locked designs are preferred over complex lock-free ones.
* Trace memory is one chunk pool shared by all threads. No per-thread rings or large per-thread
  buffers: idle threads must not reserve memory.
* Application threads never wait for the pool lock when switching chunks: a bounded `try_lock`
  spin, then the event is dropped and counted (`events_dropped_no_chunk`). They only `try_lock`
  tier mutexes.
* Nothing on the application path wakes another thread (the service thread polls), and no loop
  yields the CPU.
* The library's bulk users (service, snapshot, streamer) never park in the kernel on the pool
  lock; they use `lock_bulk()`, `lock_urgent()` and `polite_lock()` (DESIGN.md section 1.3).
* The memory-ordering sequences in DESIGN.md (chunk switch, committed publication, closed list)
  are load-bearing: change them only together with the document.
* Trace memory contains no pointers.
* `thread_local` state stays trivially constructible and destructible.

[docs/DESIGN.md](docs/DESIGN.md) section 1 explains each rule.

### Protocol changes

A change to wire messages, record kinds, the args / flows blocks, discovery packets or the file
format updates, together and in one change:

1. `src/common/svkt/protocol.hpp`,
2. the C++ client (`src/client`),
3. the reader (`src/reader`),
4. the Python client (`python/svkt`),
5. both independent test decoders (`tests/client/svkt_test_decoder.hpp`,
   `python/tests/svkt_decoder.py`),
6. `docs/PROTOCOL.md`, including the versioning rules of its section 10.

The checklist is in [.claude/skills/protocol-change/SKILL.md](.claude/skills/protocol-change/SKILL.md).
A change to the authentication (PROTOCOL 3.3) also has to keep the C++ and Python verifiers
agreeing on `tests/common/ed25519_vectors.txt` (generated by `tests/common/gen_ed25519_vectors.py`).
The reader must never crash on malformed input, and the Python client behaves like the C++ client
wherever PROTOCOL.md specifies the behaviour.

## Commit messages

A plain, descriptive subject line (no `feat:` / `fix:` prefixes), then a body with a bullet list
of what changed and why. Mention what was verified (compilers, test runs, measurements) where it
matters.

## AI-assisted contributions

Contributions written with the help of AI coding assistants are allowed. The contributor is
responsible for them as for any other contribution: you must understand what you submit, have
tested it as described above, and have the right to submit it under the project's licence. An
`Assisted-by:` trailer in the commit message (naming the tool) is welcome but not required.

The repository contains [CLAUDE.md](CLAUDE.md) and [.claude/skills/](.claude/skills/), which are
instructions for AI coding assistants. They are also a compact summary of the project's build,
test and review rules, and are worth reading for human contributors too. Coding assistants follow
these instructions in every clone, so a change to them, like one to `.github/` (workflows), needs
the maintainer's review ([.github/CODEOWNERS](.github/CODEOWNERS)).

## README images

The viewer image in [README.md](README.md), `docs/images/viewer.png`, is generated:

```bash
python tools/readme_images.py   # newest svkt_viewer under build/, or --viewer PATH
```

It comes from synthetic data (`--synth`) with the screenshot option `--settle` and `TZ=UTC0`,
reduced to 256 colours (about 70 KiB), and the same viewer gives the same bytes: the script
rewrites the file only when they change. Every committed version stays in the history and makes
clones bigger, so regenerate after a change that alters what the viewer looks like, and commit
the image only when the change is worth showing. Rendering can differ by a few pixels between
GPUs and drivers; the committed image was made on Windows. Needs Pillow; Linux without a display:
`xvfb-run python tools/readme_images.py`.

## Releasing

A release is a tag `v<major>.<minor>.<patch>` on `master`, made by the maintainer. Pushing the tag
runs [.github/workflows/pypi.yml](.github/workflows/pypi.yml): it checks the tag against the
version numbers, builds the Python package and runs the Python tests against the installed wheel,
builds and tests the viewer and CLI binaries
([.github/workflows/binaries.yml](.github/workflows/binaries.yml)), uploads the Python client
to [PyPI](https://pypi.org/project/svkt/) and the binary wheels to
[PyPI](https://pypi.org/project/svkt-viewer/) once the maintainer approves the deployment, and
creates a draft GitHub release with all of them attached. The C++ library and reader are
released as the tagged source (the release's source archives).

The binaries (`svkt_viewer`, `svkt`) come as an archive and as a wheel of the PyPI project
`svkt-viewer` per platform, written by [tools/release/package.py](tools/release/package.py)
(what is in them: its docstring):

* Windows x64: MSVC with the static C++ runtime (`-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`),
  so the `.exe` files need nothing beyond Windows (the workflow checks the imports).
* Linux x86_64: built in the `manylinux_2_28` container (glibc 2.28) by
  [tools/release/linux_build.sh](tools/release/linux_build.sh), which checks the linked
  libraries and runs `auditwheel`; then tested on stock Ubuntu 22.04 and 24.04 runners, the
  viewer's self test under Xvfb included.

[tools/release/smoke_test.py](tools/release/smoke_test.py) runs both packages (the archive
unpacked, the wheel installed with pip into a new environment). `binaries.yml` also runs on
master pushes, on pull requests that change the packaging, and by hand (Actions, "Binaries",
"Run workflow"), so a release build that broke shows before a tag. To build the Linux packages
locally (Docker): `docker run --rm -v "$PWD:/src" -w /src quay.io/pypa/manylinux_2_28_x86_64
bash tools/release/linux_build.sh` (output in `dist/`); on Windows, configure with the flags of
the workflow's Build step, then `python tools/release/package.py --bin <build>/bin --platform
win_amd64` and `python tools/release/smoke_test.py`.

Every release needs its own version commit: merging a pull request does not change the version,
and a tag on a commit whose version numbers are still the old ones fails the workflow's first
check (nothing is uploaded then). In 0.x a change of the source API, the wire protocol or the
file format raises the minor version, anything else the patch version.

1. Version commit on `master` (subject "Version 0.2.0"): the new number in four files,
   * `CMakeLists.txt`: `project(svkt VERSION 0.2.0`
   * `include/svkt/version.h`: `SVKT_VERSION_MAJOR` / `MINOR` / `PATCH`
   * `python/pyproject.toml`: `version = "0.2.0"`
   * `python/svkt/_core.py`: `__version__ = "0.2.0"`

   the version in the first line of `docs/STATUS.md`, and a section `## 0.2.0 (<release date>)`
   at the top of [CHANGELOG.md](CHANGELOG.md): only the main changes since the previous release
   (`git log --oneline v0.1.1..` lists them), one line each, and a change of the source API,
   the wire protocol or the file format if there is one; no minor fixes (they stay in
   `docs/HISTORY.md`). The tests (`test_version`) check
   that the four agree with each other, not that they were raised. Check before tagging:
   `git grep -nE "^project\(svkt VERSION|VERSION_(MAJOR|MINOR|PATCH) |^version =|^__version__" -- CMakeLists.txt include/svkt/version.h python/pyproject.toml python/svkt/_core.py`
   shows the new number in each of the four files.
2. Push `master` and wait for CI to pass on that commit.
3. Tag that commit and push the tag: `git tag -a v0.2.0 -m "SVKT 0.2.0"` (signed when
   `tag.gpgsign` is set), `git push origin v0.2.0`.
4. In the workflow run (Actions, "Release"), approve the `pypi` deployment ("Review
   deployments"). The job uploads `svkt-viewer` first and `svkt` second; after a failure "Re-run
   failed jobs" skips the files already on PyPI.
5. Edit the draft release on GitHub (its notes are generated from the commits since the previous
   tag): put the version's CHANGELOG section above them, publish.

A tag whose run failed **before** the upload (the job "Publish to PyPI" was skipped, nothing on
pypi.org): delete it (`git push origin --delete v0.2.0`, `git tag -d v0.2.0`), fix master and
tag again with the same version. Once a file of a version is on PyPI, that version is used up
(PyPI takes each version only once, also after a release is deleted): a broken release is then
followed by a new patch version, never by moving its tag.

One-time setup: the repository's environment `pypi` (Settings,
Environments) requires the maintainer as reviewer and allows only tags `v*`; the trusted
publisher of both PyPI projects (`svkt` and `svkt-viewer`) is owner `StefanVK`, repository
`svk_tracing`, workflow `pypi.yml`, environment `pypi`. PyPI accepts uploads only from that
workflow, so renaming the file or the environment needs the same change on pypi.org for both
projects. `svkt-viewer` is created by its first upload: before the first release with binaries,
add it as a "pending publisher" (pypi.org, Your projects, Publishing) with those four values.
Version 0.1.0 was uploaded by hand, before this workflow existed, and has no binaries.

## Licence

SVKT is under the MIT licence ([LICENSE](LICENSE)). By submitting a contribution you agree that it
is distributed under the same licence.

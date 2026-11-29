#!/usr/bin/env python3
"""Runs cppcheck over the repository's own sources of a configured build tree; fails on any finding.

  cmake -S . -B build/cppcheck -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
  python3 tools/cppcheck.py -p build/cppcheck                    # every own source file of the build
  python3 tools/cppcheck.py -p build/cppcheck src/client viewer  # only files under these paths

Needs a compile_commands.json, so a Ninja (or Makefile) configure; nothing has to be built. The commands of the
repository's own sources (not build*/, not _deps/) are written to <build>/cppcheck/compile_commands.json and
cppcheck runs once over that, in parallel (-j). Only findings in the repository's own files are reported. Every
finding counts; the exit code is 1 if there is any, 2 on a usage error or a cppcheck failure.

cppcheck: --cppcheck PATH, else cppcheck on PATH. The tree is kept clean with the version docker/build_cppcheck.sh
pins (CI and the Docker image build that one); other versions report other findings (2.13, Ubuntu 24.04's, has
many false positives here). Windows: the Cppcheck MSI of that release; it reads a compile_commands.json of a Ninja
configure from a Developer PowerShell.

Checks (chosen 2026-11-29 on cppcheck 2.22 over the whole tree, every finding read):
  error (always on), warning, portability: defects, undefined behaviour, non-portable code.
  --library=googletest: cppcheck then knows that ASSERT_* leaves the test (no out-of-bounds or uninitialized-
      variable reports after an ASSERT_GT(v.size(), n)); 10 false positives fewer, same run time.
  Cost: 26 s on 12 cores, 104 s with -j 2 (idle machine, 2026-11-29); the check classes hardly change it (the
      parse and the value flow analysis dominate).
Left out:
  style        ~600 findings, nearly all taste (functionStatic, useStlAlgorithm, shadowFunction, const*) or false
               (knownConditionTrueFalse on platform stubs, duplicateExpression on Level | Severity); the few real
               ones were harmless redundancies. The compilers' -Wall -Wextra and clang-tidy cover unused and
               redundant code.
  performance  every finding was a by-value parameter on a cold path or by design (coro::Site, like
               std::source_location); clang-tidy's performance-* checks cover the same ground.
  unusedFunction  needs a single-threaded whole-program run, and a library's API is unused inside the library.
  information  configuration notes (missing system headers, check level), no defects.
The ids in SUPPRESS are left out for the reason beside each. A single intentional exception is marked where it
occurs, with the reason:  // cppcheck-suppress <id> ; <reason>   (on the line before, or at the end of the line).

Pure standard library, Python >= 3.8.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE_DIRS = ("bench", "examples", "include", "src", "tests", "tools", "viewer")
ENABLE = "warning,portability"
LIBRARIES = ("googletest",)
SUPPRESS = (
    # (id, why it is off) - counts are cppcheck 2.22 on the tree of 2026-11-29
    ("uninitMemberVar", "trivially constructible state is a hot-path rule (thread_local, records), payload and "
                        "placement-new buffers are left uninitialized on purpose (4 findings, all intentional)"),
    ("uninitMemberVarNoCtor", "the same for aggregates without a constructor, filled by their users (72, all "
                              "intentional); a read of an uninitialized member is the compilers' and MSan's"),
    ("duplInheritedMember", "promise hooks hide BasicTracedPromise's, test option structs override defaults: "
                            "on purpose (10)"),
    ("objectIndex", "false positive for a vector of pointers to container elements (v.push_back(&e); v[1]) (5)"),
    ("missingIncludeSystem", "system headers are not given to cppcheck"),
    ("unmatchedSuppression", "an inline suppression for a finding of another configuration or of a file outside "
                             "the paths given"),
)


def norm(path):
    return os.path.normcase(os.path.realpath(path))


def own_root_dirs():
    root = norm(ROOT)
    return tuple(os.path.join(root, d) + os.sep for d in SOURCE_DIRS)


def is_own(path, dirs):
    p = norm(path)
    return p.startswith(dirs) and os.sep + "_deps" + os.sep not in p


def rel(path):
    return os.path.relpath(norm(path), norm(ROOT)).replace(os.sep, "/")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("-p", dest="build", required=True, help="build dir with compile_commands.json")
    ap.add_argument("paths", nargs="*", help="only files under these paths (relative to the repository root)")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 1, help="parallel jobs (default: all cores)")
    ap.add_argument("--cppcheck", help="cppcheck executable (default: cppcheck on PATH)")
    ap.add_argument("--github", action="store_true", help="also print GitHub Actions ::error annotations")
    args = ap.parse_args()

    exe = args.cppcheck or shutil.which("cppcheck")
    if not exe:
        print("error: cppcheck not found (--cppcheck PATH)", file=sys.stderr)
        return 2
    db_path = os.path.join(args.build, "compile_commands.json")
    if not os.path.isfile(db_path):
        print("error: %s not found (configure with -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)" % db_path,
              file=sys.stderr)
        return 2
    with open(db_path, encoding="utf-8") as f:
        db = json.load(f)
    dirs = own_root_dirs()
    only = tuple(norm(os.path.join(ROOT, p)) for p in args.paths)
    entries = []
    for e in db:
        path = os.path.join(e["directory"], e["file"])
        if not is_own(path, dirs):
            continue
        if only and not any(norm(path) == o or norm(path).startswith(o + os.sep) for o in only):
            continue
        entries.append(e)
    if not entries:
        print("error: no source file of the repository in %s%s" % (db_path, " under the paths given" if only else ""),
              file=sys.stderr)
        return 2
    work = os.path.join(args.build, "cppcheck")
    os.makedirs(work, exist_ok=True)
    project = os.path.join(work, "compile_commands.json")
    with open(project, "w", encoding="utf-8") as f:
        json.dump(entries, f, indent=1)

    version = subprocess.run([exe, "--version"], capture_output=True, text=True).stdout.strip()
    sep = "\x1f"  # unit separator: never in a path or message
    cmd = [exe, "--project=" + project, "-j%d" % max(1, args.j), "--quiet", "--inline-suppr", "--enable=" + ENABLE,
           "--template=" + sep.join(["{file}", "{line}", "{column}", "{severity}", "{id}", "{message}"])]
    cmd += ["--library=" + lib for lib in LIBRARIES]
    cmd += ["--suppress=" + cid for cid, _ in SUPPRESS]
    cmd += ["--suppress=*:*/_deps/*"]
    print("%s over %d files, %d jobs" % (version or exe, len(entries), max(1, args.j)), flush=True)
    t0 = time.monotonic()
    proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    secs = time.monotonic() - t0

    findings, other = [], []
    seen = set()
    for line in (proc.stderr + proc.stdout).splitlines():
        parts = line.split(sep)
        if len(parts) != 6:
            if line.strip():
                other.append(line)
            continue
        file, ln, col, severity, cid, msg = parts
        if severity == "information":
            continue
        if file and not is_own(file, dirs):
            continue
        key = (rel(file) if file else "", ln, col, cid, msg)
        if key in seen:  # a header's finding, once per file that includes it
            continue
        seen.add(key)
        findings.append((key, severity))
    for line in other:
        print(line)
    findings.sort()
    for (file, ln, col, cid, msg), severity in findings:
        print("%s:%s:%s: %s: %s [%s]" % (file or "(no file)", ln, col, severity, msg, cid))
        if args.github:
            where = "file=%s,line=%s,col=%s," % (file, ln, col) if file else ""
            text = msg.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
            print("::error %stitle=cppcheck %s::%s" % (where, cid, text))
    print("cppcheck: %d finding(s) in %.0f s" % (len(findings), secs))
    if proc.returncode != 0 and not findings:
        print("error: cppcheck exited with %d" % proc.returncode, file=sys.stderr)
        return 2
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())

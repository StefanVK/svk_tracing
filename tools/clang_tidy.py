#!/usr/bin/env python3
"""Runs clang-tidy (checks: .clang-tidy) over the repository's own sources of a configured build tree.

  cmake -S . -B build/tidy -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON [-DCMAKE_CXX_COMPILER=clang++-18]
  python tools/clang_tidy.py -p build/tidy                    # every own source file of the build
  python tools/clang_tidy.py -p build/tidy src/client viewer  # only files under these paths

Needs a compile_commands.json, so a Ninja (or Makefile) configure; the Visual Studio generator writes none. Nothing
has to be built: the tree's sources include no generated headers. Files under build*/ and _deps/ are skipped, and
only headers in the repository's own source directories are reported (--header-filter). Every finding counts as an
error; the exit code is 1 if there is any (2 on a usage error). A header's finding is printed once, however many
files include it.

clang-tidy: --clang-tidy PATH, else $CLANG_TIDY, else the first of clang-tidy, clang-tidy-22 ... clang-tidy-18 on
PATH. CI uses clang-tidy 18 (Ubuntu 24.04); Visual Studio 2026 ships 22 (VC/Tools/Llvm/x64/bin/clang-tidy.exe).
The tree is kept clean with both.

Pure standard library, Python >= 3.8.
"""
import argparse
import collections
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE_DIRS = ("bench", "examples", "include", "src", "tests", "tools", "viewer")
DIAG = re.compile(r"^(?P<file>.+?):(?P<line>\d+):(?P<col>\d+): (?:warning|error): .*\[(?P<checks>[\w.,-]+)\]$")


def norm(path):
    return os.path.normcase(os.path.realpath(path))


def find_clang_tidy(explicit):
    if explicit:
        return explicit
    if os.environ.get("CLANG_TIDY"):
        return os.environ["CLANG_TIDY"]
    for name in ["clang-tidy"] + ["clang-tidy-%d" % v for v in range(22, 17, -1)]:
        found = shutil.which(name)
        if found:
            return found
    return None


def ere_escape(text):
    """Escapes text for clang-tidy's POSIX extended regular expressions."""
    return "".join("\\" + c if c in ".[]()*+?{}|^$\\" else c for c in text)


def header_filter():
    """Matches headers in the repository's source directories, with either separator (Windows spells include
    paths with both), and a drive letter in either case."""
    parts = [p for p in re.split(r"[\\/]", os.path.abspath(ROOT)) if p]
    if re.fullmatch(r"[A-Za-z]:", parts[0]):
        drive = "[%s%s]:" % (parts[0][0].upper(), parts[0][0].lower())
        prefix = "^" + drive
        parts = parts[1:]
    else:
        prefix = "^"
    sep = "[/\\\\]"
    root = prefix + "".join(sep + ere_escape(p) for p in parts)
    return root + sep + "(" + "|".join(SOURCE_DIRS) + ")" + sep


def own_files(build, only):
    db_path = os.path.join(build, "compile_commands.json")
    if not os.path.isfile(db_path):
        sys.exit("error: %s not found (configure with -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)" % db_path)
    with open(db_path, encoding="utf-8") as f:
        db = json.load(f)
    root = norm(ROOT)
    dirs = tuple(os.path.join(root, d) + os.sep for d in SOURCE_DIRS)
    only = [norm(os.path.join(ROOT, p)) for p in only]
    files = {}
    for entry in db:
        path = entry["file"]
        if not os.path.isabs(path):
            path = os.path.join(entry["directory"], path)
        key = norm(path)
        rel = os.path.relpath(key, root)
        parts = rel.split(os.sep)
        if not key.startswith(dirs) or "_deps" in parts or any(p.startswith("build") for p in parts[:-1]):
            continue
        if only and not any(key == o or key.startswith(o + os.sep) for o in only):
            continue
        files.setdefault(key, path)
    return sorted(files.values())


def run_one(tidy, build, hfilter, extra, path):
    cmd = [tidy, "-p", build, "--quiet", "--header-filter=" + hfilter] + extra + [path]
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=ROOT)
    return path, proc.returncode, proc.stdout.decode("utf-8", "replace")


def split_diagnostics(output):
    """Yields (key, check list, text block) per diagnostic: its line plus the notes and source lines after it."""
    block, key, checks = [], None, None
    for line in output.splitlines():
        m = DIAG.match(line)
        if m:
            if key:
                yield key, checks, block
            key = (norm(m.group("file")), int(m.group("line")), int(m.group("col")), m.group("checks"))
            checks, block = m.group("checks").split(","), [line]
        elif key:
            block.append(line)
    if key:
        yield key, checks, block


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("-p", "--build", required=True, help="build directory with compile_commands.json")
    ap.add_argument("paths", nargs="*", help="only files under these paths (relative to the repository root)")
    ap.add_argument("--clang-tidy", help="clang-tidy executable")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 2, help="parallel clang-tidy processes")
    ap.add_argument("--extra", action="append", default=[], metavar="ARG", help="extra clang-tidy argument")
    ap.add_argument("--github", action="store_true", help="also print each finding as a GitHub Actions annotation")
    args = ap.parse_args()

    tidy = find_clang_tidy(args.clang_tidy)
    if not tidy:
        ap.error("no clang-tidy found (--clang-tidy PATH or CLANG_TIDY)")
    version = subprocess.run([tidy, "--version"], stdout=subprocess.PIPE).stdout.decode("utf-8", "replace")
    m = re.search(r"version (\S+)", version)
    files = own_files(args.build, args.paths)
    if not files:
        ap.error("no source files of the repository in %s/compile_commands.json" % args.build)
    print("clang-tidy %s: %d files, %d jobs" % (m.group(1) if m else "?", len(files), args.jobs), flush=True)

    start = time.monotonic()
    seen = set()
    per_check = collections.Counter()
    failed = []
    hfilter = header_filter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(run_one, tidy, args.build, hfilter, args.extra, f) for f in files]
        for fut in concurrent.futures.as_completed(futures):
            path, code, output = fut.result()
            found = False
            for key, checks, block in split_diagnostics(output):
                found = True
                if key in seen:
                    continue
                seen.add(key)
                per_check.update(checks)
                print("\n".join(block), flush=True)
                if args.github:
                    rel = os.path.relpath(key[0], norm(ROOT)).replace(os.sep, "/")
                    message = block[0].split(": ", 2)[-1] if block[0].count(": ") >= 2 else block[0]
                    print("::error file=%s,line=%d,col=%d,title=clang-tidy::%s" % (rel, key[1], key[2], message),
                          flush=True)
            if code != 0 and not found:
                # clang-tidy failed without a check diagnostic: a compile error, a bad config, a crash
                failed.append(path)
                print("error: clang-tidy failed on %s (exit code %d):\n%s" % (path, code, output), flush=True)

    elapsed = time.monotonic() - start
    if per_check:
        print("\nfindings per check:")
        for check, n in per_check.most_common():
            print("  %4d  %s" % (n, check))
    print("%d findings, %d files failed, %.0f s" % (len(seen), len(failed), elapsed))
    return 1 if seen or failed else 0


if __name__ == "__main__":
    sys.exit(main())

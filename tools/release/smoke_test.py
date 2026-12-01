#!/usr/bin/env python3
"""Smoke test of the packages package.py wrote, on the platform they are for.

    python tools/release/smoke_test.py --dist dist [--selftest]

Unpacks the archive (svkt-<version>-<os>.zip / .tar.gz) and runs its two binaries; installs the svkt-viewer
wheel into a new virtual environment and runs the binaries from the environment's script directory, through
`python -m svkt_viewer`, the launcher svkt-viewer and svkt_viewer.executable(). Checks the versions against CMakeLists.txt.
--selftest also runs the viewer's self test (svkt_viewer --selftest: needs a display with OpenGL, e.g. under
xvfb-run). Without it the viewer only prints its version: the Windows runners have no OpenGL.
The release workflow (.github/workflows/binaries.yml) runs this on Windows and on stock Ubuntu runners.
Standard library only.
"""

import argparse
import glob
import os
import subprocess
import sys
import tarfile
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import package  # noqa: E402  (project_version, PKG)

EXE = ".exe" if os.name == "nt" else ""


def run(cmd, expect=None, **kw):
    print("+", " ".join(cmd), flush=True)
    out = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600, **kw)
    text = out.stdout.decode("utf-8", "replace")
    if out.returncode != 0:
        sys.exit(f"exit code {out.returncode}:\n{text}")
    if expect is not None and expect not in text:
        sys.exit(f"output lacks {expect!r}:\n{text}")
    return text.strip()


def one(pattern):
    found = glob.glob(pattern)
    if len(found) != 1:
        sys.exit(f"{pattern}: {len(found)} files, expected one")
    return found[0]


def check_binaries(bin_dir, version, work, selftest):
    viewer = os.path.join(bin_dir, "svkt_viewer" + EXE)
    cli = os.path.join(bin_dir, "svkt" + EXE)
    if run([viewer, "--version"]) != f"svkt_viewer {version}":
        sys.exit(f"{viewer}: wrong version")
    if run([cli, "--version"]) != f"svkt {version}":
        sys.exit(f"{cli}: wrong version")
    trace = os.path.join(work, "gen.svkt")
    run([cli, "gen", "-o", trace, "--zones", "20000", "--quiet"])
    run([cli, "info", trace], expect="malformed 0")
    if selftest:
        run([viewer, "--selftest", "--zones", "200000", "--frames", "100"], expect="selftest: PASS", cwd=work)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--dist", default="dist", help="directory with the archive and the wheel")
    ap.add_argument("--selftest", action="store_true", help="also run svkt_viewer --selftest (needs a display)")
    args = ap.parse_args()
    version = package.project_version()
    label = "windows-x64" if os.name == "nt" else "linux-x86_64"
    platform = "win_amd64" if os.name == "nt" else "manylinux_2_28_x86_64"

    with tempfile.TemporaryDirectory() as work:
        # The archive: one folder, the binaries runnable where they are unpacked.
        folder = f"svkt-{version}-{label}"
        if os.name == "nt":
            with zipfile.ZipFile(one(os.path.join(args.dist, f"{folder}.zip"))) as z:
                z.extractall(work)
        else:
            with tarfile.open(one(os.path.join(args.dist, f"{folder}.tar.gz"))) as t:
                t.extractall(work)  # (our own archive; Python 3.12+ would want a filter argument)
        unpacked = os.path.join(work, folder)
        for name in ("README.md", "LICENSE", "THIRD_PARTY_NOTICES.md"):
            if not os.path.isfile(os.path.join(unpacked, name)):
                sys.exit(f"archive lacks {folder}/{name}")
        check_binaries(unpacked, version, work, args.selftest)

        # The wheel, installed by pip into a new environment.
        wheel = one(os.path.join(args.dist, f"{package.PKG}-{version}-py3-none-{platform}.whl"))
        env_dir = os.path.join(work, "venv")
        run([sys.executable, "-m", "venv", env_dir])
        scripts = os.path.join(env_dir, "Scripts" if os.name == "nt" else "bin")
        python = os.path.join(scripts, "python" + EXE)
        run([python, "-m", "pip", "install", "--disable-pip-version-check", "--no-index", wheel])
        check_binaries(scripts, version, work, False)
        if run([python, "-m", "svkt_viewer", "--version"]) != f"svkt_viewer {version}":
            sys.exit("python -m svkt_viewer: wrong version")
        # The launcher pip generated from entry_points.txt (the project's name as a command).
        if run([os.path.join(scripts, "svkt-viewer" + EXE), "--version"]) != f"svkt_viewer {version}":
            sys.exit("svkt-viewer (launcher): wrong version")
        got = run([python, "-c", "import svkt_viewer as v; print(v.__version__)"])
        if got != version:
            sys.exit(f"svkt_viewer.__version__ is {got!r}, expected {version!r}")
        # executable() finds the binaries of this environment, also without its script directory on PATH (an
        # environment that is not activated): from the installed files' record, not from PATH.
        env = dict(os.environ, PATH=os.path.dirname(sys.executable))
        for name in package.BINARIES:
            got = run([python, "-c", f"import svkt_viewer as v; print(v.executable({name!r}))"], env=env)
            expected = os.path.join(scripts, name + EXE)
            if os.path.normcase(os.path.realpath(got)) != os.path.normcase(os.path.realpath(expected)):
                sys.exit(f"svkt_viewer.executable({name!r}) gave {got}, expected the one in {scripts}")
    print(f"smoke test passed: {label} {version}")


if __name__ == "__main__":
    main()

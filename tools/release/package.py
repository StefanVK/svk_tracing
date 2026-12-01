#!/usr/bin/env python3
"""Packages the release binaries svkt_viewer and svkt: an archive for the GitHub release and a wheel for PyPI.

    python tools/release/package.py --bin DIR --platform win_amd64|manylinux_2_28_x86_64 [--out dist]

DIR holds the built svkt_viewer and svkt (.exe on Windows). Written into --out:

    svkt-<version>-windows-x64.zip  or  svkt-<version>-linux-x86_64.tar.gz
        one folder svkt-<version>-<os>/: the two binaries, README.md (README_binaries.md), LICENSE,
        THIRD_PARTY_NOTICES.md
    svkt_viewer-<version>-py3-none-<platform>.whl  (PyPI project "svkt-viewer")
        svkt_viewer/                   the Python package of this directory's svkt_viewer/: executable(name)
                                       finds the installed binaries, python -m svkt_viewer runs the viewer
        svkt_viewer-<version>.data/scripts/   the two binaries: pip installs them as they are into the
                                       environment's script directory (Scripts on Windows, bin on Linux)
        svkt_viewer-<version>.dist-info/      METADATA (README_binaries.md as the description), WHEEL,
                                       entry_points.txt (pip generates the launcher command svkt-viewer,
                                       the project's name, which runs svkt_viewer), RECORD, licenses/

The version is CMakeLists.txt's project(VERSION); both binaries must print it for --version, so this runs on
the platform the binaries are for. File times in both packages are SOURCE_DATE_EPOCH when it is set (the
release workflow sets the tagged commit's time), so packaging the same binaries twice gives the same files.
The wheel is written here rather than by a build backend: it holds no compiled Python code, only two
executables, and the build of those is CMake's.

Standard library only (Python 3.8+). linux_build.sh runs this in the manylinux container, the release
workflow (.github/workflows/binaries.yml) on Windows.
"""

import argparse
import base64
import gzip
import hashlib
import io
import os
import re
import stat
import subprocess
import sys
import tarfile
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

DIST_NAME = "svkt-viewer"  # PyPI project
PKG = "svkt_viewer"  # import name, and the normalized name in file names
BINARIES = ("svkt_viewer", "svkt")
PLATFORMS = {
    # wheel platform tag -> (archive label, archive format)
    "win_amd64": ("windows-x64", "zip"),
    "manylinux_2_28_x86_64": ("linux-x86_64", "tar.gz"),
    "linux_x86_64": ("linux-x86_64", "tar.gz"),  # a local build outside the manylinux container (PyPI refuses it)
}
# People type the project's name: pip makes it a command (a small launcher that starts Python, which starts the
# viewer: python -m svkt_viewer). The binaries keep their own names.
ENTRY_POINTS = "[console_scripts]\nsvkt-viewer = svkt_viewer.__main__:main\n"
LICENSE_FILES = ("LICENSE", "THIRD_PARTY_NOTICES.md")
SUMMARY = "SVKT trace viewer (svkt_viewer) and command-line tool (svkt), prebuilt for Windows and Linux"
# The wheel contains SVKT (MIT), Dear ImGui (MIT), GLFW (zlib) and the Roboto font (Apache-2.0).
LICENSE_EXPRESSION = "MIT AND Zlib AND Apache-2.0"
CLASSIFIERS = (
    "Development Status :: 3 - Alpha",
    "Environment :: Win32 (MS Windows)",
    "Environment :: X11 Applications",
    "Intended Audience :: Developers",
    "Operating System :: Microsoft :: Windows",
    "Operating System :: POSIX :: Linux",
    "Programming Language :: C++",
    "Topic :: Software Development :: Debuggers",
    "Topic :: System :: Monitoring",
)
URLS = (
    ("Homepage", "https://github.com/StefanVK/svk_tracing"),
    ("Documentation", "https://github.com/StefanVK/svk_tracing/blob/master/docs/USER_GUIDE.md#viewer"),
    ("Repository", "https://github.com/StefanVK/svk_tracing"),
    ("Issues", "https://github.com/StefanVK/svk_tracing/issues"),
)


def project_version():
    with open(os.path.join(ROOT, "CMakeLists.txt"), encoding="utf-8") as f:
        m = re.search(r"^project\(svkt VERSION (\d+\.\d+\.\d+)\b", f.read(), re.M)
    if not m:
        sys.exit("CMakeLists.txt: no project(svkt VERSION x.y.z)")
    return m.group(1)


def read_bytes(path):
    with open(path, "rb") as f:
        return f.read()


def check_binaries(bin_dir, exe_suffix, version):
    """Paths of the two binaries, after checking that each prints `<name> <version>` for --version."""
    paths = {}
    for name in BINARIES:
        path = os.path.join(bin_dir, name + exe_suffix)
        if not os.path.isfile(path):
            sys.exit(f"{path}: not found")
        out = subprocess.run([path, "--version"], stdout=subprocess.PIPE, check=True, timeout=60).stdout
        printed = out.decode("utf-8", "replace").strip()
        if printed != f"{name} {version}":
            sys.exit(f"{path} --version printed {printed!r}, expected {name} {version!r}")
        paths[name] = path
    return paths


class Entries:
    """Files of an archive: (path in the archive, content, executable)."""

    def __init__(self):
        self.items = []

    def add(self, arcname, data, executable=False):
        self.items.append((arcname, data, executable))


def zip_info(arcname, executable, mtime):
    # Zip times start in 1980 and have no time zone: the UTC fields of the epoch time.
    zi = zipfile.ZipInfo(arcname, date_time=time.gmtime(max(mtime, 315532800))[:6])
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = ((stat.S_IFREG | (0o755 if executable else 0o644)) & 0xFFFF) << 16
    zi.create_system = 3  # Unix: the mode bits above are read (pip, unzip)
    return zi


def write_zip(path, entries, mtime):
    with zipfile.ZipFile(path, "w") as z:
        for arcname, data, executable in entries.items:
            z.writestr(zip_info(arcname, executable, mtime), data, compresslevel=9)


def write_tar_gz(path, entries, mtime):
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.PAX_FORMAT) as t:
        dirs = set()
        for arcname, data, executable in entries.items:
            parent = arcname.rsplit("/", 1)[0]
            if "/" in arcname and parent not in dirs:
                dirs.add(parent)
                d = tarfile.TarInfo(parent)
                d.type, d.mode, d.mtime = tarfile.DIRTYPE, 0o755, mtime
                t.addfile(d)
            ti = tarfile.TarInfo(arcname)
            ti.size, ti.mode, ti.mtime = len(data), 0o755 if executable else 0o644, mtime
            t.addfile(ti, io.BytesIO(data))
    with open(path, "wb") as f, gzip.GzipFile(filename="", mode="wb", fileobj=f, mtime=mtime) as gz:
        gz.write(raw.getvalue())


def metadata(version, readme):
    lines = [
        "Metadata-Version: 2.4",
        f"Name: {DIST_NAME}",
        f"Version: {version}",
        f"Summary: {SUMMARY}",
        "Author: Stefan van Kessel",
        f"License-Expression: {LICENSE_EXPRESSION}",
    ]
    lines += [f"License-File: {name}" for name in LICENSE_FILES]
    lines += [f"Project-URL: {label}, {url}" for label, url in URLS]
    lines += [f"Classifier: {c}" for c in CLASSIFIERS]
    lines += ["Requires-Python: >=3.8", "Description-Content-Type: text/markdown"]
    return ("\n".join(lines) + "\n\n" + readme).encode("utf-8")


def record_line(arcname, data):
    digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode("ascii")
    return f"{arcname},sha256={digest},{len(data)}"


def wheel_entries(version, platform, binaries, readme):
    data_dir = f"{PKG}-{version}.data"
    info_dir = f"{PKG}-{version}.dist-info"
    e = Entries()
    pkg_src = os.path.join(HERE, PKG)
    for name in sorted(os.listdir(pkg_src)):
        if name.endswith(".py"):
            text = read_bytes(os.path.join(pkg_src, name)).decode("utf-8")
            if name == "__init__.py":
                text, n = re.subn(r'^__version__ = "[^"]*"', f'__version__ = "{version}"', text, flags=re.M)
                if n != 1:
                    sys.exit(f"{PKG}/__init__.py: no __version__ line")
            e.add(f"{PKG}/{name}", text.encode("utf-8"))
    for path in binaries.values():
        e.add(f"{data_dir}/scripts/{os.path.basename(path)}", read_bytes(path), executable=True)
    e.add(f"{info_dir}/METADATA", metadata(version, readme))
    wheel = f"Wheel-Version: 1.0\nGenerator: svkt tools/release/package.py\nRoot-Is-Purelib: false\nTag: py3-none-{platform}\n"
    e.add(f"{info_dir}/WHEEL", wheel.encode("ascii"))
    e.add(f"{info_dir}/entry_points.txt", ENTRY_POINTS.encode("ascii"))
    for name in LICENSE_FILES:
        e.add(f"{info_dir}/licenses/{name}", read_bytes(os.path.join(ROOT, name)))
    record = [record_line(arcname, data) for arcname, data, _ in e.items] + [f"{info_dir}/RECORD,,"]
    e.add(f"{info_dir}/RECORD", ("\n".join(record) + "\n").encode("utf-8"))
    return e


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--bin", required=True, help="directory with the built svkt_viewer and svkt")
    ap.add_argument("--platform", required=True, choices=sorted(PLATFORMS), help="wheel platform tag")
    ap.add_argument("--out", default="dist", help="output directory (default: dist)")
    args = ap.parse_args()

    version = project_version()
    label, fmt = PLATFORMS[args.platform]
    windows = args.platform.startswith("win")
    if windows != (os.name == "nt"):
        sys.exit(f"--platform {args.platform}: package on the platform the binaries are for (they are run)")
    binaries = check_binaries(args.bin, ".exe" if windows else "", version)
    mtime = int(os.environ.get("SOURCE_DATE_EPOCH") or time.time())
    # The description in LF: a Windows checkout has CRLF files, and METADATA's header lines are LF. (The licence
    # files are copied as checked out: CRLF in the Windows packages.)
    readme = read_bytes(os.path.join(HERE, "README_binaries.md")).decode("utf-8").replace("\r\n", "\n")
    readme = readme.replace("@VERSION@", version)
    os.makedirs(args.out, exist_ok=True)

    folder = f"svkt-{version}-{label}"
    archive = Entries()
    for path in binaries.values():
        archive.add(f"{folder}/{os.path.basename(path)}", read_bytes(path), executable=True)
    archive.add(f"{folder}/README.md", readme.encode("utf-8"))
    for name in LICENSE_FILES:
        archive.add(f"{folder}/{name}", read_bytes(os.path.join(ROOT, name)))
    archive_path = os.path.join(args.out, f"{folder}.{fmt}")
    (write_zip if fmt == "zip" else write_tar_gz)(archive_path, archive, mtime)

    wheel_path = os.path.join(args.out, f"{PKG}-{version}-py3-none-{args.platform}.whl")
    write_zip(wheel_path, wheel_entries(version, args.platform, binaries, readme), mtime)

    for path in (archive_path, wheel_path):
        print(f"{path} ({os.path.getsize(path) / 1048576:.1f} MiB)")


if __name__ == "__main__":
    main()

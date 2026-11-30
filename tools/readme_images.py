#!/usr/bin/env python3
"""Renders the viewer image of README.md (docs/images/viewer.png) with svkt_viewer --screenshot.

    python tools/readme_images.py                  # with the newest svkt_viewer under build/
    python tools/readme_images.py --viewer build/vs2026/bin/Release/svkt_viewer.exe
    python tools/readme_images.py --list

The image is rendered from synthetic data (--synth: fixed seed, made-up host and process names) with --settle
(steady highlights, fades over, no frame rate) and TZ=UTC0 (wall-clock times do not depend on this machine's time
zone), then reduced to a 256-colour PNG. The same viewer gives the same bytes, and the file is only rewritten when
they change: rerun after a GUI change and commit the image only if it was updated (every version stays in the
history). Rendering can differ by a few pixels between GPUs / drivers, so regenerate on one machine.

Needs Pillow (pip install pillow). Linux without a display: xvfb-run python tools/readme_images.py
"""

import argparse
import dataclasses
import io
import os
import subprocess
import sys
import tempfile
from pathlib import Path

try:
    from PIL import Image
except ImportError:
    sys.exit("readme_images.py needs Pillow: pip install pillow")

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "docs" / "images"

COMMON = ["--synth", "200000", "--no-discovery", "--scale", "1", "--settle"]


@dataclasses.dataclass
class Shot:
    name: str  # file name without extension
    what: str  # one line for --list
    width: int
    height: int
    args: list  # svkt_viewer options after COMMON

    @property
    def file(self):
        return self.name + ".png"


SHOTS = [
    Shot("viewer", "the whole window: three processes, a selected zone with its tooltip, arguments and connected zones",
         1280, 760, ["--focus", "--related", "all", "--tab", "selection"]),
]


def find_viewer():
    exe = "svkt_viewer.exe" if os.name == "nt" else "svkt_viewer"
    found = [p for p in (ROOT / "build").glob("**/bin/**/" + exe) if "_deps" not in p.parts]
    if not found:
        sys.exit(f"no {exe} under {ROOT / 'build'}: build it, or pass --viewer")
    return max(found, key=lambda p: p.stat().st_mtime)


def render(viewer, shot, tmp):
    png = Path(tmp) / shot.file
    cmd = [str(viewer)] + COMMON + ["--width", str(shot.width), "--height", str(shot.height)] + shot.args
    cmd += ["--screenshot", str(png)]
    r = subprocess.run(cmd, capture_output=True, text=True, env=dict(os.environ, TZ="UTC0"))
    if r.returncode != 0 or not png.exists():
        sys.exit(f"failed: {' '.join(cmd)}\n{r.stdout}{r.stderr}")
    # The viewer writes uncompressed PNGs (~3 MB); the UI has a few thousand colours, and 256 of them look the same.
    img = Image.open(png).convert("RGB").quantize(colors=256, method=Image.Quantize.FASTOCTREE,
                                                   dither=Image.Dither.NONE)
    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True)
    return buf.getvalue()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("names", nargs="*", help="only these (see --list)")
    ap.add_argument("--viewer", type=Path, help="svkt_viewer to use (default: the newest one under build/)")
    ap.add_argument("--out", type=Path, default=OUT, help="output directory (default docs/images)")
    ap.add_argument("--list", action="store_true", help="list the images and exit")
    a = ap.parse_args()

    if a.list:
        for s in SHOTS:
            print(f"{s.file:12} {s.width}x{s.height}  {s.what}")
        return 0
    unknown = set(a.names) - {s.name for s in SHOTS}
    if unknown:
        sys.exit(f"unknown: {', '.join(sorted(unknown))} (see --list)")
    todo = [s for s in SHOTS if not a.names or s.name in a.names]
    viewer = (a.viewer or find_viewer()).resolve()
    print(f"viewer: {viewer}")
    a.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="svkt_readme_") as tmp:
        for s in todo:
            data = render(viewer, s, tmp)
            out = a.out / s.file
            old = out.read_bytes() if out.exists() else None
            state = "new" if old is None else "unchanged" if old == data else "updated"
            if state != "unchanged":
                out.write_bytes(data)
            print(f"{state:9} {out} ({len(data) // 1024} KiB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

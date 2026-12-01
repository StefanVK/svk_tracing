"""python -m svkt_viewer [options]: runs the viewer (python -m svkt_viewer --help lists the options).

main() is also the command svkt-viewer that pip generates from the wheel's entry_points.txt."""

import os
import subprocess
import sys

from . import executable


def main():
    try:
        exe = executable("svkt_viewer")
    except FileNotFoundError as e:
        print(e, file=sys.stderr)
        return 1
    if os.name != "nt":
        os.execv(exe, [exe] + sys.argv[1:])  # (does not return)
    try:
        return subprocess.call([exe] + sys.argv[1:])
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())

"""SVKT viewer (svkt_viewer) and command-line tool (svkt) as prebuilt binaries (PyPI project svkt-viewer).

pip installs both executables into the environment's script directory (Scripts on Windows, bin on Linux), so
in an activated environment, or with that directory on PATH, `svkt_viewer` and `svkt` run directly.
executable() finds them also when it is not on PATH:

    import subprocess, svkt_viewer
    subprocess.run([svkt_viewer.executable("svkt"), "info", "run.svkt"])

`python -m svkt_viewer [options]` and the command `svkt-viewer` (the project's name) run the viewer too. The tracing client for Python programs is the separate
package svkt (pip install svkt).
"""

import os
import shutil

__version__ = "0.0.0"  # set by tools/release/package.py
__all__ = ["executable", "__version__"]

_BINARIES = ("svkt_viewer", "svkt")


def executable(name="svkt_viewer"):
    """Absolute path of the installed binary `name`: "svkt_viewer" (the viewer) or "svkt" (the CLI)."""
    if name not in _BINARIES:
        raise ValueError(f"unknown binary {name!r}: one of {', '.join(_BINARIES)}")
    file = name + (".exe" if os.name == "nt" else "")
    try:
        from importlib import metadata

        files = metadata.distribution("svkt-viewer").files or []
    except Exception:  # metadata missing or unreadable: fall back to PATH
        files = []
    for f in files:
        # The installer's RECORD lists the scripts relative to site-packages (../../Scripts/svkt.exe).
        if f.name == file:
            path = os.path.abspath(str(f.locate()))
            if os.path.isfile(path):
                return path
    path = shutil.which(file)
    if path:
        return os.path.abspath(path)
    raise FileNotFoundError(f"{file} of svkt-viewer not found (pip install --force-reinstall svkt-viewer)")

# SVKT viewer and CLI @VERSION@

Prebuilt binaries of the [SVKT](https://github.com/StefanVK/svk_tracing) trace viewer
`svkt_viewer` and the command-line tool `svkt`. SVKT is an instrumentation tracing library for
C++ and Python applications; these two programs show and record what it traces: live from
running processes, from saved `.svkt` files, and from other machines through an SSH tunnel.

![The viewer: three processes on one timeline; a selected zone with its tooltip, its arguments and the zones connected to it](https://raw.githubusercontent.com/StefanVK/svk_tracing/v@VERSION@/docs/images/viewer.png)

## Install

* **pip**: `pip install svkt-viewer` puts `svkt_viewer` and `svkt` into the environment's script
  directory (`Scripts` on Windows, `bin` on Linux), and the command `svkt-viewer`, which starts
  `svkt_viewer`. Without that directory on `PATH`:
  `python -m svkt_viewer`, and from Python `svkt_viewer.executable("svkt")` gives the CLI's path.
* **Archive**: `svkt-@VERSION@-windows-x64.zip` or `svkt-@VERSION@-linux-x86_64.tar.gz` from
  the [GitHub release](https://github.com/StefanVK/svk_tracing/releases/tag/v@VERSION@). Unpack
  it anywhere and run the programs from there; nothing else is installed.

Requirements:

* Windows 10 or 11, x64. Nothing else: the C++ runtime is linked in.
* Linux x86_64 with glibc 2.28 or later (Ubuntu 20.04, Debian 10, RHEL 8 and newer). The viewer
  needs an X11 or XWayland display and OpenGL 3.0 (Mesa or a GPU driver); `svkt` needs neither.
* For remote hosts: the `ssh` client on `PATH` (Windows 10 and 11 include one).

The binaries are not code-signed: Windows SmartScreen may warn about an unknown publisher the
first time you start a downloaded `svkt_viewer.exe` ("More info", "Run anyway"). Installed with
pip, they carry no download mark and start without that warning.

## Use

```bash
svkt_viewer                                    # lists running producers; click Connect
svkt_viewer --open run.svkt                    # a saved trace (or drop the file on the window)
svkt_viewer --demo                             # synthetic data, no producer needed
svkt_viewer --remote-host user@machine         # producers on another machine, through an SSH tunnel

svkt capture 127.0.0.1:47474 -o session.svkt   # record a live stream to a file (Ctrl+C stops)
svkt info session.svkt                         # streams, tracks, counts
svkt convert session.svkt -o session.json      # Chrome Trace Event JSON
svkt discover --ssh user@machine               # running producers on another machine
```

Timeline: wheel = zoom, drag = pan, right-drag = select a range (statistics), double-click = zoom
to a zone, Ctrl+F = find. `svkt_viewer --help` and `svkt --help` list all options.

Documentation for this version: the
[user guide](https://github.com/StefanVK/svk_tracing/blob/v@VERSION@/docs/USER_GUIDE.md#viewer)
(viewer, remote access, CLI) and the
[README](https://github.com/StefanVK/svk_tracing/blob/v@VERSION@/README.md). To trace an
application: the C++ library is built from source (CMake), the Python client is
`pip install svkt`.

## Licence

SVKT is under the MIT licence (`LICENSE`). The viewer contains Dear ImGui (MIT), GLFW (zlib) and
the Roboto font (Apache 2.0); their notices are in `THIRD_PARTY_NOTICES.md`.

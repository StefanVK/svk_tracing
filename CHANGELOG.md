# Changelog

The main changes of each release; every change in detail: [docs/HISTORY.md](docs/HISTORY.md).

## Unreleased

* Optional authentication of consumers: a producer (C++, C or Python) can require a password, a
  token or an Ed25519 key (OpenSSH public keys); the reader, `svkt capture` (`--auth-*` options,
  `SVKT_AUTH_*` variables) and the viewer (a credentials window) authenticate. Off by default;
  not encryption ([USER_GUIDE](docs/USER_GUIDE.md#authentication-optional)).
* Protocol minor revision 4 (`AuthRequest`, `AuthResponse`, Error codes 4-6; a consumer sends
  nothing before the producer's first message). Consumers of 0.1.x cannot connect to a producer
  that requires authentication; everything else stays compatible.
* C API version 5: `svkt_config.auth_*`, `svkt_stats.auth_failures` (C++ `Config::auth`,
  `Stats::auth_failures`).
* Monocypher 4.0.2 is vendored in `third_party/` (BSD-2-Clause) and compiled into the libraries
  and the binaries.

## 0.1.1 (2026-12-01)

* Prebuilt viewer and CLI for Windows x64 and Linux x86_64: `pip install svkt-viewer`, or the
  archives on the [GitHub release](https://github.com/StefanVK/svk_tracing/releases).
* Fixes in discovery, the reader and the Python client.

## 0.1.0 (2026-11-29)

First public release: C++20 client and reader libraries, `svkt` CLI, viewer, and the Python
client [`svkt`](https://pypi.org/project/svkt/) on PyPI.

"""Shared test helpers: start/stop the tracer with test-safe settings; OpenSSH
Ed25519 key files for the authentication tests."""

import base64
import os
import shutil
import struct
import sys
import tempfile
import time
import unittest

import svkt
from svkt_decoder import read_file

# Wall-clock performance gates (latency / overhead thresholds) are enforced only with SVKT_PERF_GATES=1
# (docker/ci.sh PERF=1), like the C++ SVKT_PERF_EXPECT_*: on a loaded machine they fail without a bug.
PERF_GATES = os.environ.get("SVKT_PERF_GATES", "0") not in ("", "0")


def system_monotonic_ns():
    """The system-wide monotonic clock of PROTOCOL 2.1, read independently of
    svkt: QueryPerformanceCounter with the integer formula on Windows (on
    Python < 3.10 perf_counter_ns() is process-relative there), else
    perf_counter_ns() (CLOCK_MONOTONIC)."""
    if sys.platform != "win32":
        return time.perf_counter_ns()
    import ctypes
    k32 = ctypes.WinDLL("kernel32")
    c = ctypes.c_int64()
    f = ctypes.c_int64()
    k32.QueryPerformanceFrequency(ctypes.byref(f))
    k32.QueryPerformanceCounter(ctypes.byref(c))
    c, f = c.value, f.value
    return (c // f) * 1_000_000_000 + (c % f) * 1_000_000_000 // f


def _ssh_string(b):
    if isinstance(b, str):
        b = b.encode("utf-8")
    return struct.pack(">I", len(b)) + b


def ssh_public_blob(public_key):
    """The OpenSSH public key blob: string "ssh-ed25519" · string key (51 bytes)."""
    return _ssh_string(b"ssh-ed25519") + _ssh_string(bytes(public_key))


def public_key_line(seed, comment=""):
    """The authorized_keys / .pub line of a 32-byte seed."""
    import ed25519_ref
    line = "ssh-ed25519 " + base64.b64encode(ssh_public_blob(ed25519_ref.public_key(seed))).decode("ascii")
    return line + " " + comment if comment else line


def openssh_private_key(seed, comment="", check=0x5EC0DE11, crlf=False):
    """The text of an unencrypted OpenSSH private key file ("openssh-key-v1",
    what ``ssh-keygen -t ed25519 -N ""`` writes) for a 32-byte seed. Built here
    from a fixed seed so no PEM private key is committed (secret scanners flag
    them); the C++ test writer (tests/reader/key_files.hpp) writes the same
    format."""
    import ed25519_ref
    pk = ed25519_ref.public_key(seed)
    priv = (struct.pack(">II", check, check) + _ssh_string(b"ssh-ed25519") + _ssh_string(pk)
            + _ssh_string(bytes(seed) + pk) + _ssh_string(comment))
    i = 1
    while len(priv) % 8:   # cipher "none": block size 8, padding 01 02 03 ...
        priv += bytes((i,))
        i += 1
    blob = (b"openssh-key-v1\x00" + _ssh_string(b"none") + _ssh_string(b"none") + _ssh_string(b"")
            + struct.pack(">I", 1) + _ssh_string(ssh_public_blob(pk)) + _ssh_string(priv))
    b64 = base64.b64encode(blob).decode("ascii")
    nl = "\r\n" if crlf else "\n"
    lines = ["-----BEGIN OPENSSH PRIVATE KEY-----"] + [b64[i:i + 70] for i in range(0, len(b64), 70)] \
        + ["-----END OPENSSH PRIVATE KEY-----"]
    return nl.join(lines) + nl


def write_key_pair(directory, seed, name="id_ed25519", comment="svkt test"):
    """Writes <directory>/<name> (private key) and <name>.pub; returns the
    private key path."""
    path = os.path.join(directory, name)
    with open(path, "w", newline="") as f:
        f.write(openssh_private_key(seed, comment))
    if hasattr(os, "chmod"):
        try:
            os.chmod(path, 0o600)
        except OSError:
            pass
    with open(path + ".pub", "w", newline="") as f:
        f.write(public_key_line(seed, comment) + "\n")
    return path


class TracerTestCase(unittest.TestCase):
    """Starts svkt per test: loopback only, ephemeral port, no discovery."""

    init_options = {}

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="svkt-test-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.start()

    def start(self, **overrides):
        opts = dict(port=0, bind_address="127.0.0.1", enable_discovery=False,
                    install_atexit=False, save_directory=os.path.join(self.tmp, "saves"))
        opts.update(self.init_options)
        opts.update(overrides)
        name = opts.pop("process_name", "svkt_test")
        self.assertTrue(svkt.init(name, **opts))
        self.addCleanup(svkt.shutdown)

    def restart(self, **overrides):
        svkt.shutdown()
        self.start(**overrides)

    def roundtrip(self):
        """save() -> decode with the reference decoder -> Model of stream 0."""
        path = os.path.join(self.tmp, "roundtrip.svkt")
        svkt.save(path)
        models = read_file(path)
        self.assertEqual(list(models), [0])
        m = models[0]
        self.assertEqual(m.undefined, [], "references before definitions")
        return m

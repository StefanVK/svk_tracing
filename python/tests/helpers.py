"""Shared test helpers: start/stop the tracer with test-safe settings."""

import os
import shutil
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

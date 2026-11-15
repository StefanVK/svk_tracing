"""Timestamps, clock samples, the retained clock log and clock_domain_id.

Ticks are ``time.perf_counter_ns()`` (PROTOCOL 2.1: QPC on Windows with the
exact integer formula, CLOCK_MONOTONIC on Linux), so ``ticks == monotonic_ns``
and ``ns_per_tick == 1.0``.
"""

import collections
import sys
import threading
import time

now = time.perf_counter_ns


def sample():
    """One tightly bracketed (ticks, monotonic_ns, realtime_ns) sample.

    Takes the minimum-latency bracket of several ``tick, wall, tick`` reads and
    uses the midpoint tick (PROTOCOL 2.2)."""
    best = None
    pc = time.perf_counter_ns
    wall = time.time_ns
    for _ in range(5):
        a = pc()
        r = wall()
        b = pc()
        if best is None or b - a < best[0]:
            best = (b - a, (a + b) // 2, r)
    mid = best[1]
    return (mid, mid, best[2])


class ClockLog:
    """Retained clock samples, independent of any consumer (PROTOCOL 2.2).

    Keeps the init sample, one sample per second for the last 60 s and one per
    minute in a 1024-entry ring. (The C++ library keeps denser samples because
    its TSC ticks drift against the monotonic clock; Python ticks *are* the
    monotonic clock, so mapping is exact at any spacing.) Maintained by the
    background thread via :meth:`tick`; thread safe."""

    def __init__(self):
        self._lock = threading.Lock()
        self._init = sample()
        self._seconds = collections.deque(maxlen=60)
        self._minutes = collections.deque(maxlen=1024)
        self._last_sec_tick = self._init[0]
        self._last_min_tick = self._init[0]
        self._latest = self._init

    def tick(self, force=False):
        """Takes a new sample if >= 1 s passed since the last one (or force).
        Returns the new sample or None."""
        t = now()
        if not force and t - self._last_sec_tick < 1_000_000_000:
            return None
        s = sample()
        with self._lock:
            self._seconds.append(s)
            self._last_sec_tick = s[0]
            if s[0] - self._last_min_tick >= 60_000_000_000:
                self._minutes.append(s)
                self._last_min_tick = s[0]
            self._latest = s
        return s

    def latest(self):
        with self._lock:
            return self._latest

    def samples(self):
        """All retained samples, sorted by ticks, without duplicates."""
        with self._lock:
            items = [self._init]
            items.extend(self._minutes)
            items.extend(self._seconds)
        seen = set()
        out = []
        for s in sorted(items):
            if s[0] in seen:
                continue
            seen.add(s[0])
            out.append(s)
        return out

    def to_realtime_ns(self, ticks):
        """Maps ticks to wall clock ns using the nearest retained sample
        (ns_per_tick == 1, so this is a pure offset)."""
        best = None
        for s in self.samples():
            d = abs(s[0] - ticks)
            if best is None or d < best[0]:
                best = (d, s)
        s = best[1]
        return s[2] + (ticks - s[0])


def _windows_machine_guid():
    try:
        import winreg
    except ImportError:  # pragma: no cover - not Windows
        return ""
    for access in (winreg.KEY_READ | getattr(winreg, "KEY_WOW64_64KEY", 0), winreg.KEY_READ):
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                                r"SOFTWARE\Microsoft\Cryptography", 0, access) as k:
                value, _ = winreg.QueryValueEx(k, "MachineGuid")
                return str(value)
        except OSError:
            continue
    return ""


def clock_domain_id():
    """PROTOCOL 2.3: Linux boot_id; Windows ``MachineGuid + "-" + boot time``
    where boot time = (realtime_ns - monotonic_ns) rounded to seconds (decimal).
    Empty if unknown."""
    try:
        if sys.platform.startswith("linux"):
            with open("/proc/sys/kernel/random/boot_id", "r", encoding="ascii") as f:
                return f.read().strip()
        if sys.platform == "win32":
            guid = _windows_machine_guid()
            if not guid:
                return ""
            _, mono, real = sample()
            boot_s = (real - mono + 500_000_000) // 1_000_000_000
            return "%s-%d" % (guid, boot_s)
    except OSError:
        pass
    return ""

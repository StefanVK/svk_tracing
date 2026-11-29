"""Timestamps, clock samples, the retained clock log and clock_domain_id.

Ticks are ``time.perf_counter_ns()`` (PROTOCOL 2.1: QPC on Windows with the
exact integer formula, CLOCK_MONOTONIC on Linux) and ``ns_per_tick == 1.0``.
``monotonic_ns = ticks + MONO_OFFSET``; ``MONO_OFFSET`` is 0 except on Windows
with Python < 3.10, where ``perf_counter_ns()`` counts from interpreter start
(CPython subtracts the QPC value it read first) instead of being system-wide:
there the offset back to the system-wide QPC clock is measured once at import
(:func:`_windows_qpc_offset`), so ClockSync, Pong, ``clock_domain_id`` and the
Chrome export report the system-wide clock while the recording path keeps
calling ``perf_counter_ns`` directly.
"""

import collections
import sys
import time

from ._lock import _TracerLock

now = time.perf_counter_ns


def _windows_qpc_offset(trials=200):
    """System-wide QPC ns minus ``perf_counter_ns()`` (Windows, Python < 3.10).

    QPC ns use the PROTOCOL 2.1 integer formula. Each trial reads QPC, then
    ``perf_counter_ns``, then QPC again; the offset lies inside every trial's
    interval [lo, hi], so it lies in the intersection of all of them, which is
    at most as wide as the narrowest bracket. The midpoint is returned; when
    the QPC period is a whole number of ns (1e9 % f == 0, e.g. 10 MHz) the
    offset is a multiple of the period and the midpoint is rounded to one
    (still inside the intersection, whose ends are multiples too).

    Not exact, and no exact method exists: CPython 3.8 / 3.9 compute
    ``perf_counter_ns = muldiv(QPC - t0, 1e9, f)`` with t0, the QPC value read
    at interpreter start, kept in a private C static, so the offset (t0 x the
    period at 10 MHz) can only be bracketed, and a bracket of two ctypes QPC
    calls is wider than one QPC period. Bound: the error is at most the
    distance to the farther end of the intersection, about half its width
    rounded up to one QPC period. Measured on a 10 MHz QPC: intersections 200
    to 300 ns wide on 3.8, so the error is at most 200 ns (in practice 0 or
    one period, varying from process to process). Python 3.8 / 3.9 events can
    thus be up to that far off against other processes on the host.
    Returns None if QPC cannot be read."""
    import ctypes
    k32 = ctypes.WinDLL("kernel32")
    freq = ctypes.c_int64()
    if not k32.QueryPerformanceFrequency(ctypes.byref(freq)) or freq.value <= 0:
        return None
    f = freq.value
    c = ctypes.c_int64()
    ref = ctypes.byref(c)
    qpc = k32.QueryPerformanceCounter
    pc = time.perf_counter_ns
    lo = hi = None
    for _ in range(trials):
        qpc(ref)
        c1 = c.value
        p = pc()
        qpc(ref)
        c2 = c.value
        a = (c1 // f) * 1_000_000_000 + (c1 % f) * 1_000_000_000 // f - p
        b = (c2 // f) * 1_000_000_000 + (c2 % f) * 1_000_000_000 // f - p
        lo = a if lo is None else max(lo, a)
        hi = b if hi is None else min(hi, b)
    if lo > hi:  # only possible through +-1 ns conversion rounding
        lo, hi = hi, lo
    off = (lo + hi) // 2
    if 1_000_000_000 % f == 0:
        period = 1_000_000_000 // f
        off = (off + period // 2) // period * period
    return off


# ticks + MONO_OFFSET == system-wide monotonic ns (PROTOCOL 2.1). MONO_OK is
# False if the offset is needed but could not be measured (then the clock
# domain is reported as unknown).
MONO_OFFSET = 0
MONO_OK = True
if sys.platform == "win32" and sys.version_info < (3, 10):
    try:
        _off = _windows_qpc_offset()
    except (OSError, AttributeError, ImportError):  # pragma: no cover
        _off = None
    if _off is None:  # pragma: no cover
        MONO_OK = False
    else:
        MONO_OFFSET = _off


def sample_interval_ns():
    """Spacing of the retained and live clock samples (PROTOCOL 2.2). 1 s while
    ticks are the monotonic clock (identity: consumers map events exactly
    without waiting for a sample). 100 ms when they are not (``MONO_OFFSET !=
    0``: Windows, Python 3.8 / 3.9), as PROTOCOL 2.2 asks of such producers:
    a live consumer holds events newer than the newest sample back until the
    next one, so this bounds that wait to about 100 ms (the C++ reader's own
    bound is 250 ms)."""
    return 1_000_000_000 if MONO_OFFSET == 0 else 100_000_000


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
    return (mid, mid + MONO_OFFSET, best[2])


class ClockLog:
    """Retained clock samples, independent of any consumer (PROTOCOL 2.2).

    Keeps the init sample, one sample per :func:`sample_interval_ns` (1 s, or
    100 ms on Windows with Python 3.8 / 3.9) for the last 60 s and one per
    minute in a 1024-entry ring. (Python ticks are the monotonic clock, or
    differ from it by the constant MONO_OFFSET, so mapping is exact at any
    spacing; the 100 ms spacing only shortens how long a live consumer holds
    events back, see :func:`sample_interval_ns`.) Each new sample is also
    streamed to the consumer. Maintained by the background thread via
    :meth:`tick`; thread safe.

    The lock is a ``_TracerLock`` (sections run through ``run``): saves take
    it on the application's thread, so a signal handler that saves while the
    same thread is inside a section gets ``_Reentrant`` instead of a deadlock,
    and an asynchronous exception (Ctrl+C) never leaves it held, which would
    stop the server thread at its next tick."""

    def __init__(self, interval_ns=None):
        self._lock = _TracerLock()
        self.interval_ns = sample_interval_ns() if interval_ns is None else int(interval_ns)
        self._init = sample()
        self._seconds = collections.deque(maxlen=max(1, 60_000_000_000 // self.interval_ns))
        self._minutes = collections.deque(maxlen=1024)
        self._last_sec_tick = self._init[0]
        self._last_min_tick = self._init[0]
        self._latest = self._init

    def tick(self, force=False):
        """Takes a new sample if >= interval_ns passed since the last periodic
        one (or force). Returns the new sample or None. A forced sample (for a
        handshake or a save) is retained but does not move the periodic
        schedule: the next periodic sample, the one streamed to the consumers
        already connected, is still due interval_ns after the previous one, however
        often forced samples are taken (PROTOCOL 2.2)."""
        t = now()
        if not force and t - self._last_sec_tick < self.interval_ns:
            return None
        s = sample()
        self._lock.run(self._add, s, force)
        return s

    def _add(self, s, force):
        self._seconds.append(s)
        if not force:
            self._last_sec_tick = s[0]
        if s[0] - self._last_min_tick >= 60_000_000_000:
            self._minutes.append(s)
            self._last_min_tick = s[0]
        self._latest = s

    def latest(self):
        return self._latest     # one attribute load: atomic

    def _items(self):
        items = [self._init]
        items.extend(self._minutes)
        items.extend(self._seconds)
        return items

    def samples(self):
        """All retained samples, sorted by ticks, without duplicates."""
        items = self._lock.run(self._items)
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
            if not guid or not MONO_OK:
                return ""
            _, mono, real = sample()
            boot_s = (real - mono + 500_000_000) // 1_000_000_000
            return "%s-%d" % (guid, boot_s)
    except OSError:
        pass
    return ""

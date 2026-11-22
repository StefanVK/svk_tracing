"""Recording core: the process-wide tracer, execution contexts, tiers and the
instrumentation primitives (zones, instants, counters, messages, frames, flows).

Concurrency model
-----------------
* All retained records live in ONE set of tier deques shared by every thread
  (the "shared memory pool" of the C++ design), guarded by ``Tracer.lock``.
  The GIL alone is not enough because the capacity check, the eviction /
  demotion cascade, the tier append and the appends to the consumers' live
  queues form one compound operation.
* Application threads never wait for that lock on the recording path: they
  append finished records to a shared *intake* deque
  (``collections.deque.append`` is atomic in CPython, including free-threaded
  builds). The server thread drains the intake into the tiers every stream
  interval, in batches of ``DRAIN_BATCH`` records with the lock released in
  between (background demotion, as in the C++ design). If the intake exceeds
  ``INTAKE_LIMIT`` (server starved), the appending thread moves at most
  ``ASSIST_BATCH`` records itself, and only if the lock is free right now
  (``try_run``): bounded work, no waiting.
* New thread / fiber contexts and track ends are registered without the lock
  as well: contexts go through ``Tracer._new_ctxs``, track ends travel as
  pseudo-records through the intake; both are applied by the next drain,
  before the records that refer to them.
* The lock is not re-entrant but knows exactly whether the calling thread
  holds it (C ``RLock`` owner bookkeeping), so instrumentation that runs
  inside a locked section on the same thread (a ``__del__`` / weakref callback
  triggered by the cyclic GC, a signal handler), including right after the
  acquire or right before the release, never deadlocks: it skips the locked
  work instead. Locked sections are ``_TracerLock.run`` / ``try_run`` (never
  ``with lock``, which up to Python 3.9 can skip ``__exit__``): an exception
  raised by a signal handler (Ctrl+C) at any single point leaves the lock
  released, and a section it interrupts half-way is repaired before the lock is
  given back, so at most the records being moved are lost (see ``_TracerLock``).
* Anything that reads the tiers (snapshots, live streaming, stats) drains the
  intake first, inside the same critical section, so it sees every record
  that was appended before it started.
* Records are immutable tuples; nothing in them refers to user objects (arg
  values are normalised to bool/int/float/str when recorded). Args and flows
  are *flat* tuples ``(k1, v1, k2, v2, ...)`` / ``(phase1, id1, ...)``: a record
  then holds only atomic values and tuples of atomic values, which CPython's
  cyclic GC untracks within one or two young collections. (With nested
  ``(k, v)`` pairs the args tuples reach the oldest generation still tracked,
  and full collections, run by whichever application thread allocates, slow
  down with the amount of retained history.)
* Per-context state (depth counter + open-zone stack) is only mutated by the
  thread that owns the context (the OS thread for a thread context, the event
  loop thread for an asyncio-task fiber). The server thread only *reads* the
  open-zone stacks, by taking a list slice (atomic in CPython). A zone that
  ends on another thread (or, for a fiber, in another task or a plain loop
  callback) only adds its key to the owner's ``xend`` set; the owner pops such
  zones off its stack at its next zone begin.
"""

import asyncio
import collections
import functools
import inspect
import itertools
import operator
import os
import socket
import sys
import threading
import weakref
from contextvars import ContextVar

from . import _proto as P
from ._clock import ClockLog, clock_domain_id, now

__version__ = "0.1.0"
CLIENT_LIBRARY = "svkt-python " + __version__

DETAIL = P.LEVEL_DETAIL
NORMAL = P.LEVEL_NORMAL
IMPORTANT = P.LEVEL_IMPORTANT
CRITICAL = P.LEVEL_CRITICAL

# Severities (PROTOCOL 5.1): what a record is, independent of its level (how
# long it is kept). Stored in the record's flags.
INFO = P.SEVERITY_INFO
WARNING = P.SEVERITY_WARNING
ERROR = P.SEVERITY_ERROR
_WARNING_FLAGS = WARNING << P.FLAG_SEVERITY_SHIFT
_ERROR_FLAGS = ERROR << P.FLAG_SEVERITY_SHIFT

MAX_OPEN_DEPTH = 64          # open-zone stack entries tracked per context
MAX_TEXT_CHARS = P.MAX_TEXT_BYTES  # cheap char-based pre-truncation at record time
MAX_LOCS = 65536             # source location table bound
MAX_ENDED_TRACKS = 65536     # ended threads / fibers kept regardless of retained data
MAX_FOREIGN_THREADS = 1024   # tracks kept for threads not started by ``threading``
INTAKE_LIMIT = 8192          # records waiting for the server before app threads help
ASSIST_BATCH = 64            # records an app thread moves per help (bounded, ~0.2 ms)
DRAIN_BATCH = 1024           # records moved per lock hold by the server thread
SCAN_FORGET_BATCH = 256      # ended tracks forgotten per lock hold by the reference scan
MAX_CONSUMERS = 64           # upper bound of Config.max_consumers

# Record field getters for the ended-track reference scan (_scan_ended_tracks).
_GET_KIND = operator.itemgetter(0)
_GET_TRACK = operator.itemgetter(2)
_GET_SRC = operator.itemgetter(3)
_GET_FIBER = operator.itemgetter(6)     # REC_FIBER_SLICE: the fiber's track
_IS_SLICE = P.REC_FIBER_SLICE.__eq__

# Pseudo-record kinds: pass through the intake (to keep their order relative to
# the track's records) into the live queues only, never into the tiers.
K_TRACK_END = 100
K_TRACK_DEF = 101

try:  # C-accelerated, returns None when no loop runs in this thread.
    _get_running_loop = asyncio._get_running_loop
except AttributeError:  # pragma: no cover
    def _get_running_loop():
        try:
            return asyncio.get_running_loop()
        except RuntimeError:
            return None
_current_task = asyncio.current_task
_get_ident = threading.get_ident
_getframe = getattr(sys, "_getframe", None)

# Execution-context variable for asyncio tasks: (weakref(task), fiber_ctx, tracer).
# Child tasks inherit a copy of the parent's value; the weakref identity check
# makes them create their own fiber (depth 0) instead of inheriting.
_TASK_CTX = ContextVar("svkt_task_ctx", default=None)

# The active tracer (None before init / after shutdown). Read on every hot path.
_tracer = None


_DummyThread = getattr(threading, "_DummyThread", None)


class _Reentrant(Exception):
    """Raised by ``_TracerLock.run`` / ``__enter__`` when the calling thread
    already holds the lock (instrumentation re-entered from a finalizer / signal
    handler)."""


# The tracer lock's base: the C RLock (its owner bookkeeping and C-level
# release), or the pure Python one where there is no C version.
_RLockBase = getattr(threading, "_CRLock", None) or threading._PyRLock


def _undo_acquire(lock):
    """Gives ``lock`` back if this thread owns it. Called on every exceptional
    exit from a locked section: an asynchronous exception (a signal handler
    raising ``KeyboardInterrupt``, ``PyThreadState_SetAsyncExc``) raised right
    after ``acquire()`` returned or anywhere inside the section, the only kind
    of exception a section can raise. Before releasing, the lock's ``repair``
    (if set) restores the invariants the interrupted section may have left
    half-updated. A further asynchronous exception arriving in here is dropped
    (the first one propagates) and the step repeated (``repair`` at most three
    times), so the lock is never left behind."""
    repairs = 0
    while True:
        try:
            if lock._is_owned():
                if repairs < 3:
                    repairs += 1
                    repair = getattr(lock, "repair", None)
                    if repair is not None:
                        repair()
                    repairs = 3
                lock.release()
            return
        except BaseException:   # noqa: BLE001 - see docstring
            continue


def _noop():
    pass


class _TracerLock(_RLockBase):
    """The tracer lock: not re-entrant to its users, exact about whether the
    calling thread holds it, and never left held by an asynchronous exception.

    Python code can run inside any locked section on the same thread: the
    cyclic GC runs ``__del__`` methods and weakref callbacks on whatever thread
    allocates, and signal handlers (and, from 3.12, finalizers) run at the
    interpreter's eval-breaker checks, so also between the underlying acquire
    returning and the next statement. If such code records an SVKT event, a
    blocking re-acquire would deadlock this thread and then every application
    thread. Callers on paths reachable from instrumentation therefore either
    ``try_run`` (never waits) or check ``held_by_me`` first; ``run`` raises
    ``_Reentrant`` instead of deadlocking.

    It is a C ``RLock`` used for its owner bookkeeping, never acquired
    recursively (every entry point checks ownership first): acquire and release
    update the owner inside the same C call that takes / gives back the lock,
    so ``held_by_me()`` is exact at every bytecode boundary and there is no
    separate "inside" mark that a signal handler raising (Ctrl+C) between two
    statements could leave stale.

    Locked sections are ``run`` / ``try_run``, never ``with lock`` or
    ``try: ... finally: release()``: up to Python 3.9 the interpreter also
    checks for pending signals right after a ``try`` / ``with`` block has been
    popped and before its ``finally`` / ``__exit__`` runs (bpo-29988, fixed in
    3.10), so an exception raised there skips the release. ``run`` releases
    the lock as the last call *inside* its ``try`` and gives it back from the
    ``except`` path (``_undo_acquire``) whenever an exception, wherever it was
    raised, leaves the section with the lock still owned. The one remaining
    window, on every version, is a second asynchronous exception raised at the
    first bytecode of that ``except`` path, before ``_undo_acquire`` is called
    (two exceptions within a few bytecodes). ``__enter__`` / ``try_acquire``
    remain for diagnostics and tests; they are only safe against asynchronous
    exceptions from Python 3.10.

    An asynchronous exception can also end a section in the middle of an
    update. ``repair`` (optional, called with the lock held before it is
    given back) restores the invariants that later code relies on, so such an
    exception costs at most the records being moved, never a later failure."""
    __slots__ = ("repair",)

    held_by_me = _RLockBase._is_owned

    def run(self, fn, *args):
        """Returns ``fn(*args)``, called holding the lock (waits for it). Raises
        ``_Reentrant`` if this thread already holds it."""
        if self._is_owned():
            raise _Reentrant()
        try:
            self.acquire()
            r = fn(*args)
            self.release()      # inside the try: see the class docstring
        except BaseException:
            _undo_acquire(self)
            raise
        return r

    def try_run(self, fn, *args):
        """Calls ``fn(*args)`` holding the lock if it is free right now and not
        held by this thread; never waits. Returns whether ``fn`` ran."""
        if self._is_owned():
            return False
        try:
            if not self.acquire(False):
                return False
            fn(*args)
            self.release()      # inside the try: see the class docstring
        except BaseException:
            _undo_acquire(self)
            raise
        return True

    def locked(self):
        """Whether any thread holds the lock (diagnostics and tests only)."""
        if self._is_owned():
            return True
        return not self.try_run(_noop)

    def try_acquire(self):
        """Acquires the lock if it is free right now and not held by this
        thread; never waits. Diagnostics and tests only: up to Python 3.9 an
        asynchronous exception can leave the lock held right after this
        returns True (the client uses ``try_run``)."""
        if self._is_owned():
            return False
        try:
            return self.acquire(False)
        except BaseException:
            _undo_acquire(self)
            raise

    def __enter__(self):
        """``with lock``: diagnostics and tests only, see ``try_acquire``."""
        if self._is_owned():
            raise _Reentrant()
        try:
            self.acquire()
        except BaseException:   # KeyboardInterrupt while waiting, or right after
            _undo_acquire(self)
            raise
        return self

    # release() and __exit__ are inherited unchanged (C).


class Ctx:
    """An execution context: an OS thread or an asyncio task (fiber).

    ``depth`` and ``open`` are only mutated by the owner: the thread
    (``ident``), and for a fiber only while its task (``task_ref``) runs.
    ``xend`` holds (depth, t_begin) keys of this context's zones that were ended
    by a non-owner (added by it, consumed by the owner)."""
    __slots__ = ("track", "depth", "open", "ident", "fiber", "task_ref", "task_id",
                 "info", "native", "xend", "in_slice", "_sentinel_ref", "__weakref__")

    def __init__(self, track, ident, fiber, info):
        self.track = track
        self.depth = 0
        # Open-zone stack entries: (level, depth, loc, name, t_begin).
        self.open = []
        self.ident = ident
        self.fiber = fiber
        self.task_ref = None
        self.task_id = None
        self.info = info          # the track's [kind, os_tid, parent, t_create, name, t_end]
        self.native = None        # native thread id for foreign (non-threading) threads
        self.xend = None
        self.in_slice = False
        self._sentinel_ref = None


REC_CHUNK = 512


class _RecQueue:
    """FIFO of records for the tiers and the live queue.

    Records are kept in frozen tuples of up to REC_CHUNK records plus a short
    list tail. A full cyclic-GC collection visits every element of a deque or
    list (about 13 ms for 375k records even though the records themselves are
    untracked), on whichever application thread triggers it; it does not
    traverse untracked chunk tuples at all. Not thread safe: lock held.

    An asynchronous exception can interrupt ``append`` / ``popleft`` between
    two of their updates; ``repair`` then restores a consistent queue (losing
    at most the record being popped). For that, ``_head_of`` names the chunk
    ``_head`` was last set for: if that is not the first chunk any more, the
    head is 0."""
    __slots__ = ("_chunks", "_head", "_head_of", "_tail", "n")

    def __init__(self):
        self._chunks = collections.deque()
        self._head = 0           # index of the oldest record in _chunks[0]
        self._head_of = None     # the chunk _head was last set for (see repair)
        self._tail = []
        self.n = 0

    @classmethod
    def of(cls, chunks, tail):
        """A queue holding the records of the tuples ``chunks``, then of the
        list ``tail`` (taken over)."""
        q = cls()
        q._chunks.extend(chunks)
        q._tail = tail
        q.n = sum(map(len, chunks)) + len(tail)
        return q

    def __len__(self):
        return self.n

    def append(self, rec):
        tail = self._tail
        tail.append(rec)
        self.n += 1
        if len(tail) >= REC_CHUNK:
            self._chunks.append(tuple(tail))
            self._tail = []

    def popleft(self):
        chunks = self._chunks
        if not chunks:
            if not self._tail:
                raise IndexError("pop from an empty _RecQueue")
            chunks.append(tuple(self._tail))
            self._tail = []
        c = chunks[0]
        h = self._head + 1
        rec = c[h - 1]
        if h >= len(c):
            chunks.popleft()
            self._head = 0
        else:
            self._head_of = c    # before _head (see repair)
            self._head = h
        self.n -= 1
        return rec

    def repair(self):
        """Restores the invariants after an asynchronous exception interrupted
        ``append`` / ``popleft`` (between two of their updates): a used-up
        first chunk, a stale head index, a tail already frozen into a chunk
        but not yet cleared, a wrong count."""
        ch = self._chunks
        if not ch or self._head_of is not ch[0]:
            self._head = 0       # set for a chunk popped since (or never)
        while ch and self._head >= len(ch[0]):
            ch.popleft()
            self._head = 0
        tail = self._tail
        if ch and tail and len(ch[-1]) == len(tail) and ch[-1][0] is tail[0] \
                and ch[-1][-1] is tail[-1]:
            self._tail = []
        n = len(self._tail)
        if ch:
            n += len(ch[0]) - self._head
            n += sum(map(len, itertools.islice(ch, 1, None)))
        self.n = n

    def first(self):
        """The oldest record (queue must not be empty)."""
        if self._chunks:
            return self._chunks[0][self._head]
        return self._tail[0]

    def chunks(self):
        """The records, oldest first, as a list of tuples (cheap copy)."""
        out = []
        ch = self._chunks
        if ch:
            h = self._head
            out.append(ch[0][h:] if h else ch[0])
            out.extend(itertools.islice(ch, 1, None))
        if self._tail:
            out.append(tuple(self._tail))
        return out

    def __iter__(self):
        for c in self.chunks():
            yield from c


def _rec_queue_tail(q, k):
    """The newest ``k`` records of the _RecQueue ``q`` (all if it has fewer), as
    a list, oldest first. O(k + len(q) / REC_CHUNK)."""
    if k <= 0:
        return []
    parts = []
    for c in reversed(q.chunks()):
        if len(c) >= k:
            parts.append(c[len(c) - k:])
            break
        parts.append(c)
        k -= len(c)
    parts.reverse()
    return [r for c in parts for r in c]


class Records:
    """Read-only view of records stored as a list of tuples (a snapshot of a
    _RecQueue): iterable and sized, without one big GC-visited list."""
    __slots__ = ("_chunks", "_n")

    def __init__(self, chunks):
        self._chunks = chunks
        self._n = sum(len(c) for c in chunks)

    def __len__(self):
        return self._n

    def __iter__(self):
        for c in self._chunks:
            yield from c


class LiveState:
    """One consumer's live stream (guarded by the tracer lock): the records
    drained since its last ``take_live``, its gaps per source track (see
    ``Tracer._live_drop``) and the end time of its last streamed record per
    source track. Each consumer has its own, so one that stops reading only
    loses records from its own queue (bounded by ``max_live_records``)."""
    __slots__ = ("q", "drops", "last_end", "active")

    def __init__(self):
        self.q = _RecQueue()
        self.drops = {}
        self.last_end = {}
        self.active = True


class _ThreadSentinel:
    """Stored in threading.local; collected when the thread exits."""
    __slots__ = ("__weakref__",)


def _norm_value(v):
    """Normalises an arg value to bool/int/float/str. Returns (value, truncated)."""
    c = v.__class__
    if c is bool or c is int or c is float:
        return v, False
    if c is str:
        if len(v) > MAX_TEXT_CHARS:
            return v[:MAX_TEXT_CHARS], True
        return v, False
    if isinstance(v, bool):
        return bool(v), False
    if isinstance(v, int):
        return int(v), False
    if isinstance(v, float):
        return float(v), False
    try:
        s = str(v)
    except Exception:  # noqa: BLE001 - user __str__ may raise anything
        s = "<unprintable %s>" % type(v).__name__
    if len(s) > MAX_TEXT_CHARS:
        return s[:MAX_TEXT_CHARS], True
    return s, False


def _norm_text(s):
    if s.__class__ is not str:
        s = str(s)
    if len(s) > MAX_TEXT_CHARS:
        return s[:MAX_TEXT_CHARS], True
    return s, False


def _exception_text(et, ev):
    try:
        msg = str(ev)
    except Exception:  # noqa: BLE001
        msg = "<unprintable>"
    name = getattr(et, "__name__", "Exception")
    return ("%s: %s" % (name, msg)) if msg else name


def _norm_level(level):
    """Clamps a level to DETAIL..CRITICAL (PROTOCOL 5: 0..3). Non-integers are
    truncated (``1.5`` -> NORMAL); unusable values become NORMAL. Records keep
    only valid levels, so a bad level can never break encoding."""
    try:
        v = int(level)
    except (TypeError, ValueError, OverflowError):
        return NORMAL
    if v < DETAIL:
        return DETAIL
    if v > CRITICAL:
        return CRITICAL
    return v


def _severity_flags(severity):
    """A severity as its record flag bits (PROTOCOL 5.1), clamped to
    INFO..ERROR (the reserved 3 is never sent). Non-integers are truncated;
    unusable values are INFO."""
    if severity.__class__ is int and INFO <= severity <= ERROR:
        return severity << P.FLAG_SEVERITY_SHIFT
    try:
        v = int(severity)
    except (TypeError, ValueError, OverflowError):
        return 0
    if v <= INFO:
        return 0
    return (ERROR if v > ERROR else v) << P.FLAG_SEVERITY_SHIFT


class Config:
    """Tracer configuration; see :func:`svkt.init` for the meaning of each field."""

    def __init__(self, **kw):
        self.process_name = None
        self.port = P.DEFAULT_PORT
        self.port_range = P.PORT_RANGE
        # Loopback: only consumers on this machine can connect (the stream is neither
        # authenticated nor encrypted). "0.0.0.0" or an interface address opts in to the network.
        self.bind_address = "127.0.0.1"
        self.enable_server = True
        self.enable_discovery = True         # local registry file (PROTOCOL 7.2)
        self.discovery_multicast = False     # also announce by multicast (PROTOCOL 7.1)
        # Shared tiers: (capacity in records, min_level). Tier 0 receives everything
        # >= its min_level; tier k+1 is fed by demotion out of tier k.
        self.tiers = [(100_000, DETAIL), (50_000, NORMAL), (25_000, IMPORTANT)]
        self.min_level = DETAIL
        self.stream_interval_ms = 10
        self.max_live_records = 200_000      # per consumer
        self.max_consumers = 4               # consumers served at once (1..64)
        self.allow_remote_save = True
        self.allow_remote_save_from_network = False
        self.save_directory = None
        self.save_max_files = 50
        self.save_max_bytes = 2 << 30
        self.save_min_interval_s = 5.0
        # Liveness (PROTOCOL 3). Exposed so tests can shorten them.
        self.heartbeat_timeout_s = 10.0
        self.consumer_stale_s = 5.0
        self.send_deadline_s = 5.0
        self.handshake_timeout_s = 5.0
        # Discovery (PROTOCOL 7). Overridable for tests.
        self.registry_dir = None
        self.discovery_group = P.DISCOVERY_GROUP
        self.discovery_port = P.DISCOVERY_PORT
        # Multicast interfaces: None = the listener's (PROTOCOL 7.1: all for 0.0.0.0)
        self.discovery_interfaces = None
        self.install_atexit = True
        for k, v in kw.items():
            if not hasattr(self, k):
                raise TypeError("unknown svkt config option %r" % k)
            setattr(self, k, v)
        self._validate()

    def _validate(self):
        if not self.tiers:
            raise ValueError("at least one tier is required")
        tiers = []
        for cap, lvl in self.tiers:
            cap = int(cap)
            lvl = int(lvl)
            if cap < 1:
                raise ValueError("tier capacity must be >= 1")
            if not DETAIL <= lvl <= CRITICAL:
                raise ValueError("invalid tier level %r" % lvl)
            tiers.append((cap, lvl))
        self.tiers = tiers
        self.min_level = int(self.min_level)
        if not 0 <= int(self.port) <= 65535:
            raise ValueError("invalid port")
        self.port_range = max(1, int(self.port_range))
        self.max_live_records = max(1, int(self.max_live_records))
        self.max_consumers = min(MAX_CONSUMERS, max(1, int(self.max_consumers)))
        if self.process_name is None:
            self.process_name = _default_process_name()


def _default_process_name():
    try:
        main = sys.modules.get("__main__")
        path = getattr(main, "__file__", None) or (sys.argv[0] if sys.argv and sys.argv[0] else "")
        base = os.path.splitext(os.path.basename(path))[0]
        if base and base not in ("-c", "__main__"):
            return base
    except Exception:  # noqa: BLE001
        pass
    return "python"


class Tracer:
    """Process-wide recording state. One instance per init()."""

    def __init__(self, cfg):
        self.cfg = cfg
        self.lock = _TracerLock()
        self.lock.repair = self._repair_locked
        self.min_level = cfg.min_level
        self.active = True
        self.instance_id = 0
        while self.instance_id == 0:
            self.instance_id = int.from_bytes(os.urandom(8), "little")
        self.flow_base = P.splitmix64(self.instance_id)
        self.pid = os.getpid()
        self.process_name = str(cfg.process_name)
        try:
            self.host_name = socket.gethostname()
        except OSError:
            self.host_name = ""
        self.clock = ClockLog()
        self.clock_domain_id = clock_domain_id()

        # Shared tiers (guarded by self.lock).
        self.tiers = [_RecQueue() for _ in cfg.tiers]
        self.tier_caps = [c for c, _ in cfg.tiers]
        self.tier_levels = [lv for _, lv in cfg.tiers]
        self._tier0 = self.tiers[0]
        self._cap0 = self.tier_caps[0]
        self._lvl0 = self.tier_levels[0]
        # (source thread track, tier) -> [count, t_first, t_last]: records offered
        # to that tier (recorded into tier 0 / demoted out of the tier before it)
        # and discarded below its min_level, with the range of their end times
        # (TierCoverage, PROTOCOL 4).
        self.discards = {}
        # Lock-free intake (see module docstring).
        self.intake = collections.deque()
        self.intake_limit = INTAKE_LIMIT
        # One LiveState per streaming consumer (empty without consumers). The tuple
        # is replaced, never mutated, by the server thread under the lock.
        self.lives = ()
        self.live_max = cfg.max_live_records
        # Track end / def pseudo-records may exceed live_max by this much.
        self.live_pseudo_max = cfg.max_live_records + max(1024, cfg.max_live_records // 4)
        self.ended_soft_max = MAX_ENDED_TRACKS
        self.ended_hard_max = max(MAX_ENDED_TRACKS,
                                  sum(self.tier_caps) + cfg.max_live_records * cfg.max_consumers)
        self._ended_scan_at = 0       # ended_tracks size that schedules the next reference scan
        self._scan_due = False        # a reference scan is scheduled (_scan_ended_tracks)

        self.n_written = 0
        self.n_demoted = 0
        self.n_discarded = 0
        self.n_aged_out = 0
        self.n_dropped_stream = 0
        self.n_streamed = 0

        # Tracks / contexts (guarded by self.lock for structural changes).
        self._track_ids = itertools.count(1)
        self._flow_counter = itertools.count(1)
        self.tracks = {}              # live tracks: id -> [kind, os_tid, parent, t_create, name, t_end]
        self.ended_tracks = collections.OrderedDict()   # bounded
        # The ids of ended_tracks in the same (end) order, as a _RecQueue whose
        # frozen chunks the reference scan copies in O(n / REC_CHUNK) under the
        # lock. May also hold ids already forgotten: the oldest are trimmed by
        # _prune_ended_tracks, the others removed when the scan compacts it.
        self._ended_order = _RecQueue()
        self._n_ended = 0             # tracks ever added to ended_tracks
        self.contexts = {}            # track id -> Ctx for alive contexts (open-zone scan)
        self.task_fibers = {}         # id(task) -> Ctx (fallback if the ContextVar was lost)
        self.foreign = {}             # native thread id -> Ctx of a non-``threading`` thread
        self._new_ctxs = collections.deque()   # contexts created but not yet registered
        self.tls = threading.local()

        # Source locations: id (1-based) -> (name, function, file, line, color, level).
        # Own lock, held for microseconds only: registering a new call site never
        # waits for a drain or snapshot holding the tier lock.
        self.locs = []
        self.loc_keys = {}
        self.loc_lock = _TracerLock()

        self.server = None

    # ------------------------------------------------------------------ contexts
    def thread_ctx(self):
        try:
            return self.tls.ctx
        except AttributeError:
            return self._new_thread_ctx()

    def _new_thread_ctx(self):
        th = threading.current_thread()
        try:
            native = threading.get_native_id()
        except AttributeError:  # pragma: no cover - Python < 3.8
            native = _get_ident()
        foreign = _DummyThread is not None and isinstance(th, _DummyThread)
        if foreign:
            # A thread not started by ``threading`` (a native camera / SDK thread
            # calling into Python via ctypes, cffi, pybind11...). CPython gives
            # such a thread a fresh thread state, and therefore fresh
            # threading.local storage, for every callback: key its context by the
            # native thread id instead, so all callbacks share one track. Its exit
            # cannot be observed; the track ends when evicted (MAX_FOREIGN_THREADS).
            ctx = self.foreign.get(native)
            if ctx is not None:
                self.tls.ctx = ctx
                return ctx
        track = next(self._track_ids)
        info = [P.TRACK_THREAD, native, 0, now(), th.name or ("thread %d" % native), 0]
        ctx = Ctx(track, _get_ident(), False, info)
        if foreign:
            ctx.native = native
            prev = self.foreign.setdefault(native, ctx)   # atomic
            if prev is not ctx:   # pragma: no cover - one native thread cannot race itself
                self.tls.ctx = prev
                return prev
            self._new_ctxs.append(ctx)
            self.tls.ctx = ctx
            return ctx
        sentinel = _ThreadSentinel()
        # When the thread exits its threading.local storage is released, the
        # sentinel dies and the callback ends the track (runs on whichever thread
        # releases it; lock-free).
        ctx._sentinel_ref = weakref.ref(sentinel, functools.partial(_thread_exited, weakref.ref(self), track))
        # Registered by the next drain: lock-free here, because this may run in a
        # finalizer on a thread that already holds the tracer lock.
        self._new_ctxs.append(ctx)
        self.tls.ctx = ctx
        self.tls.sentinel = sentinel
        return ctx

    def _repair_locked(self):
        """The tier lock's ``repair`` (see ``_TracerLock``): makes the record
        queues consistent again after an asynchronous exception interrupted a
        locked section. Lock held. O(records / REC_CHUNK)."""
        qs = list(self.tiers)
        qs.append(self._ended_order)
        qs.extend(ls.q for ls in self.lives)
        for q in qs:
            q.repair()

    def _flush_new_ctxs(self):
        """Registers contexts created since the last call. Lock held."""
        q = self._new_ctxs
        while q:
            # Popped after it is registered: an asynchronous exception in
            # between leaves it to the next call (registering is idempotent).
            ctx = q[0]
            self.tracks[ctx.track] = ctx.info
            self.contexts[ctx.track] = ctx
            q.popleft()
        if len(self.foreign) > MAX_FOREIGN_THREADS:
            # Only lock holders remove entries; foreign threads only insert.
            for native in list(self.foreign)[:len(self.foreign) - MAX_FOREIGN_THREADS]:
                ctx = self.foreign.pop(native, None)
                if ctx is not None:
                    self.end_track(ctx.track)

    def current_ctx(self):
        """Returns (context to record on, OS-thread context)."""
        try:
            tctx = self.tls.ctx
        except AttributeError:
            tctx = self._new_thread_ctx()
        loop = _get_running_loop()
        if loop is None:
            return tctx, tctx
        return self.task_ctx(loop, tctx), tctx

    def task_ctx(self, loop, tctx):
        """The current asyncio task's fiber context, or tctx outside tasks."""
        task = _current_task(loop)
        if task is None:
            return tctx
        cv = _TASK_CTX.get()
        if cv is not None and cv[2] is self and cv[0]() is task:
            return cv[1]
        return self._fiber_for(task, cv, tctx)

    def _fiber_for(self, task, cv, tctx):
        f = self.task_fibers.get(id(task))
        if f is not None and f.task_ref() is task:
            _TASK_CTX.set((f.task_ref, f, self))
            return f
        parent = cv[1].track if (cv is not None and cv[2] is self) else tctx.track
        track = next(self._track_ids)
        try:
            name = task.get_name()
        except AttributeError:  # pragma: no cover
            name = "task"
        try:
            coro = task.get_coro()
            qn = getattr(coro, "__qualname__", None)
            if qn:
                name = "%s (%s)" % (name, qn)
        except AttributeError:  # pragma: no cover
            pass
        f = Ctx(track, tctx.ident, True, [P.TRACK_FIBER, 0, parent, now(), name, 0])
        f.task_ref = weakref.ref(task)
        f.task_id = id(task)
        self.task_fibers[f.task_id] = f      # atomic; removed by the drain at track end
        self._new_ctxs.append(f)             # registered by the next drain
        try:
            task.add_done_callback(functools.partial(self._fiber_done, f))
        except RuntimeError:  # pragma: no cover - loop closing
            pass
        _TASK_CTX.set((f.task_ref, f, self))
        return f

    def _fiber_done(self, f, _task):
        self.end_track(f.track)

    def end_track(self, track):
        """Ends a track. Lock-free: the end travels through the intake (after the
        track's own records) and the drain retires the track's metadata."""
        self.append((K_TRACK_END, CRITICAL, track, track, now()))

    def _retire_track(self, track, t):
        """Applies a track end (lock held). Returns False if the track was not alive."""
        ctx = self.contexts.pop(track, None)
        info = self.tracks.pop(track, None)
        if ctx is not None:
            if ctx.task_id is not None and self.task_fibers.get(ctx.task_id) is ctx:
                del self.task_fibers[ctx.task_id]
            if ctx.native is not None and self.foreign.get(ctx.native) is ctx:
                del self.foreign[ctx.native]
        if info is None:
            return False
        info[5] = t
        # A tuple: immutable from now on, and untracked by the cyclic GC.
        self.ended_tracks[track] = tuple(info)
        self._ended_order.append(track)
        self._n_ended += 1
        return True

    def _prune_ended_tracks(self):
        """Forgets the metadata of ended tracks that no retained record refers to
        any more; the ``ended_soft_max`` most recently ended are kept regardless
        (records still in transit, zones ended by other threads). Beyond that:
        the tracks that ended before the oldest retained record began (cheap,
        here). That alone stalls while one old record stays in a rarely recycled
        tier, so when it is not enough, once per ``ended_soft_max // 8`` further
        track ends a reference scan is scheduled (``_scan_ended_tracks``, run by
        the server thread outside the lock). Beyond ``ended_hard_max`` (>=
        retained + live capacity) the oldest go regardless. Lock held; bounded
        work (this also runs on application threads helping to drain)."""
        ended = self.ended_tracks
        soft = self.ended_soft_max
        if len(ended) <= soft:
            return
        oldest = None
        for tier in self.tiers:
            if tier.n:
                t = tier.first()[4]
                if oldest is None or t < oldest:
                    oldest = t
        while len(ended) > soft:
            track, info = next(iter(ended.items()))
            if len(ended) <= self.ended_hard_max and (oldest is None or info[5] >= oldest):
                break
            self._forget_ended(track)
        order = self._ended_order
        while order.n and order.first() not in ended:
            order.popleft()     # amortized O(1) per forgotten track
        if len(ended) > max(soft, self._ended_scan_at):
            self._scan_due = True

    def _forget_ended(self, track):
        """Drops an ended track's metadata and its discard counters. Lock held."""
        del self.ended_tracks[track]
        if self.discards:
            for k in range(len(self.tiers)):
                self.discards.pop((track, k), None)

    def _scan_ended_tracks(self):
        """The reference scan scheduled by ``_prune_ended_tracks``: forgets the
        oldest ended tracks that no retained or not yet streamed record refers
        to (as its track, its source thread or a fiber slice's fiber), nor the
        parent of such a track or of an alive one, down to ``ended_soft_max`` if
        possible. Only tracks that had ended when the records were taken are
        candidates: all their records were drained before their end, so a
        reference to them cannot be missed. Runs once per ``ended_soft_max // 8``
        track ends, on the server thread. All the per-record and per-track work
        (about 0.1-0.2 us per record, plus a pass over the ended tracks) is done
        outside the lock: the lock is only held to copy chunk references
        (O(records / REC_CHUNK + ended / REC_CHUNK)), the alive tracks' metadata
        and the ids of the tracks that ended during the scan, and to forget
        ``SCAN_FORGET_BATCH`` tracks at a time."""
        run = self.lock.run
        start = run(self._scan_begin_locked)
        if start is None:
            return
        chunks, order, n0 = start
        refs = set()
        upd = refs.update
        for c in chunks:
            upd(map(_GET_TRACK, c))
            upd(map(_GET_SRC, c))
            upd(map(_GET_FIBER, itertools.compress(c, map(_IS_SLICE, map(_GET_KIND, c)))))
        del chunks
        ended = self.ended_tracks
        # Parents of referenced tracks that had ended (their metadata no longer
        # changes; dict gets are atomic, as in track_info).
        get = ended.get
        parents = set()
        for t in refs:
            info = get(t)
            if info is not None and info[2]:
                parents.add(info[2])
        # Parents of the tracks alive now and of those that ended since.
        alive, since = run(self._scan_parents_locked, n0)
        for info in alive:
            if info[2]:
                parents.add(info[2])
        for t in since:
            info = get(t)
            if info is not None and info[2]:
                parents.add(info[2])
        del alive, since
        refs |= parents
        del parents
        # Oldest first. Ids already forgotten are skipped under the lock.
        drop = [t for c in order for t in c if t not in refs]
        del refs
        for i in range(0, len(drop), SCAN_FORGET_BATCH):
            if not run(self._forget_unreferenced_locked, drop[i:i + SCAN_FORGET_BATCH]):
                break
        del drop
        # Compact the end order (it holds every id of ended_tracks, plus the
        # forgotten ones not trimmed yet) if it holds forgotten ids. One
        # forgotten meanwhile stays until _prune_ended_tracks trims it or the
        # next scan.
        if sum(map(len, order)) + (self._n_ended - n0) > len(ended):
            keep = [t for c in order for t in c if t in ended]
            chunks = [tuple(keep[i:i + REC_CHUNK]) for i in range(0, len(keep), REC_CHUNK)]
            del keep
        else:
            chunks = None
        del order
        run(self._scan_end_locked, chunks, n0)

    def _scan_begin_locked(self):
        """First critical section of _scan_ended_tracks: (record chunks, ended
        order chunks, _n_ended) or None if no scan is needed."""
        if not self._scan_due:
            return None
        self._scan_due = False
        ended = self.ended_tracks
        soft = self.ended_soft_max
        if len(ended) <= soft:
            return None
        # No back-to-back rescheduling while this scan runs.
        self._ended_scan_at = len(ended) + max(1, soft >> 3)
        queues = list(self.tiers)
        queues.extend(ls.q for ls in self.lives)
        chunks = [c for q in queues for c in q.chunks()]
        return chunks, self._ended_order.chunks(), self._n_ended

    def _scan_parents_locked(self, n0):
        """(metadata of the alive tracks, ids of the tracks that ended since the
        scan began)."""
        return list(self.tracks.values()), _rec_queue_tail(self._ended_order, self._n_ended - n0)

    def _forget_unreferenced_locked(self, batch):
        """Forgets the ``batch`` tracks still known, while there are more than
        ``ended_soft_max``. Returns False once there are not."""
        ended = self.ended_tracks
        soft = self.ended_soft_max
        for t in batch:
            if len(ended) <= soft:
                return False
            if t in ended:
                self._forget_ended(t)
        return True

    def _scan_end_locked(self, chunks, n0):
        """Installs the compacted end order (unless ``chunks`` is None):
        ``chunks`` (the ids of the tracks that had ended when the scan began,
        minus the forgotten ones) followed by the ids of the tracks that ended
        since."""
        if chunks is not None:
            since = _rec_queue_tail(self._ended_order, self._n_ended - n0)
            self._ended_order = _RecQueue.of(chunks, since)
        self._ended_scan_at = len(self.ended_tracks) + max(1, self.ended_soft_max >> 3)

    def track_info(self, track):
        """[kind, os_tid, parent, t_create, name, t_end] or None. Thread safe (dict get)."""
        info = self.tracks.get(track)
        if info is None:
            info = self.ended_tracks.get(track)
        return info

    def set_thread_name(self, name):
        name = str(name)
        ctx = self.thread_ctx()
        ctx.info[4] = name   # atomic item store; the same list is in self.tracks
        self.append((K_TRACK_DEF, CRITICAL, ctx.track, ctx.track, 0))

    def snapshot_open_zones(self):
        """[(track, [entries...]), ...] for all alive contexts with open zones."""
        ctxs = self.lock.run(self._alive_contexts_locked)
        out = []
        for c in ctxs:
            entries = c.open[:]  # atomic copy; owner may mutate concurrently
            if entries:
                # A context whose task was collected without finishing: forget it.
                if c.fiber and c.task_ref() is None:
                    continue
                x = c.xend
                if x:
                    # Zones ended by a non-owner are no longer open.
                    entries = [e for e in entries if (e[1], e[4]) not in x]
                    if not entries:
                        continue
                out.append((c.track, entries))
        return out

    def _alive_contexts_locked(self):
        self._flush_new_ctxs()
        return list(self.contexts.values())

    # ------------------------------------------------------------------ locations
    def loc_at(self, frame, name, level, color):
        """(loc id, loc name) for a call site, keyed by (code object, instruction
        offset): cheap to compute and stable per call site."""
        if frame is None:
            return self.loc_named(name, level, color)
        code = frame.f_code
        key = (code, frame.f_lasti)
        e = self.loc_keys.get(key)
        if e is not None:
            return e
        self.register_loc(key, name, code.co_name, code.co_filename,
                          frame.f_lineno or 0, color, level)
        return self.loc_keys.get(key, (0, None))

    def loc_named(self, name, level, color):
        key = ("name", name)
        e = self.loc_keys.get(key)
        if e is not None:
            return e
        self.register_loc(key, name, "", "", 0, color, level)
        return self.loc_keys.get(key, (0, None))

    def register_loc(self, key, name, function, file, line, color, level):
        """Registers (once) a source location under ``key``; returns its id (0 if
        the table is full, or when called re-entrantly from inside a locked
        section, e.g. by a finalizer). ``loc_keys[key]`` holds (id, name)."""
        lock = self.loc_lock
        if lock.held_by_me():
            return 0
        return lock.run(self._register_loc_locked, key, name, function, file, line, color, level)

    def _register_loc_locked(self, key, name, function, file, line, color, level):
        e = self.loc_keys.get(key)
        if e is not None:
            return e[0]
        if len(self.locs) >= MAX_LOCS:
            return 0
        name, trunc = _norm_text(name)
        if not trunc and len(name) * 4 > P.MAX_TEXT_BYTES:
            # <= 4096 characters but possibly > 4096 UTF-8 bytes: the
            # SourceLocDef carries it truncated, so every record using the
            # location's name is TRUNCATED (encoder), as with a runtime name.
            trunc = P.encode_text(name)[1]
        # [6]: the name is truncated (records using it get FLAG_TRUNCATED).
        self.locs.append((name, str(function), str(file), int(line) & 0xFFFFFFFF,
                          int(color) & 0xFFFFFF, _norm_level(level), trunc))
        lid = len(self.locs)
        self.loc_keys[key] = (lid, name)
        return lid

    def loc_name(self, lid):
        if 0 < lid <= len(self.locs):
            return self.locs[lid - 1][0]
        return None

    # ------------------------------------------------------------------ records
    def append(self, rec):
        """Hands a finished record to the shared intake. Lock-free (atomic
        deque append); over the intake limit the caller helps draining, bounded
        and without ever waiting for the lock."""
        intake = self.intake
        intake.append(rec)
        if len(intake) > self.intake_limit:
            self.assist_drain()

    def assist_drain(self):
        """Moves at most ASSIST_BATCH intake records into the tiers if the lock
        is free right now. Called by application threads when the server thread
        falls behind; never blocks (a held lock means someone is draining, or
        this very thread is inside a locked section, e.g. in a finalizer).
        ``try_run``, so an asynchronous exception (Ctrl+C) never leaves the lock
        held (see ``_TracerLock``)."""
        self.lock.try_run(self._drain_locked, ASSIST_BATCH)

    def drain(self, maintain=False):
        """Moves the intake into the tiers in batches of DRAIN_BATCH records,
        releasing the lock between batches so it is never held for long. Moves
        at most what was queued when called, so a fast producer cannot keep the
        caller here forever. Not re-entrant: from inside a locked section of the
        same thread it does nothing. ``maintain`` (only the server thread, which
        always runs, also with the listener disabled) also runs a scheduled
        ended-track scan."""
        lock = self.lock
        if lock.held_by_me():
            return
        n = len(self.intake)
        run = lock.run
        drain_locked = self._drain_locked
        while n > 0:
            done = run(drain_locked, min(n, DRAIN_BATCH))
            if not done:
                break
            n -= done
        if maintain and self._scan_due:
            self._scan_ended_tracks()

    def _drain_locked(self, limit=None):
        """Moves up to ``limit`` intake records (all if None) into tier 0
        (demoting evicted records) and into every consumer's live queue. Lock
        held. Only lock holders pop from the intake, so the n records counted
        here are guaranteed to be there. Returns the number of records moved.

        Each live queue is bounded on its own (``live_max``; records beyond it
        are accounted as that consumer's gap by ``_live_drop``), so a consumer
        that stops reading never costs the others a record. The common cases
        (no consumer, one consumer) take an inlined path; more consumers loop."""
        intake = self.intake
        n = len(intake)
        if limit is not None and n > limit:
            n = limit
        # After counting: every context created before a counted record was
        # appended is registered before that record is processed.
        if self._new_ctxs or len(self.foreign) > MAX_FOREIGN_THREADS:
            self._flush_new_ctxs()
        if not n:
            return 0
        pop = intake.popleft
        t0 = self._tier0
        cap0 = self._cap0
        lvl0 = self._lvl0
        lives = self.lives
        live_max = self.live_max
        if len(lives) == 1:
            # One consumer (inlined): its queue, gaps and last end times.
            one = lives[0]
            live = one.q
            drops = one.drops
            last_end = one.last_end
            lives = ()
        else:
            # None (lives empty) or several consumers (the loops below).
            one = live = drops = last_end = None
        written = 0
        retired = False
        for _ in range(n):
            rec = pop()
            k = rec[0]
            if k >= K_TRACK_END:
                if k == K_TRACK_END:
                    if not self._retire_track(rec[2], rec[4]):
                        continue   # already ended (or never registered)
                    retired = True
                if live is not None:
                    if live.n < self.live_pseudo_max:
                        live.append(rec)
                elif lives:
                    pmax = self.live_pseudo_max
                    for ls in lives:
                        if ls.q.n < pmax:
                            ls.q.append(rec)
                continue
            if rec[1] < lvl0:
                # Below tier 0's level: not retained (and therefore not streamed).
                self._discard(rec, 0)
                continue
            written += 1
            if t0.n >= cap0:
                self._evict(0)
            t0.append(rec)
            if live is not None:
                if live.n < live_max:
                    live.append(rec)
                    src = rec[3]
                    e = rec[5] if (k == P.REC_ZONE or k == P.REC_FIBER_SLICE) else rec[4]
                    last_end[src] = e
                    if drops:
                        d = drops.get(src)
                        if d is not None and d[3]:
                            d[2] = e        # the first record after the gap closes it
                            d[3] = False
                else:
                    self._live_drop(one, rec)
            elif lives:
                src = rec[3]
                e = rec[5] if (k == P.REC_ZONE or k == P.REC_FIBER_SLICE) else rec[4]
                for ls in lives:
                    q = ls.q
                    if q.n < live_max:
                        q.append(rec)
                        ls.last_end[src] = e
                        if ls.drops:
                            d = ls.drops.get(src)
                            if d is not None and d[3]:
                                d[2] = e
                                d[3] = False
                    else:
                        self._live_drop(ls, rec)
        self.n_written += written
        if retired:
            self._prune_ended_tracks()
        return n

    def _live_drop(self, ls, rec):
        """Accounts a record lost from the live stream of the consumer ``ls``
        (lock held). Per source thread a gap spans [end of the last streamed
        record before it, end of the first streamed record after it]
        (PROTOCOL 4, Dropped)."""
        self.n_dropped_stream += 1
        src = rec[3]
        k = rec[0]
        e = rec[5] if (k == P.REC_ZONE or k == P.REC_FIBER_SLICE) else rec[4]
        d = ls.drops.get(src)
        if d is None:
            # [count, t_from, t_to, open, latest end of a lost record, takes seen open]
            ls.drops[src] = [1, ls.last_end.get(src, 0), 0, True, e, 0]
        else:
            d[0] += 1
            d[3] = True
            if e > d[4]:
                d[4] = e

    def _evict(self, k):
        """Removes the oldest record of tier k and demotes it (cascading). Lock held."""
        rec = self.tiers[k].popleft()
        ntiers = len(self.tiers)
        while True:
            nk = k + 1
            if nk >= ntiers:
                self.n_aged_out += 1
                return
            if rec[1] >= self.tier_levels[nk]:
                self.n_demoted += 1
                tier = self.tiers[nk]
                if tier.n >= self.tier_caps[nk]:
                    old = tier.popleft()
                    tier.append(rec)
                    rec = old
                    k = nk
                    continue
                tier.append(rec)
                return
            # Discarded on entry to tier nk (inline: once per record in steady state).
            self.n_discarded += 1
            key = (rec[3], nk)
            e = rec[5] if (rec[0] == P.REC_ZONE or rec[0] == P.REC_FIBER_SLICE) else rec[4]
            d = self.discards.get(key)
            if d is None:
                self.discards[key] = [1, e, e]
            else:
                d[0] += 1
                # Per source thread records arrive in end time order: e only grows
                # (the min keeps t_first exact otherwise).
                if e > d[2]:
                    d[2] = e
                elif e < d[1]:
                    d[1] = e
            return

    def _discard(self, rec, k):
        """Accounts ``rec`` as discarded on entry to tier k (below its min_level):
        per (source thread, tier) the count and the range of end times. Lock held."""
        self.n_discarded += 1
        key = (rec[3], k)
        kind = rec[0]
        e = rec[5] if (kind == P.REC_ZONE or kind == P.REC_FIBER_SLICE) else rec[4]
        d = self.discards.get(key)
        if d is None:
            self.discards[key] = [1, e, e]
        else:
            d[0] += 1
            if e > d[2]:
                d[2] = e
            elif e < d[1]:
                d[1] = e

    def snapshot(self, start_live=False):
        """Copies all retained records (oldest tier first) atomically.

        Returns (history, discards): history is [(tier, records)], oldest tier
        first; discards maps (source thread, tier) to (count, t_first, t_last),
        plus the key None -> end time before which records have aged out of the
        last tier (0 if none has), for TierCoverage.

        With start_live, a new consumer's live stream (a LiveState, returned as
        a third element) starts inside the same critical section, so for that
        consumer history and live data partition the record stream exactly:
        every record drained before is in the history, every one drained after
        goes to its live queue. Other consumers' live states are untouched."""
        self.drain()   # bounded lock holds; the final drain below is short
        return self.lock.run(self._snapshot_locked, start_live)

    def _snapshot_locked(self, start_live):
        self._drain_locked()
        history = [(k, Records(self.tiers[k].chunks()))
                   for k in range(len(self.tiers) - 1, -1, -1)]
        discards = {key: tuple(d) for key, d in self.discards.items()}
        last = self.tiers[-1]
        aged_before = 0
        if self.n_aged_out and last.n:
            # The tiers are FIFOs: every record aged out of the last tier was
            # added before the oldest record still in it.
            r = last.first()
            aged_before = r[5] if (r[0] == P.REC_ZONE or r[0] == P.REC_FIBER_SLICE) else r[4]
        discards[None] = aged_before
        if start_live:
            ls = LiveState()
            self.lives = self.lives + (ls,)
            return history, discards, ls
        return history, discards

    def take_live(self, ls):
        """(records, drops) streamed to the consumer ``ls`` (a LiveState from
        ``snapshot(start_live=True)``) since the last call. ``drops`` maps a
        source track to (count, t_from, t_to). A gap is reported once the first
        record after it was streamed (t_to = that record's end); a gap still
        open after two calls is reported with t_to = the latest end of a lost
        record. Empty once ``ls`` was stopped."""
        self.drain()
        return self.lock.run(self._take_live_locked, ls)

    def _take_live_locked(self, ls):
        self._drain_locked()
        if not ls.active:
            return (), {}
        recs = ls.q
        ls.q = _RecQueue()
        drops = ls.drops
        if not drops:
            return recs, {}
        report = {}
        keep = {}
        for src, d in drops.items():
            if not d[3]:
                report[src] = (d[0], d[1], d[2])
            elif d[5] >= 2:
                report[src] = (d[0], d[1], d[4])
            else:
                d[5] += 1
                keep[src] = d
        ls.drops = keep
        return recs, report

    def stop_live(self, ls=None):
        """Ends the live stream of the consumer ``ls`` (all consumers' if None)."""
        self.lock.run(self._stop_live_locked, ls)

    def _stop_live_locked(self, ls):
        if ls is None:
            stopped, self.lives = self.lives, ()
        else:
            stopped = (ls,)
            self.lives = tuple(x for x in self.lives if x is not ls)
        for x in stopped:
            x.active = False
            x.q = _RecQueue()
            x.drops = {}
            x.last_end = {}

    def new_flow_id(self):
        return (self.flow_base + next(self._flow_counter) * 0x9E3779B97F4A7C15) & P.U64_MASK

    def stats(self):
        self.drain()
        st = self.lock.run(self._stats_locked)
        srv = self.server
        st["client_connected"] = bool(srv and srv.connected)
        st["port"] = srv.port if srv else 0
        return st

    def _stats_locked(self):
        self._drain_locked()
        return {
            "events_written": self.n_written,
            "events_demoted": self.n_demoted,
            "events_discarded": self.n_discarded,
            "events_aged_out": self.n_aged_out,
            "events_streamed": self.n_streamed,
            "events_dropped_stream": self.n_dropped_stream,
            "tier_records": [len(t) for t in self.tiers],
            "tier_capacity": list(self.tier_caps),
            "threads": sum(1 for i in self.tracks.values() if i[0] == P.TRACK_THREAD),
            "fibers": sum(1 for i in self.tracks.values() if i[0] == P.TRACK_FIBER),
        }


def _pop_ended_elsewhere(ctx, d):
    """Owner side of a cross-context zone end (``Ctx.xend``): pops zones that
    were ended by a non-owner (another thread or task) off the top of the
    open-zone stack and returns the depth for the next zone. Keys of zones no
    longer on the stack are forgotten, so ``xend`` is normally empty again
    afterwards."""
    x = ctx.xend
    op = ctx.open
    while 0 < d <= len(op):
        e = op[d - 1]
        key = (e[1], e[4])
        if key not in x:
            break
        x.discard(key)
        d -= 1
        del op[d:]
    if x:
        on_stack = {(e[1], e[4]) for e in op[:d]}
        for key in list(x):
            if key not in on_stack:
                x.discard(key)
    return d


def _thread_exited(tracer_ref, track, _ref):
    tr = tracer_ref()
    if tr is None:
        return
    try:
        tr.end_track(track)
    except Exception:  # noqa: BLE001 - may run during interpreter shutdown
        pass


# ---------------------------------------------------------------------- zones
class zone:  # noqa: N801 - public API name
    """Scoped zone, recorded once when it ends::

        with svkt.zone("decode", level=svkt.NORMAL, image=17) as z:
            z.arg("bytes", n)
            z.flow_begin(fid)

    Also usable as ``async with``. Keyword arguments other than ``level``,
    ``color`` and ``severity`` become args. ``severity`` (INFO, WARNING, ERROR)
    marks the zone as a warning or error, as :meth:`severity` does later. An
    exception escaping the block is recorded as the ``exception`` arg and
    propagates unchanged.
    """
    __slots__ = ("_tr", "_name", "_level", "_loc", "_args", "_flows", "_flags",
                 "_t0", "_ctx", "_src", "_depth")

    def __init__(self, name, level=NORMAL, color=0, severity=INFO, **args):
        tr = _tracer
        if tr is None:
            self._tr = None
            self._ctx = None
            return
        if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
            level = _norm_level(level)
        if level < tr.min_level:
            self._tr = None
            self._ctx = None
            return
        self._tr = tr
        self._level = level
        self._flags = 0 if severity is INFO else _severity_flags(severity)
        if name.__class__ is not str or len(name) > MAX_TEXT_CHARS:
            name, trunc = _norm_text(name)
            if trunc:
                self._flags = P.FLAG_TRUNCATED
        if _getframe is not None:
            f = _getframe(1)
            e = tr.loc_keys.get((f.f_code, f.f_lasti))
            if e is None:
                e = tr.loc_at(f, name, level, color)
        else:
            e = tr.loc_named(name, level, color)
        self._loc = e[0]
        # name None = "use the source location's name" (the common, compact case)
        self._name = None if e[1] == name else name
        self._flows = None
        self._ctx = None
        if args:
            lst = []
            for k, v in args.items():
                c = v.__class__
                if not (c is int or c is float or c is bool
                        or (c is str and len(v) <= MAX_TEXT_CHARS)):
                    v, t = _norm_value(v)
                    if t:
                        self._flags |= P.FLAG_TRUNCATED
                lst.append(k)
                lst.append(v)
            self._args = lst    # flat: k1, v1, k2, v2, ...
        else:
            self._args = None

    @classmethod
    def _make(cls, tr, level, loc, name=None):
        z = cls.__new__(cls)
        z._tr = tr
        z._level = level
        z._loc = loc
        z._name = name
        z._args = None
        z._flows = None
        z._flags = 0
        z._ctx = None
        return z

    def __enter__(self):
        tr = self._tr
        if tr is None:
            return self
        try:
            tctx = tr.tls.ctx
        except AttributeError:
            tctx = tr._new_thread_ctx()
        loop = _get_running_loop()
        ctx = tctx if loop is None else tr.task_ctx(loop, tctx)
        d = ctx.depth
        if ctx.xend:
            d = _pop_ended_elsewhere(ctx, d)
        ctx.depth = d + 1
        self._ctx = ctx
        self._src = tctx.track
        self._depth = d
        t0 = now()
        if d < MAX_OPEN_DEPTH:
            op = ctx.open
            if len(op) > d:
                del op[d:]
            op.append((self._level, d, self._loc, self._name, t0))
        self._t0 = t0
        return self

    def __exit__(self, et, ev, tb):
        t1 = now()
        ctx = self._ctx
        if ctx is None:
            return False
        self._ctx = None
        tr = self._tr
        d = self._depth
        flags = self._flags
        owner = _get_ident() == ctx.ident
        if owner and ctx.fiber:
            # All tasks of a loop share its thread: a task's fiber is owned by
            # that task only (not by another task or a plain loop callback, e.g.
            # the aclose() task of an abandoned async generator).
            loop = _get_running_loop()
            owner = loop is not None and _current_task(loop) is ctx.task_ref()
        if owner:
            # Owner: restore by assignment so non-LIFO ends self-heal.
            ctx.depth = d
            op = ctx.open
            if len(op) > d:
                del op[d:]
            src = self._src
        else:
            # Ended on another thread or task: never touch the owner's stack or
            # depth (the owner may be changing them right now, or be suspended
            # with deeper zones open). Publish the end instead
            # (atomic set add): open-zone snapshots stop reporting the zone and
            # the owner pops it off its stack at its next zone begin.
            flags |= P.FLAG_CROSS_CONTEXT
            if d < MAX_OPEN_DEPTH:
                x = ctx.xend
                if x is None:
                    x = ctx.xend = set()
                x.add((d, self._t0))
            src = tr.thread_ctx().track
        args = self._args
        if et is not None:
            if args is None:
                args = self._args = []
            args.append("exception")
            args.append(_norm_text(_exception_text(et, ev))[0])
        # Records hold flat tuples only (no lists): tuples of atomic values are
        # untracked by the cyclic GC, so hundreds of thousands of retained
        # records do not turn every full collection into a long pause of
        # whichever application thread triggers it.
        if args is not None:
            args = tuple(args)
        flows = self._flows
        if flows is not None:
            flows = tuple(flows)
        # HAS_ARGS / HAS_FLOWS are derived by the encoder from the record contents.
        if tr is _tracer:  # not shut down / re-initialised meanwhile
            intake = tr.intake
            intake.append((P.REC_ZONE, self._level, ctx.track, src, self._t0, t1, d, flags,
                           self._loc, self._name, flows, args))
            if len(intake) > tr.intake_limit:
                tr.assist_drain()
        return False

    async def __aenter__(self):
        return self.__enter__()

    async def __aexit__(self, et, ev, tb):
        return self.__exit__(et, ev, tb)

    def arg(self, key, value):
        """Adds a key/value arg. Returns self (chainable)."""
        if self._tr is not None:
            value, trunc = _norm_value(value)
            if trunc:
                self._flags |= P.FLAG_TRUNCATED
            if self._args is None:
                self._args = []
            self._args.append(_norm_text(key)[0])
            self._args.append(value)
        return self

    def set_name(self, name):
        """Replaces the zone's (runtime) name. Returns self."""
        if self._tr is not None:
            name, trunc = _norm_text(name)
            if trunc:
                self._flags |= P.FLAG_TRUNCATED
            self._name = name
        return self

    def severity(self, severity):
        """Marks the zone as a warning or an error (WARNING / ERROR; INFO
        clears it), e.g. when the step failed; the last call wins. The zone
        keeps its level. Returns self."""
        if self._tr is not None:
            self._flags = (self._flags & ~P.FLAG_SEVERITY_MASK) | _severity_flags(severity)
        return self

    def _flow(self, phase, flow_id):
        if self._tr is not None:
            if self._flows is None:
                self._flows = []
            self._flows.append(phase)     # flat: phase1, id1, phase2, id2, ...
            self._flows.append(int(flow_id) & P.U64_MASK)
        return self

    def flow_begin(self, flow_id):
        """Binds a flow begin to this zone. Returns self."""
        return self._flow(P.FLOW_BEGIN, flow_id)

    def flow_step(self, flow_id):
        return self._flow(P.FLOW_STEP, flow_id)

    def flow_end(self, flow_id):
        return self._flow(P.FLOW_END, flow_id)


class _Sliced:
    """Awaitable trampoline around a coroutine that records FiberSlice records:
    each resumption of the coroutine is one slice of the task's fiber on the OS
    thread that ran it. Only the outermost traced coroutine of a task records
    slices (``Ctx.in_slice``), nested ones pass through."""
    __slots__ = ("_coro", "_tr")

    def __init__(self, coro, tr):
        self._coro = coro
        self._tr = tr

    def __await__(self):
        coro = self._coro
        tr = self._tr
        send_val = None
        exc = None
        while True:
            fiber, tctx = tr.current_ctx()
            own = fiber is not tctx and not fiber.in_slice
            if own:
                fiber.in_slice = True
                d = tctx.depth
                tctx.depth = d + 1
                t0 = now()
            try:
                if exc is None:
                    y = coro.send(send_val)
                else:
                    y = coro.throw(exc)
            except StopIteration as e:
                if own:
                    self._end_slice(fiber, tctx, d, t0)
                return e.value
            except BaseException:
                if own:
                    self._end_slice(fiber, tctx, d, t0)
                raise
            if own:
                self._end_slice(fiber, tctx, d, t0)
            exc = None
            try:
                send_val = yield y
            except GeneratorExit:
                coro.close()
                raise
            except BaseException as e:  # noqa: BLE001 - forwarded into the coroutine
                exc = e
                send_val = None

    def _end_slice(self, fiber, tctx, d, t0):
        t1 = now()
        fiber.in_slice = False
        tctx.depth = d
        tr = self._tr
        if tr is _tracer and NORMAL >= tr.min_level:
            tr.append((P.REC_FIBER_SLICE, NORMAL, tctx.track, tctx.track, t0, t1, fiber.track, d))


def traced(func=None, *, name=None, level=NORMAL, color=0):
    """Decorator recording a zone per call. Works for sync and ``async def``
    functions::

        @svkt.traced
        def f(): ...

        @svkt.traced("custom name", level=svkt.IMPORTANT)
        async def g(): ...

    For coroutine functions the zone lives on the asyncio task's fiber track and
    the task's execution slices are recorded on the OS thread (FiberSlice).
    Generator functions are returned unwrapped (a zone around generator creation
    would be misleading)."""
    if isinstance(func, str):
        name, func = func, None
    level = _norm_level(level)

    def deco(fn):
        if inspect.isgeneratorfunction(fn) or inspect.isasyncgenfunction(fn):
            return fn
        qual = getattr(fn, "__qualname__", None) or getattr(fn, "__name__", "function")
        zname = name if name is not None else qual
        code = getattr(fn, "__code__", None)
        file = code.co_filename if code else ""
        line = code.co_firstlineno if code else 0
        key = ("traced", code if code is not None else id(fn), zname)
        cache = [None, 0]   # (tracer, loc id): locations are per tracer instance

        def loc_for(tr):
            if cache[0] is not tr:
                lid = tr.register_loc(key, zname, qual, file, line, color, level)
                if not lid:
                    return 0   # table full or re-entrant call: retry next time
                cache[0], cache[1] = tr, lid
            return cache[1]

        if inspect.iscoroutinefunction(fn):
            @functools.wraps(fn)
            async def awrapper(*a, **kw):
                tr = _tracer
                if tr is None or level < tr.min_level:
                    return await fn(*a, **kw)
                lid = loc_for(tr)
                with zone._make(tr, level, lid, None if lid else zname):
                    return await _Sliced(fn(*a, **kw), tr)
            return awrapper

        @functools.wraps(fn)
        def wrapper(*a, **kw):
            tr = _tracer
            if tr is None or level < tr.min_level:
                return fn(*a, **kw)
            lid = loc_for(tr)
            with zone._make(tr, level, lid, None if lid else zname):
                return fn(*a, **kw)
        return wrapper

    if func is not None:
        return deco(func)
    return deco


# ---------------------------------------------------------------------- point events
def _args_list(args):
    """kwargs -> (flat args tuple k1, v1, k2, v2, ..., flags)."""
    flags = 0
    lst = []
    for k, v in args.items():
        v, t = _norm_value(v)
        if t:
            flags |= P.FLAG_TRUNCATED
        lst.append(k)
        lst.append(v)
    return tuple(lst), flags | P.FLAG_HAS_ARGS


def instant(name, level=NORMAL, color=0, severity=INFO, **args):
    """Point event on the current context's track. ``severity`` (INFO,
    WARNING, ERROR) marks it as a warning or error, independently of its level
    (see :func:`warn` / :func:`error`)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    # _instant()'s body, inline: an Info instant costs no extra call.
    t = now()
    flags = 0 if severity is INFO else _severity_flags(severity)
    name, trunc = _norm_text(name)
    if trunc:
        flags |= P.FLAG_TRUNCATED
    lid, lname = tr.loc_at(_getframe(1) if _getframe else None, name, level, color)
    rname = None if lname == name else name
    lst = None
    if args:
        lst, f2 = _args_list(args)
        flags |= f2 & P.FLAG_TRUNCATED
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_INSTANT, level, ctx.track, tctx.track, t, flags, lid, rname, None, lst))


def warn(name, level=CRITICAL, color=0, **args):
    """Instant with severity WARNING. Level CRITICAL unless given, so it
    survives tier demotion; the level filters (``min_level``, tiers, stream
    level) apply to it as to any record."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    _instant(tr, _getframe(1) if _getframe else None, name, level, color, _WARNING_FLAGS, args)


def error(name, level=CRITICAL, color=0, **args):
    """Instant with severity ERROR; level CRITICAL unless given (see :func:`warn`)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    _instant(tr, _getframe(1) if _getframe else None, name, level, color, _ERROR_FLAGS, args)


def _instant(tr, f, name, level, color, flags, args):
    """Records an instant called from frame ``f`` (its source location) with
    the severity bits ``flags``. Kept in sync with instant()'s inline copy."""
    t = now()
    name, trunc = _norm_text(name)
    if trunc:
        flags |= P.FLAG_TRUNCATED
    lid, lname = tr.loc_at(f, name, level, color)
    rname = None if lname == name else name
    lst = None
    if args:
        lst, f2 = _args_list(args)
        flags |= f2 & P.FLAG_TRUNCATED
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_INSTANT, level, ctx.track, tctx.track, t, flags, lid, rname, None, lst))


def plot(name, value, level=NORMAL):
    """Counter sample ``name = value`` (number)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    t = now()
    try:
        value = float(value)
    except (TypeError, ValueError, OverflowError):
        return
    name = _norm_text(name)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_COUNTER, level, ctx.track, tctx.track, t, name, value))


def message(text, level=NORMAL, color=0, severity=INFO):
    """Log message (text truncated to 4096 UTF-8 bytes). ``severity`` as for
    :func:`instant` (see :func:`warn_message` / :func:`error_message`)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    # _message()'s body, inline: an Info message costs no extra call.
    t = now()
    flags = 0 if severity is INFO else _severity_flags(severity)
    text, trunc = _norm_text(text)
    if trunc:
        flags |= P.FLAG_TRUNCATED
    lid = tr.loc_at(_getframe(1) if _getframe else None, "message", level, color)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_MESSAGE, level, ctx.track, tctx.track, t, flags, lid,
               int(color) & 0xFFFFFF, text))


def warn_message(text, level=CRITICAL, color=0):
    """Message with severity WARNING; level CRITICAL unless given (see :func:`warn`)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    _message(tr, _getframe(1) if _getframe else None, text, level, color, _WARNING_FLAGS)


def error_message(text, level=CRITICAL, color=0):
    """Message with severity ERROR; level CRITICAL unless given (see :func:`warn`)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    _message(tr, _getframe(1) if _getframe else None, text, level, color, _ERROR_FLAGS)


def _message(tr, f, text, level, color, flags):
    """Records a message called from frame ``f`` with the severity bits
    ``flags``. Kept in sync with message()'s inline copy."""
    t = now()
    text, trunc = _norm_text(text)
    if trunc:
        flags |= P.FLAG_TRUNCATED
    lid = tr.loc_at(f, "message", level, color)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_MESSAGE, level, ctx.track, tctx.track, t, flags, lid,
               int(color) & 0xFFFFFF, text))


def frame(name="frame", level=NORMAL):
    """Frame boundary on the named frame set (e.g. one camera image)."""
    tr = _tracer
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if tr is None or level < tr.min_level:
        return
    t = now()
    name = _norm_text(name)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_FRAME, level, ctx.track, tctx.track, t, name))


def _flow_point(phase, flow_id, name, level):
    if flow_id is None:
        # Only a begin may create an id (also before init, so the id can be
        # handed on); a step or end of "no flow" records nothing.
        if phase != P.FLOW_BEGIN:
            return None
        flow_id = new_flow_id()
    tr = _tracer
    if tr is None:
        return flow_id
    if level.__class__ is not int or not DETAIL <= level <= CRITICAL:
        level = _norm_level(level)
    if level < tr.min_level:
        return flow_id
    t = now()
    ctx, tctx = tr.current_ctx()
    # Bound to the innermost zone open in this context (explicit depth); if no
    # zone is open, let the consumer bind to whatever contains t (0xFFFF).
    depth = ctx.depth - 1 if ctx.depth > 0 else P.FLOW_DEPTH_INNERMOST
    if name is not None:
        name = _norm_text(name)[0]
    tr.append((P.REC_FLOW, level, ctx.track, tctx.track, t, phase,
               int(flow_id) & P.U64_MASK, depth, name))
    return flow_id


def flow_begin(flow_id=None, name=None, level=NORMAL):
    """Standalone flow begin bound to the innermost open zone of the current
    context. Generates a new id if none is given (also before init(), like
    new_flow_id()). Returns the flow id."""
    return _flow_point(P.FLOW_BEGIN, flow_id, name, level)


def flow_step(flow_id, name=None, level=NORMAL):
    """Standalone flow step. ``flow_id`` None records nothing and returns None."""
    return _flow_point(P.FLOW_STEP, flow_id, name, level)


def flow_end(flow_id, name=None, level=NORMAL):
    """Standalone flow end. ``flow_id`` None records nothing and returns None."""
    return _flow_point(P.FLOW_END, flow_id, name, level)


def new_flow_id():
    """New process-unique flow id (PROTOCOL 5.4). Works before init() too
    (then derived from a per-process random seed)."""
    tr = _tracer
    if tr is not None:
        return tr.new_flow_id()
    return (_PRE_INIT_BASE + next(_PRE_INIT_COUNTER) * 0x9E3779B97F4A7C15) & P.U64_MASK


_PRE_INIT_BASE = P.splitmix64(int.from_bytes(os.urandom(8), "little"))
_PRE_INIT_COUNTER = itertools.count(1 << 62)


def set_thread_name(name):
    """Names the calling thread's track (re-sent to a connected consumer)."""
    tr = _tracer
    if tr is not None:
        tr.set_thread_name(name)


def set_min_level(level):
    """Runtime recording filter: events below ``level`` are not recorded."""
    tr = _tracer
    if tr is not None:
        tr.min_level = int(level)


def now_ticks():
    return now()


def current_tracer():
    return _tracer


def _set_tracer(tr):
    global _tracer
    _tracer = tr

"""Recording core: the process-wide tracer, execution contexts, tiers and the
instrumentation primitives (zones, instants, counters, messages, frames, flows).

Concurrency model
-----------------
* All retained records live in ONE set of tier deques shared by every thread
  (the "shared memory pool" of the C++ design), guarded by ``Tracer.lock``.
  The GIL alone is not enough because the capacity check, the eviction /
  demotion cascade, the tier append and the live-queue append form one
  compound operation.
* Application threads do not take that lock: they append finished records to
  a shared *intake* deque (``collections.deque.append`` is atomic in CPython,
  including free-threaded builds). The server thread drains the intake into
  the tiers every stream interval (background demotion, as in the C++
  design). If the intake exceeds ``INTAKE_LIMIT`` (server starved), the
  appending thread drains it itself under the lock (bounded work).
* Anything that reads the tiers (snapshots, live streaming, stats) drains the
  intake first, inside the same critical section, so it sees every record
  that was appended before it started.
* Records are immutable tuples; nothing in them refers to user objects (arg
  values are normalised to bool/int/float/str when recorded).
* Per-context state (depth counter + open-zone stack) is only mutated by the
  thread that owns the context (the OS thread for a thread context, the event
  loop thread for an asyncio-task fiber). The server thread only *reads* the
  open-zone stacks, by taking a list slice (atomic in CPython).
"""

import asyncio
import collections
import functools
import inspect
import itertools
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

MAX_OPEN_DEPTH = 64          # open-zone stack entries tracked per context
MAX_TEXT_CHARS = P.MAX_TEXT_BYTES  # cheap char-based pre-truncation at record time
MAX_LOCS = 65536             # source location table bound
MAX_ENDED_TRACKS = 65536     # metadata kept for ended threads / fibers
INTAKE_LIMIT = 8192          # records waiting for the server before a thread drains itself

# Pseudo-record kinds: pass through the intake (to keep their order relative to
# the track's records) into the live queue only, never into the tiers.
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


class Ctx:
    """An execution context: an OS thread or an asyncio task (fiber).

    ``depth`` and ``open`` are only mutated by the owning thread (``ident``)."""
    __slots__ = ("track", "depth", "open", "ident", "fiber", "task_ref",
                 "in_slice", "_sentinel_ref", "__weakref__")

    def __init__(self, track, ident, fiber):
        self.track = track
        self.depth = 0
        # Open-zone stack entries: (level, depth, loc, name, t_begin).
        self.open = []
        self.ident = ident
        self.fiber = fiber
        self.task_ref = None
        self.in_slice = False
        self._sentinel_ref = None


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


class Config:
    """Tracer configuration; see :func:`svkt.init` for the meaning of each field."""

    def __init__(self, **kw):
        self.process_name = None
        self.port = P.DEFAULT_PORT
        self.port_range = P.PORT_RANGE
        self.bind_address = "0.0.0.0"
        self.enable_server = True
        self.enable_discovery = True
        # Shared tiers: (capacity in records, min_level). Tier 0 receives everything
        # >= its min_level; tier k+1 is fed by demotion out of tier k.
        self.tiers = [(100_000, DETAIL), (50_000, NORMAL), (25_000, IMPORTANT)]
        self.min_level = DETAIL
        self.stream_interval_ms = 10
        self.max_live_records = 200_000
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
        self.discovery_interfaces = None   # None = all IPv4 interfaces found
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
        self.lock = threading.Lock()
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
        self.tiers = [collections.deque() for _ in cfg.tiers]
        self.tier_caps = [c for c, _ in cfg.tiers]
        self.tier_levels = [lv for _, lv in cfg.tiers]
        self._tier0 = self.tiers[0]
        self._cap0 = self.tier_caps[0]
        self._lvl0 = self.tier_levels[0]
        # (source thread track, tier) -> records discarded when they did not
        # qualify for that tier during demotion.
        self.discards = {}
        # Lock-free intake (see module docstring).
        self.intake = collections.deque()
        self.intake_limit = INTAKE_LIMIT
        # Live queue while a consumer is streaming (None otherwise). Swapped out by
        # the server thread under the lock.
        self.live = None
        self.live_max = cfg.max_live_records
        self.live_drops = {}          # src track -> [count, t_from, t_to]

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
        self.contexts = {}            # track id -> Ctx for alive contexts (open-zone scan)
        self.task_fibers = {}         # id(task) -> Ctx (fallback if the ContextVar was lost)
        self.tls = threading.local()

        # Source locations: id (1-based) -> (name, function, file, line, color, level).
        self.locs = []
        self.loc_keys = {}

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
        track = next(self._track_ids)
        ctx = Ctx(track, _get_ident(), False)
        sentinel = _ThreadSentinel()
        # When the thread exits its threading.local storage is released, the
        # sentinel dies and the callback ends the track (runs on whichever thread
        # releases it; it only takes self.lock briefly).
        ctx._sentinel_ref = weakref.ref(sentinel, functools.partial(_thread_exited, weakref.ref(self), track))
        info = [P.TRACK_THREAD, native, 0, now(), th.name or ("thread %d" % native), 0]
        with self.lock:
            self.tracks[track] = info
            self.contexts[track] = ctx
        self.tls.ctx = ctx
        self.tls.sentinel = sentinel
        return ctx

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
        f = Ctx(track, tctx.ident, True)
        f.task_ref = weakref.ref(task)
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
        info = [P.TRACK_FIBER, 0, parent, now(), name, 0]
        with self.lock:
            self.tracks[track] = info
            self.contexts[track] = f
            self.task_fibers[id(task)] = f
        try:
            task.add_done_callback(functools.partial(self._fiber_done, f, id(task)))
        except RuntimeError:  # pragma: no cover - loop closing
            pass
        _TASK_CTX.set((f.task_ref, f, self))
        return f

    def _fiber_done(self, f, task_id, _task):
        self.end_track(f.track)
        with self.lock:
            if self.task_fibers.get(task_id) is f:
                del self.task_fibers[task_id]

    def end_track(self, track):
        t = now()
        with self.lock:
            self.contexts.pop(track, None)
            info = self.tracks.pop(track, None)
            if info is None:
                return
            info[5] = t
            self.ended_tracks[track] = info
            while len(self.ended_tracks) > MAX_ENDED_TRACKS:
                self.ended_tracks.popitem(last=False)
        self.append((K_TRACK_END, CRITICAL, track, track, t))

    def track_info(self, track):
        """[kind, os_tid, parent, t_create, name, t_end] or None. Thread safe (dict get)."""
        info = self.tracks.get(track)
        if info is None:
            info = self.ended_tracks.get(track)
        return info

    def set_thread_name(self, name):
        name = str(name)
        ctx = self.thread_ctx()
        with self.lock:
            info = self.tracks.get(ctx.track)
            if info is not None:
                info[4] = name
        self.append((K_TRACK_DEF, CRITICAL, ctx.track, ctx.track, 0))

    def snapshot_open_zones(self):
        """[(track, [entries...]), ...] for all alive contexts with open zones."""
        with self.lock:
            ctxs = list(self.contexts.values())
        out = []
        for c in ctxs:
            entries = c.open[:]  # atomic copy; owner may mutate concurrently
            if entries:
                # A context whose task was collected without finishing: forget it.
                if c.fiber and c.task_ref() is None:
                    continue
                out.append((c.track, entries))
        return out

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
        the table is full). ``loc_keys[key]`` holds (id, name)."""
        with self.lock:
            e = self.loc_keys.get(key)
            if e is not None:
                return e[0]
            if len(self.locs) >= MAX_LOCS:
                return 0
            name = _norm_text(name)[0]
            self.locs.append((name, str(function), str(file), int(line) & 0xFFFFFFFF,
                              int(color) & 0xFFFFFF, int(level) & 0xFF))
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
        deque append) unless the intake is over its limit."""
        intake = self.intake
        intake.append(rec)
        if len(intake) > self.intake_limit:
            self.drain()

    def drain(self):
        with self.lock:
            self._drain_locked()

    def _drain_locked(self):
        """Moves intake records into tier 0 (demoting evicted records) and into
        the live queue. Lock held. Only lock holders pop from the intake, so the
        n records counted here are guaranteed to be there."""
        intake = self.intake
        n = len(intake)
        if not n:
            return
        pop = intake.popleft
        t0 = self._tier0
        cap0 = self._cap0
        lvl0 = self._lvl0
        live = self.live
        live_max = self.live_max
        written = 0
        for _ in range(n):
            rec = pop()
            if rec[0] >= K_TRACK_END:
                if live is not None:
                    live.append(rec)
                continue
            if rec[1] < lvl0:
                # Below tier 0's level: not retained (and therefore not streamed).
                self.n_discarded += 1
                key = (rec[3], 0)
                self.discards[key] = self.discards.get(key, 0) + 1
                continue
            written += 1
            if len(t0) >= cap0:
                self._evict(0)
            t0.append(rec)
            if live is not None:
                if len(live) < live_max:
                    live.append(rec)
                else:
                    self._live_drop(rec)
        self.n_written += written

    def _live_drop(self, rec):
        # lock held
        self.n_dropped_stream += 1
        t = rec[4]
        d = self.live_drops.get(rec[3])
        if d is None:
            self.live_drops[rec[3]] = [1, t, t]
        else:
            d[0] += 1
            if t < d[1]:
                d[1] = t
            if t > d[2]:
                d[2] = t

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
                if len(tier) >= self.tier_caps[nk]:
                    old = tier.popleft()
                    tier.append(rec)
                    rec = old
                    k = nk
                    continue
                tier.append(rec)
                return
            self.n_discarded += 1
            key = (rec[3], nk)
            self.discards[key] = self.discards.get(key, 0) + 1
            return

    def snapshot(self, start_live=False):
        """Copies all retained records (oldest tier first) atomically.

        With start_live, the live queue is (re)started inside the same critical
        section, so history and live data partition the record stream exactly."""
        with self.lock:
            self._drain_locked()
            history = [(k, list(self.tiers[k])) for k in range(len(self.tiers) - 1, -1, -1)]
            discards = dict(self.discards)
            if start_live:
                self.live = []
                self.live_drops = {}
        return history, discards

    def take_live(self):
        with self.lock:
            self._drain_locked()
            recs = self.live
            if recs is None:
                return [], {}
            self.live = []
            drops = self.live_drops
            self.live_drops = {}
        return recs, drops

    def stop_live(self):
        with self.lock:
            self.live = None
            self.live_drops = {}

    def new_flow_id(self):
        return (self.flow_base + next(self._flow_counter) * 0x9E3779B97F4A7C15) & P.U64_MASK

    def stats(self):
        with self.lock:
            self._drain_locked()
            st = {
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
        srv = self.server
        st["client_connected"] = bool(srv and srv.connected)
        st["port"] = srv.port if srv else 0
        return st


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

    Also usable as ``async with``. Keyword arguments other than ``level`` and
    ``color`` become args. An exception escaping the block is recorded as the
    ``exception`` arg and propagates unchanged.
    """
    __slots__ = ("_tr", "_name", "_level", "_loc", "_args", "_flows", "_flags",
                 "_t0", "_ctx", "_src", "_depth")

    def __init__(self, name, level=NORMAL, color=0, **args):
        tr = _tracer
        if tr is None or level < tr.min_level:
            self._tr = None
            self._ctx = None
            return
        self._tr = tr
        self._level = level
        self._flags = 0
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
                lst.append((k, v))
            self._args = lst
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
        if _get_ident() == ctx.ident:
            # Owner: restore by assignment so non-LIFO ends self-heal.
            ctx.depth = d
            op = ctx.open
            if len(op) > d:
                del op[d:]
            src = self._src
        else:
            # Ended on another thread: never touch the owner's state.
            flags |= P.FLAG_CROSS_CONTEXT
            src = tr.thread_ctx().track
        args = self._args
        if et is not None:
            if args is None:
                args = self._args = []
            args.append(("exception", _norm_text(_exception_text(et, ev))[0]))
        # HAS_ARGS / HAS_FLOWS are derived by the encoder from the record contents.
        if tr is _tracer:  # not shut down / re-initialised meanwhile
            intake = tr.intake
            intake.append((P.REC_ZONE, self._level, ctx.track, src, self._t0, t1, d, flags,
                           self._loc, self._name, self._flows, args))
            if len(intake) > tr.intake_limit:
                tr.drain()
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
            self._args.append((_norm_text(key)[0], value))
        return self

    def set_name(self, name):
        """Replaces the zone's (runtime) name. Returns self."""
        if self._tr is not None:
            name, trunc = _norm_text(name)
            if trunc:
                self._flags |= P.FLAG_TRUNCATED
            self._name = name
        return self

    def _flow(self, phase, flow_id):
        if self._tr is not None:
            if self._flows is None:
                self._flows = []
            self._flows.append((phase, int(flow_id) & P.U64_MASK))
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
    flags = 0
    lst = []
    for k, v in args.items():
        v, t = _norm_value(v)
        if t:
            flags |= P.FLAG_TRUNCATED
        lst.append((k, v))
    return lst, flags | P.FLAG_HAS_ARGS


def instant(name, level=NORMAL, color=0, **args):
    """Point event on the current context's track."""
    tr = _tracer
    if tr is None or level < tr.min_level:
        return
    t = now()
    name, trunc = _norm_text(name)
    flags = P.FLAG_TRUNCATED if trunc else 0
    lid, lname = tr.loc_at(_getframe(1) if _getframe else None, name, level, color)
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
    if tr is None or level < tr.min_level:
        return
    t = now()
    try:
        value = float(value)
    except (TypeError, ValueError):
        return
    name = _norm_text(name)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_COUNTER, level, ctx.track, tctx.track, t, name, value))


def message(text, level=NORMAL, color=0):
    """Log message (text truncated to 4096 UTF-8 bytes)."""
    tr = _tracer
    if tr is None or level < tr.min_level:
        return
    t = now()
    text, trunc = _norm_text(text)
    lid = tr.loc_at(_getframe(1) if _getframe else None, "message", level, color)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_MESSAGE, level, ctx.track, tctx.track, t,
               P.FLAG_TRUNCATED if trunc else 0, lid, int(color) & 0xFFFFFF, text))


def frame(name="frame", level=NORMAL):
    """Frame boundary on the named frame set (e.g. one camera image)."""
    tr = _tracer
    if tr is None or level < tr.min_level:
        return
    t = now()
    name = _norm_text(name)[0]
    ctx, tctx = tr.current_ctx()
    tr.append((P.REC_FRAME, level, ctx.track, tctx.track, t, name))


def _flow_point(phase, flow_id, name, level):
    tr = _tracer
    if tr is None:
        return flow_id
    if flow_id is None:
        flow_id = tr.new_flow_id()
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
    context. Generates a new id if none is given. Returns the flow id."""
    return _flow_point(P.FLOW_BEGIN, flow_id, name, level)


def flow_step(flow_id, name=None, level=NORMAL):
    return _flow_point(P.FLOW_STEP, flow_id, name, level)


def flow_end(flow_id, name=None, level=NORMAL):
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

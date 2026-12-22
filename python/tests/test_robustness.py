"""Robustness regressions: application threads never stall or deadlock because
of tracing, bounded memory, bad inputs never poison the stream, and a few
protocol conformance details (Busy at accept, Dropped interval, save gating,
Chrome export names)."""

import _thread
import asyncio
import faulthandler
import gc
import itertools
import json
import os
import signal
import socket
import struct
import sys
import threading
import time
import unittest

import svkt
from svkt import _core
from svkt import _proto as P
from svkt import _server, _sysinfo
from helpers import PERF_GATES, TracerTestCase
from svkt_decoder import Consumer


def history_done(m):
    return m.history_end_index is not None


def run_with_timeout(test, fn, timeout=10.0):
    """Runs fn on a fresh thread; fails the test if it does not finish (deadlock)."""
    err = []

    def body():
        try:
            fn()
        except BaseException as e:  # noqa: BLE001 - reported below
            err.append(e)
    th = threading.Thread(target=body, name="svkt-test-worker", daemon=True)
    th.start()
    th.join(timeout)
    test.assertFalse(th.is_alive(), "deadlocked (still running after %.0f s)" % timeout)
    if err:
        raise err[0]


class ReentrancyTests(TracerTestCase):
    """Instrumentation from finalizers / signal handlers that run while the same
    thread holds the tracer lock must not deadlock."""

    def test_events_recorded_inside_locked_section_do_not_deadlock(self):
        tr = _core.current_tracer()
        tr.intake_limit = 0     # every append tries to help draining

        def body():
            # Fresh thread (no context yet), new call sites, intake over its limit.
            with tr.lock:
                svkt.instant("reentrant instant", k=1)
                with svkt.zone("reentrant zone"):
                    pass
                svkt.message("reentrant message")
                svkt.set_thread_name("reentrant-thread")
                svkt.stats   # noqa: B018 - attribute only; stats() would raise _Reentrant
        run_with_timeout(self, body)
        tr.intake_limit = _core.INTAKE_LIMIT
        m = self.roundtrip()
        names = {r.get("name") for r in m.records}
        self.assertIn("reentrant instant", names)
        self.assertIn("reentrant zone", names)
        msgs = [r["text"] for r in m.of_kind("Message")]
        self.assertIn("reentrant message", msgs)
        self.assertIn("reentrant-thread", [t["name"] for t in m.tracks.values()])

    def test_gc_finalizer_inside_locked_section(self):
        tr = _core.current_tracer()
        freed = []

        class Frame:
            def __init__(self):
                self.me = self          # cycle: only the cyclic GC frees it

            def __del__(self):
                freed.append(threading.current_thread().name)
                svkt.instant("frame freed")
                with svkt.zone("finalizer zone"):
                    pass

        def body():
            Frame()
            with tr.lock:           # e.g. snapshot_open_zones' list() triggering a collection
                gc.collect()
        tr.intake_limit = 0
        try:
            run_with_timeout(self, body)
        finally:
            tr.intake_limit = _core.INTAKE_LIMIT
        self.assertEqual(freed, ["svkt-test-worker"])
        m = self.roundtrip()
        names = {r.get("name") for r in m.records}
        self.assertIn("frame freed", names)
        self.assertIn("finalizer zone", names)

    def test_stats_reentrant_raises_instead_of_deadlocking(self):
        tr = _core.current_tracer()

        def body():
            with tr.lock:
                with self.assertRaises(_core._Reentrant):
                    tr.stats()
        run_with_timeout(self, body)

    def test_save_or_set_system_info_reentered_inside_their_locks_raises(self):
        # A signal handler that calls svkt.save() / set_system_info() while the
        # same thread is inside the clock log's or the system info's locked
        # section. Before the fix (plain Locks) that deadlocked the thread.
        tr = _core.current_tracer()
        path = os.path.join(self.tmp, "reentrant.svkt")
        self.addCleanup(_sysinfo._reset_app_info)

        def inside_clock_lock():
            with self.assertRaises(_core._Reentrant):
                svkt.save(path)
            self.assertTrue(svkt.set_system_info("reentrant", "1"))   # another lock

        def inside_app_lock():
            with self.assertRaises(_core._Reentrant):
                svkt.save(path)
            with self.assertRaises(_core._Reentrant):
                svkt.set_system_info("reentrant", "2")

        def body():
            tr.clock._lock.run(inside_clock_lock)
            _sysinfo._app_lock.run(inside_app_lock)
        run_with_timeout(self, body)
        self.assertEqual(svkt.save(path), path)     # both locks are free again

    def test_shutdown_and_init_reentered_from_a_signal_handler_return(self):
        # A SIGINT / SIGTERM handler that calls svkt.shutdown() (or init()) while
        # this thread is already inside shutdown(), e.g. a second Ctrl+C while
        # the first shutdown joins the server thread. Before the fix the handler
        # blocked for good on the init lock its own thread held (the process hung
        # at exit). The handler runs inside the server stop (signal.raise_signal
        # runs it before returning).
        if threading.current_thread() is not threading.main_thread():
            self.skipTest("signal handlers only run on the main thread")
        tr = _core.current_tracer()
        srv = tr.server
        real_stop = srv.stop
        got = []

        def handler(signum, frame):
            got.append(svkt.init("nested", port=0, enable_discovery=False, install_atexit=False))
            svkt.shutdown()
            got.append("shutdown returned")

        def stop(timeout=5.0):
            signal.raise_signal(signal.SIGINT)
            real_stop(timeout)
        srv.stop = stop
        # A deadlock here would hang this (main) thread: fail the run instead.
        faulthandler.dump_traceback_later(60, exit=True)
        self.addCleanup(faulthandler.cancel_dump_traceback_later)
        old = signal.signal(signal.SIGINT, handler)
        try:
            svkt.shutdown()
        finally:
            signal.signal(signal.SIGINT, old)
        self.assertEqual(got, [False, "shutdown returned"])
        self.assertFalse(svkt.is_active())
        self.assertFalse(srv.is_alive(), "the outer shutdown finished the job")
        # init() re-entered from inside init(): returns False, starts nothing.
        nested = []
        real_set = _core._set_tracer

        def set_tracer(t):
            if t is not None and not nested:
                nested.append(svkt.init("nested", port=0, enable_discovery=False, install_atexit=False))
            real_set(t)
        _core._set_tracer = set_tracer
        try:
            self.start()
        finally:
            _core._set_tracer = real_set
        faulthandler.cancel_dump_traceback_later()
        self.assertEqual(nested, [False])
        self.assertEqual(_core.current_tracer().process_name, "svkt_test")

    def use_locks(self, cls):
        """Replaces both tracer locks by instances of the _TracerLock subclass
        ``cls`` (tracer without a listener; its server thread still drains under
        the tier lock every 0.25 s)."""
        self.restart(enable_server=False)
        tr = _core.current_tracer()
        tr.lock, tr.loc_lock = cls("tier"), cls("loc")
        return tr

    def test_code_run_right_after_acquire_or_before_release_does_not_deadlock(self):
        # The interpreter runs signal handlers (and, from 3.12, GC finalizers) at
        # the eval-breaker check right after the underlying acquire() returns and
        # right before the release, i.e. while the thread holds the lock. Such
        # code must see itself as re-entrant: registering a new call site
        # (loc_lock) or draining (tier lock) there must not block on the lock.
        ran = []
        busy = [False]

        def handler(tag, where):
            # Only on the test thread.
            if busy[0] or threading.current_thread().name != "svkt-test-worker":
                return
            busy[0] = True
            try:
                ran.append((tag, where))
                svkt.instant("%s %s %d" % (tag, where, len(ran)))   # new call site
                svkt.message("handler message %d" % len(ran))
                tr.drain()
            finally:
                busy[0] = False

        class EvalBreakerLock(_core._TracerLock):
            """Runs instrumentation at exactly the points where the eval breaker would."""

            def __init__(self, tag):
                super().__init__()
                self.tag = tag

            def acquire(self, blocking=True, timeout=-1):
                ok = super().acquire(blocking, timeout)
                if ok:
                    handler(self.tag, "after-acquire")
                return ok

            def release(self):
                handler(self.tag, "before-release")
                super().release()

            def __exit__(self, et, ev, tb):
                handler(self.tag, "before-release")
                return super().__exit__(et, ev, tb)

        tr = self.use_locks(EvalBreakerLock)
        tr.intake_limit = 0     # every append also tries to help draining (try_acquire)
        try:
            def body():
                for i in range(3):
                    svkt.instant("new call site %d" % i)
                tr.drain()
            run_with_timeout(self, body)
        finally:
            tr.intake_limit = _core.INTAKE_LIMIT
        wheres = set(ran)
        for w in (("loc", "after-acquire"), ("loc", "before-release"),
                  ("tier", "after-acquire"), ("tier", "before-release")):
            self.assertIn(w, wheres)
        self.assertFalse(tr.loc_lock.held_by_me())
        self.assertFalse(tr.lock.held_by_me())
        m = self.roundtrip()
        self.assertEqual(len(m.zones()), 0)
        self.assertEqual(len(m.of_kind("Instant")), 3 + len(ran))
        self.assertEqual(len(m.of_kind("Message")), len(ran))

    def assert_lock_clean(self, lk):
        # Not left held for good: it is seen free within 5 s. Not "free at this instant": the
        # tracer's server thread runs also with enable_server=False and drains under the tier lock
        # every 0.25 s, so an instant check races with it (failed now and then under CPU load).
        # Not "another thread acquires it" either: on Linux a new thread can reuse the ident of a
        # dead holder, and the RLock then counts the acquire as a recursion.
        self.assertFalse(lk.held_by_me())
        deadline = time.monotonic() + 5
        while lk.locked() and time.monotonic() < deadline:
            time.sleep(0.001)
        self.assertFalse(lk.locked())

    def test_release_paths_cannot_be_preempted(self):
        # An asynchronous exception can be raised at the start of any Python
        # function: a Python-level __exit__ / release could be interrupted
        # before releasing anything (the lock then stays held for good). They
        # must be the C lock's own methods.
        self.assertIs(_core._TracerLock.__exit__, _core._RLockBase.__exit__)
        self.assertIs(_core._TracerLock.release, _core._RLockBase.release)

    def test_async_exception_right_after_acquire_leaves_nothing_behind(self):
        # A signal handler that raises (Ctrl+C -> KeyboardInterrupt, also when
        # the app catches it and goes on) runs at the eval-breaker check right
        # after the acquire returns. Neither the lock nor any "this thread is
        # inside" mark may be left behind: before the fix the lock stayed held
        # (deadlocking every other thread) or the thread stayed marked as
        # inside, so stats()/save() raised _Reentrant from then on.
        class Boom(BaseException):
            pass

        class RaisingLock(_core._TracerLock):
            """Raises right after a successful acquire, like a signal handler would."""

            def __init__(self, tag):
                super().__init__()
                self.mode = None
                self.owned_raises = 0   # a second signal arriving during the cleanup

            def _is_owned(self):
                if self.owned_raises:
                    self.owned_raises -= 1
                    raise Boom()
                return super()._is_owned()

            def acquire(self, blocking=True, timeout=-1):
                ok = super().acquire(blocking, timeout)
                if ok and self.mode is not None:
                    self.owned_raises = self.mode
                    self.mode = None
                    raise Boom()
                return ok

        def with_block(lk):
            with lk:
                pass

        def try_block(lk):
            if lk.try_acquire():
                lk.release()

        def run_block(lk):
            lk.run(int)

        def try_run_block(lk):
            lk.try_run(int)

        tr = self.use_locks(RaisingLock)
        for lk in (tr.lock, tr.loc_lock):
            for second in (0, 1, 3):    # further signals during the cleanup
                for op in (with_block, try_block, run_block, try_run_block):
                    lk.mode = second
                    with self.assertRaises(Boom):
                        op(lk)
                    self.assertIsNone(lk.mode)
                    self.assertEqual(lk.owned_raises, 0)
                    self.assert_lock_clean(lk)
        # Everything still works on this thread.
        svkt.message("after the interrupts")
        self.assertIsInstance(svkt.stats(), dict)
        self.assertGreater(tr.register_loc(("after", 1), "after", "f", "file.py", 1, 0, 1), 0)
        m = self.roundtrip()
        self.assertIn("after the interrupts", [r["text"] for r in m.of_kind("Message")])

    def test_interrupt_storm_on_main_thread_leaves_tracer_usable(self):
        # Real asynchronous exceptions (_thread.interrupt_main every ~0.2 ms)
        # while the main thread takes both tracer locks in every way the client
        # does. The handler only raises while the driver runs and only inside
        # the svkt package's own frames, so every exception reaches the
        # driver's try.
        if threading.current_thread() is not threading.main_thread():
            self.skipTest("signal handlers only run on the main thread")
        tr = _core.current_tracer()
        tr.intake_limit = 0     # every record also runs assist_drain (try_acquire)

        class Boom(Exception):
            pass

        armed = [False]
        pkg = os.path.dirname(os.path.abspath(_core.__file__))

        def handler(signum, frame):
            if armed[0] and frame is not None and                     os.path.dirname(os.path.abspath(frame.f_code.co_filename)) == pkg:
                raise Boom()

        stop = threading.Event()

        def interrupter():
            while not stop.is_set():
                _thread.interrupt_main()
                time.sleep(0.0002)

        def driver(t_end, counts):
            i = 0
            armed[0] = True
            while time.monotonic() < t_end:
                i += 1
                try:
                    tr.lock.run(int)
                    tr.lock.try_run(int)
                    if sys.version_info >= (3, 10):
                        # Diagnostics API, only safe from 3.10 (bpo-29988).
                        with tr.lock:
                            pass
                        if tr.lock.try_acquire():
                            tr.lock.release()
                    tr.register_loc(("storm", i % 1024), "s", "f", "file.py", i % 1024, 0, 1)
                    with svkt.zone("storm"):
                        svkt.instant("storm instant")
                    tr.drain()
                    if i % 64 == 0:
                        svkt.stats()
                except Boom:
                    counts[0] += 1
                except _core._Reentrant:
                    counts[1] += 1
            return i

        counts = [0, 0]
        # A lock left held deadlocks this (main) thread: fail the run instead of hanging.
        faulthandler.dump_traceback_later(60, exit=True)
        old = signal.signal(signal.SIGINT, handler)
        th = threading.Thread(target=interrupter, daemon=True)
        try:
            th.start()
            n = driver(time.monotonic() + 2.0, counts)
        finally:
            armed[0] = False
            stop.set()
            th.join(5)
            time.sleep(0.01)    # let a still pending interrupt run the (disarmed) handler
            signal.signal(signal.SIGINT, old)
            faulthandler.cancel_dump_traceback_later()
            tr.intake_limit = _core.INTAKE_LIMIT
        self.assertGreater(n, 100)
        self.assertGreater(counts[0], 10, "too few interrupts landed in SVKT code")
        self.assertEqual(counts[1], 0, "stale re-entrancy state after an interrupt")
        self.assert_lock_clean(tr.lock)
        self.assert_lock_clean(tr.loc_lock)
        self.assertIsInstance(svkt.stats(), dict)
        self.assertGreater(tr.register_loc(("storm-after", 1), "a", "f", "file.py", 1, 0, 1), 0)
        self.roundtrip()

    def test_one_async_exception_at_any_bytecode_never_leaves_a_lock_held(self):
        # Deterministic and exhaustive: for every tracer operation that takes a
        # lock, an exception is raised (by a trace function) before the 1st,
        # 2nd, 3rd ... bytecode executed in the svkt package's frames, one per
        # run, like a signal handler raising (Ctrl+C) there. That is a superset
        # of the interpreter's eval-breaker checks on every Python version,
        # including the 3.8 / 3.9 check right after a with / try block has been
        # popped and before its __exit__ / finally runs (bpo-29988): there,
        # before the fix, ``with lock`` and try/finally sections left the lock
        # held for good (stats() / save() from other threads then hung, and the
        # server thread stopped draining). Afterwards neither lock may be held
        # and the tracer must still be consistent and usable.
        self.restart(enable_server=False,   # small tiers: the scan walks every record
                     tiers=[(60, svkt.DETAIL), (30, svkt.NORMAL), (15, svkt.IMPORTANT)])
        tr = _core.current_tracer()
        pkg = os.path.dirname(os.path.abspath(_core.__file__))

        class Boom(BaseException):
            pass

        st = {"n": 0, "at": 0}
        in_pkg = {}

        def local(frame, event, arg):
            if event == "opcode":
                st["n"] += 1
                if st["n"] == st["at"]:
                    raise Boom()
            return local

        def glob(frame, event, arg):
            code = frame.f_code
            mine = in_pkg.get(code)
            if mine is None:
                mine = in_pkg[code] = os.path.dirname(os.path.abspath(code.co_filename)) == pkg
            if not mine:
                return None
            frame.f_trace_opcodes = True
            return local

        def inject(name, op, setup=None, warm_up=None):
            at = 0
            raised = 0
            while True:
                at += 1
                self.assertLess(at, 50000, name)
                # Warm-up in the same traced region: one run that never injects (warm_up: op without its lasting
                # effect), and setup() traced too. Python 3.13 and later deliver no opcode events during the first
                # traced call of a code object after an untraced run of it; the loop would mistake that for "op
                # completed before reaching the injection point" and end early.
                st["at"] = 0
                sys.settrace(glob)
                try:
                    if setup is not None:
                        setup()
                    (warm_up or op)()
                    if setup is not None:
                        setup()
                    st["n"], st["at"] = 0, at
                    op()
                except Boom:
                    raised += 1
                finally:
                    sys.settrace(None)
                self.assertFalse(tr.lock.held_by_me(), "%s: tier lock left held at bytecode %d" % (name, at))
                self.assertFalse(tr.loc_lock.held_by_me(), "%s: loc lock left held at bytecode %d" % (name, at))
                self.assertFalse(tr.clock._lock.held_by_me(), "%s: clock lock left held at bytecode %d" % (name, at))
                self.assertFalse(_sysinfo._app_lock.held_by_me(),
                                 "%s: system info lock left held at bytecode %d" % (name, at))
                if st["n"] < at:
                    break       # completed before reaching the injection point
            self.assertGreater(raised, 10, name)

        seq = itertools.count()

        def record():
            svkt.instant("injected", i=next(seq))

        def scan_due():
            record()
            tr.ended_soft_max = 0
            tr._ended_scan_at = 0
            tr._scan_due = True

        def ended_track():
            th = threading.Thread(target=record)
            th.start()
            th.join()
            scan_due()

        # Python 3.12 delivers opcode events only from the sys.settrace() call after the first frame that asked for
        # them: one traced region before all others.
        sys.settrace(glob)
        try:
            record()
        finally:
            sys.settrace(None)
        inject("drain", tr.drain, record)
        inject("assist_drain", tr.assist_drain, record)
        inject("stats", svkt.stats, record)
        # The live streams started here belong to no consumer: keep the server
        # from ending them meanwhile (inject("stop_live") ends them all).
        tr.server._reap_orphan_lives = lambda: None
        self.addCleanup(vars(tr.server).pop, "_reap_orphan_lives", None)
        inject("snapshot", lambda: tr.snapshot(start_live=True), record,
               warm_up=lambda: tr.stop_live(tr.snapshot(start_live=True)[2]))
        live = tr.snapshot(start_live=True)[2]
        other = tr.snapshot(start_live=True)[2]
        inject("take_live", lambda: tr.take_live(live), record)
        inject("stop_live one", lambda: tr.stop_live(other))
        inject("stop_live", tr.stop_live)
        self.assertEqual(tr.lives, ())
        inject("snapshot_open_zones", tr.snapshot_open_zones)
        inject("register_loc", lambda: tr.register_loc(("inject", next(seq)), "n", "f", "file.py", 1, 0, 1))
        inject("ended-track scan", lambda: tr.drain(maintain=True), ended_track)
        tr.ended_soft_max = _core.MAX_ENDED_TRACKS
        # The other locks taken on application threads (before the fix plain
        # Locks in with blocks: on 3.8 / 3.9 left held, and the server thread
        # then stopped at its next tick / connect).
        inject("clock tick", lambda: tr.clock.tick(force=True))
        inject("clock samples", tr.clock.samples)
        self.addCleanup(_sysinfo._reset_app_info)
        inject("set_system_info", lambda: svkt.set_system_info("injected", next(seq)))
        inject("system info snapshot", _sysinfo.snapshot)

        self.assert_lock_clean(tr.lock)
        self.assert_lock_clean(tr.loc_lock)
        self.assert_lock_clean(tr.clock._lock)
        self.assert_lock_clean(_sysinfo._app_lock)
        recs = []
        for q in tr.tiers:
            self.assertEqual(sum(map(len, q.chunks())), len(q))
            recs.extend(q)
        self.assertEqual(len(set(map(id, recs))), len(recs), "duplicated records")
        svkt.message("after the injections")
        self.assertIsInstance(svkt.stats(), dict)
        m = self.roundtrip()
        self.assertIn("after the injections", [r["text"] for r in m.of_kind("Message")])
        self.assertGreater(len(m.of_kind("Instant")), 10)

    def test_record_queue_repair_after_an_exception_at_any_bytecode(self):
        # _RecQueue.append / popleft interrupted (exception raised by a trace
        # function) before each of their bytecodes in turn, then repaired as the
        # tracer lock's except path does: the queue must hold exactly the
        # records before or after the interrupted operation (a pop may lose the
        # record it was taking), with a correct count, crossing chunk
        # boundaries. Before the repair existed, an interrupted popleft left a
        # stale head index (IndexError or skipped records later).
        class Boom(BaseException):
            pass
        codes = {_core._RecQueue.append.__code__, _core._RecQueue.popleft.__code__}
        st = {"n": 0, "at": 0}

        def local(frame, event, arg):
            if event == "opcode":
                st["n"] += 1
                if st["n"] == st["at"]:
                    raise Boom()
            return local

        def glob(frame, event, arg):
            if frame.f_code in codes:
                frame.f_trace_opcodes = True
                return local
            return None

        rng = list(range(1000))
        ops = ["a"] * 9 + ["p"] * 5 + ["a"] * 6 + ["p"] * 10 + ["a", "p"] * 5 + ["p"]
        old_chunk = _core.REC_CHUNK
        _core.REC_CHUNK = 4
        faults = 0
        # Python 3.12 delivers opcode events only from the sys.settrace() call
        # after the first frame that asked for them.
        sys.settrace(glob)
        try:
            _core._RecQueue().append(0)
        finally:
            sys.settrace(None)
        try:
            for i, op in enumerate(ops):
                at = 0
                while True:
                    at += 1
                    q = _core._RecQueue()
                    model = []
                    nxt = iter(rng)
                    for o in ops[:i]:   # the state before op i, without faults
                        if o == "a":
                            v = next(nxt)
                            q.append(v)
                            model.append(v)
                        elif model:
                            self.assertEqual(q.popleft(), model.pop(0))
                    if op == "p" and not model:
                        break
                    v = next(nxt)
                    st["at"] = 0
                    scratch = _core._RecQueue()
                    sys.settrace(glob)
                    try:
                        # Warm-up: Python 3.13 and later deliver no opcode events
                        # during the first traced call after an untraced one.
                        scratch.append(0)
                        scratch.popleft()
                        st["n"], st["at"] = 0, at
                        if op == "a":
                            q.append(v)
                        else:
                            got = q.popleft()
                    except Boom:
                        faults += 1
                        q.repair()
                        content = list(q)
                        if op == "a":
                            self.assertIn(content, (model, model + [v]), (i, at))
                        else:
                            self.assertIn(content, (model, model[1:]), (i, at))
                    else:
                        if op == "a":
                            model.append(v)
                        else:
                            self.assertEqual(got, model.pop(0))
                        content = list(q)
                        self.assertEqual(content, model)
                    finally:
                        sys.settrace(None)
                    self.assertEqual(len(q), len(content), (i, at))
                    if content:
                        self.assertEqual(q.first(), content[0])
                    # It keeps working after the repair.
                    q.append(-1)
                    content.append(-1)
                    for x in content:
                        self.assertEqual(q.popleft(), x)
                    self.assertEqual(len(q), 0)
                    if st["n"] < at:
                        break
        finally:
            _core.REC_CHUNK = old_chunk
        self.assertGreater(faults, 100)

    @unittest.skipUnless(hasattr(signal, "setitimer"), "needs POSIX interval timers")
    def test_signal_handler_registering_call_sites_never_deadlocks(self):
        # Real SIGALRM every 200 us; the handler registers new call sites while
        # the main thread does the same (each holds loc_lock for microseconds).
        # Before the fix this hung within about a second. A hang kills the run
        # through faulthandler (a signal handler can only run on the main thread,
        # so the hang cannot be detected from another thread).
        tr = _core.current_tracer()
        hits = [0, 0]   # signals, signals that found loc_lock held by this thread
        in_handler = [False]

        def handler(signum, frame):
            if in_handler[0]:
                return      # a slow machine must not stack handlers until RecursionError
            in_handler[0] = True
            try:
                record()
            finally:
                in_handler[0] = False

        def record():
            hits[0] += 1
            if tr.loc_lock.locked():
                hits[1] += 1
            # a never-seen call site per signal (what instrumentation at a new
            # site does: register_loc under loc_lock)
            tr.register_loc(("sig", hits[0]), "sig", "handler", "file.py", hits[0], 0, 1)
            svkt.instant("signal")

        faulthandler.dump_traceback_later(60, exit=True)
        old = signal.signal(signal.SIGALRM, handler)
        try:
            signal.setitimer(signal.ITIMER_REAL, 0.0002, 0.0002)
            t_end = time.monotonic() + 3.0
            i = 0
            while time.monotonic() < t_end:
                i += 1
                tr.register_loc(("main", i), "m", "f", "file.py", i, 0, 1)
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0, 0)
            signal.signal(signal.SIGALRM, old)
            faulthandler.cancel_dump_traceback_later()
        self.assertGreater(hits[0], 100)
        self.assertGreater(i, 1000)
        self.assertFalse(tr.loc_lock.held_by_me())
        self.assertFalse(tr.loc_lock.locked())


class NoStallTests(TracerTestCase):
    init_options = {"stream_interval_ms": 5}

    def test_recording_never_waits_for_the_lock(self):
        tr = _core.current_tracer()
        tr.intake_limit = 100
        held = threading.Event()
        release = threading.Event()

        def holder():
            with tr.lock:
                held.set()
                release.wait(1.0)
        th = threading.Thread(target=holder)
        th.start()
        try:
            self.assertTrue(held.wait(5))
            worst = 0
            for i in range(5000):
                t0 = time.perf_counter()
                with svkt.zone("while locked", i=i):
                    pass
                worst = max(worst, time.perf_counter() - t0)
            # A zone that waited would take about the whole hold (up to 1 s); 0.2 s is the latency gate.
            self.assertLess(worst, 0.9, "a zone waited for the tracer lock")
            if PERF_GATES:
                self.assertLess(worst, 0.2, "a zone took too long while the tracer lock was held")
        finally:
            release.set()
            th.join()
            tr.intake_limit = _core.INTAKE_LIMIT
        m = self.roundtrip()
        self.assertEqual(len(m.zones("while locked")), 5000)

    def test_drain_holds_lock_in_bounded_batches(self):
        tr = _core.current_tracer()
        holds = []
        real = tr._drain_locked

        def spy(limit=None):
            n = real(limit)
            holds.append((limit, n))
            return n
        tr._drain_locked = spy
        try:
            with tr.lock:      # keep the server out while the intake fills
                for i in range(5000):
                    with svkt.zone("batch", i=i):
                        pass
            tr.drain()
        finally:
            del tr._drain_locked
        self.assertTrue(holds)
        self.assertTrue(all(lim is not None and lim <= _core.DRAIN_BATCH and n <= lim
                            for lim, n in holds), holds[:5])
        self.assertEqual(len(tr.intake), 0)

    def test_server_drains_while_consumer_is_backpressured(self):
        tr = _core.current_tracer()
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(history_done))
        srv = tr.server
        old = _server.OUT_HIGH_WATER
        _server.OUT_HIGH_WATER = 0   # every consumer counts as backpressured
        self.addCleanup(setattr, _server, "OUT_HIGH_WATER", old)
        time.sleep(0.05)
        for i in range(1000):
            with svkt.zone("bp", i=i):
                pass
        deadline = time.monotonic() + 5
        while len(tr.intake) and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertEqual(len(tr.intake), 0, "server stopped draining under backpressure")
        self.assertEqual(len(srv._consumers), 1)

    def test_retained_records_are_untracked_by_gc(self):
        tr = _core.current_tracer()
        fid = svkt.new_flow_id()
        for i in range(3000):
            with svkt.zone("gc", i=i, s="x", f=1.5) as z:
                z.flow_step(fid)
            svkt.instant("gci", k=i)
        tr.drain()
        for _ in range(3):
            gc.collect()
        with tr.lock:
            recs = [r for t in tr.tiers for r in t]
            chunks = [c for t in tr.tiers for c in t._chunks]
        self.assertGreaterEqual(len(recs), 6000)
        self.assertEqual(sum(1 for r in recs if gc.is_tracked(r)), 0)
        self.assertEqual(sum(1 for c in chunks if gc.is_tracked(c)), 0)


class ForeignThreadTests(TracerTestCase):
    def test_foreign_thread_keeps_one_track_across_thread_states(self):
        tr = _core.current_tracer()
        done = threading.Event()
        tracks = []

        def native_like():
            # A thread not started by ``threading``: CPython creates a new thread
            # state (and threading.local) for every callback from such a thread.
            try:
                for i in range(5):
                    with svkt.zone("callback", i=i):
                        tracks.append(tr.thread_ctx().track)
                    for attr in ("ctx", "sentinel"):   # what releasing the tstate does
                        try:
                            delattr(tr.tls, attr)
                        except AttributeError:
                            pass
            finally:
                done.set()
        _thread.start_new_thread(native_like, ())
        self.assertTrue(done.wait(10))
        self.assertEqual(len(set(tracks)), 1)
        m = self.roundtrip()
        zs = m.zones("callback")
        self.assertEqual(len(zs), 5)
        self.assertEqual(len({z["track"] for z in zs}), 1)
        self.assertEqual(m.tracks[zs[0]["track"]]["track_kind"], P.TRACK_THREAD)
        self.assertNotIn(zs[0]["track"], m.track_ends)

    @unittest.skipUnless(sys.platform == "win32", "Windows timer-queue thread")
    def test_ctypes_callbacks_from_native_thread_share_one_track(self):
        import ctypes
        from ctypes import wintypes
        tr = _core.current_tracer()
        seen = []
        CB = ctypes.WINFUNCTYPE(None, ctypes.c_void_p, wintypes.BOOLEAN)

        @CB
        def cb(_p, _f):
            with svkt.zone("native callback"):
                seen.append((threading.get_native_id(), tr.thread_ctx().track))
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.CreateTimerQueueTimer.argtypes = [ctypes.POINTER(wintypes.HANDLE), wintypes.HANDLE, CB,
                                              ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD,
                                              wintypes.ULONG]
        k32.CreateTimerQueueTimer.restype = wintypes.BOOL
        k32.DeleteTimerQueueTimer.argtypes = [wintypes.HANDLE, wintypes.HANDLE, wintypes.HANDLE]
        h = wintypes.HANDLE()
        self.assertTrue(k32.CreateTimerQueueTimer(ctypes.byref(h), None, cb, None, 5, 5, 0x20))
        deadline = time.monotonic() + 5
        while len(seen) < 20 and time.monotonic() < deadline:
            time.sleep(0.01)
        k32.DeleteTimerQueueTimer(None, h, wintypes.HANDLE(-1))   # waits for callbacks
        self.assertGreaterEqual(len(seen), 20)
        by_thread = {}
        for native, track in seen:
            by_thread.setdefault(native, set()).add(track)
        for native, tracks in by_thread.items():
            self.assertEqual(len(tracks), 1, "native thread %d got %d tracks" % (native, len(tracks)))


class CrossThreadEndTests(TracerTestCase):
    def test_zone_ended_on_other_thread_heals_owner(self):
        tr = _core.current_tracer()
        z = svkt.zone("handoff")
        z.__enter__()
        t = threading.Thread(target=lambda: z.__exit__(None, None, None))
        t.start()
        t.join()
        self.assertEqual(tr.snapshot_open_zones(), [])
        with svkt.zone("later"):
            pass
        ctx = tr.thread_ctx()
        self.assertEqual(ctx.depth, 0)
        self.assertEqual(ctx.open, [])
        self.assertFalse(ctx.xend)
        m = self.roundtrip()
        h = m.zones("handoff")[0]
        self.assertTrue(h["flags"] & P.FLAG_CROSS_CONTEXT)
        self.assertEqual(h["depth"], 0)
        self.assertEqual(m.zones("later")[0]["depth"], 0)

    def test_inner_zone_ended_elsewhere_inside_open_outer(self):
        tr = _core.current_tracer()
        with svkt.zone("outer"):
            inner = svkt.zone("inner")
            inner.__enter__()
            t = threading.Thread(target=lambda: inner.__exit__(None, None, None))
            t.start()
            t.join()
            snap = dict(tr.snapshot_open_zones())
            track = tr.thread_ctx().track
            self.assertEqual([e[1] for e in snap[track]], [0])   # only "outer" is open
            with svkt.zone("next"):
                pass
        m = self.roundtrip()
        self.assertEqual(m.zones("next")[0]["depth"], 1)
        self.assertEqual(m.zones("outer")[0]["depth"], 0)
        self.assertEqual(tr.thread_ctx().depth, 0)


class StandaloneFlowTests(TracerTestCase):
    def test_flow_begin_before_init_returns_id_that_connects_after_init(self):
        svkt.shutdown()
        fid = svkt.flow_begin()          # before init: like new_flow_id()
        self.assertIsInstance(fid, int)
        self.assertIsNone(svkt.flow_step(None))
        self.assertIsNone(svkt.flow_end(None))
        self.start()
        with svkt.zone("receiver"):
            self.assertEqual(svkt.flow_end(fid), fid)
        m = self.roundtrip()
        flows = m.of_kind("Flow")
        self.assertEqual([(f["phase"], f["flow_id"]) for f in flows], [(P.FLOW_END, fid)])

    def test_step_or_end_without_id_records_nothing(self):
        with svkt.zone("z"):
            self.assertIsNone(svkt.flow_step(None, name="s"))
            self.assertIsNone(svkt.flow_end(None))
            fid = svkt.flow_begin()
            self.assertIsNotNone(fid)
        m = self.roundtrip()
        flows = m.of_kind("Flow")
        self.assertEqual([(f["phase"], f["flow_id"]) for f in flows], [(P.FLOW_BEGIN, fid)])

    def test_flow_begin_keyword_is_flow_id(self):
        with svkt.zone("z"):
            fid = svkt.new_flow_id()
            self.assertEqual(svkt.flow_begin(flow_id=fid, name="n"), fid)


class BadInputTests(TracerTestCase):
    def test_invalid_levels_are_clamped_and_never_poison_the_stream(self):
        with svkt.zone("float level", level=1.5):
            pass
        with svkt.zone("big level", level=256):
            pass
        with svkt.zone("negative level", level=-4):
            pass
        with svkt.zone("str level", level="x"):
            pass
        svkt.instant("instant level", level=7)
        svkt.message("message level", level=2.9)
        svkt.frame("frame level", level=99)
        svkt.plot("plot level", 1, level=-1)
        svkt.flow_begin(level=1e9)

        @svkt.traced(level=17)
        def f():
            pass
        f()
        m = self.roundtrip()
        levels = {r.get("name"): r["level"] for r in m.records if "level" in r}
        self.assertEqual(levels["float level"], svkt.NORMAL)
        self.assertEqual(levels["big level"], svkt.CRITICAL)
        self.assertEqual(levels["negative level"], svkt.DETAIL)
        self.assertEqual(levels["str level"], svkt.NORMAL)
        self.assertEqual(levels["instant level"], svkt.CRITICAL)
        self.assertTrue(all(0 <= r["level"] <= 3 for r in m.records if "level" in r))
        for loc in m.locs.values():
            self.assertLessEqual(loc["level"], 3)
        # a consumer still gets the whole history
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(history_done))
        self.assertTrue(c.model.zones("big level"))

    def test_huge_int_args_do_not_break_encoding(self):
        big = 10 ** 5000
        with svkt.zone("huge", big=big, neg=-(10 ** 30), u=(1 << 64) - 1):
            pass
        svkt.plot("huge plot", big)      # not a float: ignored, does not raise
        m = self.roundtrip()
        a = m.zones("huge")[0]["args_d"]
        # Interpreters with an int -> str digit limit (3.11+, 3.10.7+) refuse
        # str() of 10**5000: then hex text; older ones give (truncated) decimal.
        limit = getattr(sys, "get_int_max_str_digits", lambda: 0)()
        self.assertIsInstance(a["big"], str)
        if limit and limit < 5001:
            self.assertTrue(a["big"].startswith("0x"), a["big"][:20])
        else:
            self.assertTrue(a["big"].startswith("1000") and a["big"].isdigit(), a["big"][:20])
        self.assertEqual(a["neg"], str(-(10 ** 30)))
        self.assertEqual(a["u"], (1 << 64) - 1)
        path = os.path.join(self.tmp, "huge.json")
        svkt.export_chrome_json(path)
        with open(path, encoding="utf-8") as f:
            doc = json.load(f)
        ev = [e for e in doc["traceEvents"] if e.get("name") == "huge"][0]
        self.assertIsInstance(ev["args"]["big"], str)

    def test_unencodable_record_is_skipped(self):
        tr = _core.current_tracer()
        with svkt.zone("good before"):
            pass
        # A record that cannot be packed (bypassing the API's normalisation).
        tr.append((P.REC_ZONE, 1000, tr.thread_ctx().track, tr.thread_ctx().track,
                   1, 2, 0, 0, 0, "bad", None, None))
        with svkt.zone("good after"):
            pass
        m = self.roundtrip()
        self.assertTrue(m.zones("good before"))
        self.assertTrue(m.zones("good after"))


class ConnectionTests(TracerTestCase):
    init_options = {"consumer_stale_s": 5.0, "handshake_timeout_s": 5.0}

    def test_busy_sent_right_after_accept(self):
        self.restart(max_consumers=1, **self.init_options)
        c1 = Consumer(svkt.port())
        self.addCleanup(c1.close)
        self.assertTrue(c1.wait_for(history_done))
        c2 = Consumer(svkt.port(), send_header=False)   # waits for the producer first
        self.addCleanup(c2.close)
        t0 = time.monotonic()
        self.assertTrue(c2.wait_for(lambda m: m.errors, timeout=3, ping_every=None))
        self.assertLess(time.monotonic() - t0, 3)
        self.assertEqual(c2.header, (b"SVKT", 1, 0))
        self.assertEqual(c2.model.errors[0]["code"], P.ERR_BUSY)
        self.assertTrue(c2.wait_closed(3))
        c1.ping()
        self.assertTrue(c1.wait_for(lambda m: m.pongs))   # first consumer unaffected

    def test_outbound_queue_bounded_for_peer_that_pings_but_never_reads(self):
        tr = _core.current_tracer()
        old = _server.OUT_HIGH_WATER
        limit = 64 << 10
        _server.OUT_HIGH_WATER = limit
        self.addCleanup(setattr, _server, "OUT_HIGH_WATER", old)
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(s.close)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        s.connect(("127.0.0.1", svkt.port()))
        s.sendall(b"SVKT" + struct.pack("<HH", 1, 1))
        ping = struct.pack("<IB", 17, 0x81) + struct.pack("<QQ", 1, 0)
        burst = ping * 5000
        s.settimeout(10)
        for _ in range(30):          # 150k Pings (3 MB) -> would queue 6 MB of Pongs
            s.sendall(burst)
        srv = tr.server
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            c = srv._consumers[0] if srv._consumers else None
            if c is not None and not c.inbuf and time.monotonic() - c.last_rx > 0.2:
                break
            time.sleep(0.05)
        c = srv._consumers[0] if srv._consumers else None
        self.assertIsNotNone(c, "a pinging consumer must be kept")
        # history + at most one Pong / ClockSync beyond the limit
        self.assertLess(c.out_bytes, limit + (256 << 10))
        self.assertLess(len(c.out), 64)

    def test_outbound_queue_bounded_for_peer_that_floods_save_requests_but_never_reads(self):
        # Every refused SaveRequest (here: an unknown format, refused whatever the
        # save settings) is answered at once. Before the fix these Responses were
        # queued without the bound: about 3 times the bytes the peer sent, for
        # good, and every request kept the peer alive.
        tr = _core.current_tracer()
        old = _server.OUT_HIGH_WATER
        limit = 64 << 10
        _server.OUT_HIGH_WATER = limit
        self.addCleanup(setattr, _server, "OUT_HIGH_WATER", old)
        srv = tr.server
        dropped0 = srv.replies_dropped
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(s.close)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        s.connect(("127.0.0.1", svkt.port()))
        s.sendall(b"SVKT" + struct.pack("<HH", 1, 1))
        req = struct.pack("<IB", 8, P.MSG_SAVE_REQUEST) + struct.pack("<IBH", 1, 7, 0)
        burst = req * 5000
        s.settimeout(10)
        for _ in range(30):          # 150k requests (1.8 MB) -> would queue about 6 MB
            s.sendall(burst)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            c = srv._consumers[0] if srv._consumers else None
            if (c is not None and not c.inbuf and not srv._responses
                    and time.monotonic() - c.last_rx > 0.2):
                break
            time.sleep(0.05)
        c = srv._consumers[0] if srv._consumers else None
        self.assertIsNotNone(c, "a consumer that keeps sending must be kept")
        self.assertLess(c.out_bytes, limit + (256 << 10))
        # How many replies the kernel's send buffer takes before the bound is reached
        # depends on the platform (Linux autotuning: ~67k of the 150k; Windows: few),
        # so only "replies were dropped, not queued" is checked here.
        self.assertGreater(srv.replies_dropped - dropped0, 10000)

    def _burst_overflowing_live_queue(self, n=500):
        """Connects, then records a burst that reaches the live queue in one drain
        (max_live_records=20). Returns (consumer, t_last_lost_end_upper_bound)."""
        tr = _core.current_tracer()
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(history_done))
        with tr.lock:                # the server cannot drain until the burst is complete
            for i in range(n):
                with svkt.zone("burst", i=i):
                    pass
            t_burst_end = svkt.now_ticks()
        deadline = time.monotonic() + 5
        while len(tr.intake) and time.monotonic() < deadline:
            time.sleep(0.005)
        self.assertEqual(len(tr.intake), 0)
        return c, t_burst_end

    def test_dropped_interval_bounded_by_neighbouring_records(self):
        # Long stream interval: the gap is still open (no record after it yet)
        # when the follow-up zone arrives, which then closes it.
        self.restart(max_live_records=20, stream_interval_ms=300)
        c, _t = self._burst_overflowing_live_queue()
        with svkt.zone("after"):
            pass
        self.assertTrue(c.wait_for(lambda m: m.dropped and m.zones("after"), timeout=5))
        burst = c.model.zones("burst")
        after = c.model.zones("after")[0]
        d = c.model.dropped[0]
        self.assertEqual(len(c.model.dropped), 1)
        self.assertEqual(d["source_track"], after["track"])
        self.assertEqual(len(burst), 20)
        self.assertEqual(d["count"], 480)
        # PROTOCOL 4: end of the last record before the gap / of the first after it.
        self.assertEqual(d["t_from"], max(z["t_end"] for z in burst))
        self.assertEqual(d["t_to"], after["t_end"])

    def test_dropped_gap_without_following_record_is_still_reported(self):
        self.restart(max_live_records=20, stream_interval_ms=10)
        c, t_burst_end = self._burst_overflowing_live_queue()
        self.assertTrue(c.wait_for(lambda m: m.dropped, timeout=5, ping_every=0.5))
        d = c.model.dropped[0]
        burst = c.model.zones("burst")
        self.assertEqual(d["count"] + len(burst), 500)
        self.assertEqual(d["t_from"], max(z["t_end"] for z in burst))
        # bounded by the latest end of a lost record
        self.assertGreater(d["t_to"], d["t_from"])
        self.assertLessEqual(d["t_to"], t_burst_end)

    def test_save_permissions_gate_loopback_and_network_independently(self):
        from svkt._save import SaveManager
        self.restart(allow_remote_save=False, allow_remote_save_from_network=True)
        tr = _core.current_tracer()
        sm = SaveManager(tr)
        self.assertIsNotNone(sm.check_peer(True))
        self.assertIsNone(sm.check_peer(False))
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(lambda m: m.hello is not None))
        self.assertTrue(c.model.hello["capabilities"] & P.CAP_SAVE_REQUEST)


class TrackChurnTests(TracerTestCase):
    def test_encoder_forgets_ended_fibers(self):
        tr = _core.current_tracer()
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(history_done))

        async def work(i):
            with svkt.zone("task", i=i):
                await asyncio.sleep(0)

        async def main():
            for _ in range(10):
                await asyncio.gather(*(work(i) for i in range(200)))

        # The workload runs on its own thread while this thread keeps reading and
        # pinging (PROTOCOL 3: a consumer silent for 10 s is closed). In asyncio
        # debug mode (python -X dev) the workload alone takes several seconds.
        done = threading.Event()
        err = []

        def run():
            try:
                asyncio.run(main())
            except BaseException as e:  # noqa: BLE001 - reported below
                err.append(e)
            finally:
                done.set()
        th = threading.Thread(target=run, name="asyncio-churn", daemon=True)
        th.start()
        ok = c.wait_for(lambda m: done.is_set() and len(m.track_ends) >= 2000,
                        timeout=120, ping_every=0.5)
        th.join(5)
        if err:
            raise err[0]
        self.assertTrue(done.is_set(), "asyncio workload did not finish")
        self.assertFalse(c.closed, "consumer was disconnected")
        self.assertTrue(ok, "only %d track ends" % len(c.model.track_ends))
        enc = tr.server._consumers[0].encoder
        self.assertLess(len(enc._tracks_sent), 100)
        self.assertLess(len(tr.task_fibers), 10)

    def test_empty_open_zone_set_after_track_end_does_not_redefine_the_track(self):
        # A track whose OpenZone set was streamed and which then ends (TrackEnd
        # streamed, track forgotten) before the next open-zone pass gets the "none
        # open any more" set after its TrackEnd. That set must not define the
        # track again (TrackDef after TrackEnd; ended tracks would pile up in the
        # encoder's memo under fiber churn).
        old_interval = _server.OPEN_ZONE_INTERVAL_S
        _server.OPEN_ZONE_INTERVAL_S = 1.0     # TrackEnd reliably lands between two passes
        self.addCleanup(setattr, _server, "OPEN_ZONE_INTERVAL_S", old_interval)
        self.restart(stream_interval_ms=5)
        tr = _core.current_tracer()
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(history_done))
        opened = threading.Event()
        release = threading.Event()
        track = []

        def worker():
            track.append(tr.thread_ctx().track)
            with svkt.zone("held open"):
                opened.set()
                release.wait(10)
        th = threading.Thread(target=worker, name="short-lived")
        th.start()
        try:
            self.assertTrue(opened.wait(5))
            tid = track[0]
            self.assertTrue(c.wait_for(lambda m: m.open_sets.get(tid), timeout=5, ping_every=0.5))
        finally:
            release.set()
            th.join(5)

        def end_index(m):
            for i, msg in enumerate(m.messages):
                if msg["type"] == "TrackEnd" and msg["track_id"] == tid:
                    return i
            return None

        def empty_set_after_end(m):
            i = end_index(m)
            return i is not None and any(
                msg["type"] == "Events" and msg["track_id"] == tid and not msg["records"]
                for msg in m.messages[i + 1:])
        self.assertTrue(c.wait_for(empty_set_after_end, timeout=10, ping_every=0.5))
        later = c.model.messages[end_index(c.model) + 1:]
        self.assertEqual([m for m in later if m["type"] == "TrackDef" and m["track_id"] == tid], [])
        self.assertEqual(c.model.open_sets.get(tid), [])
        self.assertEqual(c.model.undefined, [])
        self.assertNotIn(tid, tr.server._consumers[0].encoder._tracks_sent)

    def test_ended_thread_metadata_kept_while_records_are_retained(self):
        tr = _core.current_tracer()
        tr.ended_soft_max = 5

        def worker(i):
            with svkt.zone("short-lived", i=i):
                pass
        for i in range(30):
            th = threading.Thread(target=worker, args=(i,), name="worker-%d" % i)
            th.start()
            th.join()
        gc.collect()
        tr.drain()
        m = self.roundtrip()
        zs = m.zones("short-lived")
        self.assertEqual(len(zs), 30)
        for z in zs:
            t = m.tracks[z["track"]]
            self.assertEqual(t["track_kind"], P.TRACK_THREAD)
            self.assertTrue(t["name"].startswith("worker-"), t["name"])
        tr.ended_hard_max = 10
        with svkt.zone("trigger"):
            pass
        threading.Thread(target=worker, args=(99,)).start()
        time.sleep(0.2)
        gc.collect()
        tr.drain()
        self.assertLessEqual(len(tr.ended_tracks), 10)

    def unowned_live_states(self, n, **options):
        """A tracer without listener and ``n`` live streams no consumer owns
        (the server thread is kept from ending them)."""
        self.restart(enable_server=False, **options)
        tr = _core.current_tracer()
        tr.server._reap_orphan_lives = lambda: None
        self.addCleanup(vars(tr.server).pop, "_reap_orphan_lives", None)
        return tr, [tr.snapshot(start_live=True)[2] for _ in range(n)]

    def churn_threads(self, tr, n):
        """n short-lived threads, one zone each; returns once all have ended."""
        def worker(i):
            with svkt.zone("short-lived", i=i):
                pass
        for i in range(n):
            th = threading.Thread(target=worker, args=(i,), name="worker-%d" % i)
            th.start()
            th.join()
        deadline = time.monotonic() + 5
        while True:
            gc.collect()
            tr.drain()
            if not any(str(i[4]).startswith("worker-") for i in list(tr.tracks.values())):
                break
            self.assertLess(time.monotonic(), deadline, "the threads' ends were not seen")
            time.sleep(0.01)

    def test_live_last_end_forgets_ended_threads(self):
        # Before the fix every source thread ever streamed left an entry in each
        # live consumer's last_end until it disconnected (thread-per-request
        # servers: about 100 B per request per consumer, for good).
        for n in (1, 2):    # the inlined one-consumer path and the loop
            tr, lives = self.unowned_live_states(n)
            for _ in range(3):
                self.churn_threads(tr, 300)
                for ls in lives:
                    recs, _drops, _alive = tr.take_live(ls)
                    self.assertGreaterEqual(sum(1 for r in recs if r[0] == P.REC_ZONE), 300)
            for ls in lives:
                self.assertLess(len(ls.last_end), 10, "consumers: %d" % n)

    def test_gap_of_an_ended_thread_is_still_reported(self):
        # The live queue is full when the threads end: their gaps are open, and
        # must still be reported (once each) after last_end forgot them.
        tr, (ls,) = self.unowned_live_states(1, max_live_records=10)
        with svkt.zone("fills"):
            pass
        self.churn_threads(tr, 30)
        self.assertEqual(list(ls.last_end), [tr.thread_ctx().track])
        reported = {}
        streamed = 0
        ended = set()
        for _ in range(4):
            recs, drops, _alive = tr.take_live(ls)
            streamed += sum(1 for r in recs if r[0] == P.REC_ZONE)
            for src, d in drops.items():
                self.assertNotIn(src, reported, "a gap is reported once")
                self.assertNotIn(src, ended, "a gap is reported with its thread's TrackEnd, not after it")
                self.assertLessEqual(d[1], d[2])
                reported[src] = d
            ended.update(r[2] for r in recs if r[0] == _core.K_TRACK_END)
        lost = sum(d[0] for d in reported.values())
        self.assertGreater(lost, 10)
        self.assertEqual(streamed + lost, 31)
        self.assertEqual(lost, tr.n_dropped_stream)
        self.assertEqual(ls.drops, {})

    def test_lost_track_end_and_rename_are_reconciled(self):
        # A consumer that pings but stops reading: its live queue fills up to
        # live_pseudo_max with TrackEnd / TrackDef pseudo-records, and later ones
        # are lost. Before the fix that was silent: a thread the consumer knew
        # stayed alive at the consumer for good, and a rename was lost.
        from svkt._encode import Encoder
        from svkt_decoder import Model, iter_frames
        tr, (ls,) = self.unowned_live_states(1, max_live_records=10)
        phase2, phase3 = threading.Event(), threading.Event()
        ready = []

        def known(role):
            with svkt.zone("known " + role):
                pass
            ready.append((role, tr.thread_ctx().track))
            phase2.wait(10)
            if role == "renamed":
                svkt.set_thread_name("new name")
            if role != "ends":
                phase3.wait(10)
        ths = [threading.Thread(target=known, args=(r,), name="known-" + r)
               for r in ("ends", "renamed", "stays")]
        for th in ths:
            th.start()
        self.addCleanup(phase3.set)
        self.addCleanup(phase2.set)
        deadline = time.monotonic() + 5
        while len(ready) < 3 and time.monotonic() < deadline:
            time.sleep(0.01)
        tracks = dict(ready)
        self.assertEqual(len(tracks), 3)
        enc = Encoder(tr)
        recs, drops, alive = tr.take_live(ls)
        self.assertIsNone(alive)
        enc.records_(recs)                                   # the consumer knows the three
        enc.take()
        # Without a take: fill the queue up to live_pseudo_max.
        main = tr.thread_ctx().track
        for _ in range(tr.live_pseudo_max + 10):
            tr.append((_core.K_TRACK_DEF, svkt.CRITICAL, main, main, 0))
        tr.drain()
        self.assertTrue(ls.pseudo_lost)
        phase2.set()                                         # one ends, one is renamed
        ths[0].join(5)
        deadline = time.monotonic() + 5
        while tracks["ends"] in tr.tracks and time.monotonic() < deadline:
            gc.collect()
            tr.drain()
            time.sleep(0.01)
        self.assertNotIn(tracks["ends"], tr.tracks)
        while tr.tracks[tracks["renamed"]][4] != "new name" and time.monotonic() < deadline:
            time.sleep(0.01)
        tr.drain()
        recs, drops, alive = tr.take_live(ls)
        self.assertIsNotNone(alive)
        self.assertFalse(ls.pseudo_lost)
        enc.dropped(drops)
        enc.records_(recs)
        enc.reconcile_tracks(alive)
        m = Model()
        for mtype, payload in iter_frames(enc.take())[0]:
            m.apply(mtype, payload)
        self.assertEqual(list(m.track_ends), [tracks["ends"]])
        self.assertGreater(m.track_ends[tracks["ends"]], 0, "its end time is still known")
        self.assertEqual(m.tracks[tracks["renamed"]]["name"], "new name")
        self.assertIn(tracks["stays"], m.tracks)
        self.assertNotIn(tracks["ends"], enc._tracks_sent)
        # Nothing was lost since: the next take needs no reconciling.
        self.assertIsNone(tr.take_live(ls)[2])
        phase3.set()
        for th in ths:
            th.join(5)


class EndedTrackPruneTests(TracerTestCase):
    """Thread-per-request churn while one old record stays in the rarely
    recycled last tier: the ended tracks no record refers to must still be
    forgotten (before, the "ended before the oldest retained record" rule was
    blocked by that record and ended_tracks grew to ended_hard_max)."""
    init_options = {"tiers": [(200, svkt.DETAIL), (100, svkt.NORMAL), (50, svkt.IMPORTANT)],
                    "stream_interval_ms": 5}
    SOFT = 64
    THREADS = 1500

    def churn(self, tr, n, asyncio_every=0):
        async def task(i):
            with svkt.zone("task", i=i):
                await asyncio.sleep(0)

        def worker(i):
            with svkt.zone("request", i=i):
                svkt.instant("served", i=i)
            if asyncio_every and i % asyncio_every == 0:
                asyncio.run(task(i))
        for i in range(n):
            th = threading.Thread(target=worker, args=(i,), name="worker-%d" % i)
            th.start()
            th.join()
        gc.collect()

    def referenced(self, tr):
        with tr.lock:
            refs = set()
            for q in tr.tiers:
                for r in q:
                    refs.add(r[2])
                    refs.add(r[3])
                    if r[0] == P.REC_FIBER_SLICE:
                        refs.add(r[6])
            return refs

    def check(self, tr, m):
        ended = len(tr.ended_tracks)
        slack = max(1, self.SOFT >> 3)
        # At most ~350 records are retained (2 per request): far fewer
        # referenced tracks than requests.
        self.assertLessEqual(ended, 350 + self.SOFT + slack)
        self.assertGreater(ended, 0)
        # Every track a retained record refers to still has its metadata.
        for t in self.referenced(tr):
            self.assertIsNotNone(tr.track_info(t), t)
        for z in m.zones("request"):
            t = m.tracks[z["track"]]
            self.assertEqual(t["track_kind"], P.TRACK_THREAD)
            self.assertTrue(t["name"].startswith("worker-"), t["name"])
        for t in m.tracks.values():
            if t["track_kind"] == P.TRACK_FIBER:
                self.assertTrue(t["name"], t)
        self.assertIn("started", [r["text"] for r in m.of_kind("Message")])

    def test_server_thread_forgets_unreferenced_tracks(self):
        tr = _core.current_tracer()
        tr.ended_soft_max = self.SOFT
        scanned_on = []
        scan = tr._scan_ended_tracks

        def recording_scan():
            scanned_on.append(threading.current_thread().name)
            scan()
        tr._scan_ended_tracks = recording_scan
        tr.intake_limit = 0     # application threads help draining all the time
        try:
            svkt.message("started", level=svkt.IMPORTANT)   # pinned in the last tier
            self.churn(tr, self.THREADS, asyncio_every=7)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and len(tr.ended_tracks) > 350 + self.SOFT:
                time.sleep(0.02)
        finally:
            tr.intake_limit = _core.INTAKE_LIMIT
        self.assertTrue(scanned_on)
        # Never on an application thread (the scan walks every retained record).
        self.assertEqual(set(scanned_on), {"svkt-server"})
        self.check(tr, self.roundtrip())

    def test_maintenance_drain_forgets_unreferenced_tracks(self):
        # Deterministic: the scan run by this thread (the same call the server
        # thread makes every stream interval), with the listener disabled.
        self.restart(enable_server=False)
        tr = _core.current_tracer()
        tr.ended_soft_max = self.SOFT
        svkt.message("started", level=svkt.IMPORTANT)
        for _ in range(3):
            self.churn(tr, self.THREADS // 3, asyncio_every=5)
            tr.drain()
            # A scan is scheduled, unless the server thread (it also runs with
            # the listener disabled) has already started it: then the tracks
            # get forgotten shortly.
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline and not (
                    len(tr.ended_tracks) <= 350 + self.SOFT or tr._scan_due):
                time.sleep(0.01)
            self.assertTrue(len(tr.ended_tracks) <= 350 + self.SOFT or tr._scan_due)
            tr.drain(maintain=True)
            self.assertFalse(tr._scan_due)
            # (The server thread may be running the very same scan right now.)
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline and len(tr.ended_tracks) > 350 + self.SOFT:
                time.sleep(0.01)
            self.assertLessEqual(len(tr.ended_tracks), 350 + self.SOFT)
        self.check(tr, self.roundtrip())


class EndedTrackScanLockHoldTests(TracerTestCase):
    """The ended-track reference scan holds the tier lock only briefly, also
    when most ended tracks are still referenced (thread-per-request with the
    default tiers). Before, it selected the tracks to forget in one pass over
    all ended tracks under the lock: 15-34 ms for 200k-375k ended tracks, once
    per 8192 track ends, blocking stats() / save() / streaming meanwhile."""
    init_options = {"enable_server": False}

    def fill(self, tr, n, unreferenced):
        base = 10 ** 9
        for i in range(n):
            tid = base + i
            tr.ended_tracks[tid] = (P.TRACK_THREAD, tid, 0, 1, "worker", 2)
            tr._ended_order.append(tid)
            tr._n_ended += 1
            if i >= unreferenced:
                tr.tiers[i % 3].append((P.REC_INSTANT, P.LEVEL_NORMAL, tid, tid, 10 + i, 0, (), (), 0))
        tr._ended_scan_at = 0
        tr._scan_due = True

    def test_scan_lock_holds_stay_short(self):
        n, unref = 120000, 4096
        holds = []
        lock = _core.current_tracer().lock

        def timed_run(fn, *args):
            def timed(*a):
                t0 = time.perf_counter()
                try:
                    return fn(*a)
                finally:
                    holds.append(time.perf_counter() - t0)
            return _core._TracerLock.run(lock, timed, *args)

        best = None
        old_interval = sys.getswitchinterval()
        sys.setswitchinterval(1.0)      # no GIL hand-over inside a measured hold
        try:
            for attempt in range(3):
                if attempt:
                    self.restart(**self.init_options)
                tr = _core.current_tracer()
                lock = tr.lock
                lock.run(self.fill, tr, n, unref)
                soft = tr.ended_soft_max
                tr.lock = TimedRunLock(timed_run, tr._repair_locked)
                del holds[:]
                t0 = time.perf_counter()
                tr._scan_ended_tracks()
                total = time.perf_counter() - t0
                tr.lock = lock
                # Only the unreferenced tracks were forgotten, the oldest first.
                self.assertEqual(len(tr.ended_tracks), n - unref)
                self.assertNotIn(10 ** 9, tr.ended_tracks)
                self.assertIn(10 ** 9 + unref, tr.ended_tracks)
                self.assertGreater(len(tr.ended_tracks), soft)
                # The end order was compacted to the remaining tracks.
                self.assertEqual(list(tr._ended_order), list(tr.ended_tracks))
                best = min(best or 1e9, max(holds) / total)
                if max(holds) < max(0.002, total / 20):
                    break
        finally:
            sys.setswitchinterval(old_interval)
        if PERF_GATES:
            self.assertLess(best, 1 / 20, "longest tier-lock hold vs whole scan")
        self.assertIsInstance(svkt.stats(), dict)


class TimedRunLock:
    """Stand-in tier lock for EndedTrackScanLockHoldTests: ``run`` timed."""

    def __init__(self, run, repair):
        self.run = run
        self.repair = repair


class ChromeConformanceTests(TracerTestCase):
    def test_message_name_truncated_to_80_utf8_bytes_and_origin_is_string(self):
        text = "é" * 100 + " tail"     # 2 bytes per char
        svkt.message(text)
        svkt.message("short")
        path = os.path.join(self.tmp, "msg.json")
        svkt.export_chrome_json(path)
        with open(path, encoding="utf-8") as f:
            doc = json.load(f)
        msgs = [e for e in doc["traceEvents"] if e.get("cat") == "message"]
        long = [e for e in msgs if e["args"]["text"] == text][0]
        self.assertEqual(long["name"], "é" * 40)
        self.assertLessEqual(len(long["name"].encode("utf-8")), 80)
        self.assertEqual([e for e in msgs if e["args"]["text"] == "short"][0]["name"], "short")
        labels = [e for e in doc["traceEvents"] if e.get("name") == "process_labels"][0]
        self.assertIsInstance(labels["args"]["svkt_origin_realtime_ns"], str)
        int(labels["args"]["svkt_origin_realtime_ns"])


@unittest.skipUnless(hasattr(os, "fork") and os.path.isdir("/proc/self/fd"), "fork + /proc")
class ForkTests(TracerTestCase):
    def test_child_closes_inherited_sockets_and_parent_keeps_serving(self):
        import warnings
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(udp.close)
        udp.bind(("127.0.0.1", 0))
        udp.settimeout(5)
        reg = os.path.join(self.tmp, "registry")
        self.restart(enable_discovery=True, discovery_multicast=True, registry_dir=reg,
                     discovery_group="127.0.0.1",
                     discovery_port=udp.getsockname()[1], discovery_interfaces=["127.0.0.1"])
        udp.recvfrom(4096)                      # the announcer socket exists
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(history_done))
        srv = _core.current_tracer().server
        deadline = time.monotonic() + 5
        while not srv._consumers and time.monotonic() < deadline:
            time.sleep(0.01)
        socks = [srv.listener, srv._consumers[0].sock, srv.announcer._sock]
        inodes = {os.fstat(s.fileno()).st_ino for s in socks}
        registry = srv.announcer.registry_path
        self.assertTrue(os.path.exists(registry))
        # set_system_info() entries are process state: the child keeps them (with a usable lock).
        from svkt import _sysinfo
        self.addCleanup(_sysinfo._reset_app_info)
        self.assertTrue(svkt.set_system_info("role", "parent"))

        r, w = os.pipe()
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)   # multi-threaded fork
            pid = os.fork()
        if pid == 0:   # child: report and leave without running any cleanup
            code = 1
            try:
                left = 0
                for fd in os.listdir("/proc/self/fd"):
                    try:
                        if os.fstat(int(fd)).st_ino in inodes:
                            left += 1
                    except OSError:
                        pass
                kept = int(dict(_sysinfo.entries()).get("role") == "parent"
                           and svkt.set_system_info("role", "child")
                           and dict(_sysinfo.entries()).get("role") == "child")
                reinit = svkt.init("svkt_child", port=0, bind_address="127.0.0.1",
                                   enable_discovery=False, install_atexit=False)
                child_port = svkt.port()
                svkt.shutdown()
                os.write(w, ("%d %d %d %d" % (left, reinit, child_port, kept)).encode())
                code = 0
            finally:
                os._exit(code)
        os.close(w)
        with os.fdopen(r, "rb") as f:
            left, reinit, child_port, kept = (int(x) for x in f.read().split())
        _, status = os.waitpid(pid, 0)
        self.assertEqual(status, 0)
        self.assertEqual(left, 0, "child kept the parent's sockets open")
        self.assertEqual(reinit, 1)
        self.assertNotEqual(child_port, 0)
        self.assertEqual(kept, 1, "child lost or could not change its SystemInfo entries")
        self.assertEqual(dict(_sysinfo.entries()).get("role"), "parent")
        self.assertTrue(os.path.exists(registry), "child removed the parent's registry file")
        # The parent's server still answers on its connection (selector intact).
        with svkt.zone("after_fork"):
            pass
        self.assertTrue(c.wait_for(lambda m: m.pongs and m.zones("after_fork"), ping_every=0.2))


@unittest.skipUnless(sys.platform.startswith("linux"), "POSIX registry permissions / interfaces")
class LinuxDiscoveryTests(TracerTestCase):
    def test_registry_dir_sticky_world_writable_and_symlink_safe(self):
        from svkt._discovery import Announcer
        reg = os.path.join(self.tmp, "registry")
        tr = _core.current_tracer()
        tr.cfg.registry_dir = reg
        a = Announcer(tr)
        a.interfaces = a._ifaces = []          # no datagrams from this test
        victim = os.path.join(self.tmp, "victim")
        with open(victim, "w") as f:
            f.write("precious")
        os.makedirs(reg)
        os.chmod(reg, 0o1777)
        for name in ("%016x.ann.tmp" % tr.instance_id, "%016x.tmp" % tr.instance_id):
            os.symlink(victim, os.path.join(reg, name))
        a.announce(1234, False)
        with open(victim) as f:
            self.assertEqual(f.read(), "precious")
        st = os.lstat(a.registry_path)
        self.assertTrue(os.path.isfile(a.registry_path) and not os.path.islink(a.registry_path))
        self.assertEqual(st.st_mode & 0o777, 0o644)
        a.close()
        # A directory the producer creates itself: world-writable + sticky.
        reg2 = os.path.join(self.tmp, "registry2")
        tr.cfg.registry_dir = reg2
        b = Announcer(tr)
        b.interfaces = b._ifaces = []
        b.announce(1234, False)
        self.assertEqual(os.stat(reg2).st_mode & 0o7777, 0o1777)
        b.close()

    def test_default_save_directory_private(self):
        from svkt import _save
        import tempfile
        d = _save.default_save_directory()
        self.assertEqual(os.path.basename(d), "svkt-%d" % os.geteuid())
        self.assertEqual(os.path.dirname(d), tempfile.gettempdir())
        # created 0700; group/other bits are removed from an existing directory
        mine = os.path.join(self.tmp, "svkt-mine")
        _save.prepare_save_directory(mine, True)
        self.assertEqual(os.stat(mine).st_mode & 0o777, 0o700)
        os.chmod(mine, 0o777)
        _save.prepare_save_directory(mine, True)
        self.assertEqual(os.stat(mine).st_mode & 0o777, 0o700)
        # a planted symbolic link is refused (never followed)
        target = os.path.join(self.tmp, "elsewhere")
        os.mkdir(target)
        link = os.path.join(self.tmp, "svkt-link")
        os.symlink(target, link)
        with self.assertRaises(OSError):
            _save.prepare_save_directory(link, True)
        # a configured directory is used as-is
        cfgd = os.path.join(self.tmp, "cfg", "saves")
        _save.prepare_save_directory(cfgd, False)
        self.assertTrue(os.path.isdir(cfgd))

    def test_interfaces_enumerated_not_resolved_from_hostname(self):
        from svkt._discovery import _linux_interfaces, _local_ipv4_addresses
        ifs = _linux_interfaces()
        self.assertIsNotNone(ifs)
        self.assertIn("127.0.0.1", ifs)
        addrs = _local_ipv4_addresses()
        self.assertTrue(set(ifs) <= set(addrs))


if __name__ == "__main__":
    unittest.main()

"""Live streaming over TCP, decoded by the reference consumer in svkt_decoder."""

import socket
import struct
import sys
import threading
import time
import unittest

import svkt
from svkt import _clock, _server, _sysinfo
from svkt import _proto as P
from helpers import TracerTestCase
from svkt_decoder import Consumer


def history_done(m):
    return m.history_end_index is not None


class StreamTests(TracerTestCase):
    def connect(self, **kw):
        c = Consumer(svkt.port(), **kw)
        self.addCleanup(c.close)
        return c

    def test_handshake_hello_clock_history_order(self):
        with svkt.zone("before_connect", level=svkt.IMPORTANT, k=1):
            pass
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        self.assertEqual(c.header, (b"SVKT", 1, 0))
        types = [m["type"] for m in c.model.messages]
        self.assertEqual(types[0], "Hello")
        self.assertEqual(types[1], "SystemInfo")
        self.assertEqual(types[2], "ClockSync")
        hb = types.index("HistoryBegin")
        self.assertTrue(all(t == "ClockSync" for t in types[2:hb]))
        self.assertEqual(c.model.history_begin, 0)
        h = c.model.hello
        tr = svkt._core.current_tracer()
        self.assertEqual(h["protocol_version"], 1)
        self.assertEqual(h["ns_per_tick"], 1.0)
        self.assertEqual(h["pid"], tr.pid)
        self.assertEqual(h["instance_id"], tr.instance_id)
        self.assertNotEqual(h["instance_id"], 0)
        self.assertEqual(h["process_name"], "svkt_test")
        self.assertTrue(h["client_library"].startswith("svkt-python "))
        self.assertEqual(h["clock_domain_id"], tr.clock_domain_id)
        caps = h["capabilities"]
        for bit in (P.CAP_PING_PONG, P.CAP_OPEN_ZONES, P.CAP_SET_STREAM_LEVEL, P.CAP_SAVE_REQUEST):
            self.assertTrue(caps & bit)
        # clock samples are sorted and ticks + MONO_OFFSET == monotonic_ns
        # (ns_per_tick 1; the offset is 0 except on Windows with Python < 3.10)
        ticks = [s[0] for s in c.model.clock]
        self.assertEqual(ticks, sorted(ticks))
        for t, mono, real in c.model.clock:
            self.assertEqual(t + _clock.MONO_OFFSET, mono)
            self.assertGreater(real, 1_500_000_000 * 10**9)
        z = c.model.zones("before_connect")
        self.assertEqual(len(z), 1)
        self.assertEqual(z[0]["args_d"], {"k": 1})
        self.assertEqual(c.model.track_name(z[0]["track"]), threading.current_thread().name)
        self.assertEqual(c.model.tracks[z[0]["track"]]["os_thread_id"], threading.get_native_id())
        self.assertEqual(c.model.undefined, [])
        # history reports coverage of the current thread's tier 0
        self.assertTrue(any(cv["source_track"] == z[0]["track"] and cv["tier"] == 0
                            for cv in c.model.coverage))

    def test_system_info_right_after_hello_on_every_connect(self):
        # PROTOCOL 3.1 / 4: SystemInfo follows Hello on each connection (revision 3).
        for _ in range(2):
            c = self.connect()
            self.assertTrue(c.wait_for(history_done))
            self.assertEqual([m["type"] for m in c.model.messages[:2]], ["Hello", "SystemInfo"])
            self.assertGreaterEqual(c.model.hello["minor_revision"], 3)
            info = c.model.system_info
            keys = [k for k, _v in c.model.messages[1]["entries"]]
            self.assertEqual(len(keys), len(set(keys)), "no repeated keys")
            self.assertTrue(set(keys) <= {"os", "arch", "cpu", "logical_cpus", "ram_bytes",
                                          "page_size"}, keys)
            self.assertTrue(info["os"])
            self.assertTrue(info["arch"])
            self.assertNotEqual(info["arch"].lower(), "amd64")   # normalised spelling
            for k in ("logical_cpus", "ram_bytes", "page_size"):
                self.assertRegex(info[k], r"^[1-9][0-9]*$", k)   # decimal, > 0
            if sys.platform == "win32":
                self.assertRegex(info["os"], r"^Windows .+ \(\d+\.\d+\.\d+\)$")
            elif sys.platform.startswith("linux"):
                self.assertRegex(info["os"], r"Linux ")
            if "cpu" in info:
                self.assertEqual(info["cpu"], info["cpu"].strip())
            c.bye()
            self.assertTrue(c.wait_closed())   # the producer closed it: free for the next one
            c.close()

    def test_set_system_info_before_init_and_resent_live(self):
        # PROTOCOL 4: entries set before init() are in the first SystemInfo; a change while
        # a consumer is connected resends the complete SystemInfo, which replaces the earlier one.
        self.addCleanup(_sysinfo._reset_app_info)
        svkt.shutdown()
        self.assertTrue(svkt.set_system_info("config", "line 3"))   # not initialised
        self.start()
        machine = list(_sysinfo.system_info())

        def infos(m):
            return [x["entries"] for x in m.messages if x["type"] == "SystemInfo"]
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        self.assertEqual(c.model.messages[1]["type"], "SystemInfo")
        self.assertEqual(infos(c.model), [machine + [("config", "line 3")]])

        self.assertTrue(svkt.set_system_info("version", "1.2"))
        self.assertTrue(c.wait_for(lambda m: len(infos(m)) >= 2, ping_every=0.5))
        self.assertEqual(infos(c.model)[1], machine + [("config", "line 3"), ("version", "1.2")])
        self.assertEqual(c.model.system_info["version"], "1.2")
        # The same value again is no change: nothing is resent.
        self.assertTrue(svkt.set_system_info("version", "1.2"))
        with svkt.zone("marker"):
            pass
        self.assertTrue(c.wait_for(lambda m: m.zones("marker"), ping_every=0.5))
        self.assertEqual(len(infos(c.model)), 2)

        self.assertTrue(svkt.set_system_info("version", ""))
        self.assertTrue(c.wait_for(lambda m: len(infos(m)) >= 3, ping_every=0.5))
        self.assertEqual(infos(c.model)[2], machine + [("config", "line 3")])
        self.assertNotIn("version", c.model.system_info)
        self.assertEqual(c.model.undefined, [])
        # A new connection gets the current entries right after Hello.
        c.bye()
        self.assertTrue(c.wait_closed())
        c.close()
        c2 = self.connect()
        self.assertTrue(c2.wait_for(history_done))
        self.assertEqual(infos(c2.model), [machine + [("config", "line 3")]])

    def test_clock_sync_cadence_follows_tick_identity(self):
        # PROTOCOL 2.2: a sample per second while ticks are the monotonic clock
        # (consumers need not wait); one per 100 ms when they are not (Windows,
        # Python 3.8 / 3.9: ticks + MONO_OFFSET == monotonic_ns), so a live
        # consumer holds events back at most about 100 ms.
        real = _clock.MONO_OFFSET
        self.addCleanup(setattr, _clock, "MONO_OFFSET", real)
        if sys.platform == "win32" and sys.version_info < (3, 10):
            self.assertNotEqual(real, 0)
        self.assertEqual(_clock.ClockLog().interval_ns, 1_000_000_000 if real == 0 else 100_000_000)
        for offset in (0, real or 358_775_259_540_200):
            _clock.MONO_OFFSET = offset
            self.restart()
            self.assertEqual(svkt._core.current_tracer().clock.interval_ns,
                             1_000_000_000 if offset == 0 else 100_000_000)
            c = self.connect()
            self.assertTrue(c.wait_for(history_done))
            n0 = len(c.model.clock)
            c.wait_for(lambda m: False, timeout=1.2, ping_every=0.3)
            live = len(c.model.clock) - n0
            if offset == 0:
                self.assertLessEqual(live, 3, "identity ticks: one sample per second")
            else:
                self.assertGreaterEqual(live, 5, "non-identity ticks: one sample per 100 ms")
            self.assertTrue(all(mono - ticks == offset for ticks, mono, _r in c.model.clock))
            c.close()

    def test_live_events_and_clock_sync(self):
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        n_clock = len(c.model.clock)
        fid = svkt.new_flow_id()
        with svkt.zone("live", n=3) as z:
            z.flow_begin(fid)
            svkt.instant("inst", level=svkt.IMPORTANT, a="b")
            svkt.plot("queue", 7)
            svkt.message("hello world")
            svkt.frame("camera0")
            svkt.flow_step(fid, name="hop")

        def other():
            svkt.set_thread_name("worker-x")
            with svkt.zone("consume") as z2:
                z2.flow_end(fid)
        th = threading.Thread(target=other)
        th.start()
        th.join()
        self.assertTrue(c.wait_for(lambda m: m.zones("consume") and len(m.clock) > n_clock + 1,
                                   timeout=5, ping_every=0.5))
        m = c.model
        live = m.zones("live")[0]
        self.assertGreaterEqual(m.records.index(live), m.history_end_index)
        self.assertEqual(live["args_d"], {"n": 3})
        self.assertEqual(live["flows"], [(P.FLOW_BEGIN, fid)])
        inst = m.of_kind("Instant")[0]
        self.assertEqual((inst["name"], inst["level"], inst["args_d"]), ("inst", 2, {"a": "b"}))
        cnt = m.of_kind("Counter")[0]
        self.assertEqual((cnt["name"], cnt["value"]), ("queue", 7.0))
        self.assertEqual(m.of_kind("Message")[0]["text"], "hello world")
        self.assertEqual(m.of_kind("Frame")[0]["name"], "camera0")
        fl = m.of_kind("Flow")[0]
        self.assertEqual((fl["phase"], fl["flow_id"], fl["depth"], fl["name"]),
                         (P.FLOW_STEP, fid, live["depth"], "hop"))
        self.assertTrue(live["t_begin"] <= fl["t"] <= live["t_end"])
        consume = m.zones("consume")[0]
        self.assertEqual(consume["flows"], [(P.FLOW_END, fid)])
        self.assertNotEqual(consume["track"], live["track"])
        self.assertEqual(m.track_name(consume["track"]), "worker-x")
        # the worker thread exited -> TrackEnd
        self.assertTrue(c.wait_for(lambda mm: consume["track"] in mm.track_ends, timeout=3,
                                   ping_every=0.5))
        self.assertEqual(m.undefined, [])

    def test_history_and_live_partition_exactly(self):
        stop = threading.Event()
        count = [0]

        def producer():
            i = 0
            while not stop.is_set():
                with svkt.zone("p", i=i):
                    pass
                i += 1
                if i % 50 == 0:
                    time.sleep(0.0005)
            count[0] = i
        th = threading.Thread(target=producer)
        th.start()
        time.sleep(0.05)
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        time.sleep(0.1)
        stop.set()
        th.join()
        n = count[0]
        self.assertTrue(c.wait_for(lambda m: len(m.zones("p")) >= n, timeout=10, ping_every=0.5))
        seq = sorted(z["args_d"]["i"] for z in c.model.zones("p"))
        self.assertEqual(seq, list(range(n)), "every record exactly once")
        self.assertEqual(c.model.dropped, [])

    def test_ping_pong(self):
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        before = time.perf_counter_ns()
        c.ping(token=0xDEADBEEF, consumer_ns=12345)
        self.assertTrue(c.wait_for(lambda m: m.pongs))
        after = time.perf_counter_ns()
        p = c.model.pongs[0]
        self.assertEqual((p["token"], p["consumer_ns"]), (0xDEADBEEF, 12345))
        self.assertTrue(before <= p["ticks"] <= after)
        self.assertEqual(p["ticks"] + _clock.MONO_OFFSET, p["monotonic_ns"])

    def test_open_zones(self):
        entered = threading.Event()
        release = threading.Event()

        def hold():
            with svkt.zone("outer_loop", level=svkt.IMPORTANT):
                with svkt.zone("stuck"):
                    entered.set()
                    release.wait(10)
        th = threading.Thread(target=hold)
        th.start()
        self.assertTrue(entered.wait(5))
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        # open zones are part of the history...
        sets = c.model.open_sets
        self.assertEqual(len(sets), 1)
        track, opens = next(iter(sets.items()))
        self.assertEqual([(o["name"], o["depth"]) for o in opens], [("outer_loop", 0), ("stuck", 1)])
        release.set()
        th.join()
        self.assertTrue(c.wait_for(lambda m: m.zones("outer_loop"), ping_every=0.5))
        zs = {z["name"]: z for z in c.model.zones()}
        # ...and superseded by Zone records with the same (track, depth, t_begin)
        for o in opens:
            z = zs[o["name"]]
            self.assertEqual((z["track"], z["depth"], z["t_begin"]), (track, o["depth"], o["t_begin"]))

    def test_open_zones_live_update(self):
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        entered = threading.Event()
        release = threading.Event()

        def hold():
            with svkt.zone("long_running"):
                entered.set()
                release.wait(10)
        th = threading.Thread(target=hold)
        th.start()
        self.assertTrue(entered.wait(5))
        try:
            self.assertTrue(c.wait_for(
                lambda m: any(o["name"] == "long_running" for s in m.open_sets.values() for o in s),
                timeout=3, ping_every=0.5))
        finally:
            release.set()
            th.join()
        # Once the zone ended the producer sends an empty set for the track (PROTOCOL 5.1), so a consumer
        # stops showing it as running even without relying on the Zone record.
        self.assertTrue(c.wait_for(
            lambda m: not any(o["name"] == "long_running" for s in m.open_sets.values() for o in s),
            timeout=3, ping_every=0.5))

    def test_set_stream_level(self):
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        c.set_stream_level(svkt.IMPORTANT)
        time.sleep(0.1)   # let the producer process it
        with svkt.zone("filtered", level=svkt.NORMAL):
            pass
        with svkt.zone("passes", level=svkt.CRITICAL):
            pass
        self.assertTrue(c.wait_for(lambda m: m.zones("passes")))
        self.assertEqual(c.model.zones("filtered"), [])
        # never changes what is recorded
        m = self.roundtrip()
        self.assertEqual(len(m.zones("filtered")), 1)

    def test_set_stream_level_above_critical_means_critical(self):
        # PROTOCOL 6 (as the C++ client): a level above 3 is treated as 3. Before
        # the fix it filtered every record, warnings and open zones included.
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        entered = threading.Event()
        release = threading.Event()

        def hold():
            with svkt.zone("open critical", level=svkt.CRITICAL):
                entered.set()
                release.wait(10)
        c.set_stream_level(200)
        time.sleep(0.1)   # let the producer process it
        th = threading.Thread(target=hold)
        th.start()
        try:
            self.assertTrue(entered.wait(5))
            with svkt.zone("filtered", level=svkt.IMPORTANT):
                pass
            with svkt.zone("passes", level=svkt.CRITICAL):
                pass
            svkt.warn("warning passes")
            self.assertTrue(c.wait_for(
                lambda m: m.zones("passes") and m.of_kind("Instant") and any(
                    o["name"] == "open critical" for s in m.open_sets.values() for o in s),
                ping_every=0.5))
        finally:
            release.set()
            th.join()
        self.assertEqual(c.model.zones("filtered"), [])
        self.assertEqual([r["name"] for r in c.model.of_kind("Instant")], ["warning passes"])

    def test_severity_in_history_and_live(self):
        """Severity reaches the consumer in history and live data; the stream
        level filters by level only (a warning with a low explicit level is
        filtered, the CRITICAL default passes)."""
        svkt.error("hist error", code=5)
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        self.assertEqual(c.model.hello["minor_revision"], P.MINOR_REVISION)
        c.set_stream_level(svkt.IMPORTANT)
        time.sleep(0.1)   # let the producer process it
        svkt.warn("live filtered", level=svkt.NORMAL)
        svkt.instant("live info", level=svkt.CRITICAL)
        svkt.warn("live warn")
        svkt.error_message("live error text")
        self.assertTrue(c.wait_for(lambda m: m.of_kind("Message"), ping_every=0.5))
        m = c.model
        inst = {r["name"]: r for r in m.of_kind("Instant")}
        self.assertEqual({n: r["severity"] for n, r in inst.items()},
                         {"hist error": "error", "live info": "info", "live warn": "warning"})
        self.assertLess(m.records.index(inst["hist error"]), m.history_end_index)
        self.assertEqual(inst["hist error"]["args_d"], {"code": 5})
        msg = m.of_kind("Message")[0]
        self.assertEqual((msg["text"], msg["severity"], msg["level"]),
                         ("live error text", "error", svkt.CRITICAL))
        self.assertEqual(m.undefined, [])

    def test_busy_when_every_slot_is_taken(self):
        # Default max_consumers (4): four consumers are served, a fifth gets Busy.
        self.assertEqual(svkt._core.current_tracer().cfg.max_consumers, 4)
        cs = []
        for _ in range(4):
            c = self.connect()
            self.assertTrue(c.wait_for(history_done))
            self.assertEqual(c.model.errors, [])
            c.ping()
            cs.append(c)
        self.assertTrue(svkt.stats()["client_connected"])
        c5 = self.connect()
        self.assertTrue(c5.wait_for(lambda m: m.errors))
        self.assertEqual(c5.header, (b"SVKT", 1, 0))
        self.assertEqual(c5.model.errors[0]["code"], P.ERR_BUSY)
        self.assertTrue(c5.wait_closed())
        # every consumer still served
        with svkt.zone("still_live"):
            pass
        for c in cs:
            self.assertTrue(c.wait_for(lambda m: m.zones("still_live")))
            self.assertFalse(c.closed)
        # a freed slot is available again
        cs[0].bye()
        self.assertTrue(cs[0].wait_closed())
        c6 = self.connect()
        self.assertTrue(c6.wait_for(history_done))
        self.assertEqual(c6.model.errors, [])

    def test_busy_second_consumer(self):
        self.restart(max_consumers=1)
        c1 = self.connect()
        self.assertTrue(c1.wait_for(history_done))
        c1.ping()
        c2 = self.connect()
        self.assertTrue(c2.wait_for(lambda m: m.errors))
        self.assertEqual(c2.header, (b"SVKT", 1, 0))
        self.assertEqual(c2.model.errors[0]["code"], P.ERR_BUSY)
        self.assertTrue(c2.wait_closed())
        # first consumer still served
        with svkt.zone("still_live"):
            pass
        self.assertTrue(c1.wait_for(lambda m: m.zones("still_live")))

    def test_silent_consumer_replaced(self):
        self.restart(consumer_stale_s=0.3, max_consumers=1)
        c1 = self.connect()
        self.assertTrue(c1.wait_for(history_done))
        time.sleep(0.6)  # c1 stays silent
        c2 = self.connect()
        self.assertTrue(c2.wait_for(history_done))
        self.assertEqual(c2.model.errors, [])
        self.assertTrue(c1.wait_closed())

    def test_silent_consumer_replaced_when_every_slot_is_taken(self):
        # The newcomer replaces the consumer silent the longest, and only one
        # silent longer than consumer_stale_s.
        self.restart(consumer_stale_s=1.0, max_consumers=3)
        silent = self.connect()
        self.assertTrue(silent.wait_for(history_done))
        time.sleep(0.3)
        less_silent = self.connect()
        self.assertTrue(less_silent.wait_for(history_done))
        alive = self.connect()
        self.assertTrue(alive.wait_for(history_done))

        def keep_alive(seconds, cs):
            end = time.monotonic() + seconds
            while time.monotonic() < end:
                for c in cs:
                    c.ping()
                    c.pump(0.02)

        keep_alive(1.5, [alive])      # both others silent > 1 s now
        new1 = self.connect()
        self.assertTrue(new1.wait_for(history_done))
        self.assertEqual(new1.model.errors, [])
        self.assertTrue(silent.wait_closed())
        self.assertFalse(less_silent.closed)
        new2 = self.connect()          # replaces the other silent one
        self.assertTrue(new2.wait_for(history_done))
        self.assertEqual(new2.model.errors, [])
        self.assertTrue(less_silent.wait_closed())
        keep_alive(0.1, [alive, new1, new2])
        late = self.connect()          # nobody is stale: Busy
        self.assertTrue(late.wait_for(lambda m: m.errors))
        self.assertEqual(late.model.errors[0]["code"], P.ERR_BUSY)
        for c in (alive, new1, new2):
            c.ping()
            self.assertTrue(c.wait_for(lambda m: m.pongs))
            self.assertFalse(c.closed)

    def test_long_handshake_does_not_make_pinging_consumers_look_silent(self):
        # PROTOCOL 3's replace rule measures silence from the last read of the
        # socket. A handshake snapshot longer than consumer_stale_s leaves the
        # other consumers' Pings unread meanwhile; a newcomer whose stream
        # header is handled before those reads in the next pass must not
        # replace a consumer that never stopped pinging (the C++ server's
        # defect of 2026-11-29). The selector's events are reversed, newest
        # connection first, an order epoll can return them in.
        self.restart(consumer_stale_s=0.5, max_consumers=2)
        tr = svkt._core.current_tracer()
        pinging = self.connect()
        self.assertTrue(pinging.wait_for(history_done))
        sel = tr.server._sel
        real_select = sel.select
        sel.select = lambda timeout=None: list(reversed(real_select(timeout)))
        self.addCleanup(lambda: setattr(sel, "select", real_select))
        newcomer = self.connect(send_header=False)   # pending, no stream header yet
        time.sleep(0.2)                               # accepted (a slot is free)
        real_snapshot = tr.snapshot
        slow = threading.Event()

        def slow_snapshot(*a, **kw):
            slow.set()
            time.sleep(1.2)                           # > consumer_stale_s
            return real_snapshot(*a, **kw)

        tr.snapshot = slow_snapshot
        self.addCleanup(lambda: setattr(tr, "snapshot", real_snapshot))
        second = self.connect()                       # takes the second slot; its handshake is slow
        self.assertTrue(slow.wait(5))
        tr.snapshot = real_snapshot
        end = time.monotonic() + 0.9                  # both consumers keep pinging, unread
        while time.monotonic() < end:
            pinging.ping()
            second.ping()
            time.sleep(0.05)
        newcomer.sock.sendall(b"SVKT" + struct.pack("<HH", P.VERSION, 1))
        self.assertTrue(second.wait_for(history_done))
        self.assertTrue(newcomer.wait_for(lambda m: m.errors))
        self.assertEqual(newcomer.model.errors[0]["code"], P.ERR_BUSY)
        for c in (pinging, second):
            c.ping(token=7)
            self.assertTrue(c.wait_for(lambda m: any(p["token"] == 7 for p in m.pongs)))
            self.assertFalse(c.closed)

    def test_max_consumers_is_clamped(self):
        self.assertEqual(svkt.Config(max_consumers=0).max_consumers, 1)
        self.assertEqual(svkt.Config(max_consumers=-5).max_consumers, 1)
        self.assertEqual(svkt.Config(max_consumers=1000).max_consumers, 64)
        self.assertEqual(svkt.Config(max_consumers="3").max_consumers, 3)
        self.assertEqual(svkt.Config().max_consumers, 4)
        with self.assertRaises(ValueError):
            svkt.Config(max_consumers="many")

    def pump_all(self, consumers, pred, timeout=20.0):
        """Reads from every consumer (pinging them) until pred() holds."""
        deadline = time.monotonic() + timeout
        next_ping = 0.0
        while time.monotonic() < deadline:
            if pred():
                return True
            if time.monotonic() >= next_ping:
                for c in consumers:
                    try:
                        c.ping()
                    except OSError:
                        pass
                next_ping = time.monotonic() + 0.5
            for c in consumers:
                c.pump(0.01)
        return pred()

    @staticmethod
    def split_zones(m, name):
        """(arg i of the history zones ``name``, of the live ones), in stream order."""
        hist, live = [], []
        end = m.history_end_index
        for idx, r in enumerate(m.records):
            if r["kind"] == "Zone" and r["name"] == name:
                (hist if idx < end else live).append(r["args_d"]["i"])
        return hist, live

    def test_several_consumers_receive_history_and_the_same_live_records(self):
        with svkt.zone("before", level=svkt.IMPORTANT, i=-1):
            pass
        cs = [self.connect() for _ in range(3)]
        for c in cs:
            self.assertTrue(c.wait_for(history_done))
        n = 500
        for i in range(n):
            with svkt.zone("live", i=i):
                pass
        self.assertTrue(self.pump_all(cs, lambda: all(len(c.model.zones("live")) >= n for c in cs)))
        for c in cs:
            m = c.model
            hist, _live = self.split_zones(m, "before")
            self.assertEqual(hist, [-1])
            hist, live = self.split_zones(m, "live")
            self.assertEqual(hist, [])
            self.assertEqual(live, list(range(n)))
            self.assertEqual(m.dropped, [])
            self.assertEqual(m.errors, [])
            self.assertEqual(m.undefined, [])
        st = svkt.stats()
        self.assertEqual(st["events_dropped_stream"], 0)
        self.assertGreaterEqual(st["events_streamed"], 3 * (n + 1))

    def test_consumer_joining_while_another_streams_gets_every_record_once(self):
        first = self.connect()
        self.assertTrue(first.wait_for(history_done))
        n = 20000
        half = threading.Event()

        def record():
            for i in range(n):
                with svkt.zone("flow", i=i):
                    pass
                if i % 200 == 199:
                    if i >= n // 2:
                        half.set()
                    time.sleep(0.002)
        th = threading.Thread(target=record)
        th.start()
        self.addCleanup(th.join)
        while not half.is_set():
            first.pump(0.01)
        second = self.connect()
        both = [first, second]
        self.assertTrue(self.pump_all(both, lambda: second.model.history_end_index is not None))
        th.join()
        self.assertTrue(self.pump_all(
            both, lambda: all(len(c.model.zones("flow")) >= n for c in both)))
        hist, live = self.split_zones(first.model, "flow")
        self.assertEqual(hist, [])
        self.assertEqual(live, list(range(n)), "first consumer: every record once, in order")
        hist, live = self.split_zones(second.model, "flow")
        self.assertGreater(len(hist), 0)
        self.assertGreater(len(live), 0)
        # history + live partition the records: a prefix, then the rest
        self.assertEqual(sorted(hist), list(range(len(hist))))
        self.assertEqual(live, list(range(len(hist), n)))
        for c in both:
            self.assertEqual(c.model.dropped, [])
            self.assertEqual(c.model.errors, [])
            self.assertEqual(c.model.undefined, [])
        self.assertEqual(svkt.stats()["events_dropped_stream"], 0)

    def test_slow_consumer_does_not_cost_the_others_records(self):
        old = _server.OUT_HIGH_WATER
        _server.OUT_HIGH_WATER = 256 << 10
        self.addCleanup(setattr, _server, "OUT_HIGH_WATER", old)
        self.restart(max_live_records=5000)
        fast = self.connect()
        slow = self.connect(rcvbuf=4096)
        for c in (fast, slow):
            self.assertTrue(c.wait_for(history_done))
        # ~10 MB at <= ~10k records/s: far more than the slow consumer's socket
        # buffers + OUT_HIGH_WATER + live queue hold; the fast one keeps up.
        n = 30000
        pad = "x" * 300
        done = threading.Event()

        def record():
            for i in range(n):
                with svkt.zone("bulk", i=i, pad=pad):
                    pass
                if i % 100 == 99:
                    time.sleep(0.01)
            done.set()
        th = threading.Thread(target=record)
        th.start()
        self.addCleanup(th.join)
        # The slow consumer pings (it is kept) but reads nothing meanwhile.
        next_ping = 0.0
        deadline = time.monotonic() + 60
        while not (done.is_set() and len(fast.model.zones("bulk")) >= n) \
                and time.monotonic() < deadline:
            if time.monotonic() >= next_ping:
                fast.ping()
                slow.ping()
                next_ping = time.monotonic() + 0.5
            fast.pump(0.01)
        th.join()
        lost_in_between = svkt.stats()["events_dropped_stream"]
        self.assertGreater(lost_in_between, 0, "the slow consumer was never backpressured")
        _hist, live = self.split_zones(fast.model, "bulk")
        self.assertEqual(live, list(range(n)), "fast consumer: every record once, in order")
        self.assertEqual(fast.model.dropped, [])
        self.assertFalse(slow.closed)
        # Once it reads again, the slow consumer gets the rest and the loss as Dropped.
        self.assertTrue(slow.wait_for(
            lambda m: len(m.zones("bulk")) + sum(d["count"] for d in m.dropped) >= n,
            timeout=30, ping_every=0.5))
        got = len(slow.model.zones("bulk"))
        lost = sum(d["count"] for d in slow.model.dropped)
        self.assertGreater(lost, 0)
        self.assertEqual(got + lost, n)
        self.assertEqual(svkt.stats()["events_dropped_stream"], lost)
        self.assertEqual(fast.model.dropped, [])
        self.assertEqual(slow.model.undefined, [])

    def test_heartbeat_timeout(self):
        self.restart(heartbeat_timeout_s=0.8)
        silent = self.connect()
        self.assertTrue(silent.wait_for(history_done))
        t0 = time.monotonic()
        self.assertTrue(silent.wait_closed(timeout=5))
        self.assertGreater(time.monotonic() - t0, 0.5)
        # a pinging consumer is kept
        alive = self.connect()
        self.assertTrue(alive.wait_for(history_done))
        alive.wait_for(lambda m: False, timeout=2.0, ping_every=0.2)
        self.assertFalse(alive.closed)
        with svkt.zone("after_heartbeats"):
            pass
        self.assertTrue(alive.wait_for(lambda m: m.zones("after_heartbeats"), ping_every=0.2))

    def test_version_mismatch(self):
        c = self.connect(version=2)
        self.assertTrue(c.wait_for(lambda m: m.errors))
        self.assertEqual(c.model.errors[0]["code"], P.ERR_VERSION_MISMATCH)
        self.assertTrue(c.wait_closed())

    def test_malformed_input(self):
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        c.sock.sendall(struct.pack("<I", 0) + b"\x81")   # size 0 is invalid
        self.assertTrue(c.wait_for(lambda m: m.errors))
        self.assertEqual(c.model.errors[0]["code"], P.ERR_PROTOCOL)
        self.assertTrue(c.wait_closed())
        # garbage header
        raw = socket.create_connection(("127.0.0.1", svkt.port()), timeout=5)
        self.addCleanup(raw.close)
        raw.sendall(b"GET / HTTP/1.1\r\n\r\n")
        raw.settimeout(5)
        data = b""
        while True:
            chunk = raw.recv(4096)
            if not chunk:
                break
            data += chunk
        self.assertTrue(data.startswith(b"SVKT"))
        # unknown message types are skipped, and so are known messages that are
        # too short (PROTOCOL 3.2, as the C++ client): the connection stays.
        # Before the fix a short one was answered with Error{Protocol} and closed.
        c2 = self.connect()
        self.assertTrue(c2.wait_for(history_done))
        c2.send(0x99, b"whatever")
        c2.ping(token=5)
        self.assertTrue(c2.wait_for(lambda m: m.pongs))
        c2.send(P.MSG_PING, b"\x01\x02")                            # short Ping
        c2.send(P.MSG_SAVE_REQUEST, struct.pack("<IB", 7, 0))       # no tag length
        c2.send(P.MSG_SAVE_REQUEST, struct.pack("<IBH", 8, 0, 10) + b"ab")   # tag cut short
        c2.send(P.MSG_SET_STREAM_LEVEL, b"")                        # no level
        c2.ping(token=6)
        self.assertTrue(c2.wait_for(lambda m: any(p["token"] == 6 for p in m.pongs)))
        time.sleep(0.1)     # a Response to a SaveRequest would have been routed by now
        c2.ping(token=7)
        self.assertTrue(c2.wait_for(lambda m: any(p["token"] == 7 for p in m.pongs)))
        self.assertEqual(c2.model.errors, [])
        self.assertEqual(c2.model.responses, [], "the short SaveRequests were ignored")
        self.assertFalse(c2.closed)
        with svkt.zone("after short messages"):   # the stream level is unchanged
            pass
        self.assertTrue(c2.wait_for(lambda m: m.zones("after short messages"), ping_every=0.5))
        # the server survives and accepts a new consumer
        c3 = self.connect()
        self.assertTrue(c3.wait_for(history_done))

    def test_random_garbage_does_not_kill_server(self):
        import random
        rnd = random.Random(1234)
        for _ in range(20):
            s = socket.create_connection(("127.0.0.1", svkt.port()), timeout=5)
            payload = b"SVKT\x01\x00\x01\x00" + bytes(rnd.getrandbits(8) for _ in range(rnd.randint(0, 300)))
            try:
                s.sendall(payload)
            except OSError:
                pass
            s.close()
        c = self.connect()
        self.assertTrue(c.wait_for(history_done, timeout=10))

    def test_bye_frees_the_slot(self):
        c1 = self.connect()
        self.assertTrue(c1.wait_for(history_done))
        c1.bye()
        self.assertTrue(c1.wait_closed())
        c2 = self.connect()
        self.assertTrue(c2.wait_for(history_done))
        self.assertEqual(c2.model.errors, [])

    def test_goodbye_on_shutdown(self):
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        with svkt.zone("last_words"):
            pass
        svkt.shutdown()
        self.assertTrue(c.wait_for(lambda m: m.goodbye))
        self.assertEqual(len(c.model.zones("last_words")), 1)

    def test_slow_consumer_gets_dropped_report(self):
        self.restart(max_live_records=20, stream_interval_ms=50)
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))
        total = 5000
        for i in range(total):
            with svkt.zone("burst", i=i):
                pass
        self.assertTrue(c.wait_for(
            lambda m: len(m.zones("burst")) + sum(d["count"] for d in m.dropped) >= total,
            timeout=10, ping_every=0.5))
        got = len(c.model.zones("burst"))
        lost = sum(d["count"] for d in c.model.dropped)
        self.assertGreater(lost, 0)
        self.assertEqual(got + lost, total)
        d = c.model.dropped[0]
        self.assertIn(d["source_track"], c.model.tracks)
        self.assertTrue(0 < d["t_from"] <= d["t_to"])
        self.assertEqual(svkt.stats()["events_dropped_stream"], lost)

    def test_port_probing(self):
        blocker = socket.socket()
        self.addCleanup(blocker.close)
        blocker.bind(("127.0.0.1", 0))
        blocker.listen(1)
        base = blocker.getsockname()[1]
        self.restart(port=base, port_range=4)
        p = svkt.port()
        self.assertNotEqual(p, base)
        self.assertTrue(base < p < base + 4)
        c = self.connect()
        self.assertTrue(c.wait_for(history_done))

    def test_server_disabled(self):
        self.restart(enable_server=False)
        self.assertEqual(svkt.port(), 0)
        with svkt.zone("offline"):
            pass
        self.assertEqual(len(self.roundtrip().zones("offline")), 1)


if __name__ == "__main__":
    unittest.main()

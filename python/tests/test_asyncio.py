"""asyncio tasks as fiber tracks (DESIGN 5, PROTOCOL 5.5)."""

import asyncio
import threading
import unittest

import svkt
from svkt import _core
from svkt import _proto as P
from helpers import TracerTestCase
from svkt_decoder import Consumer


@svkt.traced
async def child(i):
    with svkt.zone("child_zone", i=i):
        await asyncio.sleep(0.01)
        with svkt.zone("child_inner"):
            await asyncio.sleep(0)
    return i * 2


@svkt.traced("parent task")
async def parent():
    with svkt.zone("parent_zone"):
        results = await asyncio.gather(*(asyncio.ensure_future(child(i)) for i in range(3)))
    async with svkt.zone("async_with"):
        await asyncio.sleep(0)
    return results


@svkt.traced
async def failing():
    await asyncio.sleep(0)
    raise ValueError("boom")


@svkt.traced
def sync_traced(x):
    return x + 1


def open_name(tr, entry):
    """Name of an open-zone stack entry (level, depth, loc, name, t_begin)."""
    return entry[3] if entry[3] is not None else tr.loc_name(entry[2])


class AsyncioTests(TracerTestCase):
    def test_tasks_get_own_fibers(self):
        with svkt.zone("main_outer"):
            self.assertEqual(asyncio.run(parent()), [0, 2, 4])
        m = self.roundtrip()
        main_track = m.zones("main_outer")[0]["track"]
        self.assertEqual(m.tracks[main_track]["track_kind"], P.TRACK_THREAD)

        p = m.zones("parent task")[0]
        pz = m.zones("parent_zone")[0]
        aw = m.zones("async_with")[0]
        fiber = p["track"]
        self.assertNotEqual(fiber, main_track)
        self.assertEqual(m.tracks[fiber]["track_kind"], P.TRACK_FIBER)
        self.assertEqual((p["depth"], pz["depth"], aw["depth"]), (0, 1, 1))
        self.assertEqual({pz["track"], aw["track"]}, {fiber})
        self.assertIn("parent", m.tracks[fiber]["name"])
        self.assertNotEqual(m.tracks[fiber]["t_create"], 0)

        children = m.zones("child")
        self.assertEqual(len(children), 3)
        child_fibers = {z["track"] for z in children}
        self.assertEqual(len(child_fibers), 3, "each task has its own fiber")
        self.assertNotIn(fiber, child_fibers)
        for z in children:
            self.assertEqual(z["depth"], 0, "child tasks do not inherit depth")
            self.assertEqual(m.tracks[z["track"]]["parent_track"], fiber)
            self.assertEqual(m.tracks[z["track"]]["track_kind"], P.TRACK_FIBER)
        for z in m.zones("child_zone"):
            self.assertIn(z["track"], child_fibers)
            self.assertEqual(z["depth"], 1)
        for z in m.zones("child_inner"):
            self.assertEqual(z["depth"], 2)
        # zones that span awaits keep their fiber's timing
        for z in m.zones("child_zone"):
            self.assertGreaterEqual(z["t_end"] - z["t_begin"], 5_000_000)

        # FiberSlices on the OS thread track for each traced task, at the thread's depth
        slices = m.of_kind("FiberSlice")
        self.assertTrue(slices)
        sliced = {s["fiber"] for s in slices}
        self.assertTrue({fiber} | child_fibers <= sliced)
        for s in slices:
            self.assertEqual(s["track"], main_track)
            self.assertEqual(s["depth"], 1)   # inside "main_outer"
            self.assertLessEqual(s["t_begin"], s["t_end"])
        # slices of one fiber do not overlap
        for f in sliced:
            ss = sorted((s["t_begin"], s["t_end"]) for s in slices if s["fiber"] == f)
            for a, b in zip(ss, ss[1:]):
                self.assertLessEqual(a[1], b[0])
        # finished tasks end their fiber tracks
        self.assertTrue({fiber} | child_fibers <= set(m.track_ends))

    def test_exceptions_recorded(self):
        with self.assertRaises(ValueError):
            asyncio.run(failing())
        with self.assertRaises(ZeroDivisionError):
            with svkt.zone("sync_fail"):
                1 / 0  # noqa: B018
        m = self.roundtrip()
        self.assertEqual(m.zones("failing")[0]["args_d"]["exception"], "ValueError: boom")
        self.assertTrue(m.zones("sync_fail")[0]["args_d"]["exception"].startswith("ZeroDivisionError"))

    def test_sync_traced_and_metadata(self):
        self.assertEqual(sync_traced(1), 2)
        self.assertEqual(sync_traced.__name__, "sync_traced")
        m = self.roundtrip()
        z = m.zones("sync_traced")[0]
        loc = m.locs[z["loc"]]
        self.assertEqual(m.strings[loc["function_str"]], "sync_traced")
        self.assertGreater(loc["line"], 0)

    def test_to_thread_does_not_inherit_fiber(self):
        if not hasattr(asyncio, "to_thread"):
            self.skipTest("asyncio.to_thread needs Python 3.9")

        def blocking():
            with svkt.zone("in_worker_thread"):
                return threading.get_native_id()

        async def main():
            with svkt.zone("task_zone"):
                return await asyncio.to_thread(blocking)
        tid = asyncio.run(main())
        m = self.roundtrip()
        w = m.zones("in_worker_thread")[0]
        self.assertEqual(m.tracks[w["track"]]["track_kind"], P.TRACK_THREAD)
        self.assertEqual(m.tracks[w["track"]]["os_thread_id"], tid)
        self.assertEqual(w["depth"], 0)

    def test_async_generator_closed_by_another_task_is_cross_context(self):
        """`break` out of an async generator holding a zone across `yield`:
        asyncio closes the generator in a new task, which ends the zone while
        the consumer task runs. That task does not own the consumer's fiber, so
        the zone is CROSS_CONTEXT and the consumer's depth stack stays intact."""
        tr = _core.current_tracer()
        seen = {}

        async def frames(closed):
            try:
                with svkt.zone("stream"):
                    while True:
                        await asyncio.sleep(0)
                        yield 1
            finally:
                closed.set()

        async def main():
            closed = asyncio.Event()
            with svkt.zone("session"):
                async for _f in frames(closed):
                    break
                with svkt.zone("post"):
                    # The generator's aclose() task runs while "post" is open.
                    await asyncio.wait_for(closed.wait(), 5)
                    ctx = tr.task_ctx(asyncio.get_running_loop(), tr.thread_ctx())
                    seen["open"] = [open_name(tr, e) for e in ctx.open]
                    seen["snap"] = sorted(open_name(tr, e) for _t, es in tr.snapshot_open_zones()
                                          for e in es if _t == ctx.track)
                    with svkt.zone("inner"):
                        pass
        asyncio.run(main())
        self.assertEqual(seen["open"], ["session", "stream", "post"])
        self.assertEqual(seen["snap"], ["post", "session"])   # stream no longer open
        m = self.roundtrip()
        s = m.zones("stream")[0]
        self.assertTrue(s["flags"] & P.FLAG_CROSS_CONTEXT)
        self.assertEqual(s["depth"], 1)
        depths = {n: m.zones(n)[0]["depth"] for n in ("session", "post", "inner")}
        self.assertEqual(depths, {"session": 0, "post": 2, "inner": 3})
        self.assertFalse(m.zones("session")[0]["flags"] & P.FLAG_CROSS_CONTEXT)
        self.assertFalse(m.zones("post")[0]["flags"] & P.FLAG_CROSS_CONTEXT)

    def test_zone_ended_by_other_task_or_callback_keeps_owner_depth(self):
        tr = _core.current_tracer()
        seen = {}

        async def owner(handed, resume):
            by_task = svkt.zone("by_task")
            by_task.__enter__()
            by_callback = svkt.zone("by_callback")
            by_callback.__enter__()
            with svkt.zone("owner_inner"):
                handed.set_result((by_task, by_callback))
                await resume.wait()
                ctx = tr.task_ctx(asyncio.get_running_loop(), tr.thread_ctx())
                seen["depth"] = ctx.depth
                seen["open"] = [open_name(tr, e) for e in ctx.open]
            with svkt.zone("owner_next"):
                seen["next_depth"] = ctx.depth   # both ended zones popped here
            seen["final"] = (ctx.depth, list(ctx.open), set(ctx.xend or ()))

        async def main():
            loop = asyncio.get_running_loop()
            handed = loop.create_future()
            resume = asyncio.Event()
            t = asyncio.ensure_future(owner(handed, resume))
            by_task, by_callback = await handed

            async def ender():
                by_task.__exit__(None, None, None)
            await asyncio.ensure_future(ender())
            done = loop.create_future()

            def callback():   # a plain loop callback: no current task
                by_callback.__exit__(None, None, None)
                done.set_result(None)
            loop.call_soon(callback)
            await done
            resume.set()
            await t
        asyncio.run(main())
        self.assertEqual(seen["depth"], 3)
        self.assertEqual(seen["open"], ["by_task", "by_callback", "owner_inner"])
        self.assertEqual(seen["next_depth"], 1)
        self.assertEqual(seen["final"], (0, [], set()))
        m = self.roundtrip()
        for name, depth in (("by_task", 0), ("by_callback", 1)):
            z = m.zones(name)[0]
            self.assertTrue(z["flags"] & P.FLAG_CROSS_CONTEXT, name)
            self.assertEqual(z["depth"], depth)
        self.assertEqual(m.zones("owner_inner")[0]["depth"], 2)
        self.assertFalse(m.zones("owner_inner")[0]["flags"] & P.FLAG_CROSS_CONTEXT)
        self.assertEqual(m.zones("owner_next")[0]["depth"], 0)

    def test_fibers_streamed_live(self):
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(lambda mm: mm.history_end_index is not None))
        asyncio.run(parent())
        self.assertTrue(c.wait_for(lambda mm: len(mm.zones("child")) == 3 and mm.zones("parent task"),
                                   ping_every=0.5))
        m = c.model
        f = m.zones("parent task")[0]["track"]
        self.assertEqual(m.tracks[f]["track_kind"], P.TRACK_FIBER)
        self.assertTrue(c.wait_for(lambda mm: f in mm.track_ends, ping_every=0.5))
        self.assertEqual(m.undefined, [])


if __name__ == "__main__":
    unittest.main()

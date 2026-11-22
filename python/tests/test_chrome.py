"""Chrome Trace Event JSON export (PROTOCOL 9)."""

import asyncio
import json
import os
import re
import threading
import unittest

import svkt
from helpers import TracerTestCase, system_monotonic_ns


@svkt.traced
async def fiber_work():
    with svkt.zone("in_fiber"):
        await asyncio.sleep(0)


class ChromeTests(TracerTestCase):
    def export(self):
        path = os.path.join(self.tmp, "out.json")
        self.assertEqual(svkt.export_chrome_json(path), path)
        with open(path, encoding="utf-8") as f:
            raw = f.read()
        return raw, json.loads(raw)

    def test_mapping(self):
        mono_lo = system_monotonic_ns()
        fid = svkt.new_flow_id()
        with svkt.zone("outer", big=(1 << 60), small=5, nan=float("nan"), text="€") as z:
            z.flow_begin(fid)
            svkt.instant("tick")
            svkt.plot("q", 2.5)
            svkt.message("log line")
            svkt.frame("cam")
            svkt.flow_step(fid, name="mid")

        def worker():
            with svkt.zone("worker") as w:
                w.flow_end(fid)
        th = threading.Thread(target=worker, name="wthread")
        th.start()
        th.join()
        asyncio.run(fiber_work())
        entered = threading.Event()
        release = threading.Event()

        def hold():
            with svkt.zone("still_open"):
                entered.set()
                release.wait(10)
        h = threading.Thread(target=hold)
        h.start()
        self.assertTrue(entered.wait(5))
        try:
            raw, doc = self.export()
            mono_hi = system_monotonic_ns()
        finally:
            release.set()
            h.join()
        evs = doc["traceEvents"]
        meta = [e for e in evs if e["ph"] == "M"]
        names = {(e["name"], e["tid"]): e["args"] for e in meta}
        self.assertEqual(names[("process_name", 0)]["name"], "svkt_test")
        self.assertEqual(names[("process_name", 0)]["pid"], os.getpid())
        self.assertIn("svkt_origin_realtime_ns", names[("process_labels", 0)])
        self.assertTrue(all(e["pid"] == 1 for e in evs))
        thread_names = {e["tid"]: e["args"]["name"] for e in meta if e["name"] == "thread_name"}
        self.assertEqual(sorted(thread_names), list(range(1, len(thread_names) + 1)))
        self.assertIn("wthread", thread_names.values())
        fiber_tids = [t for t, n in thread_names.items() if n.startswith("fiber: ")]
        self.assertEqual(len(fiber_tids), 1)
        # PROTOCOL 9 metadata keys (shared with the C++ library and the reader).
        labels = names[("process_labels", 0)]
        self.assertIn("svkt_origin_monotonic_ns", labels)
        # The system-wide monotonic clock (PROTOCOL 2.1), also on Windows with
        # Python < 3.10 where perf_counter_ns() is process-relative.
        self.assertLessEqual(mono_lo, int(labels["svkt_origin_monotonic_ns"]))
        self.assertLessEqual(int(labels["svkt_origin_monotonic_ns"]), mono_hi)
        self.assertNotIn("svkt_origin_ticks", labels)
        for e in meta:
            if e["name"] != "thread_name":
                continue
            a = e["args"]
            self.assertRegex(a["track_id"], r"^0x[0-9a-f]{16}$")
            self.assertIn(a["track_kind"], ("thread", "fiber", "custom"))
            self.assertIsInstance(a["os_thread_id"], int)
            if a["track_kind"] == "fiber":
                self.assertEqual(a["os_thread_id"], 0)

        by_name = {}
        for e in evs:
            if e["ph"] != "M":
                by_name.setdefault(e["name"], []).append(e)
        outer = by_name["outer"][0]
        self.assertEqual(outer["ph"], "X")
        self.assertEqual(outer["args"]["big"], str(1 << 60))
        self.assertEqual(outer["args"]["small"], 5)
        self.assertEqual(outer["args"]["nan"], "NaN")  # spelled like the C++ exporters
        self.assertEqual(outer["args"]["text"], "€")
        self.assertEqual(by_name["tick"][0]["ph"], "i")
        self.assertEqual(by_name["tick"][0]["s"], "t")
        self.assertEqual(by_name["q"][0]["ph"], "C")
        self.assertEqual(by_name["q"][0]["args"], {"q": 2.5})
        msg = [e for e in evs if e.get("cat") == "message"][0]
        self.assertEqual((msg["ph"], msg["s"], msg["args"]["text"]), ("i", "t", "log line"))
        self.assertIn(msg["args"]["level"], ("detail", "normal", "important", "critical"))
        self.assertIn(outer["cat"], ("detail", "normal", "important", "critical"))
        self.assertEqual(by_name["q"][0]["cat"], "counter")
        frame = [e for e in evs if e.get("cat") == "frame"][0]
        self.assertEqual((frame["ph"], frame["s"], frame["name"]), ("i", "p", "cam"))
        flows = [e for e in evs if e.get("cat") == "svkt.flow"]
        self.assertEqual(sorted(e["ph"] for e in flows), ["f", "s", "t"])
        for e in flows:
            self.assertEqual(e["id"], "0x%016x" % fid)
            self.assertEqual(e["name"], "flow")
            if e["ph"] != "s":
                self.assertEqual(e["bp"], "e")
        s = [e for e in flows if e["ph"] == "s"][0]
        self.assertEqual(s["ts"], outer["ts"])
        t = [e for e in flows if e["ph"] == "t"][0]
        self.assertEqual(t["args"]["name"], "mid")
        self.assertEqual(by_name["in_fiber"][0]["tid"], fiber_tids[0])
        fs = [e for e in evs if e.get("cat") == "fiber"]
        self.assertTrue(fs)
        self.assertTrue(all(e["ph"] == "X" and e["tid"] != fiber_tids[0] for e in fs))
        # PROTOCOL 9: fiber_track is the only exporter-defined FiberSlice arg.
        fiber_track = [e["args"]["track_id"] for e in meta
                       if e["name"] == "thread_name" and e["tid"] == fiber_tids[0]][0]
        for e in fs:
            self.assertEqual(e["args"], {"fiber_track": fiber_track})
        self.assertEqual(by_name["still_open"][0]["ph"], "B")
        self.assertFalse([e for e in evs if e["ph"] == "E"])
        # ts / dur relative to the earliest event, 3 decimals
        self.assertEqual(min(e["ts"] for e in evs if "ts" in e), 0.0)
        for m in re.finditer(r'"(ts|dur)":([^,}]+)', raw):
            self.assertRegex(m.group(2), r"^\d+\.\d{3}$")

    def test_strings_truncated_to_4096_utf8_bytes_like_native(self):
        """Names, texts, arg keys and string values are cut to 4096 UTF-8 bytes
        on a code point boundary, as in the .svkt file (so svkt.save() and
        export_chrome_json() agree); lone surrogates become '?' as there."""
        long = "é" * 4000                     # 4000 characters, 8000 bytes
        svkt.set_thread_name("t" + long)
        with svkt.zone("z" + long, **{"k" + long: "v" + long}):
            svkt.instant("i" + long)
            svkt.message("m" + long)
            svkt.plot("c" + long, 1)
            svkt.frame("f" + long)
            svkt.flow_step(svkt.new_flow_id(), name="w" + long)
        with svkt.zone("bad\udc80"):
            pass
        _raw, doc = self.export()
        native = os.path.join(self.tmp, "same.svkt")
        svkt.save(native)
        from svkt_decoder import read_file
        nm = read_file(native)[0]
        expect = "é" * 2047
        seen = set()
        for e in doc["traceEvents"]:
            texts = [e.get("name", "")]
            for k, v in e.get("args", {}).items():
                texts.append(k)
                if isinstance(v, str):
                    texts.append(v)
            for t in texts:
                if len(t) > 100:
                    self.assertLessEqual(len(t.encode("utf-8")), 4096)
                    self.assertEqual(t[1:], expect, (e["ph"], t[:1]))
                    seen.add(t[0])
        self.assertEqual(seen, set("tzkvimcfw"))
        self.assertIn("bad?", {e["name"] for e in doc["traceEvents"]})
        # The same strings as in the native file.
        self.assertEqual(nm.zones("z" + expect)[0]["args_d"], {"k" + expect: "v" + expect})
        self.assertIn("bad?", {z["name"] for z in nm.zones()})

    def test_severity_appended_to_cat(self):
        """PROTOCOL 9: Warning / Error records get ",warning" / ",error" appended
        to their cat; Info adds nothing; severity is never an event arg."""
        with svkt.zone("z"):
            svkt.instant("plain", k=1)
            svkt.instant("sev", severity=svkt.WARNING)
            svkt.warn("w", k=2)
            svkt.error("e", level=svkt.DETAIL)
            svkt.message("m")
            svkt.warn_message("wm")
            svkt.message("em", level=svkt.IMPORTANT, severity=svkt.ERROR)
        with svkt.zone("ze", level=svkt.CRITICAL) as z:
            z.severity(svkt.ERROR)
        _raw, doc = self.export()
        evs = {e.get("name"): e for e in doc["traceEvents"] if e["ph"] != "M"}
        cats = {n: evs[n]["cat"] for n in ("z", "ze", "plain", "sev", "w", "e", "m", "wm", "em")}
        self.assertEqual(cats, {"z": "normal", "ze": "critical,error", "plain": "normal",
                                "sev": "normal,warning",
                                "w": "critical,warning", "e": "detail,error", "m": "message",
                                "wm": "message,warning", "em": "message,error"})
        self.assertEqual(evs["w"]["args"], {"k": 2})
        self.assertEqual(evs["wm"]["args"], {"text": "wm", "level": "critical"})
        self.assertEqual(evs["em"]["args"], {"text": "em", "level": "important"})
        self.assertFalse([e for e in doc["traceEvents"] if "severity" in e.get("args", {})])

    def test_empty_export(self):
        _raw, doc = self.export()
        self.assertTrue(all(e["ph"] == "M" for e in doc["traceEvents"]))


if __name__ == "__main__":
    unittest.main()

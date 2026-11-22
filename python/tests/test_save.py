"""save() round trip and consumer-initiated SaveRequest rules."""

import json
import os
import threading
import time
import unittest

import svkt
from svkt import _proto as P, _sysinfo
from svkt._save import SaveManager, sanitize, save_file_name, save_to_path
from helpers import TracerTestCase
from svkt_decoder import Consumer, read_file


class SaveRoundTripTests(TracerTestCase):
    def test_native_file_contents(self):
        fid = svkt.new_flow_id()
        with svkt.zone("a", level=svkt.IMPORTANT, x=1.5) as z:
            z.flow_begin(fid)
            svkt.plot("cnt", 3)
        entered = threading.Event()
        release = threading.Event()

        def hold():
            with svkt.zone("open_at_save"):
                entered.set()
                release.wait(10)
        th = threading.Thread(target=hold)
        th.start()
        self.assertTrue(entered.wait(5))
        try:
            m = self.roundtrip()
        finally:
            release.set()
            th.join()
        types = [x["type"] for x in m.messages]
        self.assertEqual(types[0], "Hello")
        self.assertEqual(types[1], "SystemInfo")   # PROTOCOL 8: right after Hello in files too
        self.assertEqual(types[2], "ClockSync")
        self.assertEqual(types[-1], "HistoryEnd")
        self.assertEqual(types.count("SystemInfo"), 1)
        for k in ("os", "arch", "logical_cpus", "ram_bytes", "page_size"):
            self.assertTrue(m.system_info.get(k), k)
        self.assertGreater(int(m.system_info["ram_bytes"]), 0)
        self.assertEqual(m.history_begin, 1)
        self.assertEqual(m.hello["process_name"], "svkt_test")
        a = m.zones("a")[0]
        self.assertEqual((a["level"], a["args_d"], a["flows"]), (2, {"x": 1.5}, [(1, fid)]))
        self.assertEqual(m.of_kind("Counter")[0]["value"], 3.0)
        opens = [o["name"] for s in m.open_sets.values() for o in s]
        self.assertEqual(opens, ["open_at_save"])
        self.assertTrue(m.coverage)

    def test_system_info_in_native_file_and_chrome_json(self):
        # PROTOCOL 8: SystemInfo right after Hello; PROTOCOL 9: the same entries, in message
        # order and as strings, as process_labels.args.system after the other keys.
        with svkt.zone("z"):
            pass
        native_path = os.path.join(self.tmp, "sys.svkt")
        svkt.save(native_path)
        native = read_file(native_path)[0]
        entries = [x for x in native.messages if x["type"] == "SystemInfo"][0]["entries"]
        path = os.path.join(self.tmp, "sys.json")
        svkt.export_chrome_json(path)
        with open(path, encoding="utf-8") as f:
            doc = json.load(f, object_pairs_hook=lambda pairs: pairs)
        events = [dict(e) for e in dict(doc)["traceEvents"]]
        labels = [e for e in events if e["name"] == "process_labels"][0]["args"]
        self.assertEqual(labels[-1][0], "system")
        self.assertEqual(labels[-1][1], entries)
        system = dict(labels[-1][1])
        for k in ("os", "arch", "logical_cpus", "ram_bytes", "page_size"):
            self.assertIsInstance(system[k], str)
            self.assertTrue(system[k], k)
        for k in ("logical_cpus", "ram_bytes", "page_size"):
            self.assertGreater(int(system[k]), 0)

    def test_application_system_info_in_native_file_and_chrome_json(self):
        # set_system_info() entries follow the machine's, in insertion order, in both formats.
        self.addCleanup(_sysinfo._reset_app_info)
        svkt.set_system_info("version", "2.3.1")
        svkt.set_system_info("config", "Ünïcødé €")
        svkt.set_system_info("version", "2.3.2")   # keeps its place
        machine = list(_sysinfo.system_info())
        app = [("version", "2.3.2"), ("config", "Ünïcødé €")]
        native_path = os.path.join(self.tmp, "app.svkt")
        svkt.save(native_path)
        native = read_file(native_path)[0]
        infos = [x["entries"] for x in native.messages if x["type"] == "SystemInfo"]
        self.assertEqual(infos, [machine + app])
        path = os.path.join(self.tmp, "app.json")
        svkt.export_chrome_json(path)
        with open(path, encoding="utf-8") as f:
            doc = json.load(f, object_pairs_hook=lambda pairs: pairs)
        events = [dict(e) for e in dict(doc)["traceEvents"]]
        labels = [e for e in events if e["name"] == "process_labels"][0]["args"]
        self.assertEqual(labels[-1], ("system", machine + app))

    def test_truncated_file_tolerated(self):
        for i in range(50):
            with svkt.zone("z%d" % i):
                pass
        path = os.path.join(self.tmp, "t.svkt")
        svkt.save(path)
        with open(path, "rb") as f:
            data = f.read()
        cut = os.path.join(self.tmp, "cut.svkt")
        with open(cut, "wb") as f:
            f.write(data[:-7])
        m = read_file(cut)[0]
        self.assertGreater(len(m.zones()), 0)

    def test_default_save_name(self):
        path = svkt.save()
        self.assertTrue(os.path.isfile(path))
        self.assertEqual(os.path.dirname(path), os.path.join(self.tmp, "saves"))
        self.assertRegex(os.path.basename(path), r"^svkt_test_%d_\d{8}-\d{6}\.svkt$" % os.getpid())

    def test_default_save_never_overwrites(self):
        paths = {svkt.save() for _ in range(3)}
        self.assertEqual(len(paths), 3)
        for p in paths:
            self.assertTrue(os.path.isfile(p))

    def test_save_requires_init(self):
        svkt.shutdown()
        with self.assertRaises(RuntimeError):
            svkt.save(os.path.join(self.tmp, "x.svkt"))
        self.start()


class NamingTests(unittest.TestCase):
    def test_sanitize(self):
        self.assertEqual(sanitize("../../etc/passwd x!", 48), "etcpasswdx")
        self.assertEqual(sanitize("a" * 100, 48), "a" * 48)
        self.assertEqual(sanitize("ok_tag-1", 48), "ok_tag-1")

    def test_file_name(self):
        when = 1700000000  # 2023-11-14 22:13:20 UTC
        self.assertEqual(save_file_name("my app", 42, "", 0, when), "myapp_42_20231114-221320.svkt")
        self.assertEqual(save_file_name("a", 1, "t/../x", 1, when), "a_1_20231114-221320_tx.json")
        self.assertEqual(save_file_name("../", 1, "", 0, when), "process_1_20231114-221320.svkt")


class SaveRequestTests(TracerTestCase):
    init_options = {"save_min_interval_s": 0.5}

    def connect(self):
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(lambda m: m.history_end_index is not None))
        return c

    def wait_response(self, c, rid):
        self.assertTrue(c.wait_for(lambda m: any(r["request_id"] == rid for r in m.responses),
                                   timeout=10, ping_every=0.5))
        return [r for r in c.model.responses if r["request_id"] == rid][0]

    def test_save_request_rules(self):
        with svkt.zone("saved_zone"):
            pass
        c = self.connect()
        c.save_request(7, 0, "../evil tag!")
        r = self.wait_response(c, 7)
        self.assertEqual(r["status"], P.RESP_OK, r["message"])
        path = r["message"]
        self.assertEqual(os.path.dirname(path), os.path.abspath(os.path.join(self.tmp, "saves")))
        self.assertRegex(os.path.basename(path),
                         r"^svkt_test_%d_\d{8}-\d{6}_eviltag\.svkt$" % os.getpid())
        m = read_file(path)[0]
        self.assertEqual(len(m.zones("saved_zone")), 1)
        # rate limit: immediately again -> refused
        c.save_request(8, 0, "again")
        r = self.wait_response(c, 8)
        self.assertEqual(r["status"], P.RESP_REFUSED)
        # after the interval: Chrome JSON allowed
        time.sleep(0.6)
        c.save_request(9, 1, "json")
        r = self.wait_response(c, 9)
        self.assertEqual(r["status"], P.RESP_OK, r["message"])
        self.assertTrue(r["message"].endswith("_json.json"))
        with open(r["message"], encoding="utf-8") as f:
            json.load(f)
        # unknown format -> refused
        time.sleep(0.6)
        c.save_request(10, 7, "")
        self.assertEqual(self.wait_response(c, 10)["status"], P.RESP_REFUSED)

    def test_quota(self):
        self.restart(save_max_files=1)
        d = os.path.join(self.tmp, "saves")
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "existing.svkt"), "wb") as f:
            f.write(b"x")
        c = self.connect()
        c.save_request(1, 0, "")
        r = self.wait_response(c, 1)
        self.assertEqual(r["status"], P.RESP_REFUSED)
        self.assertIn("quota", r["message"])

    def test_disabled(self):
        self.restart(allow_remote_save=False)
        c = self.connect()
        self.assertFalse(c.model.hello["capabilities"] & P.CAP_SAVE_REQUEST)
        c.save_request(3, 0, "")
        self.assertEqual(self.wait_response(c, 3)["status"], P.RESP_REFUSED)

    def test_network_peers_refused_by_default(self):
        tr = svkt._core.current_tracer()
        sm = SaveManager(tr)
        self.assertIsNone(sm.check_peer(True))
        self.assertIsNotNone(sm.check_peer(False))
        tr.cfg.allow_remote_save_from_network = True
        try:
            self.assertIsNone(SaveManager(tr).check_peer(False))
        finally:
            tr.cfg.allow_remote_save_from_network = False
        from svkt._server import _is_loopback
        self.assertTrue(_is_loopback("127.0.0.1"))
        self.assertTrue(_is_loopback("127.5.0.1"))
        self.assertTrue(_is_loopback("::1"))
        self.assertTrue(_is_loopback("::ffff:127.0.0.1"))
        self.assertFalse(_is_loopback("192.168.1.2"))
        self.assertFalse(_is_loopback("not an ip"))

    def test_exclusive_create(self):
        tr = svkt._core.current_tracer()
        path = os.path.join(self.tmp, "exists.svkt")
        with open(path, "wb") as f:
            f.write(b"keep")
        with self.assertRaises(FileExistsError):
            save_to_path(tr, path, exclusive=True)
        with open(path, "rb") as f:
            self.assertEqual(f.read(), b"keep")


if __name__ == "__main__":
    unittest.main()

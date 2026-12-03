"""Protocol primitives, flow ids, size bounds and arg encoding."""

import os
import re
import sys
import threading
import time
import unittest

import svkt
from svkt import _clock, _core, _encode, _sysinfo
from svkt import _proto as P
from svkt._clock import clock_domain_id
from helpers import TracerTestCase, system_monotonic_ns as qpc_ns
from svkt_decoder import decode_message


class PrimitiveTests(unittest.TestCase):
    def test_splitmix64_reference_vector(self):
        # First output of the reference SplitMix64 generator seeded with 0.
        self.assertEqual(P.splitmix64(0), 0xE220A8397B1DCDAF)
        self.assertEqual(P.splitmix64(P.U64_MASK) >> 64, 0)

    def test_track_kinds_and_minor_revision_match_cpp(self):
        # The C++ definitions (src/common/svkt/protocol.hpp), when the source tree is there: a kind or
        # revision added on one side only fails here.
        hpp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "common",
                           "svkt", "protocol.hpp")
        if not os.path.exists(hpp):
            self.skipTest("no C++ source tree next to the Python client")
        with open(hpp, encoding="utf-8") as f:
            text = f.read()
        body = re.search(r"enum class TrackKind : uint8_t \{([^}]*)\}", text).group(1)
        kinds = {k.strip(): int(v) for k, v in (item.split("=") for item in body.split(","))}
        self.assertEqual(kinds, {"Thread": P.TRACK_THREAD, "Fiber": P.TRACK_FIBER,
                                 "Custom": P.TRACK_CUSTOM, "Async": P.TRACK_ASYNC})
        self.assertEqual(int(re.search(r"kMinorRevision = (\d+)", text).group(1)), P.MINOR_REVISION)
        # Message types (enum class Msg): SystemInfo -> P.MSG_SYSTEM_INFO etc.
        body = re.search(r"enum class Msg : uint8_t \{([^}]*)\}", text).group(1)
        msgs = {"MSG_" + re.sub(r"(?<!^)(?=[A-Z])", "_", k).upper(): int(v, 0)
                for k, v in re.findall(r"(\w+) = (0x[0-9A-Fa-f]+|\d+)", body)}
        self.assertEqual(msgs, {k: getattr(P, k) for k in dir(P) if k.startswith("MSG_")})
        # Record flags (namespace flags) and severities (revision 2).
        body = re.search(r"namespace flags \{(.*?)\}\s*// namespace flags", text, re.S).group(1)
        flags = {k: int(v, 0) for k, v in
                 re.findall(r"inline constexpr uint16_t (\w+) = (0x[0-9A-Fa-f]+|\d+);", body)}
        self.assertEqual(flags, {"HasArgs": P.FLAG_HAS_ARGS, "Truncated": P.FLAG_TRUNCATED,
                                 "HasFlows": P.FLAG_HAS_FLOWS,
                                 "CrossContext": P.FLAG_CROSS_CONTEXT,
                                 "SeverityShift": P.FLAG_SEVERITY_SHIFT,
                                 "SeverityMask": P.FLAG_SEVERITY_MASK})
        body = re.search(r"enum class Severity : uint8_t \{([^}]*)\}", text).group(1)
        sevs = {k.strip(): int(v) for k, v in (item.split("=") for item in body.split(","))}
        self.assertEqual(sevs, {"Info": P.SEVERITY_INFO, "Warning": P.SEVERITY_WARNING,
                                "Error": P.SEVERITY_ERROR})
        self.assertEqual((svkt.INFO, svkt.WARNING, svkt.ERROR),
                         (P.SEVERITY_INFO, P.SEVERITY_WARNING, P.SEVERITY_ERROR))
        # Error codes and authentication (revision 4, PROTOCOL 3.3).
        body = re.search(r"enum class ErrorCode : uint32_t \{([^}]*)\}", text).group(1)
        self.assertEqual({k: int(v) for k, v in re.findall(r"(\w+) = (\d+)", body)},
                         {"Busy": P.ERR_BUSY, "VersionMismatch": P.ERR_VERSION_MISMATCH,
                          "Protocol": P.ERR_PROTOCOL, "AuthRequired": P.ERR_AUTH_REQUIRED,
                          "AuthFailed": P.ERR_AUTH_FAILED, "AuthUnavailable": P.ERR_AUTH_UNAVAILABLE})
        body = re.search(r"enum class AuthMethod : uint8_t \{([^}]*)\}", text).group(1)
        self.assertEqual({k: int(v) for k, v in re.findall(r"(\w+) = (\d+)", body)},
                         {"Password": P.AUTH_PASSWORD, "Token": P.AUTH_TOKEN, "Ed25519": P.AUTH_ED25519})
        sizes = {k: int(v) for k, v in
                 re.findall(r"inline constexpr \w+ (k(?:Max)?Auth\w+) = (\d+);", text)}
        self.assertEqual(sizes, {"kAuthNonceSize": P.AUTH_NONCE_SIZE,
                                 "kAuthPublicKeySize": P.AUTH_PUBLIC_KEY_SIZE,
                                 "kAuthSignatureSize": P.AUTH_SIGNATURE_SIZE,
                                 "kMaxAuthUserBytes": P.MAX_AUTH_USER_BYTES,
                                 "kMaxAuthPasswordBytes": P.MAX_AUTH_PASSWORD_BYTES,
                                 "kMaxAuthTokenBytes": P.MAX_AUTH_TOKEN_BYTES,
                                 "kMaxAuthResponseSize": P.MAX_AUTH_RESPONSE_SIZE})
        ctx = re.search(r'inline constexpr char kAuthContext\[\] = "([^"]*)";', text).group(1)
        self.assertEqual(ctx.encode("ascii") + b"\x00", P.AUTH_CONTEXT)
        self.assertEqual(P.AUTH_SIGNED_MESSAGE_SIZE, 84)

    def test_flow_id_formula(self):
        inst = 0x0123456789ABCDEF
        for c in (1, 2, 1 << 40, (7 << 40) | 5):
            expect = (P.splitmix64(inst) + c * 0x9E3779B97F4A7C15) % (1 << 64)
            self.assertEqual(P.make_flow_id(inst, c), expect)

    def test_utf8_truncation_never_splits_code_points(self):
        text = "aé€\U0001F600" * 50
        data = text.encode("utf-8")
        for limit in range(0, 60):
            cut, trunc = P.utf8_truncate(data, limit)
            self.assertLessEqual(len(cut), limit)
            cut.decode("utf-8")  # must not raise
            self.assertEqual(trunc, len(data) > limit)
            # maximal: adding the next char would exceed the limit
            if trunc:
                rest = data[len(cut):].decode("utf-8")
                self.assertGreater(len(cut) + len(rest[0].encode("utf-8")), limit)

    def test_encode_text_replaces_lone_surrogates(self):
        b, trunc = P.encode_text("x\ud800y")
        self.assertFalse(trunc)
        b.decode("utf-8")

    def test_clock_domain_id(self):
        cid = clock_domain_id()
        if sys.platform.startswith("linux"):
            with open("/proc/sys/kernel/random/boot_id") as f:
                self.assertEqual(cid, f.read().strip())
        elif sys.platform == "win32":
            self.assertRegex(cid, r"^[0-9A-Fa-f-]{36}-\d+$")
            # Boot time from the system-wide QPC clock (PROTOCOL 2.1), not from
            # a process-relative perf_counter (Python < 3.10 on Windows).
            q = qpc_ns()
            boot_s = (time.time_ns() - q + 500_000_000) // 1_000_000_000
            self.assertLessEqual(abs(int(cid.rsplit("-", 1)[1]) - boot_s), 1)

    def test_system_info_formats_and_failures_omit_keys(self):
        info = dict(_sysinfo.system_info())
        self.assertEqual(_sysinfo.system_info(), _sysinfo.system_info())   # cached
        if sys.platform == "win32":
            # PROTOCOL 4 / the C++ client: "Windows 11 (10.0.26200)", 11 from build 22000.
            v = sys.getwindowsversion()
            name = ("11" if v.build >= 22000 else "10") if v.major == 10 else "%d.%d" % (v.major, v.minor)
            self.assertEqual(info["os"], "Windows %s (%d.%d.%d)" % (name, v.major, v.minor, v.build))
        elif sys.platform.startswith("linux"):
            self.assertRegex(info["os"], r"^(.+ \(Linux \S+\)|Linux \S+)$")
        self.assertEqual(info["arch"], info["arch"].lower())
        self.assertNotIn(info["arch"], ("amd64", "x64", "arm64"))   # normalised spellings
        self.assertEqual(info["logical_cpus"], str(os.cpu_count()))
        import mmap
        self.assertEqual(info["page_size"], str(mmap.PAGESIZE))
        # A failing probe only omits its key; gathering never raises.
        saved = (_sysinfo._cpu, _sysinfo._ram_bytes, _sysinfo._os_name, _sysinfo._cache)
        self.addCleanup(lambda: (setattr(_sysinfo, "_cpu", saved[0]),
                                 setattr(_sysinfo, "_ram_bytes", saved[1]),
                                 setattr(_sysinfo, "_os_name", saved[2]),
                                 setattr(_sysinfo, "_cache", saved[3])))

        def boom():
            raise OSError("no")
        _sysinfo._cpu = boom
        _sysinfo._ram_bytes = lambda: 0
        _sysinfo._os_name = lambda: "x" + "é" * 3000
        _sysinfo._cache = None
        keys = [k for k, _v in _sysinfo.system_info()]
        self.assertNotIn("cpu", keys)
        self.assertNotIn("ram_bytes", keys)
        self.assertIn("page_size", keys)
        # Encoded like every other str: at most 4096 bytes, cut on a code point boundary.
        payload = _encode.system_info_payload()
        self.assertEqual(P.S_U16.unpack_from(payload, 0)[0], len(keys))
        self.assertEqual(payload[2:6], P.S_U16.pack(2) + b"os")
        self.assertEqual(P.S_U16.unpack_from(payload, 6)[0], 4095)   # 4096 would split an "é"
        self.assertEqual(payload[8:8 + 4095].decode("utf-8"), "x" + "é" * 2047)

    @unittest.skipUnless(sys.platform == "win32", "Windows QPC")
    def test_monotonic_ns_is_system_wide_qpc_on_windows(self):
        """ClockSync / Pong monotonic_ns is QueryPerformanceCounter with the
        PROTOCOL 2.1 formula on every Python version (3.8 / 3.9 count
        perf_counter_ns from interpreter start: corrected by MONO_OFFSET)."""
        for _ in range(20):
            before = qpc_ns()
            _t, mono, _r = _clock.sample()
            after = qpc_ns()
            # The offset is exact when the QPC period is a whole number of ns,
            # else within the measurement bracket (well under 1 us).
            self.assertLessEqual(before - 1000, mono)
            self.assertLessEqual(mono, after + 1000)
        self.assertEqual(_clock.MONO_OFFSET == 0, sys.version_info >= (3, 10))

    def test_forced_clock_samples_do_not_delay_the_periodic_one(self):
        # Handshakes and saves force a sample for the new consumer / the file.
        # The periodic one, streamed to the consumers already connected, must
        # still come every interval (PROTOCOL 2.2): before the fix each forced
        # sample restarted the interval, so forced samples taken more often than
        # that suppressed the periodic one for good.
        log = _clock.ClockLog(interval_ns=50_000_000)
        time.sleep(0.06)
        self.assertIsNotNone(log.tick())
        t_end = time.monotonic() + 1.0
        periodic = None
        forced = []
        while periodic is None and time.monotonic() < t_end:
            time.sleep(0.02)
            forced.append(log.tick(force=True))
            periodic = log.tick()
        self.assertIsNotNone(periodic, "no periodic sample among %d forced ones" % len(forced))
        # Forced samples are still retained and returned.
        ticks = [s[0] for s in log.samples()]
        for s in forced:
            self.assertIn(s[0], ticks)
        self.assertEqual(log.latest(), periodic)


class AppSystemInfoTests(unittest.TestCase):
    """svkt.set_system_info(): the application's SystemInfo entries (PROTOCOL 4)."""

    def setUp(self):
        _sysinfo._reset_app_info()
        self.addCleanup(_sysinfo._reset_app_info)

    def app(self):
        """The application entries; checks that the machine's come first."""
        info = _sysinfo.entries()
        machine = _sysinfo.system_info()
        self.assertEqual(info[:len(machine)], machine)
        return list(info[len(machine):])

    def test_set_replace_remove_and_version(self):
        self.assertIn("set_system_info", svkt.__all__)
        v = _sysinfo.app_version()
        self.assertTrue(svkt.set_system_info("version", "1.0"))
        self.assertTrue(svkt.set_system_info("config", "fast"))
        self.assertEqual(self.app(), [("version", "1.0"), ("config", "fast")])
        self.assertGreater(_sysinfo.app_version(), v)
        # Replacing keeps the key's position.
        v = _sysinfo.app_version()
        self.assertTrue(svkt.set_system_info("version", "2.0"))
        self.assertEqual(self.app(), [("version", "2.0"), ("config", "fast")])
        self.assertNotEqual(_sysinfo.app_version(), v)
        # The same value again is no change: nothing to resend.
        v = _sysinfo.app_version()
        self.assertTrue(svkt.set_system_info("version", "2.0"))
        self.assertEqual(_sysinfo.app_version(), v)
        # An empty value (or None) removes the key; removing a missing key is no change.
        self.assertTrue(svkt.set_system_info("version", ""))
        self.assertEqual(self.app(), [("config", "fast")])
        self.assertNotEqual(_sysinfo.app_version(), v)
        v = _sysinfo.app_version()
        self.assertTrue(svkt.set_system_info("version", ""))
        self.assertTrue(svkt.set_system_info("never_set", None))
        self.assertEqual(_sysinfo.app_version(), v)
        self.assertTrue(svkt.set_system_info("config", None))
        self.assertEqual(self.app(), [])
        # Added again after removal: at the end.
        svkt.set_system_info("b", "1")
        svkt.set_system_info("a", "2")
        svkt.set_system_info("b", "")
        svkt.set_system_info("b", "3")
        self.assertEqual(self.app(), [("a", "2"), ("b", "3")])
        # Other types are converted with str(), like set_thread_name.
        self.assertTrue(svkt.set_system_info("workers", 8))
        self.assertEqual(self.app()[-1], ("workers", "8"))

    def test_reserved_and_empty_keys_refused(self):
        v = _sysinfo.app_version()
        self.assertFalse(svkt.set_system_info("", "x"))
        for k in ("os", "arch", "cpu", "logical_cpus", "ram_bytes", "page_size"):
            self.assertFalse(svkt.set_system_info(k, "fake"), k)
            self.assertFalse(svkt.set_system_info(k, ""), k)
        self.assertEqual(_sysinfo.app_version(), v)
        self.assertEqual(self.app(), [])
        self.assertTrue(svkt.set_system_info("OS", "keys are case-sensitive"))

    def test_at_most_128_application_keys(self):
        for i in range(128):
            self.assertTrue(svkt.set_system_info("k%d" % i, "v"))
        v = _sysinfo.app_version()
        self.assertFalse(svkt.set_system_info("k128", "v"))
        self.assertEqual(_sysinfo.app_version(), v)
        self.assertTrue(svkt.set_system_info("k5", "replaced"))   # an existing key still changes
        self.assertEqual(self.app()[5], ("k5", "replaced"))
        self.assertTrue(svkt.set_system_info("k128", ""))         # removing a missing key: fine
        self.assertTrue(svkt.set_system_info("k0", ""))
        self.assertTrue(svkt.set_system_info("k128", "v"))        # room again
        app = self.app()
        self.assertEqual(len(app), 128)
        self.assertEqual(app[-1], ("k128", "v"))
        # The u16 count holds the machine's entries plus all 128.
        msg = decode_message(P.MSG_SYSTEM_INFO, _encode.system_info_payload())
        self.assertEqual(msg["entries"], list(_sysinfo.entries()))

    def test_non_ascii_and_long_values_on_the_wire(self):
        svkt.set_system_info("größe", "Ünïcødé € \U0001F600")
        svkt.set_system_info("long", "é" * 3000)
        entries = decode_message(P.MSG_SYSTEM_INFO, _encode.system_info_payload())["entries"]
        self.assertEqual(entries[-2], ("größe", "Ünïcødé € \U0001F600"))
        # Cut to 4096 bytes on a code-point boundary on the wire; the stored value is whole.
        self.assertEqual(entries[-1], ("long", "é" * 2048))
        self.assertEqual(self.app()[-1], ("long", "é" * 3000))

    def test_concurrent_setters(self):
        def setter(n):
            for i in range(200):
                svkt.set_system_info("t%d" % n, str(i))
        threads = [threading.Thread(target=setter, args=(n,)) for n in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(sorted(self.app()), sorted(("t%d" % n, "199") for n in range(8)))


class FlowIdTests(TracerTestCase):
    def test_new_flow_id_matches_normative_formula(self):
        tr = svkt._core.current_tracer()
        first = svkt.new_flow_id()
        self.assertEqual(first, P.make_flow_id(tr.instance_id, 1))
        self.assertEqual(svkt.new_flow_id(), P.make_flow_id(tr.instance_id, 2))

    def test_new_flow_id_unique_across_threads(self):
        ids = []
        lock = threading.Lock()

        def work():
            local = [svkt.new_flow_id() for _ in range(2000)]
            with lock:
                ids.extend(local)
        ths = [threading.Thread(target=work) for _ in range(4)]
        for t in ths:
            t.start()
        for t in ths:
            t.join()
        self.assertEqual(len(ids), 8000)
        self.assertEqual(len(set(ids)), 8000)
        self.assertNotIn(0, ids)


class BoundsTests(TracerTestCase):
    def test_long_names_and_messages_truncated_utf8_safe(self):
        long_name = "€" * 5000          # 15000 bytes
        with svkt.zone(long_name):
            pass
        svkt.message("\U0001F600" * 3000)    # 12000 bytes
        svkt.instant("x" * 10000)
        m = self.roundtrip()
        z = m.zones()[0]
        self.assertTrue(z["flags"] & P.FLAG_TRUNCATED)
        self.assertLessEqual(len(z["name"].encode("utf-8")), 4096)
        self.assertTrue(z["name"] and set(z["name"]) == {"€"})
        msg = m.of_kind("Message")[0]
        self.assertTrue(msg["flags"] & P.FLAG_TRUNCATED)
        self.assertLessEqual(len(msg["text"].encode("utf-8")), 4096)
        self.assertGreater(len(msg["text"].encode("utf-8")), 4090)
        inst = m.of_kind("Instant")[0]
        self.assertTrue(inst["flags"] & P.FLAG_TRUNCATED)
        self.assertEqual(len(inst["name"]), 4096)

    def test_loc_name_over_4096_bytes_flags_every_record(self):
        """A name of <= 4096 characters but > 4096 UTF-8 bytes that becomes the
        call site's source location name is truncated in its SourceLocDef: every
        record using it is TRUNCATED, as when the same name is a runtime name."""
        name = "é" * 4000   # 8000 bytes
        for _ in range(3):
            svkt.instant(name)          # one call site: the loc name
            with svkt.zone(name):       # another call site: the loc name
                pass
        svkt.instant("other")           # runtime name at a third call site ...
        for n in ("other", name):
            svkt.instant(n)             # ... and a call site named "other" first

        @svkt.traced(name)
        def work():
            pass
        work()
        m = self.roundtrip()
        recs = [r for r in m.records if r.get("name", "").startswith("éé")]
        self.assertEqual(len(recs), 8)
        for r in recs:
            self.assertEqual(r["name"], "é" * 2048)
            self.assertTrue(r["flags"] & P.FLAG_TRUNCATED, (r["kind"], r["loc"], r["name_id"]))
        others = [r for r in m.records if r.get("name") == "other"]
        self.assertTrue(others and not any(r["flags"] & P.FLAG_TRUNCATED for r in others))

    def test_record_body_never_exceeds_limit(self):
        with svkt.zone("big") as z:
            for i in range(100):
                z.arg("k%d" % i, "v" * 4000)
            for i in range(300):
                z.flow_step(i + 1)
        with svkt.zone("many") as z:
            for i in range(400):
                z.arg("a%d" % i, i)
        m = self.roundtrip()
        big = m.zones("big")[0]
        self.assertTrue(big["flags"] & P.FLAG_TRUNCATED)
        self.assertEqual(len(big["flows"]), 255)
        self.assertGreater(len(big["args"]), 5)
        self.assertLess(len(big["args"]), 100)
        many = m.zones("many")[0]
        self.assertEqual(len(many["args"]), 255)
        self.assertTrue(many["flags"] & P.FLAG_TRUNCATED)
        self.assertEqual(many["args_d"]["a254"], 254)

    def test_arg_types(self):
        class Obj:
            def __str__(self):
                return "obj!"
        with svkt.zone("types", i=-5, u=(1 << 64) - 1, huge=1 << 70, f=2.5, b=True,
                       s="text", o=Obj()) as z:
            z.arg("none", None)
        m = self.roundtrip()
        z = m.zones("types")[0]
        types = {m.strings[k]: t for k, t, _v in z["args"]}
        a = z["args_d"]
        self.assertEqual((a["i"], types["i"]), (-5, P.ARG_I64))
        self.assertEqual((a["u"], types["u"]), ((1 << 64) - 1, P.ARG_U64))
        self.assertEqual((a["huge"], types["huge"]), (str(1 << 70), P.ARG_STR_INLINE))
        self.assertEqual((a["f"], types["f"]), (2.5, P.ARG_F64))
        self.assertEqual((a["b"], types["b"]), (True, P.ARG_BOOL))
        self.assertEqual(a["s"], "text")
        self.assertEqual(a["o"], "obj!")
        self.assertEqual(a["none"], "None")

    def test_source_locations(self):
        with svkt.zone("located"):
            pass
        line = sys._getframe().f_lineno - 2
        m = self.roundtrip()
        z = m.zones("located")[0]
        self.assertEqual(z["name_id"], 0, "static name should come from the source location")
        loc = m.locs[z["loc"]]
        self.assertEqual(loc["line"], line)
        self.assertTrue(re.search(r"test_protocol\.py$", m.strings[loc["file_str"]]))
        self.assertEqual(m.strings[loc["function_str"]], "test_source_locations")

    def test_dynamic_names_at_one_site(self):
        for i in range(3):
            with svkt.zone("item %d" % i):
                pass
        m = self.roundtrip()
        names = [z["name"] for z in m.zones()]
        self.assertEqual(names, ["item 0", "item 1", "item 2"])
        self.assertEqual(len({z["loc"] for z in m.zones()}), 1)


class SeverityTests(TracerTestCase):
    """Severity (PROTOCOL 5.1, revision 2): flag bits 4-5 of instants and
    messages; the warn / error helpers default to level CRITICAL."""

    def test_round_trip_and_default_critical_level(self):
        svkt.instant("plain", k=1)
        svkt.instant("sev", severity=svkt.WARNING, k=2)
        svkt.warn("w", k=3, s="x" * 5000)
        svkt.error("e")
        svkt.message("m")
        svkt.message("m sev", severity=svkt.ERROR)
        svkt.warn_message("wm")
        svkt.error_message("em")
        line = sys._getframe().f_lineno - 1
        m = self.roundtrip()
        self.assertEqual(m.hello["minor_revision"], P.MINOR_REVISION)
        self.assertGreaterEqual(P.MINOR_REVISION, 2)   # severity bits are revision 2
        inst = {r["name"]: r for r in m.of_kind("Instant")}
        msgs = {r["text"]: r for r in m.of_kind("Message")}
        got = {n: (r["severity"], r["level"]) for n, r in list(inst.items()) + list(msgs.items())}
        self.assertEqual(got, {
            "plain": ("info", svkt.NORMAL), "sev": ("warning", svkt.NORMAL),
            "w": ("warning", svkt.CRITICAL), "e": ("error", svkt.CRITICAL),
            "m": ("info", svkt.NORMAL), "m sev": ("error", svkt.NORMAL),
            "wm": ("warning", svkt.CRITICAL), "em": ("error", svkt.CRITICAL)})
        # Severity is not an arg; args and TRUNCATED are kept alongside it.
        self.assertEqual(inst["sev"]["args_d"], {"k": 2})
        self.assertEqual(inst["w"]["args_d"]["k"], 3)
        self.assertTrue(inst["w"]["flags"] & P.FLAG_TRUNCATED)
        self.assertEqual(inst["w"]["flags"] & P.FLAG_SEVERITY_MASK,
                         P.SEVERITY_WARNING << P.FLAG_SEVERITY_SHIFT)
        self.assertEqual(inst["plain"]["flags"] & P.FLAG_SEVERITY_MASK, 0)
        # The helpers record the caller's source location.
        loc = m.locs[msgs["em"]["loc"]]
        self.assertEqual((m.strings[loc["function_str"]], loc["line"]),
                         ("test_round_trip_and_default_critical_level", line))
        self.assertEqual(m.strings[m.locs[inst["e"]["loc"]]["function_str"]],
                         "test_round_trip_and_default_critical_level")

    def test_explicit_level_wins_and_level_filter_applies(self):
        svkt.warn("w detail", level=svkt.DETAIL)
        svkt.error_message("em normal", level=svkt.NORMAL)
        svkt.set_min_level(svkt.IMPORTANT)
        svkt.warn("w filtered", level=svkt.NORMAL)
        svkt.error_message("em filtered", level=svkt.DETAIL)
        svkt.error("e kept")
        svkt.set_min_level(svkt.DETAIL)
        m = self.roundtrip()
        got = {r.get("text", r["name"]): (r["severity"], r["level"])
               for r in m.of_kind("Instant") + m.of_kind("Message")}
        self.assertEqual(got, {"w detail": ("warning", svkt.DETAIL),
                               "em normal": ("error", svkt.NORMAL),
                               "e kept": ("error", svkt.CRITICAL)})

    def test_other_records_are_info(self):
        fid = svkt.new_flow_id()
        with svkt.zone("z") as z:
            z.flow_begin(fid)
            svkt.plot("c", 1)
            svkt.frame("f")
            svkt.flow_end(fid)
        m = self.roundtrip()
        recs = [r for r in m.records if "flags" in r]
        self.assertEqual(sorted({r["kind"] for r in recs}), ["Counter", "Flow", "Frame", "Zone"])
        self.assertEqual(len(recs), 4)
        self.assertTrue(all(r["severity"] == "info" for r in recs))

    def test_zone_severity(self):
        with svkt.zone("failed", level=svkt.IMPORTANT, k=1) as z:
            z.severity(svkt.WARNING).arg("j", 2)
            z.severity(svkt.ERROR)            # the last call wins
        with svkt.zone("cleared") as z:
            z.severity(svkt.ERROR).severity(svkt.INFO)
        with svkt.zone("plain"):
            pass
        m = self.roundtrip()
        got = {z["name"]: (z["severity"], z["level"]) for z in m.zones()}
        self.assertEqual(got, {"failed": ("error", svkt.IMPORTANT),
                               "cleared": ("info", svkt.NORMAL), "plain": ("info", svkt.NORMAL)})
        self.assertEqual(m.zones("failed")[0]["args_d"], {"k": 1, "j": 2})

    def test_zone_severity_keyword(self):
        # severity= is a keyword like level= (not an arg); z.severity() can still change it
        with svkt.zone("kw", severity=svkt.WARNING, k=1):
            pass
        with svkt.zone("kw_cleared", severity=svkt.ERROR) as z:
            z.severity(svkt.INFO)
        m = self.roundtrip()
        got = {z["name"]: z["severity"] for z in m.zones()}
        self.assertEqual(got, {"kw": "warning", "kw_cleared": "info"})
        self.assertEqual(m.zones("kw")[0]["args_d"], {"k": 1})

    def test_zone_severity_keyword_with_truncated_name(self):
        # A name cut to MAX_TEXT_CHARS adds TRUNCATED to the severity bits: before
        # the fix it replaced them, so such a zone was recorded as Info.
        class LongRepr:
            def __str__(self):
                return "r" * (_core.MAX_TEXT_CHARS + 10)
        with svkt.zone("n" * (_core.MAX_TEXT_CHARS + 10), severity=svkt.ERROR):
            pass
        with svkt.zone(LongRepr(), severity=svkt.WARNING):
            pass
        m = self.roundtrip()
        zs = sorted(m.zones(), key=lambda z: z["name"][0])
        self.assertEqual([(z["name"][0], z["severity"]) for z in zs],
                         [("n", "error"), ("r", "warning")])
        for z in zs:
            self.assertTrue(z["flags"] & P.FLAG_TRUNCATED, z["name"][0])

    def test_invalid_severities_are_clamped(self):
        for i, sev in enumerate((7, -1, "x", None, 1.5, 2.9, True, 0, 1, 2)):
            svkt.instant("i%d" % i, severity=sev)
            svkt.message("m%d" % i, severity=sev)
        m = self.roundtrip()
        expect = ["error", "info", "info", "info", "warning", "error", "warning", "info",
                  "warning", "error"]
        inst = {r["name"]: r["severity"] for r in m.of_kind("Instant")}
        msgs = {r["text"]: r["severity"] for r in m.of_kind("Message")}
        self.assertEqual([inst["i%d" % i] for i in range(len(expect))], expect)
        self.assertEqual([msgs["m%d" % i] for i in range(len(expect))], expect)

    def test_no_op_before_init(self):
        svkt.shutdown()
        try:
            for fn in (svkt.warn, svkt.error, svkt.warn_message, svkt.error_message):
                self.assertIsNone(fn("x"))
        finally:
            self.start()


if __name__ == "__main__":
    unittest.main()

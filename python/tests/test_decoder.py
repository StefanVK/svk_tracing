"""The reference decoder used by the conformance tests reports malformed input as
DecodeError and nothing else, so a producer regression fails a test with a
message that names the problem (and Consumer loops never die on it)."""

import os
import random
import shutil
import struct
import tempfile
import unittest

import svkt
from helpers import TracerTestCase
import svkt_decoder as D


def _args_block(entries):
    body = bytes((len(entries),)) + b"".join(
        struct.pack("<IBH", key, typ, len(val)) + val for key, typ, val in entries)
    return struct.pack("<H", len(body)) + body


def _instant_with_args(entries):
    body = struct.pack("<BHIIQ", 1, D.HAS_ARGS, 0, 0, 5) + _args_block(entries)
    return struct.pack("<Q", 1) + struct.pack("<BH", 2, len(body)) + body


class MalformedInputTests(unittest.TestCase):
    def test_bad_inline_string_arg_is_a_decode_error(self):
        D.Model().apply(0x06, _instant_with_args([(1, 5, "é".encode("utf-8"))]))   # valid
        with self.assertRaisesRegex(D.DecodeError, "UTF-8"):
            D.Model().apply(0x06, _instant_with_args([(1, 5, b"ok\xff\xa9")]))

    def test_string_id_arg_with_wrong_size_is_a_decode_error(self):
        D.Model().apply(0x06, _instant_with_args([(1, 6, struct.pack("<I", 7))]))    # valid
        for val in (b"", b"\x01\x02", b"\x01\x02\x03\x04\x05"):
            with self.assertRaisesRegex(D.DecodeError, "string id arg size"):
                D.Model().apply(0x06, _instant_with_args([(1, 6, val)]))

    def test_severity_bits_decoded_and_reserved_value_rejected(self):
        def events(kind, body):
            return struct.pack("<Q", 1) + struct.pack("<BH", kind, len(body)) + body
        bodies = {
            "Zone": (1, lambda f: struct.pack("<BHHIIQQ", 1, 0, f, 0, 0, 1, 2)),
            "Instant": (2, lambda f: struct.pack("<BHIIQ", 1, f, 0, 0, 5)),
            "Counter": (3, lambda f: struct.pack("<BHIIQd", 1, f, 0, 0, 5, 1.0)),
            "Message": (4, lambda f: struct.pack("<BHIIQ", 1, f, 0, 0, 5) + b"\x00\x00"),
            "Frame": (5, lambda f: struct.pack("<BHIIQ", 1, f, 0, 0, 5)),
            "Flow": (6, lambda f: struct.pack("<BBHHQIQ", 1, 1, f, 0, 7, 0, 5)),
        }
        for name, (kind, body) in bodies.items():
            for sev, expect in enumerate(("info", "warning", "error")):
                m = D.Model()
                m.apply(0x06, events(kind, body((sev << 4) | D.TRUNCATED)))
                rec = m.records[0]
                self.assertEqual((rec["kind"], rec["severity"]), (name, expect))
                self.assertTrue(rec["flags"] & D.TRUNCATED)
            with self.assertRaisesRegex(D.DecodeError, "reserved severity 3"):
                D.Model().apply(0x06, events(kind, body(0x30)))

    def test_system_info_decoded_and_truncation_is_a_decode_error(self):
        def s(text):
            b = text.encode("utf-8")
            return struct.pack("<H", len(b)) + b
        payload = (struct.pack("<H", 3) + s("os") + s("Linux 6.6") + s("cpu") + s("x é")
                   + s("os") + s("later"))
        m = D.Model()
        msg = m.apply(0x10, payload)
        self.assertEqual(msg["entries"], [("os", "Linux 6.6"), ("cpu", "x é"), ("os", "later")])
        self.assertEqual(m.system_info, {"os": "later", "cpu": "x é"})   # last value of a key
        m.apply(0x10, struct.pack("<H", 1) + s("arch") + s("x86_64"))
        self.assertEqual(m.system_info, {"arch": "x86_64"})   # replaces the earlier one
        self.assertEqual(D.Model().apply(0x10, struct.pack("<H", 0))["entries"], [])
        for n in range(len(payload)):   # every truncation: DecodeError, nothing else
            with self.assertRaises(D.DecodeError):
                D.Model().apply(0x10, payload[:n])
        with self.assertRaisesRegex(D.DecodeError, "UTF-8"):
            D.Model().apply(0x10, struct.pack("<H", 1) + s("k") + struct.pack("<H", 2) + b"\xff\xfe")
        with self.assertRaisesRegex(D.DecodeError, "> 4096"):
            D.Model().apply(0x10, struct.pack("<H", 1) + s("k") + s("v" * 4097))

    def _file(self, records):
        path = os.path.join(self.tmp, "f.svkt")
        with open(path, "wb") as f:
            f.write(b"SVKTFILE" + struct.pack("<HHI", 1, 0, 0) + records)
        return path

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="svkt-dec-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_file_record_size_out_of_range_is_a_decode_error(self):
        goodbye = struct.pack("<IIB", 0, 1, 0x0D)
        self.assertTrue(D.read_file(self._file(goodbye))[0].goodbye)
        # size 0 at EOF (used to raise IndexError) and in the middle of the file
        for recs in (struct.pack("<II", 0, 0), struct.pack("<II", 0, 0) + goodbye,
                     struct.pack("<II", 0, 16 * 1024 * 1024 + 1) + b"\x0d"):
            with self.assertRaisesRegex(D.DecodeError, "invalid file record size"):
                D.read_file(self._file(recs))
        # a truncated last record is still tolerated (PROTOCOL 8)
        models = D.read_file(self._file(goodbye + struct.pack("<II", 0, 50) + b"\x06abc"))
        self.assertTrue(models[0].goodbye)


class MutationTests(TracerTestCase):
    """Deterministic mutations of a real capture: only DecodeError is acceptable."""

    def test_mutated_capture_only_raises_decode_error(self):
        with svkt.zone("outer", i=1, s="text", f=1.5, b=True):
            svkt.instant("inst", who="xé")
            svkt.warn("warned", code=3)
            svkt.message("hello")
            svkt.error_message("failed")
            svkt.plot("c", 3.0)
            fid = svkt.new_flow_id()
            svkt.flow_begin(fid)
            svkt.flow_end(fid)
            svkt.frame("f")
        path = os.path.join(self.tmp, "base.svkt")
        svkt.save(path)
        with open(path, "rb") as f:
            base = f.read()
        D.read_file(path)
        # The same messages as a live stream: file records minus their stream id.
        stream = bytearray()
        off = 16
        while off + 8 <= len(base):
            size = struct.unpack_from("<I", base, off + 4)[0]
            stream += base[off + 4:off + 8 + size]
            off += 8 + size
        ref = D.Model()   # sanity: the unmutated stream decodes
        for mtype, payload in D.iter_frames(bytes(stream))[0]:
            ref.apply(mtype, payload)
        self.assertEqual(len(ref.zones("outer")), 1)
        rng = random.Random(1234)
        mpath = os.path.join(self.tmp, "mut.svkt")
        for it in range(1000):
            as_file = it % 2 == 0
            data = bytearray(base if as_file else stream)
            lo = 16 if as_file else 0
            for _ in range(rng.randint(1, 8)):
                op = rng.random()
                pos = rng.randrange(lo, len(data)) if len(data) > lo else lo
                if op < 0.6 and pos < len(data):
                    data[pos] = rng.randrange(256)
                elif op < 0.8:
                    del data[pos:pos + rng.randint(1, 16)]
                else:
                    data[pos:pos] = bytes(rng.randrange(256) for _ in range(rng.randint(1, 8)))
            try:
                if as_file:
                    with open(mpath, "wb") as f:
                        f.write(data)
                    D.read_file(mpath)
                else:
                    m = D.Model()
                    frames, _ = D.iter_frames(bytes(data))
                    for mtype, payload in frames:
                        m.apply(mtype, payload)
            except D.DecodeError:
                pass


if __name__ == "__main__":
    unittest.main()

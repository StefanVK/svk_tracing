"""Pure-Python reference CONSUMER / decoder for SVKT (tests only).

Independent of the producer implementation (does not import svkt): decodes the
stream header, every message type and every record kind per docs/PROTOCOL.md,
strictly validating sizes so that encoding bugs in the producer surface as
DecodeError. Also reads .svkt files.
"""

import socket
import struct
import time


class DecodeError(Exception):
    pass


MSG_NAMES = {
    0x01: "Hello", 0x02: "ClockSync", 0x03: "StringDef", 0x04: "SourceLocDef",
    0x05: "TrackDef", 0x06: "Events", 0x07: "Dropped", 0x08: "HistoryBegin",
    0x09: "HistoryEnd", 0x0A: "TrackEnd", 0x0B: "Pong", 0x0C: "Response",
    0x0D: "Goodbye", 0x0E: "Error", 0x0F: "TierCoverage", 0x10: "SystemInfo", 0x20: "TimeOffset",
    0x21: "StreamAlignment",
}
REC_NAMES = {1: "Zone", 2: "Instant", 3: "Counter", 4: "Message", 5: "Frame", 6: "Flow",
             7: "FiberSlice", 8: "OpenZone"}

HAS_ARGS, TRUNCATED, HAS_FLOWS, CROSS_CONTEXT = 0x1, 0x2, 0x4, 0x8
SEVERITY_MASK, SEVERITY_SHIFT = 0x30, 4      # revision 2: 0 Info, 1 Warning, 2 Error
SEVERITY_NAMES = ("info", "warning", "error")


class R:
    """Strict little-endian reader."""

    def __init__(self, data, what="message"):
        self.d = bytes(data)
        self.p = 0
        self.what = what

    def take(self, n):
        if self.p + n > len(self.d):
            raise DecodeError("%s: need %d bytes at %d, have %d" % (self.what, n, self.p, len(self.d)))
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def unpack(self, fmt):
        s = struct.Struct("<" + fmt)
        return s.unpack(self.take(s.size))

    def u8(self):
        return self.unpack("B")[0]

    def u16(self):
        return self.unpack("H")[0]

    def u32(self):
        return self.unpack("I")[0]

    def u64(self):
        return self.unpack("Q")[0]

    def str(self):
        n = self.u16()
        b = self.take(n)
        try:
            return b.decode("utf-8")
        except UnicodeDecodeError as e:
            raise DecodeError("%s: invalid UTF-8 in str: %s" % (self.what, e))

    def remaining(self):
        return len(self.d) - self.p

    def done(self):
        if self.p != len(self.d):
            raise DecodeError("%s: %d unexpected trailing bytes" % (self.what, len(self.d) - self.p))


def iter_frames(buf):
    """Yields (type, payload) for complete frames; returns bytes consumed via .consumed."""
    off = 0
    out = []
    while len(buf) - off >= 4:
        size = struct.unpack_from("<I", buf, off)[0]
        if size < 1 or size > 16 * 1024 * 1024:
            raise DecodeError("invalid frame size %d" % size)
        if len(buf) - off < 4 + size:
            break
        out.append((buf[off + 4], bytes(buf[off + 5:off + 4 + size])))
        off += 4 + size
    return out, off


def decode_args(r):
    block_size = r.u16()
    block = R(r.take(block_size), "args block")
    count = block.u8()
    args = []
    for _ in range(count):
        key, typ, vsize = block.unpack("IBH")
        val = block.take(vsize)
        if typ == 1:
            if vsize != 8:
                raise DecodeError("i64 arg size %d" % vsize)
            v = struct.unpack("<q", val)[0]
        elif typ == 2:
            if vsize != 8:
                raise DecodeError("u64 arg size %d" % vsize)
            v = struct.unpack("<Q", val)[0]
        elif typ == 3:
            if vsize != 8:
                raise DecodeError("f64 arg size %d" % vsize)
            v = struct.unpack("<d", val)[0]
        elif typ == 4:
            if vsize != 1 or val[0] > 1:
                raise DecodeError("bool arg")
            v = bool(val[0])
        elif typ == 5:
            if vsize > 4096:
                raise DecodeError("inline string arg too long: %d" % vsize)
            try:
                v = val.decode("utf-8")
            except UnicodeDecodeError as e:
                raise DecodeError("invalid UTF-8 in inline string arg: %s" % e)
        elif typ == 6:
            if vsize != 4:
                raise DecodeError("string id arg size %d" % vsize)
            v = ("strid", struct.unpack("<I", val)[0])
        else:
            v = ("unknown", typ, val)
        args.append((key, typ, v))
    block.done()
    return args


def decode_flows(r):
    n = r.u8()
    return [r.unpack("BQ") for _ in range(n)]


def decode_record(kind, body):
    r = R(body, "record %s" % REC_NAMES.get(kind, kind))
    if kind == 1:
        level, depth, flags, loc, name, t0, t1 = r.unpack("BHHIIQQ")
        rec = dict(kind="Zone", level=level, depth=depth, flags=flags, loc=loc, name_id=name,
                   t_begin=t0, t_end=t1)
        rec["flows"] = decode_flows(r) if flags & HAS_FLOWS else []
        rec["args"] = decode_args(r) if flags & HAS_ARGS else []
    elif kind == 2:
        level, flags, loc, name, t = r.unpack("BHIIQ")
        rec = dict(kind="Instant", level=level, flags=flags, loc=loc, name_id=name, t=t)
        rec["flows"] = decode_flows(r) if flags & HAS_FLOWS else []
        rec["args"] = decode_args(r) if flags & HAS_ARGS else []
    elif kind == 3:
        level, flags, loc, name, t, value = r.unpack("BHIIQd")
        rec = dict(kind="Counter", level=level, flags=flags, loc=loc, name_id=name, t=t, value=value)
    elif kind == 4:
        level, flags, loc, color, t = r.unpack("BHIIQ")
        text = r.str()
        if len(text.encode("utf-8")) > 4096:
            raise DecodeError("message text > 4096 bytes")
        rec = dict(kind="Message", level=level, flags=flags, loc=loc, color=color, t=t, text=text)
    elif kind == 5:
        level, flags, loc, name, t = r.unpack("BHIIQ")
        rec = dict(kind="Frame", level=level, flags=flags, loc=loc, name_id=name, t=t)
    elif kind == 6:
        phase, level, flags, depth, fid, name, t = r.unpack("BBHHQIQ")
        if phase not in (1, 2, 3):
            raise DecodeError("flow phase %d" % phase)
        rec = dict(kind="Flow", phase=phase, level=level, flags=flags, depth=depth, flow_id=fid,
                   name_id=name, t=t)
    elif kind == 7:
        fiber, depth, t0, t1 = r.unpack("QHQQ")
        rec = dict(kind="FiberSlice", fiber=fiber, depth=depth, t_begin=t0, t_end=t1)
    elif kind == 8:
        level, depth, loc, name, t0 = r.unpack("BHIIQ")
        rec = dict(kind="OpenZone", level=level, depth=depth, loc=loc, name_id=name, t_begin=t0)
    else:
        return dict(kind="unknown", raw_kind=kind)
    r.done()
    if "flags" in rec:
        sev = (rec["flags"] & SEVERITY_MASK) >> SEVERITY_SHIFT
        if sev >= len(SEVERITY_NAMES):
            # Reserved (consumers show it as Error); a producer never sends it.
            raise DecodeError("reserved severity %d" % sev)
        rec["severity"] = SEVERITY_NAMES[sev]
    return rec


def decode_events(payload):
    r = R(payload, "Events")
    track = r.u64()
    recs = []
    while r.remaining():
        kind, size = r.unpack("BH")
        body = r.take(size)
        rec = decode_record(kind, body)
        rec["track"] = track
        recs.append(rec)
    return track, recs


def decode_message(mtype, payload):
    name = MSG_NAMES.get(mtype, "unknown")
    r = R(payload, name)
    m = {"type": name}
    if mtype == 0x01:
        (m["protocol_version"], m["minor_revision"], m["capabilities"], m["pid"],
         m["instance_id"], m["ns_per_tick"]) = r.unpack("HIQIQd")
        m["process_name"] = r.str()
        m["host_name"] = r.str()
        m["clock_domain_id"] = r.str()
        m["client_library"] = r.str()
    elif mtype == 0x02:
        m["ticks"], m["monotonic_ns"], m["realtime_ns"] = r.unpack("QQQ")
    elif mtype == 0x03:
        m["id"] = r.u32()
        m["text"] = r.str()
        if len(m["text"].encode("utf-8")) > 4096:
            raise DecodeError("StringDef > 4096 bytes")
    elif mtype == 0x04:
        (m["id"], m["name_str"], m["function_str"], m["file_str"], m["line"], m["color"],
         m["level"]) = r.unpack("IIIIIIB")
    elif mtype == 0x05:
        m["track_id"], m["track_kind"], m["os_thread_id"], m["parent_track"], m["t_create"] = \
            r.unpack("QBQQQ")
        m["name"] = r.str()
    elif mtype == 0x06:
        m["track_id"], m["records"] = decode_events(payload)
        return m
    elif mtype == 0x07:
        m["source_track"], m["count"], m["t_from"], m["t_to"] = r.unpack("QQQQ")
    elif mtype == 0x08:
        m["reason"] = r.u8()
    elif mtype == 0x09 or mtype == 0x0D:
        pass
    elif mtype == 0x0A:
        m["track_id"], m["t"] = r.unpack("QQ")
    elif mtype == 0x0B:
        m["token"], m["consumer_ns"], m["ticks"], m["monotonic_ns"], m["realtime_ns"] = \
            r.unpack("QQQQQ")
    elif mtype == 0x0C:
        m["request_id"], m["status"] = r.unpack("IB")
        m["message"] = r.str()
    elif mtype == 0x0E:
        m["code"] = r.u32()
        m["message"] = r.str()
    elif mtype == 0x0F:
        (m["source_track"], m["tier"], m["min_level"], m["t_first"], m["t_last"],
         m["discarded"]) = r.unpack("QBBQQQ")
    elif mtype == 0x10:
        entries = []
        for _ in range(r.u16()):
            key = r.str()
            value = r.str()
            if len(key.encode("utf-8")) > 4096 or len(value.encode("utf-8")) > 4096:
                raise DecodeError("SystemInfo string > 4096 bytes")
            entries.append((key, value))
        m["entries"] = entries
    else:
        m["raw_type"] = mtype
        return m
    r.done()
    return m


class Model:
    """Applies decoded messages; resolves names; checks definitions-before-use."""

    def __init__(self):
        self.messages = []
        self.hello = None
        self.system_info = None  # {key: value} of the latest SystemInfo (last value of a key wins)
        self.clock = []
        self.strings = {}
        self.locs = {}
        self.tracks = {}
        self.records = []        # all event records (with resolved "name" where applicable)
        self.open_sets = {}      # track -> latest OpenZone set
        self.coverage = []
        self.dropped = []
        self.track_ends = {}
        self.pongs = []
        self.responses = []
        self.errors = []
        self.goodbye = False
        self.history_begin = None
        self.history_end_index = None   # index into self.records at HistoryEnd
        self.undefined = []      # references used before their definition

    def _name(self, rec):
        nid = rec.get("name_id", 0)
        if nid:
            if nid not in self.strings:
                self.undefined.append(("string", nid))
                return "<str %d>" % nid
            return self.strings[nid]
        loc = rec.get("loc", 0)
        if loc:
            if loc not in self.locs:
                self.undefined.append(("loc", loc))
                return "<loc %d>" % loc
            return self.strings.get(self.locs[loc]["name_str"], "<str?>")
        return None

    def apply(self, mtype, payload):
        m = decode_message(mtype, payload)
        self.messages.append(m)
        t = m["type"]
        if t == "Hello":
            self.hello = m
        elif t == "SystemInfo":
            # PROTOCOL 4: replaces any earlier SystemInfo of the stream.
            self.system_info = dict(m["entries"])
        elif t == "ClockSync":
            self.clock.append((m["ticks"], m["monotonic_ns"], m["realtime_ns"]))
        elif t == "StringDef":
            self.strings[m["id"]] = m["text"]
        elif t == "SourceLocDef":
            for k in ("name_str", "function_str", "file_str"):
                if m[k] and m[k] not in self.strings:
                    self.undefined.append(("string", m[k]))
            self.locs[m["id"]] = m
        elif t == "TrackDef":
            self.tracks[m["track_id"]] = m
        elif t == "Events":
            if m["track_id"] not in self.tracks:
                self.undefined.append(("track", m["track_id"]))
            opens = []
            for rec in m["records"]:
                if "name_id" in rec or "loc" in rec:
                    rec["name"] = self._name(rec)
                if rec.get("args"):
                    resolved = {}
                    for key, _typ, v in rec["args"]:
                        if key not in self.strings:
                            self.undefined.append(("string", key))
                        resolved[self.strings.get(key, "<str %d>" % key)] = v
                    rec["args_d"] = resolved
                else:
                    rec["args_d"] = {}
                if rec["kind"] == "FiberSlice" and rec["fiber"] not in self.tracks:
                    self.undefined.append(("track", rec["fiber"]))
                if rec["kind"] == "OpenZone":
                    opens.append(rec)
                else:
                    self.records.append(rec)
            if opens:
                self.open_sets[m["track_id"]] = opens
            elif not m["records"]:
                # PROTOCOL 5.1: an Events message without records is an empty OpenZone set.
                self.open_sets[m["track_id"]] = []
        elif t == "TierCoverage":
            self.coverage.append(m)
        elif t == "Dropped":
            self.dropped.append(m)
        elif t == "TrackEnd":
            self.track_ends[m["track_id"]] = m["t"]
        elif t == "Pong":
            self.pongs.append(m)
        elif t == "Response":
            self.responses.append(m)
        elif t == "Error":
            self.errors.append(m)
        elif t == "Goodbye":
            self.goodbye = True
        elif t == "HistoryBegin":
            self.history_begin = m["reason"]
        elif t == "HistoryEnd":
            self.history_end_index = len(self.records)
        return m

    # convenience
    def of_kind(self, kind):
        return [r for r in self.records if r["kind"] == kind]

    def zones(self, name=None):
        return [r for r in self.records if r["kind"] == "Zone" and (name is None or r["name"] == name)]

    def track_name(self, track):
        t = self.tracks.get(track)
        return t["name"] if t else None


def read_file(path):
    """Reads a .svkt file -> {stream_id: Model}. Tolerates a truncated last record."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 16 or data[:8] != b"SVKTFILE":
        raise DecodeError("not an SVKT file")
    version = struct.unpack_from("<H", data, 8)[0]
    if version != 1:
        raise DecodeError("file version %d" % version)
    off = 16
    models = {}
    while off + 8 <= len(data):
        sid, size = struct.unpack_from("<II", data, off)
        if size < 1 or size > 16 * 1024 * 1024:
            raise DecodeError("invalid file record size %d at offset %d" % (size, off))
        if off + 8 + size > len(data):
            break  # truncated last record
        mtype = data[off + 8]
        payload = data[off + 9:off + 8 + size]
        models.setdefault(sid, Model()).apply(mtype, payload)
        off += 8 + size
    return models


class Consumer:
    """Minimal blocking TCP consumer used by the tests."""

    def __init__(self, port, host="127.0.0.1", timeout=5.0, version=1, role=1, send_header=True,
                 rcvbuf=None):
        if rcvbuf:
            # A small receive buffer (set before connecting): a consumer that stops
            # reading backpressures the producer after little data.
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
            self.sock.settimeout(timeout)
            self.sock.connect((host, port))
        else:
            self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = bytearray()
        self.model = Model()
        self.header = None
        self.closed = False
        if send_header:
            self.sock.sendall(b"SVKT" + struct.pack("<HH", version, role))

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def send(self, mtype, payload=b""):
        self.sock.sendall(struct.pack("<IB", len(payload) + 1, mtype) + payload)

    def ping(self, token=1, consumer_ns=None):
        if consumer_ns is None:
            consumer_ns = time.perf_counter_ns()
        self.send(0x81, struct.pack("<QQ", token, consumer_ns))

    def save_request(self, request_id, fmt=0, tag=""):
        t = tag.encode("utf-8")
        self.send(0x82, struct.pack("<IBH", request_id, fmt, len(t)) + t)

    def set_stream_level(self, level):
        self.send(0x83, bytes((level,)))

    def bye(self):
        self.send(0x84)

    def pump(self, timeout=0.2):
        """Reads whatever arrives within timeout and applies it. Returns False on EOF."""
        if self.closed:
            return False
        self.sock.settimeout(timeout)
        try:
            data = self.sock.recv(1 << 20)
        except socket.timeout:
            return True
        except OSError:
            self.closed = True
            return False
        if not data:
            self.closed = True
            return False
        self.buf += data
        if self.header is None:
            if len(self.buf) < 8:
                return True
            magic, ver, role = struct.unpack_from("<4sHH", self.buf, 0)
            self.header = (magic, ver, role)
            del self.buf[:8]
        frames, used = iter_frames(self.buf)
        del self.buf[:used]
        for mtype, payload in frames:
            self.model.apply(mtype, payload)
        return True

    def wait_for(self, pred, timeout=5.0, ping_every=None):
        deadline = time.monotonic() + timeout
        next_ping = time.monotonic()
        while time.monotonic() < deadline:
            if pred(self.model):
                return True
            if ping_every is not None and time.monotonic() >= next_ping:
                try:
                    self.ping()
                except OSError:
                    pass
                next_ping = time.monotonic() + ping_every
            if not self.pump(0.05) and not pred(self.model):
                return pred(self.model)
        return pred(self.model)

    def wait_closed(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if not self.pump(0.1):
                return True
        return False

"""Converts recorded tuples into SVKT wire messages (PROTOCOL 4/5).

One Encoder per connection or per saved file: string ids, source-location
definitions and track definitions are scoped to it. Definitions are always
written to the output before the Events message that references them: events
are buffered per track and flushed after the definitions they needed.
"""

import struct

from . import _proto as P
from . import _core as C
from . import _sysinfo

_ZONE = struct.Struct("<BHHIIQQ")      # level depth flags loc name t_begin t_end
_INSTANT = struct.Struct("<BHIIQ")     # level flags loc name t
_COUNTER = struct.Struct("<BHIIQd")    # level flags loc name t value
_MESSAGE = struct.Struct("<BHIIQ")     # level flags loc color t (+ str)
_FRAME = struct.Struct("<BHIIQ")       # level flags loc name t
_FLOW = struct.Struct("<BBHHQIQ")      # phase level flags depth flow_id name t
_SLICE = struct.Struct("<QHQQ")        # fiber depth t_begin t_end
_OPEN = struct.Struct("<BHIIQ")        # level depth loc name t_begin
_ARG_HDR = struct.Struct("<IBH")       # key type value_size
_FLOW_ENT = struct.Struct("<BQ")
_HELLO = struct.Struct("<HIQIQd")
_CLOCK = struct.Struct("<QQQ")
_LOCDEF = struct.Struct("<IIIIIIB")
_TRACKDEF = struct.Struct("<QBQQQ")
_COVERAGE = struct.Struct("<QBBQQQ")
_DROPPED = struct.Struct("<QQQQ")
_TRACKEND = struct.Struct("<QQ")
_PONG = struct.Struct("<QQQQQ")
_RESPONSE = struct.Struct("<IB")
_ERROR = struct.Struct("<I")

I64_MIN = -(1 << 63)
I64_LIM = 1 << 63
U64_LIM = 1 << 64

MAX_INTERN_ENTRIES = 65536
MAX_INTERN_BYTES = 8 << 20
MAX_TRACKS_SENT = 65536       # defined-tracks memo; forgotten (and re-sent) beyond this
MAX_ANNOUNCE_STR = 256        # announcement strings, as the C++ client (fits one datagram)


def hello_payload(tr):
    caps = P.CAP_SET_STREAM_LEVEL | P.CAP_OPEN_ZONES | P.CAP_PING_PONG
    # PROTOCOL 6: loopback peers are gated by allow_remote_save, others by
    # allow_remote_save_from_network; advertise if any peer may save.
    if tr.cfg.allow_remote_save or tr.cfg.allow_remote_save_from_network:
        caps |= P.CAP_SAVE_REQUEST
    out = _HELLO.pack(P.VERSION, P.MINOR_REVISION, caps, tr.pid & 0xFFFFFFFF,
                      tr.instance_id, 1.0)
    for s in (tr.process_name, tr.host_name, tr.clock_domain_id, C.CLIENT_LIBRARY):
        out += P.pack_str(s, 0xFFFF)[0]
    return out


def system_info_payload(info=None):
    """SystemInfo (PROTOCOL 4): u16 count, then (str key, str value) pairs.
    ``info``: the entries (default: the machine's, then the application's)."""
    if info is None:
        info = _sysinfo.entries()
    out = P.S_U16.pack(len(info))
    for k, v in info:
        out += P.pack_str(k)[0] + P.pack_str(v)[0]
    return out


def announcement(tr, port, busy):
    """PROTOCOL 7.1 announcement bytes (also the registry file content)."""
    out = P.ANNOUNCE_MAGIC + struct.pack("<HHIQB", P.VERSION, port, tr.pid & 0xFFFFFFFF,
                                         tr.instance_id, 1 if busy else 0)
    for s in (tr.process_name, tr.host_name, tr.clock_domain_id):
        out += P.pack_str(s, MAX_ANNOUNCE_STR)[0]
    return out


def pong(token, consumer_ns, sample):
    return P.frame(P.MSG_PONG, _PONG.pack(token, consumer_ns, sample[0], sample[1], sample[2]))


def response(request_id, status, msg):
    return P.frame(P.MSG_RESPONSE, _RESPONSE.pack(request_id & 0xFFFFFFFF, status)
                   + P.pack_str(msg)[0])


def error(code, msg):
    return P.frame(P.MSG_ERROR, _ERROR.pack(code) + P.pack_str(msg)[0])


def auth_request(nonce, methods):
    """AuthRequest (PROTOCOL 3.3): nonce[32] · u8 method_count · methods (ascending)."""
    return P.frame(P.MSG_AUTH_REQUEST, bytes(nonce) + bytes((len(methods),)) + bytes(methods))


def int_text(v):
    """Decimal text of an int of any size. Python refuses str() of ints with
    more than ~4300 digits (ValueError); those are written in hex instead.
    The caller truncates to MAX_TEXT_BYTES."""
    try:
        return str(v)
    except ValueError:
        return hex(v)


def _rec_end(rec):
    """Latest time covered by a record."""
    k = rec[0]
    if k == P.REC_ZONE or k == P.REC_FIBER_SLICE:
        return rec[5]
    return rec[4]


class Encoder:
    def __init__(self, tracer, min_level=0):
        self.tr = tracer
        self.out = bytearray()
        self.min_level = min_level
        self._strings = {}            # text -> (id, truncated)
        self._string_bytes = 0
        self._next_str = 1
        self._locs_sent = set()
        self._tracks_sent = set()
        self._pending = {}            # track -> bytearray of encoded records
        self.records = 0
        self.bad_records = 0          # records that could not be encoded (skipped)
        self.system_info_version = None   # _sysinfo version of the last SystemInfo written

    # ------------------------------------------------------------------ output
    def take(self):
        """Flushes pending events and returns the accumulated bytes."""
        self.flush()
        b = bytes(self.out)
        self.out = bytearray()
        return b

    def _msg(self, msg_type, payload):
        self.out += P.S_MSG_HDR.pack(len(payload) + 1, msg_type)
        self.out += payload

    def flush(self):
        if not self._pending:
            return
        for track, buf in self._pending.items():
            if buf:
                self.out += P.S_MSG_HDR.pack(len(buf) + 9, P.MSG_EVENTS)
                self.out += P.S_U64.pack(track)
                self.out += buf
        self._pending = {}

    def _events_buf(self, track):
        buf = self._pending.get(track)
        if buf is None:
            self.track_def(track)
            buf = self._pending[track] = bytearray()
        elif len(buf) >= P.EVENTS_SPLIT_SIZE:
            self.out += P.S_MSG_HDR.pack(len(buf) + 9, P.MSG_EVENTS)
            self.out += P.S_U64.pack(track)
            self.out += buf
            buf = self._pending[track] = bytearray()
        return buf

    # ------------------------------------------------------------------ definitions
    def sid(self, text):
        """Interned string id (StringDef emitted on first use). Returns (id, truncated)."""
        e = self._strings.get(text)
        if e is not None:
            return e
        if len(self._strings) >= MAX_INTERN_ENTRIES or self._string_bytes >= MAX_INTERN_BYTES:
            # Bounded intern table: forget everything; ids are never reused, so
            # ids already referenced stay valid at the consumer.
            self._strings.clear()
            self._string_bytes = 0
        i = self._next_str
        self._next_str = (i + 1) & 0xFFFFFFFF or 1
        b, trunc = P.pack_str(text)
        self._msg(P.MSG_STRING_DEF, P.S_U32.pack(i) + b)
        e = (i, trunc)
        self._strings[text] = e
        self._string_bytes += len(b) + 64
        return e

    def loc_def(self, lid):
        if lid == 0 or lid in self._locs_sent:
            return
        locs = self.tr.locs
        if lid > len(locs):
            return
        name, function, file, line, color, level = locs[lid - 1][:6]
        self._msg(P.MSG_SOURCE_LOC_DEF, _LOCDEF.pack(
            lid, self.sid(name)[0], self.sid(function)[0] if function else 0,
            self.sid(file)[0] if file else 0, line, color, level))
        self._locs_sent.add(lid)

    def track_def(self, track, force=False):
        sent = self._tracks_sent
        if not force and track in sent:
            return
        if len(sent) >= MAX_TRACKS_SENT:
            # Bounded memo: forgetting only means a TrackDef may be sent again.
            sent.clear()
        sent.add(track)
        info = self.tr.track_info(track)
        if info is None:
            kind, os_tid, parent, t_create, name = P.TRACK_CUSTOM, 0, 0, 0, "track %d" % track
        else:
            kind, os_tid, parent, t_create, name = info[0], info[1], info[2], info[3], info[4]
            if kind == P.TRACK_FIBER and not name:
                name = "fiber %d" % track
        self._msg(P.MSG_TRACK_DEF, _TRACKDEF.pack(track, kind, os_tid & P.U64_MASK, parent,
                                                  t_create) + P.pack_str(name)[0])

    # ------------------------------------------------------------------ messages
    def hello(self):
        """Hello, then SystemInfo (PROTOCOL 3.1 / 8: right after Hello, also in files)."""
        self._msg(P.MSG_HELLO, hello_payload(self.tr))
        self.system_info()

    def system_info(self):
        """A complete SystemInfo of the current entries (also resent live when they
        change, PROTOCOL 4). Remembers the version it describes: the entries and
        the version are taken together, so a change made after this is newer."""
        version, info = _sysinfo.snapshot()
        self._msg(P.MSG_SYSTEM_INFO, system_info_payload(info))
        self.system_info_version = version

    def clock_sync(self, s):
        self._msg(P.MSG_CLOCK_SYNC, _CLOCK.pack(s[0], s[1], s[2]))

    def history_begin(self, reason):
        self._msg(P.MSG_HISTORY_BEGIN, bytes((reason,)))

    def history_end(self):
        self.flush()
        self._msg(P.MSG_HISTORY_END, b"")

    def goodbye(self):
        self.flush()
        self._msg(P.MSG_GOODBYE, b"")

    def track_end(self, track, t):
        self.flush()
        self.track_def(track)
        self._msg(P.MSG_TRACK_END, _TRACKEND.pack(track, t))
        # An ended track is not referenced again: forget it (bounded memory under
        # thread / task churn; like the C++ encoder's forget_track).
        self._tracks_sent.discard(track)

    def reconcile_tracks(self, alive):
        """After TrackEnd / TrackDef pseudo-records were lost for this live
        stream (``Tracer.take_live``): every track defined on this connection
        that is not in ``alive`` gets its TrackEnd (its end time if still
        known, else 0, "unknown") and is forgotten; every other one is defined
        again, which also carries a rename whose TrackDef was lost. Called right
        after the records of the same take, so each TrackEnd still follows the
        track's records; a TrackEnd already sent in that take forgot the track,
        so none is sent twice."""
        self.flush()
        sent = self._tracks_sent
        ended = self.tr.ended_tracks
        for track in sorted(sent):
            if track in alive:
                self.track_def(track, force=True)
            else:
                info = ended.get(track)
                self._msg(P.MSG_TRACK_END, _TRACKEND.pack(track, info[5] if info is not None else 0))
                sent.discard(track)

    def dropped(self, drops):
        """drops: {src_track: (count, t_from, t_to)}"""
        if not drops:
            return
        self.flush()
        for src, (count, t0, t1) in drops.items():
            self.track_def(src)
            self._msg(P.MSG_DROPPED, _DROPPED.pack(src, count, t0, t1))

    def tier_coverage(self, history, discards):
        """TierCoverage per (source thread, tier) for the retained history, like
        the C++ client: the range of the end times of the thread's records
        retained in the tier, extended by the end times of the records discarded
        on entry to it. The discarded part starts after the thread's newest
        record retained in an older tier (ranges do not overlap the older tiers'
        data) and after the records that aged out of the last tier (it never
        claims detail for time whose data is gone). Per source thread the tiers
        are FIFOs in end time order, so this covers exactly the spans whose
        missing records were discarded below the tier's min_level.

        history: [(tier, records)]; discards: {(src, tier): (count, t_first,
        t_last)} plus None -> aged-out bound (Tracer.snapshot)."""
        levels = self.tr.tier_levels
        ranges = {}
        for k, recs in history:
            for r in recs:
                key = (r[3], k)
                e = _rec_end(r)
                cur = ranges.get(key)
                if cur is None:
                    ranges[key] = [e, e]
                elif e < cur[0]:
                    cur[0] = e
                elif e > cur[1]:
                    cur[1] = e
        aged_before = discards.get(None, 0)
        srcs = {key[0] for key in ranges}
        srcs.update(key[0] for key, d in discards.items() if key is not None and d[0])
        out = []
        for src in srcs:
            floor = 0   # newest retained end time of this thread in older tiers
            for k in range(len(levels) - 1, -1, -1):
                r = ranges.get((src, k))
                lo, hi = r if r is not None else (U64_LIM, 0)
                d = discards.get((src, k))
                count = d[0] if d is not None else 0
                if count:
                    d0 = max(d[1], floor + 1 if floor else 0, aged_before + 1 if aged_before else 0)
                    if d0 <= d[2]:
                        lo = min(lo, d0)
                        hi = max(hi, d[2])
                if lo <= hi:
                    out.append((src, k, lo, hi, count))
                if r is not None and r[1] > floor:
                    floor = r[1]
        out.sort(key=lambda x: (x[0], -x[1]))
        for src, k, lo, hi, count in out:
            self.track_def(src)
            self._msg(P.MSG_TIER_COVERAGE, _COVERAGE.pack(src, k, levels[k], lo, hi, count))

    def open_zones(self, snapshot, allow_empty=True):
        """snapshot: [(track, [(level, depth, loc, name, t_begin), ...])]. Each
        track's set is emitted as one complete Events message. A set that is
        empty (no entries, or all below the stream level) is sent as an Events
        message without records, which PROTOCOL 5.1 defines as "no open zones".
        A track with an empty entry list must have had a set sent before on this
        connection (it is not defined again)."""
        self.flush()
        for track, entries in snapshot:
            buf = bytearray()
            for level, depth, lid, name, t0 in entries:
                if level < self.min_level:
                    continue
                self.loc_def(lid)
                nid = self.sid(name)[0] if name is not None else 0
                body = _OPEN.pack(level, depth, lid, nid, t0)
                buf += P.S_REC_HDR.pack(P.REC_OPEN_ZONE, len(body))
                buf += body
            if buf or allow_empty:
                if entries:
                    self.track_def(track)
                # else: the "none open any more" set for a track whose earlier set,
                # sent with its TrackDef on this connection, the consumer has. The
                # track may have ended since (TrackEnd sent and forgotten): do not
                # define it again (a TrackDef after its TrackEnd; ended fibers would
                # pile up in _tracks_sent under task churn).
                self.out += P.S_MSG_HDR.pack(len(buf) + 9, P.MSG_EVENTS)
                self.out += P.S_U64.pack(track)
                self.out += buf

    # ------------------------------------------------------------------ records
    def records_(self, recs):
        """Encodes a sequence of records (skipping those below min_level). A
        record that cannot be encoded is skipped instead of failing the whole
        stream / save (each record is packed completely before it is added)."""
        enc = self.encode
        for r in recs:
            try:
                enc(r)
            except Exception:  # noqa: BLE001 - never let one record poison a stream
                self.bad_records += 1

    def encode(self, r):
        kind = r[0]
        if kind >= C.K_TRACK_END:
            if kind == C.K_TRACK_END:
                self.track_end(r[2], r[4])
            elif kind == C.K_TRACK_DEF:
                self.track_def(r[2], force=True)
            return
        if r[1] < self.min_level:
            return
        if kind == P.REC_ZONE:
            self._zone(r)
        elif kind == P.REC_FIBER_SLICE:
            self.track_def(r[6])
            body = _SLICE.pack(r[6], r[7] & 0xFFFF, r[4], r[5])
            buf = self._events_buf(r[2])
            buf += P.S_REC_HDR.pack(P.REC_FIBER_SLICE, len(body))
            buf += body
        elif kind == P.REC_INSTANT:
            self._instant(r)
        elif kind == P.REC_COUNTER:
            nid, trunc = self.sid(r[5])
            body = _COUNTER.pack(r[1], P.FLAG_TRUNCATED if trunc else 0, 0, nid, r[4], r[6])
            buf = self._events_buf(r[2])
            buf += P.S_REC_HDR.pack(P.REC_COUNTER, len(body))
            buf += body
        elif kind == P.REC_MESSAGE:
            lid = r[6]
            self.loc_def(lid)
            text, trunc = P.pack_str(r[8])
            flags = r[5] | (P.FLAG_TRUNCATED if trunc else 0)
            body = _MESSAGE.pack(r[1], flags, lid, r[7], r[4]) + text
            buf = self._events_buf(r[2])
            buf += P.S_REC_HDR.pack(P.REC_MESSAGE, len(body))
            buf += body
        elif kind == P.REC_FRAME:
            nid, trunc = self.sid(r[5])
            body = _FRAME.pack(r[1], P.FLAG_TRUNCATED if trunc else 0, 0, nid, r[4])
            buf = self._events_buf(r[2])
            buf += P.S_REC_HDR.pack(P.REC_FRAME, len(body))
            buf += body
        elif kind == P.REC_FLOW:
            nid, trunc = self.sid(r[8]) if r[8] is not None else (0, False)
            body = _FLOW.pack(r[5], r[1], P.FLAG_TRUNCATED if trunc else 0, r[7] & 0xFFFF,
                              r[6], nid, r[4])
            buf = self._events_buf(r[2])
            buf += P.S_REC_HDR.pack(P.REC_FLOW, len(body))
            buf += body
        else:
            return
        self.records += 1

    def _name_id(self, lid, name):
        """(string id, truncated) of a record's runtime name; without one the
        record shows its source location's name, truncated if that is."""
        self.loc_def(lid)
        if name is None:
            locs = self.tr.locs
            return 0, (0 < lid <= len(locs) and locs[lid - 1][6])
        return self.sid(name)

    def _zone(self, r):
        # (kind, level, track, src, t0, t1, depth, flags, loc, name, flows, args)
        nid, trunc = self._name_id(r[8], r[9])
        flags = r[7] & ~(P.FLAG_HAS_ARGS | P.FLAG_HAS_FLOWS)
        if trunc:
            flags |= P.FLAG_TRUNCATED
        tail, tflags = self._tail(r[10], r[11], P.MAX_RECORD_BODY - _ZONE.size)
        flags |= tflags
        body = _ZONE.pack(r[1], r[6] & 0xFFFF, flags, r[8], nid, r[4], r[5]) + tail
        buf = self._events_buf(r[2])
        buf += P.S_REC_HDR.pack(P.REC_ZONE, len(body))
        buf += body

    def _instant(self, r):
        # (kind, level, track, src, t, flags, loc, name, flows, args)
        nid, trunc = self._name_id(r[6], r[7])
        flags = r[5] & ~(P.FLAG_HAS_ARGS | P.FLAG_HAS_FLOWS)
        if trunc:
            flags |= P.FLAG_TRUNCATED
        tail, tflags = self._tail(r[8], r[9], P.MAX_RECORD_BODY - _INSTANT.size)
        flags |= tflags
        body = _INSTANT.pack(r[1], flags, r[6], nid, r[4]) + tail
        buf = self._events_buf(r[2])
        buf += P.S_REC_HDR.pack(P.REC_INSTANT, len(body))
        buf += body

    def _tail(self, flows, args, budget):
        """Flows block + args block within ``budget`` bytes. Returns (bytes, flags).
        ``flows`` / ``args`` are flat tuples (phase, id, ...) / (key, value, ...)."""
        out = b""
        flags = 0
        if flows:
            nf = len(flows) >> 1
            n = min(nf, 255, (budget - 1) // _FLOW_ENT.size)
            if n < nf:
                flags |= P.FLAG_TRUNCATED
            if n > 0:
                pack = _FLOW_ENT.pack
                out = bytes((n,)) + b"".join(pack(flows[2 * i], flows[2 * i + 1])
                                             for i in range(n))
                flags |= P.FLAG_HAS_FLOWS
                budget -= len(out)
        if args and budget >= 3:
            block, trunc, count = self._args_block(args, budget)
            if trunc:
                flags |= P.FLAG_TRUNCATED
            if count:
                out += block
                flags |= P.FLAG_HAS_ARGS
        elif args:
            flags |= P.FLAG_TRUNCATED
        return out, flags

    def _args_block(self, args, budget):
        parts = []
        size = 3            # u16 block_size + u8 count
        trunc = False
        n = 0
        for i in range(0, len(args) - 1, 2):
            k = args[i]
            v = args[i + 1]
            if n == 255:
                trunc = True
                break
            kid, kt = self.sid(k)
            trunc |= kt
            c = v.__class__
            if c is bool:
                t, val = P.ARG_BOOL, (b"\x01" if v else b"\x00")
            elif c is int:
                if I64_MIN <= v < I64_LIM:
                    t, val = P.ARG_I64, P.S_I64.pack(v)
                elif I64_LIM <= v < U64_LIM:
                    t, val = P.ARG_U64, P.S_U64.pack(v)
                else:
                    val = int_text(v).encode("ascii")
                    if len(val) > P.MAX_TEXT_BYTES:
                        val = val[:P.MAX_TEXT_BYTES]
                        trunc = True
                    t = P.ARG_STR_INLINE
            elif c is float:
                t, val = P.ARG_F64, P.S_F64.pack(v)
            else:
                val, vt = P.encode_text(v)
                trunc |= vt
                t = P.ARG_STR_INLINE
            entry_size = _ARG_HDR.size + len(val)
            if size + entry_size > budget:
                trunc = True
                break
            parts.append(_ARG_HDR.pack(kid, t, len(val)))
            parts.append(val)
            size += entry_size
            n += 1
        return struct.pack("<HB", size - 2, n) + b"".join(parts), trunc, n

    # ------------------------------------------------------------------ snapshot
    def history(self, history, discards, open_snapshot, reason):
        """HistoryBegin · TierCoverage · records (oldest tier first) · TrackEnd for
        ended tracks · OpenZone sets · HistoryEnd."""
        self.history_begin(reason)
        self.tier_coverage(history, discards)
        for _k, recs in history:
            self.records_(recs)
        self.flush()
        # TrackEnd for referenced tracks that have already ended (then forgotten).
        for track in sorted(self._tracks_sent):
            info = self.tr.track_info(track)
            if info is not None and info[5]:
                self._msg(P.MSG_TRACK_END, _TRACKEND.pack(track, info[5]))
                self._tracks_sent.discard(track)
        self.open_zones(open_snapshot, allow_empty=False)
        self.history_end()

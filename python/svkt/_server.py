"""The ``svkt-server`` background thread: TCP listener, one consumer at a time,
handshake, history + live streaming, heartbeat/send deadlines, Ping/Pong,
SaveRequest, SetStreamLevel, Bye/Goodbye, clock sampling and discovery.

Only this thread does socket I/O. Application threads never wait on it: they
append to the tracer's live queue, which is bounded (overflow -> Dropped).
"""

import collections
import ipaddress
import selectors
import socket
import struct
import sys
import threading
import time

from . import _proto as P
from ._clock import sample as clock_sample
from ._encode import Encoder, error as error_msg, pong as pong_msg, response as response_msg
from ._save import SaveManager
from ._sysinfo import app_version as app_info_version

_PING = struct.Struct("<QQ")
_SAVE = struct.Struct("<IB")

# Outbound queue bound. At or above it the producer stops producing for the
# consumer (PROTOCOL 3 backpressure): no live records (they lap -> Dropped), no
# Pongs, ClockSync, SystemInfo or OpenZone sets (the latest clock sample is kept
# and sent later; SystemInfo and open-zone sets are sent current once below).
# Only a handshake's history
# and save Responses (rate limited) can exceed it.
OUT_HIGH_WATER = 8 << 20
COALESCE_BYTES = 64 << 10         # small messages are merged into chunks of this size
MAX_PENDING_CONNS = 8
OPEN_ZONE_INTERVAL_S = 0.1
ANNOUNCE_INTERVAL_S = 1.0
CLOSE_LINGER_S = 1.0              # time given to flush Error/Goodbye before closing


def _is_loopback(addr):
    try:
        ip = ipaddress.ip_address(addr.split("%", 1)[0])
    except ValueError:
        return False
    if getattr(ip, "ipv4_mapped", None) is not None:
        ip = ip.ipv4_mapped
    return ip.is_loopback


def bind_listener(cfg):
    """Binds the TCP listener, probing ports [port, port+port_range). port 0 ->
    ephemeral. Returns (socket, port) or (None, 0)."""
    family = socket.AF_INET6 if ":" in cfg.bind_address else socket.AF_INET
    if int(cfg.port) == 0:
        ports = [0]
    else:
        ports = range(int(cfg.port), min(65536, int(cfg.port) + int(cfg.port_range)))
    for p in ports:
        s = socket.socket(family, socket.SOCK_STREAM)
        try:
            if sys.platform == "win32":
                # MUST: otherwise two producers could share a port (PROTOCOL 3).
                s.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            else:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind((cfg.bind_address, p))
            s.listen(8)
            s.setblocking(False)
            return s, s.getsockname()[1]
        except OSError:
            s.close()
    return None, 0


class _Conn:
    _ids = 0

    def __init__(self, sock, peer, now):
        _Conn._ids += 1
        self.id = _Conn._ids
        self.sock = sock
        self.peer = peer
        self.loopback = _is_loopback(peer[0]) if peer else False
        self.inbuf = bytearray()
        self.out = collections.deque()
        self.out_off = 0
        self.out_bytes = 0
        self.created = now
        self.last_rx = now
        self.last_progress = now
        self.state = "handshake"        # handshake | consumer | closing
        self.close_at = None
        self.half_closed = False
        self.encoder = None
        self.open_sent = {}
        self.clock_pending = None
        self.want_write = False

    def push(self, data, now):
        if data:
            out = self.out
            if not out:
                self.last_progress = now
            n = len(data)
            self.out_bytes += n
            # Merge small messages (Pongs, ClockSync...) into the last chunk unless
            # it is the one being sent (out[0]): bounded per-chunk overhead.
            if n < COALESCE_BYTES and len(out) >= 2:
                last = out[-1]
                if len(last) + n <= COALESCE_BYTES:
                    if last.__class__ is not bytearray:
                        last = out[-1] = bytearray(last)
                    last += data
                    return
            out.append(data)


class Server(threading.Thread):
    def __init__(self, tr, listener, port, announcer):
        super().__init__(name="svkt-server", daemon=True)
        self.tr = tr
        cfg = tr.cfg
        self.cfg = cfg
        self.listener = listener
        self.port = port
        self.announcer = announcer
        self.interval = max(0.001, cfg.stream_interval_ms / 1000.0)
        self.saves = SaveManager(tr)
        self.connected = False
        self._stop_evt = threading.Event()
        self._consumer = None
        self._pending = []
        self._responses = collections.deque()   # (conn_id, framed bytes); appended by save workers
        self._sel = None
        self._next_open = 0.0
        self._next_announce = 0.0

    # ------------------------------------------------------------------ lifecycle
    def stop(self, timeout=5.0):
        self._stop_evt.set()
        if self.is_alive() and threading.current_thread() is not self:
            self.join(timeout)

    def close_fds_after_fork(self):
        """Child side of fork(): closes the child's copies of the parent's
        listener, consumer, pending-connection and announcer sockets and of the
        selector, so the child does not keep the parent's port listening or its
        connections open. Only the file descriptors are closed: no protocol
        traffic, no shutdown(), no selector unregister (an epoll instance is
        shared with the parent, so EPOLL_CTL_DEL would remove the parent's
        registrations), and the registry file stays (it is the parent's). Runs
        on the only thread of the child; never raises."""
        socks = [self.listener]
        c = self._consumer
        if c is not None:
            socks.append(c.sock)
        socks.extend(p.sock for p in list(self._pending))
        a = self.announcer
        if a is not None:
            socks.append(a._sock)
        for s in socks:
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        sel = self._sel
        if sel is not None:
            try:
                sel.close()
            except (OSError, ValueError):
                pass

    def run(self):
        try:
            self._run()
        finally:
            self._shutdown_sockets()

    def _run(self):
        self._sel = selectors.DefaultSelector()
        if self.listener is not None:
            self._sel.register(self.listener, selectors.EVENT_READ, None)
        while not self._stop_evt.is_set():
            if self._sel.get_map():
                try:
                    events = self._sel.select(self.interval)
                except (OSError, ValueError):
                    events = []
            else:
                self._stop_evt.wait(min(self.interval, 0.1) if self.listener else 0.25)
                events = []
            now = time.monotonic()
            for key, mask in events:
                if key.data is None:
                    self._accept(now)
                    continue
                conn = key.data
                try:
                    if mask & selectors.EVENT_READ and conn.sock is not None:
                        self._read(conn, now)
                    if mask & selectors.EVENT_WRITE and conn.sock is not None:
                        self._write(conn, now)
                except Exception:  # noqa: BLE001 - one bad connection must not stop the server
                    self._close(conn)
            try:
                self._periodic(time.monotonic())
            except Exception:  # noqa: BLE001 - the server thread must never die
                c = self._consumer
                if c is not None:
                    self._close(c)

    def _shutdown_sockets(self):
        c = self._consumer
        if c is not None and c.sock is not None:
            try:
                # Final live records, then Goodbye; best-effort blocking flush.
                self._pump_live(c, time.monotonic(), force=True)
                if c.encoder.system_info_version != app_info_version():
                    c.encoder.system_info()
                c.encoder.goodbye()
                c.push(c.encoder.take(), time.monotonic())
                c.sock.setblocking(True)
                c.sock.settimeout(CLOSE_LINGER_S)
                while c.out:
                    chunk = c.out.popleft()
                    c.sock.sendall(memoryview(chunk)[c.out_off:])
                    c.out_off = 0
            except OSError:
                pass
            self._close(c)
        for c in list(self._pending):
            self._close(c)
        if self.listener is not None:
            try:
                self.listener.close()
            except OSError:
                pass
        if self.announcer is not None:
            self.announcer.close()
        if self._sel is not None:
            try:
                self._sel.close()
            except OSError:
                pass

    # ------------------------------------------------------------------ sockets
    def _accept(self, now):
        while True:
            try:
                sock, peer = self.listener.accept()
            except (BlockingIOError, InterruptedError):
                return
            except OSError:
                return
            if len(self._pending) >= MAX_PENDING_CONNS:
                sock.close()
                continue
            try:
                sock.setblocking(False)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            except OSError:
                pass
            conn = _Conn(sock, peer, now)
            self._pending.append(conn)
            try:
                self._sel.register(sock, selectors.EVENT_READ, conn)
            except (KeyError, ValueError, OSError):
                self._close(conn)
                continue
            if self._busy(now):
                # PROTOCOL 3: Busy right after accept, without waiting for the
                # newcomer's stream header.
                self._reply_error(conn, now, P.ERR_BUSY, "another consumer is connected")

    def _busy(self, now):
        """True if a live consumer holds the producer (one that has been silent
        longer than consumer_stale_s may be replaced by a new connection)."""
        cur = self._consumer
        return (cur is not None and cur.sock is not None and cur.state == "consumer"
                and now - cur.last_rx <= self.cfg.consumer_stale_s)

    def _reply_error(self, conn, now, code, text):
        """Stream header + Error, then close after flushing (pre-handshake)."""
        conn.state = "closing"
        conn.push(P.stream_header(P.ROLE_PRODUCER) + error_msg(code, text), now)
        self._close_after_flush(conn, now)

    def _close(self, conn):
        if conn.sock is None:
            return
        try:
            self._sel.unregister(conn.sock)
        except (KeyError, ValueError, OSError):
            pass
        try:
            conn.sock.close()
        except OSError:
            pass
        conn.sock = None
        conn.out.clear()
        conn.out_bytes = 0
        if conn in self._pending:
            self._pending.remove(conn)
        if conn is self._consumer:
            self._consumer = None
            self.connected = False
            self.tr.stop_live()
            self._next_announce = 0.0   # announce the state change promptly

    def _close_after_flush(self, conn, now):
        conn.state = "closing"
        conn.close_at = now + CLOSE_LINGER_S
        self._write(conn, now)
        if conn.sock is not None and not conn.out:
            self._half_close(conn)

    def _half_close(self, conn):
        """Everything was sent: end our direction and keep reading (discarding)
        until the peer closes or close_at passes. Closing right away while the
        peer's bytes (e.g. its stream header) sit unread makes the OS send a
        reset (Windows always), which can destroy the Error/Goodbye before the
        peer has read it."""
        if conn.half_closed:
            return
        conn.half_closed = True
        try:
            conn.sock.shutdown(socket.SHUT_WR)
        except OSError:
            self._close(conn)
            return
        self._update_interest(conn)

    def _update_interest(self, conn):
        want = bool(conn.out)
        if want != conn.want_write and conn.sock is not None:
            ev = selectors.EVENT_READ | (selectors.EVENT_WRITE if want else 0)
            try:
                self._sel.modify(conn.sock, ev, conn)
                conn.want_write = want
            except (KeyError, ValueError, OSError):
                pass

    def _write(self, conn, now):
        while conn.out and conn.sock is not None:
            chunk = conn.out[0]
            mv = memoryview(chunk)[conn.out_off:conn.out_off + (1 << 20)]
            try:
                n = conn.sock.send(mv)
            except (BlockingIOError, InterruptedError):
                break
            except OSError:
                self._close(conn)
                return
            if n <= 0:
                break
            conn.last_progress = now
            conn.out_bytes -= n
            conn.out_off += n
            if conn.out_off >= len(chunk):
                conn.out.popleft()
                conn.out_off = 0
        if conn.sock is not None:
            if conn.state == "closing" and not conn.out:
                self._half_close(conn)
                return
            self._update_interest(conn)

    def _read(self, conn, now):
        try:
            data = conn.sock.recv(65536)
        except (BlockingIOError, InterruptedError):
            return
        except OSError:
            self._close(conn)
            return
        if not data:
            self._close(conn)
            return
        if conn.state == "closing":
            return  # discarded: anything after we decided to close (see _half_close)
        conn.last_rx = now
        conn.inbuf += data
        if conn.state == "handshake":
            if len(conn.inbuf) < P.STREAM_HEADER_SIZE:
                return
            self._handshake(conn, now)
            if conn.state != "consumer":
                return
        self._process(conn, now)

    # ------------------------------------------------------------------ protocol
    def _handshake(self, conn, now):
        magic, version, role = P.S_STREAM_HDR.unpack_from(conn.inbuf, 0)
        del conn.inbuf[:P.STREAM_HEADER_SIZE]
        hdr = P.stream_header(P.ROLE_PRODUCER)
        if magic != P.STREAM_MAGIC or role != P.ROLE_CONSUMER:
            conn.push(hdr + error_msg(P.ERR_PROTOCOL, "expected an SVKT consumer stream header"), now)
            self._close_after_flush(conn, now)
            return
        if version != P.VERSION:
            conn.push(hdr + error_msg(P.ERR_VERSION_MISMATCH,
                                      "producer speaks version %d, consumer %d" % (P.VERSION, version)),
                      now)
            self._close_after_flush(conn, now)
            return
        cur = self._consumer
        if cur is not None:
            if self._busy(now):
                conn.push(hdr + error_msg(P.ERR_BUSY, "another consumer is connected"), now)
                self._close_after_flush(conn, now)
                return
            self._close(cur)   # silent > stale limit: replaced by the new connection
        self._pending.remove(conn)
        conn.state = "consumer"
        self._consumer = conn
        self.connected = True
        self._next_announce = 0.0
        tr = self.tr
        enc = conn.encoder = Encoder(tr)
        enc.out += hdr
        enc.hello()
        tr.clock.tick(force=True)
        for s in tr.clock.samples():
            enc.clock_sync(s)
        # History and live start atomically: every record is either in the
        # history snapshot or in the live queue, never both, never neither.
        history, discards = tr.snapshot(start_live=True)
        open_snap = tr.snapshot_open_zones()
        before = enc.records
        enc.history(history, discards, open_snap, reason=0)
        tr.n_streamed += enc.records - before
        conn.open_sent = {t: tuple(e) for t, e in open_snap}
        conn.push(enc.take(), now)
        self._next_open = now + OPEN_ZONE_INTERVAL_S
        self._write(conn, now)

    def _process(self, conn, now):
        buf = conn.inbuf
        off = 0
        n = len(buf)
        while conn.sock is not None and n - off >= 4:
            size = P.S_U32.unpack_from(buf, off)[0]
            if size < 1 or size > P.MAX_MESSAGE_SIZE:
                self._protocol_error(conn, now, "invalid message size %d" % size)
                return
            if n - off < 4 + size:
                break
            mtype = buf[off + 4]
            payload = bytes(buf[off + 5:off + 4 + size])
            off += 4 + size
            if not self._dispatch(conn, mtype, payload, now):
                return
        if conn.sock is not None:
            del buf[:off]

    def _protocol_error(self, conn, now, text):
        conn.push(error_msg(P.ERR_PROTOCOL, text), now)
        self._close_after_flush(conn, now)

    def _dispatch(self, conn, mtype, payload, now):
        """Returns False when the connection was closed / is closing."""
        if mtype == P.MSG_PING:
            if len(payload) < _PING.size:
                self._protocol_error(conn, now, "short Ping")
                return False
            token, consumer_ns = _PING.unpack_from(payload, 0)
            if conn.out_bytes < OUT_HIGH_WATER:
                # A peer that pings but does not read gets no Pongs: the queue
                # stays bounded (the Ping still counts for liveness).
                conn.push(pong_msg(token, consumer_ns, clock_sample()), now)
                self._write(conn, now)
        elif mtype == P.MSG_SAVE_REQUEST:
            if len(payload) < _SAVE.size + 2:
                self._protocol_error(conn, now, "short SaveRequest")
                return False
            req_id, fmt = _SAVE.unpack_from(payload, 0)
            tlen = P.S_U16.unpack_from(payload, _SAVE.size)[0]
            raw = payload[_SAVE.size + 2:_SAVE.size + 2 + tlen]
            if len(raw) < tlen:
                self._protocol_error(conn, now, "truncated SaveRequest tag")
                return False
            tag = raw.decode("utf-8", "replace")
            conn_id = conn.id

            def done(rid, status, text, _cid=conn_id):
                self._responses.append((_cid, response_msg(rid, status, text)))
            self.saves.request(req_id, fmt, tag, conn.loopback, done)
        elif mtype == P.MSG_SET_STREAM_LEVEL:
            if len(payload) < 1:
                self._protocol_error(conn, now, "short SetStreamLevel")
                return False
            if conn.encoder is not None:
                conn.encoder.min_level = payload[0]
        elif mtype == P.MSG_BYE:
            self._close(conn)
            return False
        # Unknown message types are skipped (PROTOCOL 3.2).
        return True

    # ------------------------------------------------------------------ periodic work
    def _pump_live(self, c, now, force=False):
        if not force and c.out_bytes >= OUT_HIGH_WATER:
            return  # slow consumer: let the bounded live queue absorb / drop
        enc = c.encoder
        recs, drops = self.tr.take_live()
        if not recs and not drops:
            return
        before = enc.records
        enc.dropped(drops)
        enc.records_(recs)
        self.tr.n_streamed += enc.records - before
        c.push(enc.take(), now)

    def _periodic(self, now):
        tr = self.tr
        # Background demotion into the shared tiers, whatever the consumer state
        # (also while it is backpressured): application threads only help when
        # the intake overflows, so this keeps their hot path short. Also the
        # (rare, amortized) ended-track scan: never on an application thread.
        tr.drain(maintain=True)
        sample = tr.clock.tick()   # retained independent of any consumer
        c = self._consumer
        if c is not None and c.sock is not None:
            if c.state == "closing":
                if now >= c.close_at:
                    self._close(c)
                else:
                    self._write(c, now)
            elif now - c.last_rx > self.cfg.heartbeat_timeout_s:
                self._close(c)
            elif (c.out and now - c.last_progress > self.cfg.send_deadline_s
                  and now - c.last_rx > self.cfg.send_deadline_s):
                # Stalled sends AND a silent peer: gone without RST. A consumer that
                # still pings but stopped reading (backpressure) is kept; live records
                # then overflow and are reported as Dropped (DESIGN 2).
                self._close(c)
        c = self._consumer
        if c is not None and c.sock is not None and c.state == "consumer":
            enc = c.encoder
            if sample is not None:
                c.clock_pending = sample
            backpressured = c.out_bytes >= OUT_HIGH_WATER
            if c.clock_pending is not None and not backpressured:
                enc.clock_sync(c.clock_pending)
                c.clock_pending = None
            if enc.system_info_version != app_info_version() and not backpressured:
                # set_system_info() changed an entry: the complete SystemInfo again
                # (PROTOCOL 4; it replaces the earlier one at the consumer).
                enc.system_info()
            if now >= self._next_open and not backpressured:
                # Snapshot open zones BEFORE taking live records, so a zone that
                # closes in between is superseded by its Zone record afterwards.
                self._next_open = now + OPEN_ZONE_INTERVAL_S
                snap = tr.snapshot_open_zones()
                changed = []
                new_sent = {}
                for track, entries in snap:
                    tup = tuple(entries)
                    new_sent[track] = tup
                    if c.open_sent.get(track) != tup:
                        changed.append((track, entries))
                # Tracks whose zones all ended: an empty set (PROTOCOL 5.1) clears the
                # consumer's provisional open zones even if a Zone record was lost.
                for track in c.open_sent:
                    if track not in new_sent:
                        changed.append((track, []))
                c.open_sent = new_sent
                if changed:
                    enc.open_zones(changed)
            c.push(enc.take(), now)
            self._pump_live(c, now)
            while self._responses:
                cid, data = self._responses.popleft()
                if cid == c.id:
                    c.push(data, now)
            if c.out:
                self._write(c, now)
        else:
            self._responses.clear()
        for p in list(self._pending):
            if p.state == "closing":
                if p.close_at is not None and now >= p.close_at:
                    self._close(p)
                elif p.out:
                    self._write(p, now)
            elif now - p.created > self.cfg.handshake_timeout_s:
                self._close(p)
        if self.announcer is not None and now >= self._next_announce:
            self._next_announce = now + ANNOUNCE_INTERVAL_S
            self.announcer.announce(self.port, self._consumer is not None)

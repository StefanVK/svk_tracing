"""The ``svkt-server`` background thread: TCP listener, up to
``max_consumers`` consumers at once, handshake, history + live streaming,
heartbeat/send deadlines, Ping/Pong, SaveRequest, SetStreamLevel, Bye/Goodbye,
clock sampling and discovery.

Every consumer is served independently: its own history snapshot, live queue
(bounded; overflow -> Dropped for that consumer only), backpressure, timers and
liveness checks. A consumer that stops reading or fails never delays or
closes the others.

Only this thread does socket I/O. Application threads never wait on it: the
records they hand to the tracer reach the consumers' bounded live queues.

With authentication (PROTOCOL 3.3, ``cfg.auth``) a connection with a valid
header gets the stream header and ``AuthRequest`` and stays pending (state
``"auth"``, in ``_pending``) until its one ``AuthResponse`` was checked by the
``svkt-auth`` worker (``_auth.py``): no Hello, no snapshot and no consumer
slot before that. Pending connections never get Busy at accept and never
replace a consumer; at most 8 are pending, a newcomer evicts the one with the
least progress. The verdict is collected after all reads of a pass, then the
connection is admitted like a new one (slot, replace rule, Busy).
"""

import collections
import ipaddress
import select
import selectors
import socket
import struct
import sys
import threading
import time

from . import _auth
from . import _proto as P
from ._clock import sample as clock_sample
from ._encode import Encoder, auth_request as auth_request_msg, error as error_msg, pong as pong_msg, \
    response as response_msg
from ._save import SaveManager
from ._sysinfo import app_version as app_info_version

_PING = struct.Struct("<QQ")
_SAVE = struct.Struct("<IB")

# Outbound queue bound. At or above it the producer stops producing for the
# consumer (PROTOCOL 3 backpressure): no live records (they lap -> Dropped), no
# Pongs or save Responses (dropped, counted in Server.replies_dropped), no
# ClockSync, SystemInfo or OpenZone sets (the latest clock sample is kept and
# sent later; SystemInfo and open-zone sets are sent current once below). Only
# a handshake's history can exceed it.
OUT_HIGH_WATER = 8 << 20
COALESCE_BYTES = 64 << 10         # small messages are merged into chunks of this size
MAX_PENDING_CONNS = 8
MAX_AUTH_CLOSING = 16             # auth on: refused connections flushing their Error (oldest closed)
OPEN_ZONE_INTERVAL_S = 0.1
ANNOUNCE_INTERVAL_S = 1.0
CLOSE_LINGER_S = 1.0              # time given to flush Error/Goodbye before closing
BUSY_TEXT = "the producer already serves its maximum number of consumers"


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
    ephemeral. Returns (socket, port) or (None, 0). An empty bind_address is
    refused (as in the C++ client): socket.bind(("", p)) would listen on every
    interface, the opposite of the loopback default."""
    if not cfg.bind_address:
        sys.stderr.write("svkt: empty bind_address (use 127.0.0.1, or 0.0.0.0 for every "
                         "interface): streaming server not started\n")
        return None, 0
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
        self.state = "handshake"        # handshake | auth | consumer | closing
        self.nonce = None               # AuthRequest nonce (state "auth")
        self.auth_queued = False        # its AuthResponse is with the auth worker
        self.auth_method = 0
        self.close_at = None
        self.half_closed = False
        self.encoder = None
        self.open_sent = {}
        self.clock_pending = None
        self.want_write = False
        self.live = None                # its tracer LiveState while in state "consumer"
        self.next_open = 0.0            # next OpenZone set check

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
        self.max_consumers = cfg.max_consumers
        self.connected = False          # at least one consumer (state "consumer")
        self._stop_evt = threading.Event()
        # Connections past the handshake (state "consumer", or "closing" after an
        # error until flushed); only those in state "consumer" count toward
        # max_consumers.
        self._consumers = []
        self._pending = []
        self._responses = collections.deque()   # (conn_id, framed bytes); appended by save workers
        # Pongs and save Responses not queued because the consumer's outbound
        # queue was at OUT_HIGH_WATER (the C++ client's control_replies_dropped).
        self.replies_dropped = 0
        self._sel = None
        self._next_announce = 0.0
        # Authentication (PROTOCOL 3.3): None when off (or nothing listens).
        self.auth = cfg.auth if listener is not None else None
        self._worker = None
        self._throttle = _auth.Throttle()
        self._per_source = 0
        if self.auth is not None:
            self._worker = _auth.AuthWorker(self.auth, float(cfg.auth_check_delay_s))
            self._per_source = int(cfg.auth_pending_per_source)
            if self._per_source <= 0:
                try:
                    bound = listener.getsockname()[0]
                except OSError:
                    bound = cfg.bind_address
                self._per_source = 0 if _is_loopback(bound) else _auth.PENDING_PER_SOURCE
        self.auth_failures = 0          # answered with Error{AuthFailed} (stats()["auth_failures"])
        self._ad = dict.fromkeys(("ok", "failed", "not_member", "not_attempted", "throttled", "timeouts",
                                  "evicted", "per_source_refused", "jobs_cancelled", "rng_failures"), 0)
        self.snapshots = 0              # handshake snapshots taken

    def auth_details(self):
        """Internal authentication counters (tests, diagnostics); the C++
        ServerDetails names without the auth_ prefix."""
        d = dict(self._ad)
        w = self._worker
        d["callback_exceptions"] = w.callback_exceptions if w else 0
        d["keys_file_errors"] = w.keys_file_errors if w else 0
        d["queue_max"] = w.queue_max if w else 0
        d["checks"] = w.checks if w else 0
        d["pending"] = sum(1 for c in list(self._pending) if c.state in ("handshake", "auth"))
        d["snapshots"] = self.snapshots
        return d

    # ------------------------------------------------------------------ lifecycle
    def stop(self, timeout=5.0):
        self._stop_evt.set()
        if self.is_alive() and threading.current_thread() is not self:
            self.join(timeout)
        w = self._worker
        if w is not None:
            # A hung callback must not hang shutdown(): the worker is a daemon
            # thread and the join is bounded.
            w.stop()
            w.join(min(3.0, max(0.0, timeout)))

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
        socks.extend(c.sock for c in list(self._consumers))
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
            if self._worker is not None:
                self._worker.start()
            self._run()
        finally:
            self._shutdown_sockets()
            if self._worker is not None:
                self._worker.stop()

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
            # The established consumers' reads first, then the listener and the
            # pending connections: the replace rule (_admit) measures silence
            # from the last read, so a newcomer handled before Pings that are
            # already waiting (a long handshake snapshot leaves them unread)
            # would replace a consumer that kept pinging. Same order as the C++
            # server (accept after the reads).
            events.sort(key=lambda e: 0 if e[0].data is not None and e[0].data.state == "consumer" else 1)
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
            if self._worker is not None:
                # After every read of this pass, like accept: the replace rule
                # of an admission sees current Pings.
                self._deliver_auth_results(now)
            try:
                self._periodic(time.monotonic())
            except Exception:  # noqa: BLE001 - the server thread must never die
                pass   # per-connection failures are handled (closed) in _periodic

    def _shutdown_sockets(self):
        # Final live records, then Goodbye, to every consumer; then a best-effort
        # flush of all of them together, bounded by CLOSE_LINGER_S in total (a
        # stalled consumer cannot delay the others' Goodbye).
        now = time.monotonic()
        flush = []
        for c in list(self._consumers):
            if c.sock is None or c.state != "consumer":
                self._close(c)
                continue
            try:
                self._pump_live(c, now, force=True)
                if c.encoder.system_info_version != app_info_version():
                    c.encoder.system_info()
                c.encoder.goodbye()
                c.push(c.encoder.take(), now)
                flush.append(c)
            except Exception:  # noqa: BLE001 - one bad connection must not stop the others
                self._close(c)
        deadline = time.monotonic() + CLOSE_LINGER_S
        while flush:
            now = time.monotonic()
            for c in flush:
                try:
                    self._write(c, now)
                except Exception:  # noqa: BLE001
                    self._close(c)
            flush = [c for c in flush if c.sock is not None and c.out]
            if not flush or now >= deadline:
                break
            try:
                select.select([], [c.sock for c in flush], [], min(0.05, deadline - now))
            except (OSError, ValueError):
                break
        for c in list(self._consumers):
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
            if self.auth is not None:
                if not self._auth_make_room(peer):
                    sock.close()
                    continue
            elif len(self._pending) >= MAX_PENDING_CONNS:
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
            if self.auth is not None:
                continue   # no slot and no Busy before authentication (PROTOCOL 3.3 rule 9)
            if not self._admit(now)[0]:
                # PROTOCOL 3: Busy right after accept, without waiting for the
                # newcomer's stream header.
                self._reply_error(conn, now, P.ERR_BUSY, BUSY_TEXT)

    def _auth_make_room(self, peer):
        """Authentication on: whether a newcomer from ``peer`` may become pending.
        At most _auth.PENDING_PER_SOURCE pending connections per source address
        on a non-loopback bind; at most MAX_PENDING_CONNS in all: a newcomer that
        finds the table full evicts the oldest without a header, else the oldest
        waiting for its AuthResponse, never one whose response is being checked
        (if all are, the newcomer is refused). Connections flushing an Error do
        not count; above MAX_AUTH_CLOSING of them the oldest is closed."""
        pend = [c for c in self._pending if c.sock is not None and c.state in ("handshake", "auth")]
        if self._per_source and peer:
            same = sum(1 for c in pend if c.peer and c.peer[0] == peer[0])
            if same >= self._per_source:
                self._ad["per_source_refused"] += 1
                return False
        if len(pend) >= MAX_PENDING_CONNS:
            victim = next((c for c in pend if c.state == "handshake"), None)
            if victim is None:
                victim = next((c for c in pend if c.state == "auth" and not c.auth_queued), None)
            self._ad["evicted"] += 1
            if victim is None:
                return False
            self._close(victim)
        closing = [c for c in self._pending if c.state == "closing"]
        for c in closing[:max(0, len(closing) + 1 - MAX_AUTH_CLOSING)]:
            self._close(c)
        return True

    def _n_consumers(self):
        """Connections that count toward max_consumers (state "consumer")."""
        return sum(1 for c in self._consumers if c.state == "consumer" and c.sock is not None)

    def _admit(self, now):
        """(admit, victim): whether a new consumer can be served now and, if
        every slot is taken, the consumer it replaces: the one silent the
        longest, if that has been silent longer than consumer_stale_s (else
        admit is False: Busy). victim is None while a slot is free."""
        active = [c for c in self._consumers if c.state == "consumer" and c.sock is not None]
        if len(active) < self.max_consumers:
            return True, None
        victim = min(active, key=lambda c: c.last_rx)
        if now - victim.last_rx > self.cfg.consumer_stale_s:
            return True, victim
        return False, None

    def _reply_error(self, conn, now, code, text):
        """Stream header + Error, then close after flushing (pre-handshake)."""
        conn.state = "closing"
        conn.push(P.stream_header(P.ROLE_PRODUCER) + error_msg(code, text), now)
        self._close_after_flush(conn, now)

    def _auth_cancel(self, conn):
        """The connection stops waiting for a verdict: its job leaves the
        worker's queue if the worker has not taken it yet (a verdict that comes
        later is dropped), and its buffered input (it may hold credentials) is
        overwritten."""
        if conn.auth_queued:
            conn.auth_queued = False
            if self._worker is not None and self._worker.cancel(conn.id):
                self._ad["jobs_cancelled"] += 1
        if conn.inbuf and conn.state != "consumer":
            conn.inbuf[:] = bytes(len(conn.inbuf))
            del conn.inbuf[:]

    def _close(self, conn):
        if conn.sock is None:
            return
        if self.auth is not None:
            self._auth_cancel(conn)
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
        if conn in self._consumers:
            self._consumers.remove(conn)
            self._consumer_gone(conn)

    def _consumer_gone(self, conn):
        """A consumer stopped counting (closed, or closing after an error): its
        live stream ends, and the changed state is announced promptly."""
        if conn.live is not None:
            self.tr.stop_live(conn.live)
            conn.live = None
        self.connected = self._n_consumers() > 0
        self._next_announce = 0.0

    def _close_after_flush(self, conn, now):
        was_consumer = conn.state == "consumer"
        conn.state = "closing"
        conn.close_at = now + CLOSE_LINGER_S
        if was_consumer:
            self._consumer_gone(conn)   # no live records are queued for it any more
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
        if conn.state == "auth":
            self._auth_input(conn, now)
            return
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
        if self.auth is not None:
            self._begin_auth(conn, now, hdr)
            return
        self._start_consumer(conn, now, hdr)

    def _start_consumer(self, conn, now, hdr):
        """Admits ``conn`` (a free slot, else the slot of a consumer silent
        longer than consumer_stale_s, else Busy) and starts its stream: ``hdr``
        (the stream header, or b"" after authentication, which sent it), Hello,
        history and its live stream."""
        admit, victim = self._admit(now)
        if not admit:
            conn.push(hdr + error_msg(P.ERR_BUSY, BUSY_TEXT), now)
            self._close_after_flush(conn, now)
            return
        if victim is not None:
            self._close(victim)   # silent > stale limit: replaced by the new connection
        self._pending.remove(conn)
        conn.state = "consumer"
        conn.last_rx = now        # after a slow verdict: not the next replace victim
        self._consumers.append(conn)
        self.connected = True
        self._next_announce = 0.0
        self.snapshots += 1
        tr = self.tr
        enc = conn.encoder = Encoder(tr)
        enc.out += hdr
        enc.hello()
        tr.clock.tick(force=True)
        for s in tr.clock.samples():
            enc.clock_sync(s)
        # History and this consumer's live stream start atomically: every record
        # is either in its history snapshot or in its live queue, never both,
        # never neither. Other consumers' live streams are not touched.
        history, discards, conn.live = tr.snapshot(start_live=True)
        open_snap = tr.snapshot_open_zones()
        before = enc.records
        enc.history(history, discards, open_snap, reason=0)
        tr.n_streamed += enc.records - before
        conn.open_sent = {t: tuple(e) for t, e in open_snap}
        conn.push(enc.take(), now)
        conn.next_open = now + OPEN_ZONE_INTERVAL_S
        self._write(conn, now)

    # ------------------------------------------------------------------ authentication (PROTOCOL 3.3)
    def _auth_params(self):
        cfg = self.cfg
        return int(cfg.auth_budget), float(cfg.auth_refill_s)

    def _begin_auth(self, conn, now, hdr):
        """Valid consumer header, authentication on: stream header + AuthRequest
        with a fresh nonce; nothing else until the verdict. No nonce available:
        closed without a message (a zero or reused nonce is never sent)."""
        try:
            nonce = _auth.random_nonce()
        except OSError:
            self._ad["rng_failures"] += 1
            self._close(conn)
            return
        conn.nonce = nonce
        conn.state = "auth"
        conn.push(hdr + auth_request_msg(nonce, self.auth.methods), now)
        self._write(conn, now)

    def _auth_reply(self, conn, now, code, text):
        """Refuses a pending connection: Error (no second stream header), then
        close after flushing."""
        self._auth_cancel(conn)
        conn.push(error_msg(code, text), now)
        self._close_after_flush(conn, now)

    def _auth_refuse(self, conn, now):
        self._ad["failed"] += 1
        self.auth_failures += 1
        self._auth_reply(conn, now, P.ERR_AUTH_FAILED, _auth.AUTH_FAILED_TEXT)

    def _auth_input(self, conn, now):
        """Input of a connection in state "auth": its first message must be an
        AuthResponse (else Error{AuthRequired}); exactly one is framed, checked
        for format (no budget), throttled per method and queued for the worker.
        Later input is kept for the stream (at most PENDING_INPUT_MAX bytes)."""
        buf = conn.inbuf
        if conn.auth_queued:
            if len(buf) > _auth.PENDING_INPUT_MAX:
                self._close(conn)
            return
        if len(buf) < 4:
            return
        size = P.S_U32.unpack_from(buf, 0)[0]
        if size < 1 or size > P.MAX_AUTH_RESPONSE_SIZE or (len(buf) >= 5 and buf[4] != P.MSG_AUTH_RESPONSE):
            self._ad["not_attempted"] += 1
            self._auth_reply(conn, now, P.ERR_AUTH_REQUIRED, _auth.too_old_text(self.auth.methods))
            return
        if len(buf) < 4 + size:
            return
        payload = bytes(buf[5:4 + size])
        buf[:4 + size] = bytes(4 + size)   # the credentials do not stay in the buffer
        del buf[:4 + size]
        parsed = _auth.parse_response(payload, self.auth.methods)
        del payload
        if parsed is None:
            self._auth_refuse(conn, now)    # format refusal: no budget used
            return
        method, creds = parsed
        budget, refill = self._auth_params()
        if not self._throttle.take(method, now, budget, refill):
            self._ad["throttled"] += 1
            self._auth_reply(conn, now, P.ERR_AUTH_UNAVAILABLE, _auth.THROTTLED_TEXT)
            return
        conn.auth_queued = True
        conn.auth_method = method
        self._worker.submit(conn.id, method, conn.created + float(self.cfg.auth_timeout_s), creds, conn.nonce)
        if len(buf) > _auth.PENDING_INPUT_MAX:
            self._close(conn)

    def _deliver_auth_results(self, now):
        """Verdicts of the worker, matched by connection id; a verdict for a
        connection that is gone (closed, timed out, evicted) is dropped, and so
        is one collected after the connection's deadline: _periodic answers it
        AuthUnavailable as if the verdict had not come (PROTOCOL 3.3 rule 6;
        the C++ server times out before it delivers). Budget refunds: a
        successful check, and a key that is not in the allowed set (nothing was
        verified)."""
        results = self._worker.take_results()
        if not results:
            return
        collected = time.monotonic()
        timeout = float(self.cfg.auth_timeout_s)
        by_id = {c.id: c for c in self._pending
                 if c.sock is not None and c.state == "auth" and c.auth_queued}
        for conn_id, method, verdict in results:
            conn = by_id.pop(conn_id, None)
            if conn is None:
                continue
            if collected - conn.created > timeout:
                continue   # too late: left (auth_queued) for the deadline check of _periodic
            try:
                conn.auth_queued = False
                if verdict == _auth.OK:
                    budget, refill = self._auth_params()
                    self._throttle.refund(method, now, budget, refill)
                    self._ad["ok"] += 1
                    self._start_consumer(conn, now, b"")
                    if conn.state == "consumer" and conn.sock is not None and conn.inbuf:
                        self._process(conn, now)   # sent after the AuthResponse: kept
                else:
                    if verdict == _auth.NOT_MEMBER:
                        budget, refill = self._auth_params()
                        self._throttle.refund(method, now, budget, refill)
                        self._ad["not_member"] += 1
                    self._auth_refuse(conn, now)
            except Exception:  # noqa: BLE001 - only this connection is affected
                self._close(conn)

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
        """Returns False when the connection was closed / is closing. A known
        message whose payload is shorter than its fields (a ``str`` cut short
        included) is ignored like an unknown type, and the connection stays
        (PROTOCOL 3.2, as the C++ client); trailing bytes are ignored."""
        if mtype == P.MSG_PING:
            if len(payload) < _PING.size:
                return True
            token, consumer_ns = _PING.unpack_from(payload, 0)
            if conn.out_bytes < OUT_HIGH_WATER:
                # A peer that pings but does not read gets no Pongs: the queue
                # stays bounded (the Ping still counts for liveness).
                conn.push(pong_msg(token, consumer_ns, clock_sample()), now)
                self._write(conn, now)
            else:
                self.replies_dropped += 1
        elif mtype == P.MSG_SAVE_REQUEST:
            if len(payload) < _SAVE.size + 2:
                return True
            req_id, fmt = _SAVE.unpack_from(payload, 0)
            tlen = P.S_U16.unpack_from(payload, _SAVE.size)[0]
            raw = payload[_SAVE.size + 2:_SAVE.size + 2 + tlen]
            if len(raw) < tlen:
                return True
            tag = raw.decode("utf-8", "replace")
            conn_id = conn.id

            def done(rid, status, text, _cid=conn_id):
                self._responses.append((_cid, response_msg(rid, status, text)))
            self.saves.request(req_id, fmt, tag, conn.loopback, done)
        elif mtype == P.MSG_SET_STREAM_LEVEL:
            if len(payload) < 1:
                return True
            if conn.encoder is not None:
                # Above Critical means Critical (PROTOCOL 6, as the C++ client):
                # never a level no record has, which would silence the stream.
                conn.encoder.min_level = min(payload[0], P.LEVEL_CRITICAL)
        elif mtype == P.MSG_BYE:
            self._close(conn)
            return False
        # Unknown message types are skipped (PROTOCOL 3.2).
        return True

    # ------------------------------------------------------------------ periodic work
    def _pump_live(self, c, now, force=False):
        if not force and c.out_bytes >= OUT_HIGH_WATER:
            return  # slow consumer: let its bounded live queue absorb / drop
        if c.live is None:
            return
        enc = c.encoder
        recs, drops, alive = self.tr.take_live(c.live)
        if not recs and not drops and alive is None:
            return
        before = enc.records
        enc.dropped(drops)
        enc.records_(recs)
        if alive is not None:
            # TrackEnd / TrackDef pseudo-records were lost while the consumer
            # was backpressured: catch up, so no track it knows stays alive.
            enc.reconcile_tracks(alive)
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
        cfg = self.cfg
        for c in list(self._consumers):
            if c.sock is None:
                continue
            try:
                if c.state == "closing":
                    if now >= c.close_at:
                        self._close(c)
                    else:
                        self._write(c, now)
                elif now - c.last_rx > cfg.heartbeat_timeout_s:
                    self._close(c)
                elif (c.out and now - c.last_progress > cfg.send_deadline_s
                      and now - c.last_rx > cfg.send_deadline_s):
                    # Stalled sends AND a silent peer: gone without RST. A consumer that
                    # still pings but stopped reading (backpressure) is kept; live records
                    # then overflow and are reported as Dropped (DESIGN 2).
                    self._close(c)
            except Exception:  # noqa: BLE001 - one bad connection must not affect the others
                self._close(c)
        # Save Responses, routed by connection id; those for connections that
        # are gone are discarded, and like Pongs they are dropped while the
        # consumer's queue is at its bound (PROTOCOL 3: a consumer treats a
        # missing Response as a failed request). Refusals are answered at once,
        # so a peer that floods SaveRequests without reading would otherwise
        # grow the queue without limit (every request refreshes its liveness).
        if self._responses:
            by_id = {c.id: c for c in self._consumers
                     if c.sock is not None and c.state == "consumer"}
            while self._responses:
                cid, data = self._responses.popleft()
                c = by_id.get(cid)
                if c is not None:
                    if c.out_bytes < OUT_HIGH_WATER:
                        c.push(data, now)
                    else:
                        self.replies_dropped += 1
        open_snap = None   # one open-zone snapshot per pass, shared by the consumers due
        for c in list(self._consumers):
            if c.sock is None or c.state != "consumer":
                continue
            try:
                if sample is not None:
                    c.clock_pending = sample
                if open_snap is None and now >= c.next_open and c.out_bytes < OUT_HIGH_WATER:
                    # Taken BEFORE this consumer's (and every later one's) live
                    # records are taken, so a zone that closes in between is
                    # superseded by its Zone record afterwards.
                    open_snap = tr.snapshot_open_zones()
                self._stream(c, now, open_snap)
            except Exception:  # noqa: BLE001 - one bad connection must not affect the others
                self._close(c)
        self._reap_orphan_lives()
        for p in list(self._pending):
            if p.sock is None:
                continue
            try:
                if p.state == "closing":
                    if p.close_at is not None and now >= p.close_at:
                        self._close(p)
                    elif p.out:
                        self._write(p, now)
                elif p.state == "auth":
                    # Only this deadline applies before the verdict (no heartbeat,
                    # no send deadline: PROTOCOL 3.3 rules 6 and 8).
                    if now - p.created > cfg.auth_timeout_s:
                        self._ad["timeouts"] += 1
                        if p.auth_queued:
                            self._auth_reply(p, now, P.ERR_AUTH_UNAVAILABLE, _auth.NOT_IN_TIME_TEXT)
                        else:
                            self._ad["not_attempted"] += 1
                            self._auth_reply(p, now, P.ERR_AUTH_REQUIRED, _auth.TIMED_OUT_TEXT)
                    elif p.out:
                        self._write(p, now)
                elif now - p.created > self.cfg.handshake_timeout_s:
                    self._close(p)
            except Exception:  # noqa: BLE001 - one bad connection must not affect the others
                self._close(p)
        if self.announcer is not None and now >= self._next_announce:
            self._next_announce = now + ANNOUNCE_INTERVAL_S
            # Busy: a new connection would be refused (every slot taken).
            self.announcer.announce(self.port, self._n_consumers() >= self.max_consumers)

    def _stream(self, c, now, open_snap):
        """One pass for the consumer ``c``: ClockSync, SystemInfo and OpenZone
        set updates (deferred while it is backpressured), its live records and
        a non-blocking write. ``open_snap``: open zones snapshotted before this
        consumer's live records are taken (None if no consumer was due)."""
        enc = c.encoder
        backpressured = c.out_bytes >= OUT_HIGH_WATER
        if c.clock_pending is not None and not backpressured:
            enc.clock_sync(c.clock_pending)
            c.clock_pending = None
        if enc.system_info_version != app_info_version() and not backpressured:
            # set_system_info() changed an entry: the complete SystemInfo again
            # (PROTOCOL 4; it replaces the earlier one at the consumer).
            enc.system_info()
        if open_snap is not None and now >= c.next_open and not backpressured:
            c.next_open = now + OPEN_ZONE_INTERVAL_S
            changed = []
            new_sent = {}
            for track, entries in open_snap:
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
        if c.out:
            self._write(c, now)

    def _reap_orphan_lives(self):
        """Ends live streams no consumer owns (only possible if an exception
        interrupted a handshake right after its snapshot): otherwise such a
        stream would keep collecting records (bounded) forever. O(1) normally."""
        tr = self.tr
        lives = tr.lives
        owned = [c.live for c in self._consumers if c.live is not None]
        if len(lives) != len(owned):
            for ls in lives:
                if not any(ls is o for o in owned):
                    tr.stop_live(ls)

"""Consumer authentication of the Python producer (PROTOCOL 3.3, design 7.4):
everything observable from a socket, with the reference consumer of
svkt_decoder (``auth=`` dict) and the test signer ed25519_ref."""

import os
import re
import shutil
import struct
import tempfile
import threading
import time
import unittest

import svkt
from svkt import _auth, _core
from svkt import _proto as P
import ed25519_ref
from helpers import PERF_GATES, TracerTestCase, public_key_line
from svkt_decoder import Consumer, auth_response_payload

KEY_SEED = bytes(range(40, 72))        # in auth_allowed_keys
FILE_SEED = bytes(range(72, 104))      # in the keys file
OTHER_SEED = bytes(range(104, 136))    # allowed nowhere
TOO_OLD = ("authentication required (password, token, key): this consumer is too old to authenticate "
           "(needs protocol revision 4); update svkt / svkt_viewer")
# The Error texts as literals (the same in tests/client/test_auth.cpp): a text reworded in _auth.py
# or _server.py only fails here; CppTextTests checks that src/client/server.cpp sends the same.
AUTH_FAILED = "authentication failed"
THROTTLED = "too many failed authentication attempts; try again in a few seconds"
TIMED_OUT = "authentication timed out"
NOT_IN_TIME = "the credentials could not be checked in time"
BUSY = "the producer already serves its maximum number of consumers"


def key_auth(seed, public_key=None, **kw):
    return dict(method=P.AUTH_ED25519, public_key=public_key or ed25519_ref.public_key(seed),
                sign=lambda m: ed25519_ref.sign(seed, m), **kw)


PW = dict(method=P.AUTH_PASSWORD, username="alice", password="secret")
TOK = dict(method=P.AUTH_TOKEN, token="tok-1")


class AuthTestCase(TracerTestCase):
    """All three methods on: a fixed pair, a token callback, a key in the
    configuration and one in a keys file."""

    auth_options = {}

    def setUp(self):
        self.keys_dir = tempfile.mkdtemp(prefix="svkt-test-keys-")
        self.addCleanup(shutil.rmtree, self.keys_dir, True)
        self.keys_file = os.path.join(self.keys_dir, "authorized_keys")
        self.write_keys(FILE_SEED)
        self.token_calls = []
        opts = dict(auth_username="alice", auth_password="secret", auth_token_check=self.check_token,
                    auth_allowed_keys=public_key_line(KEY_SEED, "config key"),
                    auth_allowed_keys_file=self.keys_file, auth_budget=1000, auth_refill_s=0.001)
        opts.update(self.auth_options)
        self.init_options = opts
        super().setUp()

    def check_token(self, token):
        self.token_calls.append((token, threading.current_thread().name))
        return token == "tok-1"

    def write_keys(self, *seeds):
        with open(self.keys_file, "w", newline="\n") as f:
            f.write("# allowed SVKT consumers\n")
            for s in seeds:
                f.write(public_key_line(s, "file key") + "\n")

    def consumer(self, auth=None, **kw):
        c = Consumer(svkt.port(), auth=auth, **kw)
        self.addCleanup(c.close)
        return c

    @staticmethod
    def server():
        return _core._tracer.server

    def details(self):
        return self.server().auth_details()

    def assert_admitted(self, c, timeout=10.0):
        self.assertTrue(c.wait_for(lambda m: m.hello is not None, timeout), c.model.errors)
        self.assertEqual(c.model.hello["minor_revision"], P.MINOR_REVISION)
        self.assertEqual(c.model.hello["minor_revision"], 4)

    def assert_refused(self, c, code=P.ERR_AUTH_FAILED, text=AUTH_FAILED, timeout=10.0):
        """Exactly one Error (and the AuthRequest), no Hello, then close."""
        self.assertTrue(c.wait_closed(timeout), "not closed")
        got = [(m["type"], m.get("code"), m.get("message")) for m in c.model.messages]
        self.assertEqual(got, [("Error", code, text)])
        self.assertIsNone(c.model.hello)
        return got[0][2]

    def wait_until(self, pred, timeout=5.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if pred():
                return True
            time.sleep(0.01)
        return pred()


class HandshakeTests(AuthTestCase):
    def test_golden_handshake_bytes(self):
        nonces = []
        for _ in range(2):
            c = self.consumer(keep_raw=True)
            self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
            self.assertTrue(c.pump(0.3))   # nothing more comes before an AuthResponse
            c.pump(0.05)
            raw = bytes(c.raw)
            self.assertEqual(len(raw), 8 + 4 + 37, raw.hex())
            self.assertEqual(raw[:8], b"SVKT\x01\x00\x00\x00")
            self.assertEqual(raw[8:13], b"\x25\x00\x00\x00\x11")
            self.assertEqual(raw[45:], b"\x03\x01\x02\x03")
            self.assertEqual(c.model.messages, [])
            self.assertNotEqual(raw[13:45], bytes(32))
            nonces.append(raw[13:45])
        self.assertNotEqual(nonces[0], nonces[1])
        self.assertEqual(self.details()["snapshots"], 0)

    def test_each_method_streams_after_authentication(self):
        for name, auth in (("password", PW), ("token", TOK), ("config key", key_auth(KEY_SEED)),
                           ("file key", key_auth(FILE_SEED))):
            with self.subTest(name):
                c = self.consumer(auth=auth)
                self.assert_admitted(c)
                types = [m["type"] for m in c.model.messages]
                self.assertEqual(types[:2], ["Hello", "SystemInfo"])
                self.assertTrue(c.wait_for(lambda m: m.history_end_index is not None, 5))
                svkt.instant("after-auth-" + name)
                self.assertTrue(c.wait_for(lambda m, n=name: any(
                    r.get("name") == "after-auth-" + n for r in m.records), 5, ping_every=0.1))
                c.ping(token=77)
                self.assertTrue(c.wait_for(lambda m: any(p["token"] == 77 for p in m.pongs), 5))
                c.close()
        d = self.details()
        self.assertEqual((d["ok"], d["failed"], d["snapshots"]), (4, 0, 4))
        self.assertEqual(svkt.stats()["auth_failures"], 0)
        self.assertEqual(self.token_calls, [("tok-1", "svkt-auth")])

    def test_trailing_bytes_after_the_fields_are_accepted(self):
        for auth in (PW, TOK, key_auth(KEY_SEED)):
            c = self.consumer(auth=dict(auth, trailing=b"\x00future fields"))
            self.assert_admitted(c)
            c.close()

    def test_input_after_the_response_is_kept_for_the_stream(self):
        ping = struct.pack("<IBQQ", 17, P.MSG_PING, 4242, 1)
        c = self.consumer(auth=dict(TOK, extra=ping))
        self.assert_admitted(c)
        self.assertTrue(c.wait_for(lambda m: any(p["token"] == 4242 for p in m.pongs), 5))

    def test_old_style_consumers_get_auth_required(self):
        cases = {
            "ping": struct.pack("<IBQQ", 17, P.MSG_PING, 1, 2),
            "unknown type": struct.pack("<IB", 1, 0xEE),
            "size 0": struct.pack("<I", 0),
            "huge size": struct.pack("<I", 0xFFFFFF7F),
            "8193 bytes": struct.pack("<IB", 8193, P.MSG_AUTH_RESPONSE),
            "bye": struct.pack("<IB", 1, P.MSG_BYE),
        }
        for name, data in cases.items():
            with self.subTest(name):
                c = self.consumer()
                self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
                t0 = time.monotonic()
                c.sock.sendall(data)
                self.assert_refused(c, P.ERR_AUTH_REQUIRED, TOO_OLD)
                self.assertLess(time.monotonic() - t0, 2.0)
        self.assertEqual(self.details()["not_attempted"], len(cases))
        self.assertEqual(self.details()["snapshots"], 0)

    def test_old_consumer_that_pings_at_once(self):
        # A 0.1.x consumer pings as soon as the producer's header arrived, before reading the AuthRequest.
        c = self.consumer()
        c.ping()
        self.assert_refused(c, P.ERR_AUTH_REQUIRED, TOO_OLD)
        self.assertEqual(c.model.auth_requests, 1)

    def test_one_attempt_per_connection(self):
        # A second AuthResponse after a refused one is never answered: the connection is closed.
        right = auth_response_payload(P.AUTH_PASSWORD, username="alice", password="secret")
        second = struct.pack("<IB", len(right) + 1, P.MSG_AUTH_RESPONSE) + right
        c = self.consumer(auth=dict(PW, password="wrong", extra=second))
        self.assert_refused(c)
        c = self.consumer(auth=dict(PW, password="wrong"))
        self.assertTrue(c.wait_for(lambda m: c.auth_sent is not None, 5))
        time.sleep(0.1)
        try:
            c.sock.sendall(second)
        except OSError:
            pass
        self.assert_refused(c)
        self.assertEqual(self.details()["ok"], 0)
        # After success a second AuthResponse is an unknown message for the stream: ignored.
        c = self.consumer(auth=dict(TOK, extra=struct.pack("<IB", len(right) + 1, P.MSG_AUTH_RESPONSE) + right))
        self.assert_admitted(c)
        c.ping(token=5)
        self.assertTrue(c.wait_for(lambda m: any(p["token"] == 5 for p in m.pongs), 5))
        self.assertEqual(c.model.errors, [])

    def test_pending_input_cap(self):
        gate = threading.Event()
        self.addCleanup(gate.set)
        self.restart(auth_username=None, auth_password=None,
                     auth_password_check=lambda u, p: gate.wait(10) and False)
        c = self.consumer(auth=dict(PW, extra=b"\x00" * (64 << 10)))
        self.assertTrue(c.wait_closed(10))
        self.assertIsNone(c.model.hello)
        gate.set()


class RefusalTests(AuthTestCase):
    def refuse(self, auth, **kw):
        c = self.consumer(auth=auth)
        return self.assert_refused(c, **kw)

    def test_wrong_credentials(self):
        cases = [
            dict(PW, password="wrong"), dict(PW, username="bob"), dict(PW, username="Alice"),
            dict(PW, username=""), dict(PW, password="secret "), dict(TOK, token="tok-2"),
            dict(TOK, token="TOK-1"),
        ]
        for auth in cases:
            self.refuse(auth)
        self.assertEqual(svkt.stats()["auth_failures"], len(cases))
        d = self.details()
        self.assertEqual((d["failed"], d["ok"], d["snapshots"]), (len(cases), 0, 0))

    def test_key_not_in_the_set_is_refused_without_budget(self):
        self.restart(auth_budget=2, auth_refill_s=1000.0)
        for _ in range(5):
            self.refuse(key_auth(OTHER_SEED))
        d = self.details()
        self.assertEqual((d["not_member"], d["failed"], d["throttled"]), (5, 5, 0))
        # Budget unchanged: two signature failures are still checked, then the bucket is empty.
        for _ in range(2):
            self.refuse(key_auth(OTHER_SEED, public_key=ed25519_ref.public_key(KEY_SEED)))
        self.refuse(key_auth(OTHER_SEED, public_key=ed25519_ref.public_key(KEY_SEED)),
                    code=P.ERR_AUTH_UNAVAILABLE, text=THROTTLED)
        self.assertEqual(self.details()["not_member"], 5)
        # The other methods have buckets of their own.
        self.assert_admitted(self.consumer(auth=TOK))

    def test_signature_bound_to_the_connection(self):
        # A response recorded on one connection is useless on another (the producer nonce differs).
        c1 = self.consumer(auth=key_auth(KEY_SEED))
        self.assert_admitted(c1)
        recorded = c1.auth_sent
        self.refuse(dict(payload=recorded))
        # Signature by another key over the right message, presented with an allowed key.
        self.refuse(key_auth(OTHER_SEED, public_key=ed25519_ref.public_key(KEY_SEED)))
        # Signature over another consumer nonce than the one sent.
        c = self.consumer()
        self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
        n = c.model.auth_request["nonce"]
        sig = ed25519_ref.sign(KEY_SEED, P.AUTH_CONTEXT + n + bytes(32))
        c.send_auth_response(auth_response_payload(P.AUTH_ED25519, public_key=ed25519_ref.public_key(KEY_SEED),
                                                   consumer_nonce=b"\x01" * 32, signature=sig))
        self.assert_refused(c)

    def test_malformed_responses(self):
        u = lambda s: struct.pack("<H", len(s)) + s  # noqa: E731
        pk = ed25519_ref.public_key(KEY_SEED)
        cases = {
            "method 0": b"\x00" + u(b"alice") + u(b"secret"),
            "method 9": b"\x09" + u(b"tok-1"),
            "method 1, token payload": b"\x01" + u(b"tok-1"),
            "method 2, password payload": b"\x02" + u(b"") + u(b"tok-1"),
            "empty": b"",
            "password truncated": b"\x01" + u(b"alice") + u(b"secret")[:-1],
            "password str beyond payload": b"\x01" + struct.pack("<H", 600) + b"alice",
            "token truncated": b"\x02" + struct.pack("<H", 5) + b"tok-",
            "token length only": b"\x02\x05",
            "key truncated": b"\x03" + pk + bytes(32) + bytes(63),
            "username 257": b"\x01" + u(b"a" * 257) + u(b"secret"),
            "password 1025": b"\x01" + u(b"alice") + u(b"p" * 1025),
            "token 4097": b"\x02" + u(b"t" * 4097),
            "password with NUL": b"\x01" + u(b"alice") + u(b"sec\x00ret"),
            "username with NUL": b"\x01" + u(b"ali\x00ce") + u(b"secret"),
            "token with NUL": b"\x02" + u(b"tok-1\x00"),
            "overlong UTF-8": b"\x01" + u(b"alice") + u(b"\xc0\xafsecret"),
            "lone surrogate": b"\x02" + u(b"tok\xed\xa0\x80"),
            "above U+10FFFF": b"\x02" + u(b"\xf4\x90\x80\x80"),
            "empty password": b"\x01" + u(b"alice") + u(b""),
            "empty token": b"\x02" + u(b""),
        }
        for name, payload in cases.items():
            with self.subTest(name):
                self.refuse(dict(payload=payload))
        d = self.details()
        self.assertEqual((d["failed"], d["checks"]), (len(cases), 0))   # all refused on the server thread
        self.assertEqual(self.token_calls, [])                          # never reached the callback
        self.assertEqual(svkt.stats()["auth_failures"], len(cases))

    def test_no_snapshot_before_authentication(self):
        streamed = svkt.stats()["events_streamed"]
        for i in range(20):
            svkt.instant("x%d" % i)
            self.refuse(dict(PW, password="wrong%d" % i))
        self.assertEqual(self.details()["snapshots"], 0)
        self.assertEqual(svkt.stats()["events_streamed"], streamed)

    def test_timeouts(self):
        self.restart(auth_timeout_s=0.5, handshake_timeout_s=0.5)
        # Header, then silence: AuthRequired.
        c = self.consumer()
        self.assert_refused(c, P.ERR_AUTH_REQUIRED, TIMED_OUT, timeout=5)
        # No header at all: closed without a message.
        c = self.consumer(send_header=False)
        self.assertTrue(c.wait_closed(5))
        self.assertIsNone(c.header)
        self.assertEqual(c.model.messages, [])
        d = self.details()
        self.assertEqual((d["timeouts"], d["not_attempted"]), (1, 1))

    def test_verdict_not_in_time(self):
        gate = threading.Event()
        self.addCleanup(gate.set)
        calls = []

        def slow(token):
            calls.append(token)
            gate.wait(2.0)
            return True
        self.restart(auth_timeout_s=0.6, auth_token_check=slow)
        c = self.consumer(auth=TOK)
        self.assert_refused(c, P.ERR_AUTH_UNAVAILABLE, NOT_IN_TIME, timeout=5)
        gate.set()
        time.sleep(0.2)   # the late verdict changes nothing
        self.assertEqual(self.details()["ok"], 0)
        self.assertEqual(calls, ["tok-1"])

    def test_verdict_just_after_the_deadline_is_dropped(self):
        # The verdict comes 10 ms after the deadline, before the server's next pass: dropped, like the
        # C++ producer, not delivered in that pass. With no input after the AuthResponse the passes
        # come every 300 ms from it, about 0.3 and 0.6 s after the accept: none between the
        # deadline (0.45 s) and the verdict.
        timeout = 0.45
        late = []

        def just_late(token):
            pending = [p for p in self.server()._pending if p.auth_queued]
            deadline = pending[0].created + timeout
            time.sleep(max(0.0, deadline + 0.01 - time.monotonic()))
            late.append(time.monotonic() - deadline)
            return True
        self.restart(auth_timeout_s=timeout, auth_token_check=just_late, stream_interval_ms=300)
        c = self.consumer(auth=TOK)
        self.assert_refused(c, P.ERR_AUTH_UNAVAILABLE, NOT_IN_TIME, timeout=5)
        self.assertEqual(len(late), 1)
        self.assertGreater(late[0], 0)
        d = self.details()
        self.assertEqual((d["ok"], d["timeouts"]), (0, 1))


class ThrottleTests(AuthTestCase):
    auth_options = dict(auth_budget=3, auth_refill_s=0.4)

    def test_buckets_per_method(self):
        t0 = time.monotonic()
        for _ in range(3):
            self.assert_refused(self.consumer(auth=dict(PW, password="wrong")))
        c = self.consumer(auth=dict(PW, password="wrong"))
        self.assertTrue(c.wait_closed(5))
        if time.monotonic() - t0 > 0.35:
            self.skipTest("4 attempts took longer than the refill interval (loaded machine)")
        self.assert_refused(c, P.ERR_AUTH_UNAVAILABLE, THROTTLED)
        self.assertEqual(self.details()["throttled"], 1)
        # Separate buckets: token and key still work.
        self.assert_admitted(self.consumer(auth=TOK))
        self.assert_admitted(self.consumer(auth=key_auth(KEY_SEED)))
        # After the refill the password method works again; correct attempts use no budget.
        time.sleep(0.5)
        for _ in range(10):
            c = self.consumer(auth=PW)
            self.assert_admitted(c)
            c.close()
        self.assertEqual(self.details()["throttled"], 1)
        self.assertEqual(svkt.stats()["auth_failures"], 3)


class PendingTests(AuthTestCase):
    auth_options = dict(max_consumers=2)

    def pending(self):
        return self.details()["pending"]

    def test_eviction_by_least_progress(self):
        gate = threading.Event()
        self.addCleanup(gate.set)
        self.restart(auth_token_check=lambda t: gate.wait(20) and t == "tok-1")
        no_header = [self.consumer(send_header=False) for _ in range(3)]
        with_header = []
        for _ in range(3):
            c = self.consumer()
            self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
            with_header.append(c)
        queued = []
        for _ in range(2):
            c = self.consumer(auth=TOK)
            self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
            queued.append(c)
        self.assertTrue(self.wait_until(lambda: self.pending() == 8))
        self.assertTrue(self.wait_until(lambda: self.server()._worker.queue_max >= 1))
        # Each newcomer evicts the oldest without a header, then the oldest waiting for its response.
        expect_closed = no_header + with_header
        for i, victim in enumerate(expect_closed):
            newcomer = self.consumer(auth=TOK)
            self.assertTrue(victim.wait_closed(5), i)
            self.assertEqual(victim.model.messages, [])
            self.assertTrue(newcomer.wait_for(lambda m: m.auth_request is not None, 5))
            for other in expect_closed[i + 1:] + queued:
                self.assertTrue(other.pump(0.01), "closed too early")
        self.assertEqual(self.details()["evicted"], 6)
        # All 8 queued now: a newcomer is closed instead.
        self.assertTrue(self.wait_until(lambda: sum(
            1 for c in self.server()._pending if c.auth_queued) == 8))
        late = self.consumer(send_header=False)
        self.assertTrue(late.wait_closed(5))
        self.assertEqual(self.details()["evicted"], 7)
        self.assertLessEqual(self.server()._worker.queue_max, 8)
        gate.set()

    def test_pending_connections_take_no_slot(self):
        idle = []
        for _ in range(8):
            c = self.consumer()
            self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
            idle.append(c)
        self.assertEqual(self.server()._n_consumers(), 0)
        a = self.consumer(auth=TOK)
        self.assert_admitted(a)     # evicts one idle connection, takes a slot
        b = self.consumer(auth=PW)
        self.assert_admitted(b)
        self.assertEqual(self.server()._n_consumers(), 2)
        # A third that is not authenticated: no Busy, it stays pending.
        c = self.consumer()
        self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
        self.assertTrue(c.pump(0.3))
        self.assertEqual(c.model.messages, [])
        # Authenticated: Busy, without a second stream header.
        d = self.consumer(auth=key_auth(KEY_SEED), keep_raw=True)
        self.assert_refused(d, P.ERR_BUSY, BUSY)
        self.assertEqual(bytes(d.raw).count(b"SVKT"), 1)
        for x in (a, b):
            self.assertFalse(x.closed)

    def test_replace_only_by_an_authenticated_consumer(self):
        self.restart(max_consumers=1, consumer_stale_s=0.3)
        a = self.consumer(auth=TOK)
        self.assert_admitted(a)
        time.sleep(0.5)             # a is silent beyond the replace threshold
        b = self.consumer()
        self.assertTrue(b.wait_for(lambda m: m.auth_request is not None, 5))
        self.assertTrue(a.pump(0.3))
        self.assertFalse(a.closed)
        self.assertEqual(b.model.messages, [])
        c = self.consumer(auth=PW)
        self.assert_admitted(c)
        self.assertTrue(a.wait_closed(5))   # replaced by the authenticated one

    def test_last_rx_set_at_admission(self):
        def slow(u, p):
            time.sleep(0.8)
            return p == "secret"
        self.restart(max_consumers=1, consumer_stale_s=0.5, auth_username=None, auth_password=None,
                     auth_password_check=slow)
        a = self.consumer(auth=PW)
        self.assert_admitted(a)     # its verdict took longer than the replace threshold
        b = self.consumer(auth=TOK)
        self.assert_refused(b, P.ERR_BUSY, BUSY)
        self.assertFalse(a.closed)

    def test_per_source_limit(self):
        self.restart(auth_pending_per_source=2)
        a, b = self.consumer(), self.consumer()
        for c in (a, b):
            self.assertTrue(c.wait_for(lambda m: m.auth_request is not None, 5))
        c = self.consumer(send_header=False)
        self.assertTrue(c.wait_closed(5))
        self.assertEqual(self.details()["per_source_refused"], 1)
        self.assertFalse(a.closed or b.closed)
        a.close()
        self.assertTrue(self.wait_until(lambda: self.pending() == 1))
        self.assert_admitted(self.consumer(auth=TOK))


class CallbackTests(AuthTestCase):
    def test_callback_arguments_and_thread(self):
        seen = []

        def check(u, p):
            seen.append((u, p, threading.current_thread().name))
            return (u, p) == ("ü-user", "pässword")
        self.restart(auth_username=None, auth_password=None, auth_password_check=check)
        self.assert_admitted(self.consumer(auth=dict(method=1, username="ü-user", password="pässword")))
        self.assert_refused(self.consumer(auth=dict(method=1, username="", password="x")))
        self.assert_refused(self.consumer(auth=dict(method=1, username="u", password="")))   # never reaches it
        self.assertEqual(seen, [("ü-user", "pässword", "svkt-auth"), ("", "x", "svkt-auth")])

    def test_callback_raising_is_a_refusal(self):
        def boom(token):
            raise RuntimeError("callback failure")
        self.restart(auth_token_check=boom)
        self.assert_refused(self.consumer(auth=TOK))
        self.assertEqual(self.details()["callback_exceptions"], 1)
        self.assert_admitted(self.consumer(auth=PW))   # the server keeps running

    def test_callback_raising_base_exceptions_does_not_end_the_worker(self):
        # SystemExit (sys.exit() in a callback), GeneratorExit, KeyboardInterrupt: not Exceptions,
        # but still a refusal, and the svkt-auth thread keeps checking.
        raised = {"exit": SystemExit(3), "genexit": GeneratorExit(), "interrupt": KeyboardInterrupt()}

        def check(token):
            if token in raised:
                raise raised[token]
            return token == "tok-1"
        self.restart(auth_token_check=check)
        for n, token in enumerate(raised, 1):
            t0 = time.monotonic()
            self.assert_refused(self.consumer(auth=dict(TOK, token=token)), timeout=5)
            self.assertLess(time.monotonic() - t0, 4.0)   # answered, not timed out (auth_timeout_s 10 s)
            self.assertTrue(self.server()._worker._thread.is_alive())
            self.assertEqual(self.details()["callback_exceptions"], n)
            self.assert_admitted(self.consumer(auth=TOK))
        self.assert_admitted(self.consumer(auth=PW))

    def test_slow_callback_does_not_stall_streaming(self):
        def slow(token):
            time.sleep(1.5)
            return token == "tok-1"
        self.restart(auth_token_check=slow)
        a = self.consumer(auth=PW)
        self.assert_admitted(a)
        b = self.consumer(auth=TOK)
        self.assertTrue(b.wait_for(lambda m: m.auth_request is not None, 5))
        gaps = []
        last = time.monotonic()
        n = 0
        end = last + 1.6
        while time.monotonic() < end:
            n += 1
            a.ping(token=1000 + n)
            self.assertTrue(a.wait_for(lambda m, k=1000 + n: any(p["token"] == k for p in m.pongs), 2))
            t = time.monotonic()
            gaps.append(t - last)
            last = t
            b.pump(0.01)
            time.sleep(0.03)
        self.assertLess(max(gaps), 0.5, gaps)   # hang guard (wide margin)
        self.assert_admitted(b)

    def test_job_cancellation(self):
        calls = []

        def slow(token):
            calls.append(token)
            time.sleep(1.0)
            return token == "tok-1"
        self.restart(auth_token_check=slow)
        for i in range(6):
            c = self.consumer(auth=dict(TOK, token="t%d" % i))
            self.assertTrue(c.wait_for(lambda m: c.auth_sent is not None, 5))
            c.close()
        self.assertTrue(self.wait_until(lambda: self.details()["pending"] == 0))
        d = self.details()
        self.assertLessEqual(len(calls), 2)
        self.assertGreaterEqual(d["jobs_cancelled"], 4)
        self.assertLessEqual(d["queue_max"], 8)
        time.sleep(1.2)
        self.assert_admitted(self.consumer(auth=TOK))
        self.assertLessEqual(len(calls), 3)


class KeysFileTests(AuthTestCase):
    def test_keys_file_is_read_at_each_attempt(self):
        self.assert_refused(self.consumer(auth=key_auth(OTHER_SEED)))
        self.write_keys(FILE_SEED, OTHER_SEED)
        self.assert_admitted(self.consumer(auth=key_auth(OTHER_SEED)))
        self.write_keys(FILE_SEED)
        self.assert_refused(self.consumer(auth=key_auth(OTHER_SEED)))
        os.remove(self.keys_file)
        self.assert_refused(self.consumer(auth=key_auth(FILE_SEED)))
        self.assertEqual(self.details()["keys_file_errors"], 1)
        self.assert_admitted(self.consumer(auth=key_auth(KEY_SEED)))   # config keys still work
        os.mkdir(self.keys_file)
        self.assert_refused(self.consumer(auth=key_auth(FILE_SEED)))
        self.assertEqual(self.details()["keys_file_errors"], 2)   # not read for the config key
        self.assert_admitted(self.consumer(auth=TOK))
        os.rmdir(self.keys_file)
        if hasattr(os, "mkfifo"):
            os.mkfifo(self.keys_file)
            t0 = time.monotonic()
            self.assert_refused(self.consumer(auth=key_auth(FILE_SEED)))
            self.assertLess(time.monotonic() - t0, 3.0)
            self.assert_admitted(self.consumer(auth=TOK))   # the worker is not blocked

    def test_keys_file_lines_with_options_do_not_count(self):
        with open(self.keys_file, "w", newline="\n") as f:
            f.write("restrict " + public_key_line(OTHER_SEED) + "\n")
            f.write('command="echo" ' + public_key_line(FILE_SEED) + "\n")
        self.assert_refused(self.consumer(auth=key_auth(OTHER_SEED)))
        self.assert_refused(self.consumer(auth=key_auth(FILE_SEED)))
        self.assertEqual(self.details()["not_member"], 2)

    def test_keys_file_not_read_for_a_configured_key(self):
        # Like the C++ producer: the file is read only for a key that is not a configured one.
        os.remove(self.keys_file)
        self.assert_admitted(self.consumer(auth=key_auth(KEY_SEED)))
        self.assertEqual(self.details()["keys_file_errors"], 0)
        self.assert_refused(self.consumer(auth=key_auth(OTHER_SEED)))
        self.assertEqual(self.details()["keys_file_errors"], 1)

    def test_many_attempts_with_keys_not_allowed_and_a_large_file(self):
        # A peer that never authenticates sends keys that are not allowed: refused as not_member,
        # no budget used, and each one costs a scan of the file, not a parse of every key in it.
        write_large_keys_file(self.keys_file, FILE_SEED)
        self.restart(auth_budget=2, auth_refill_s=1000.0)
        for i in range(10):
            self.assert_refused(self.consumer(auth=key_auth(os.urandom(32))))
        d = self.details()
        self.assertEqual((d["not_member"], d["failed"], d["throttled"]), (10, 10, 0))
        self.assert_admitted(self.consumer(auth=key_auth(FILE_SEED)))   # the last line of the file


def write_large_keys_file(path, last_seed):
    """A keys file just below the 64 KiB limit (about 600 lines) of valid keys,
    ``last_seed``'s key on its last line."""
    lines = [public_key_line(bytes([i]) * 32, "file key") for i in range(1, 9)]
    with open(path, "w", newline="\n") as f:
        n = 0
        i = 0
        last = public_key_line(last_seed, "the last one") + "\n"
        while True:
            line = "%s %d\n" % (lines[i % len(lines)], i)
            if n + len(line) + len(last) > _auth.KEYS_FILE_MAX_BYTES:
                break
            f.write(line)
            n += len(line)
            i += 1
        f.write(last)
    return i + 1


class KeysFileMembershipTests(unittest.TestCase):
    """file_has_key decides exactly what parse_public_keys decides."""

    def test_same_decision_as_the_parser(self):
        good = [public_key_line(s) for s in (KEY_SEED, FILE_SEED)]
        other = public_key_line(OTHER_SEED)
        zero = _auth.format_public_key_line(bytes(32))          # well-formed line, unusable key
        b64_other = other.split()[1]
        text = "\n".join([
            "# " + other,                                       # a comment
            "  \t" + good[0] + " comment with blanks\r",        # leading blanks, CRLF
            "restrict " + other,                                # options: skipped whole
            "ssh-rsa " + b64_other,                             # another key type
            "ssh-ed25519 " + b64_other + "AAAA",                # longer base64
            "ssh-ed25519 " + b64_other[:-1] + "=",              # not canonical
            "ssh-ed25519\t" + good[1].split()[1] + "\tc",       # tab separators
            zero,
            "ssh-ed25519 x " + other,                           # key after a bad field
        ]) + "\n"
        allowed = set(_auth.parse_public_keys(text)[0])
        candidates = [ed25519_ref.public_key(s) for s in (KEY_SEED, FILE_SEED, OTHER_SEED)] + [bytes(32)]
        self.assertEqual(allowed, set(candidates[:2]))
        for key in candidates:
            for t in (text, text.encode("utf-8")):
                self.assertEqual(_auth.file_has_key(t, key), key in allowed, key.hex())
        self.assertFalse(_auth.file_has_key(text, candidates[0][:31]))
        self.assertFalse(_auth.file_has_key("", candidates[0]))

    def test_check_does_not_parse_every_key(self):
        d = tempfile.mkdtemp(prefix="svkt-test-keys-")
        self.addCleanup(shutil.rmtree, d, True)
        path = os.path.join(d, "authorized_keys")
        n_lines = write_large_keys_file(path, FILE_SEED)
        self.assertGreater(n_lines, 500)
        worker = _auth.AuthWorker(svkt.Config(auth_allowed_keys_file=path).auth)   # not started
        nonce = bytes(32)
        stranger = _auth._Job(1, P.AUTH_ED25519, 0.0, (ed25519_ref.public_key(OTHER_SEED), nonce, bytes(64)), nonce)
        with open(path, "rb") as f:
            data = f.read()

        def best_of(fn, n=5):
            best = 1e9
            for _ in range(n):
                t0 = time.perf_counter()
                fn()
                best = min(best, time.perf_counter() - t0)
            return best
        check = best_of(lambda: self.assertEqual(worker._check(stranger), _auth.NOT_MEMBER))
        parse = best_of(lambda: _auth.parse_public_keys(data), 2)
        note = "not-member check %.2f ms, parse of %d lines %.1f ms" % (check * 1e3, n_lines, parse * 1e3)
        # Relative (a loaded machine slows both): the check must not parse every line.
        self.assertLess(check, parse / 5, note)
        if PERF_GATES:
            self.assertLess(check, 0.005, note)
        # The key on the last line is found (and its signature then checked).
        member = _auth._Job(1, P.AUTH_ED25519, 0.0, (ed25519_ref.public_key(FILE_SEED), nonce, bytes(64)), nonce)
        self.assertEqual(worker._check(member), _auth.REFUSED)


class RandomSourceTests(AuthTestCase):
    def test_nonce_failure_closes_the_connection_without_a_message(self):
        orig = _auth.random_nonce

        def fail(n=32):
            raise BlockingIOError("not ready")
        _auth.random_nonce = fail
        self.addCleanup(setattr, _auth, "random_nonce", orig)
        c = self.consumer()
        self.assertTrue(c.wait_closed(5))
        self.assertIsNone(c.model.auth_request)
        self.assertEqual(c.model.messages, [])
        self.assertEqual(self.details()["rng_failures"], 1)
        _auth.random_nonce = orig
        self.assert_admitted(self.consumer(auth=TOK))

    def test_init_fails_without_a_random_source(self):
        svkt.shutdown()
        orig = _auth.random_nonce

        def fail(n=32):
            raise BlockingIOError("not ready")
        _auth.random_nonce = fail
        self.addCleanup(setattr, _auth, "random_nonce", orig)
        with self.assertRaisesRegex(RuntimeError, "auth: no random source yet"):
            svkt.init("x", port=0, enable_discovery=False, install_atexit=False, auth_token="t")
        self.assertFalse(svkt.is_active())
        # enable_server=False: authentication is ignored.
        self.assertTrue(svkt.init("x", port=0, enable_server=False, install_atexit=False, auth_token="t"))
        svkt.shutdown()


class ShutdownTests(AuthTestCase):
    def test_shutdown_with_pending_connection_and_hung_callback(self):
        gate = threading.Event()
        self.addCleanup(gate.set)
        self.restart(auth_token_check=lambda t: gate.wait(30))
        idle = self.consumer()
        self.assertTrue(idle.wait_for(lambda m: m.auth_request is not None, 5))
        c = self.consumer(auth=TOK)
        self.assertTrue(c.wait_for(lambda m: c.auth_sent is not None, 5))
        self.assertTrue(self.wait_until(lambda: self.details()["queue_max"] >= 1))
        t0 = time.monotonic()
        svkt.shutdown()
        self.assertLess(time.monotonic() - t0, 4.5)    # bounded: the worker is not waited for beyond 3 s
        self.assertTrue(idle.wait_closed(5))
        self.assertTrue(c.wait_closed(5))
        self.assertIsNone(c.model.hello)


class AuthOffTests(TracerTestCase):
    def test_no_auth_request_without_authentication(self):
        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(lambda m: m.hello is not None, 5))
        self.assertIsNone(c.model.auth_request)
        self.assertEqual(svkt.stats()["auth_failures"], 0)
        self.assertIsNone(_core._tracer.cfg.auth)
        self.assertIsNone(_core._tracer.server._worker)   # no svkt-auth thread without authentication


class ConfigTests(unittest.TestCase):
    LINE = public_key_line(KEY_SEED, "k")

    def test_configuration_errors_raise(self):
        small = _auth.format_public_key_line(bytes(32))
        line = self.LINE
        cases = [
            (ValueError, dict(auth_required=True)),
            (ValueError, dict(auth_username="u")),
            (ValueError, dict(auth_password="p")),
            (ValueError, dict(auth_username="", auth_password="p")),
            (ValueError, dict(auth_username="u", auth_password="")),
            (ValueError, dict(auth_token="")),
            (ValueError, dict(auth_allowed_keys_file="")),
            (ValueError, dict(auth_allowed_keys=[])),
            (ValueError, dict(auth_allowed_keys=["", "  "])),
            (ValueError, dict(auth_allowed_keys="")),
            (ValueError, dict(auth_allowed_keys=[small])),
            (ValueError, dict(auth_allowed_keys=["restrict " + line])),
            (ValueError, dict(auth_allowed_keys=[line, 'command="x" ' + line])),
            (ValueError, dict(auth_allowed_keys=["ssh-rsa AAAAB3NzaC1yc2E"])),
            (ValueError, dict(auth_allowed_keys=[line + "\nx"])),
            (ValueError, dict(auth_password_check=lambda u, p: True, auth_username="u", auth_password="p")),
            (ValueError, dict(auth_token_check=lambda t: True, auth_token="t")),
            (ValueError, dict(auth_token="t" * 4097)),
            (ValueError, dict(auth_username="u" * 257, auth_password="p")),
            (ValueError, dict(auth_username="u", auth_password="p" * 1025)),
            (ValueError, dict(auth_token="se\x00cret")),
            (ValueError, dict(auth_token="se\ud800cret")),
            (TypeError, dict(auth_token=b"secret")),
            (TypeError, dict(auth_token_check="secret")),
            (TypeError, dict(auth_password_check=42)),
            (TypeError, dict(auth_allowed_keys=[42])),
        ]
        for exc, opts in cases:
            with self.subTest(opts=sorted(opts)):
                with self.assertRaises(exc) as cm:
                    svkt.Config(**opts)
                text = str(cm.exception)
                self.assertTrue(text.startswith("auth: "), text)
                # The message never contains a credential.
                for k in ("auth_username", "auth_password", "auth_token"):
                    v = opts.get(k)
                    if isinstance(v, str) and len(v) >= 3:
                        self.assertNotIn(v[:3], text)
                self.assertNotIn("AAAAC3", text)
        self.assertFalse(svkt.is_active())

    def test_valid_configurations(self):
        c = svkt.Config(auth_username="u", auth_password="p")
        self.assertEqual(c.auth.methods, (P.AUTH_PASSWORD,))
        self.assertIsNone(c.auth_password)    # only the digest is kept
        self.assertIsNone(c.auth_username)
        c = svkt.Config(auth_token="t", auth_allowed_keys=self.LINE, auth_required=True)
        self.assertEqual(c.auth.methods, (P.AUTH_TOKEN, P.AUTH_ED25519))
        self.assertIsNone(c.auth_token)
        c = svkt.Config(auth_allowed_keys_file="/does/not/exist/yet")   # read per attempt: not an error
        self.assertEqual(c.auth.methods, (P.AUTH_ED25519,))
        c = svkt.Config(auth_password_check=lambda u, p: False, auth_token_check=lambda t: False,
                        auth_allowed_keys=["", self.LINE, "  " + self.LINE + "\r\n"])
        self.assertEqual(c.auth.methods, (1, 2, 3))
        self.assertIsNone(svkt.Config().auth)
        self.assertIsNone(svkt.Config(auth_required=False).auth)

    def test_init_raises_and_starts_nothing(self):
        with self.assertRaises(ValueError):
            svkt.init("x", port=0, enable_discovery=False, install_atexit=False, auth_required=True)
        self.assertFalse(svkt.is_active())


class CppTextTests(unittest.TestCase):
    def test_error_texts_match_the_cpp_producer(self):
        # The C++ producer (src/client/server.cpp), when the source tree is there: a text reworded on
        # one side only fails here (the wire tests above pin the Python side to the same literals).
        cpp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "client", "server.cpp")
        if not os.path.exists(cpp):
            self.skipTest("no C++ source tree next to the Python client")
        with open(cpp, encoding="utf-8") as f:
            text = f.read()
        # String literals, adjacent ones joined as the compiler joins them.
        lit = r'"(?:[^"\\\n]|\\.)*"'
        strings = ["".join(s[1:-1] for s in re.findall(lit, m.group(0)))
                   for m in re.finditer(lit + r"(?:\s*" + lit + r")*", text)]
        head, tail = TOO_OLD.split("password, token, key")
        for t in (AUTH_FAILED, THROTTLED, TIMED_OUT, NOT_IN_TIME, BUSY, head, tail):
            with self.subTest(t):
                self.assertIn(t, strings)
        self.assertEqual(_auth.too_old_text((1, 2, 3)), TOO_OLD)


if __name__ == "__main__":
    unittest.main()

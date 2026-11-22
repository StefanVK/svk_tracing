"""WSGI middleware and logging handler."""

import logging
import threading
import unittest
import urllib.request
from wsgiref.simple_server import WSGIRequestHandler, make_server
from wsgiref.util import setup_testing_defaults

import svkt
from svkt import _proto as P
from helpers import TracerTestCase


def hello_app(environ, start_response):
    with svkt.zone("handler"):
        start_response("200 OK", [("Content-Type", "text/plain")])
        return [b"hello ", b"world"]


def broken_app(environ, start_response):
    raise RuntimeError("kaputt")


class _Quiet(WSGIRequestHandler):
    def log_message(self, *args):
        pass


class WsgiTests(TracerTestCase):
    def call(self, app, **env):
        environ = {}
        setup_testing_defaults(environ)
        environ.update(env)
        status = []
        body = app(environ, lambda s, h, e=None: status.append(s))
        try:
            data = b"".join(body)
        finally:
            getattr(body, "close", lambda: None)()
        return status[0], data

    def test_request_zone(self):
        app = svkt.wsgi_middleware(hello_app)
        fid = svkt.new_flow_id()
        status, data = self.call(app, PATH_INFO="/items/3", QUERY_STRING="a=1",
                                 HTTP_X_SVKT_FLOW="0x%x" % fid)
        self.assertEqual((status, data), ("200 OK", b"hello world"))
        m = self.roundtrip()
        req = m.zones("wsgi request")[0]
        a = req["args_d"]
        self.assertEqual((a["method"], a["path"], a["query"], a["status"]),
                         ("GET", "/items/3", "a=1", "200 OK"))
        self.assertEqual(req["flows"], [(P.FLOW_END, fid)])
        h = m.zones("handler")[0]
        self.assertEqual(h["depth"], req["depth"] + 1)
        self.assertTrue(req["t_begin"] <= h["t_begin"] and h["t_end"] <= req["t_end"])

    def test_exception(self):
        app = svkt.wsgi_middleware(broken_app)
        with self.assertRaises(RuntimeError):
            self.call(app)
        m = self.roundtrip()
        self.assertEqual(m.zones("wsgi request")[0]["args_d"]["exception"], "RuntimeError: kaputt")

    def test_real_server(self):
        httpd = make_server("127.0.0.1", 0, svkt.wsgi_middleware(hello_app), handler_class=_Quiet)
        self.addCleanup(httpd.server_close)
        th = threading.Thread(target=httpd.serve_forever, kwargs={"poll_interval": 0.05})
        th.start()
        try:
            url = "http://127.0.0.1:%d/x" % httpd.server_address[1]
            with urllib.request.urlopen(url, timeout=5) as r:
                self.assertEqual(r.read(), b"hello world")
        finally:
            httpd.shutdown()
            th.join()
        m = self.roundtrip()
        self.assertEqual(m.zones("wsgi request")[0]["args_d"]["path"], "/x")

    def test_inactive_passthrough(self):
        svkt.shutdown()
        status, data = self.call(svkt.wsgi_middleware(hello_app))
        self.assertEqual(data, b"hello world")
        self.start()

    def test_logging_handler(self):
        log = logging.getLogger("svkt-test")
        log.propagate = False
        h = svkt.LoggingHandler()
        log.addHandler(h)
        self.addCleanup(log.removeHandler, h)
        log.setLevel(logging.DEBUG)
        log.warning("disk %d%% full", 93)
        log.debug("detail")
        log.info("info")
        log.error("failed")
        log.critical("gone")
        m = self.roundtrip()
        msgs = {x["text"]: x for x in m.of_kind("Message")}
        self.assertEqual(msgs["disk 93% full"]["level"], svkt.CRITICAL)  # warnings survive demotion
        self.assertEqual(msgs["detail"]["level"], svkt.DETAIL)
        sev = {t: x["severity"] for t, x in msgs.items()}
        self.assertEqual(sev, {"disk 93% full": "warning", "detail": "info", "info": "info",
                               "failed": "error", "gone": "error"})
        self.assertEqual(msgs["failed"]["level"], svkt.CRITICAL)


if __name__ == "__main__":
    unittest.main()

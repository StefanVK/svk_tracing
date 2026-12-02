"""WSGI web app traced with SVKT (standard library only: wsgiref).

Run:
    python examples/wsgi_server.py                 # HTTP on 127.0.0.1:8000, SVKT on 47474+
    python examples/wsgi_server.py --selftest      # fires a few requests, saves a trace, exits

Then open the SVKT viewer (it discovers the process automatically) or
``svkt capture 127.0.0.1:47474 -o web.svkt``, and browse http://127.0.0.1:8000/work?n=5

Every request becomes a "wsgi request" zone (method, path, query, status as
args); handlers add nested zones, counters and messages.

Using the same middleware with Flask::

    from flask import Flask
    import svkt

    app = Flask(__name__)
    svkt.init(process_name="flask_app")
    app.wsgi_app = svkt.wsgi_middleware(app.wsgi_app)

    @app.route("/work")
    @svkt.traced                       # put it below @app.route
    def work():
        with svkt.zone("query_db", table="users"):
            ...

Django: wrap the object returned by get_wsgi_application() the same way.
Cross-process flows: a client that sends ``X-SVKT-Flow: <flow id>`` (and
called ``z.flow_begin(fid)`` in its own zone) gets an arrow to this request.
"""

import argparse
import io
import json
import os
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from wsgiref.simple_server import WSGIRequestHandler, make_server

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import svkt  # noqa: E402

_requests_served = 0
_lock = threading.Lock()


@svkt.traced(level=svkt.DETAIL)
def fib(n):
    return n if n < 2 else fib(n - 1) + fib(n - 2)


@svkt.traced
def render(payload):
    with svkt.zone("json.dumps", items=len(payload)):
        return json.dumps(payload).encode("utf-8")


def app(environ, start_response):
    global _requests_served
    path = environ.get("PATH_INFO", "/")
    query = urllib.parse.parse_qs(environ.get("QUERY_STRING", ""))
    with _lock:
        _requests_served += 1
        svkt.plot("requests_served", _requests_served)
    if path == "/":
        start_response("200 OK", [("Content-Type", "text/plain")])
        return [b"SVKT WSGI example. Try /work?n=8 or /fail\n"]
    if path == "/work":
        n = max(1, min(int(query.get("n", ["8"])[0]), 22))
        with svkt.zone("compute", n=n) as z:
            result = fib(n)
            z.arg("result", result)
        time.sleep(0.002)  # pretend I/O
        body = render({"n": n, "fib": result})
        start_response("200 OK", [("Content-Type", "application/json")])
        return [body]
    if path == "/fail":
        svkt.message("about to fail", level=svkt.IMPORTANT)
        raise RuntimeError("intentional failure")
    start_response("404 Not Found", [("Content-Type", "text/plain")])
    return [b"not found\n"]


class QuietHandler(WSGIRequestHandler):
    quiet_errors = False

    def log_message(self, fmt, *args):
        pass

    def get_stderr(self):
        # wsgiref prints application tracebacks here; in --selftest the /fail
        # request is intentional, so keep the output clean.
        return io.StringIO() if self.quiet_errors else super().get_stderr()


def selftest(base_url, count):
    for i in range(count):
        fid = svkt.new_flow_id()
        with svkt.zone("client request", i=i) as z:
            z.flow_begin(fid)
            req = urllib.request.Request(base_url + "/work?n=%d" % (5 + i % 10),
                                         headers={"X-SVKT-Flow": "0x%x" % fid})
            with urllib.request.urlopen(req, timeout=5) as r:
                r.read()
    try:
        urllib.request.urlopen(base_url + "/fail", timeout=5)
    except Exception:  # noqa: BLE001 - the 500 is expected
        pass


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--http-port", type=int, default=8000)
    ap.add_argument("--svkt-port", type=int, default=47474)
    ap.add_argument("--no-discovery", action="store_true")
    ap.add_argument("--selftest", action="store_true",
                    help="serve on an ephemeral port, send requests, save a trace and exit")
    # Authentication of consumers (USER_GUIDE "Remote access"). Secrets on the command line show in the
    # process list: fine for a demo, not for production (use a file or the environment there).
    ap.add_argument("--auth-token", metavar="T", help="SVKT consumers must send this token")
    ap.add_argument("--auth-password", metavar="USER:PASS",
                    help="SVKT consumers must send this user and password")
    ap.add_argument("--auth-keys", metavar="FILE",
                    help="authorized_keys-style file: consumers prove they hold one of its ssh-ed25519 keys")
    args = ap.parse_args()
    auth = {}
    if args.auth_token is not None:
        auth["auth_token"] = args.auth_token
    if args.auth_password is not None:
        user, sep, pw = args.auth_password.partition(":")
        if not sep:
            ap.error("--auth-password needs USER:PASS")
        auth.update(auth_username=user, auth_password=pw)
    if args.auth_keys is not None:
        auth["auth_allowed_keys_file"] = args.auth_keys
    if auth:
        auth["auth_required"] = True

    if args.selftest:
        QuietHandler.quiet_errors = True
        svkt.init("wsgi_example", port=0, bind_address="127.0.0.1", enable_discovery=False, **auth)
        http_port = 0
    else:
        svkt.init("wsgi_example", port=args.svkt_port, enable_discovery=not args.no_discovery, **auth)
        http_port = args.http_port
    traced_app = svkt.wsgi_middleware(app)
    httpd = make_server("127.0.0.1", http_port, traced_app, handler_class=QuietHandler)
    base = "http://127.0.0.1:%d" % httpd.server_address[1]
    print("HTTP on %s, SVKT producer on port %d" % (base, svkt.port()))

    if not args.selftest:
        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            pass
        return

    th = threading.Thread(target=httpd.serve_forever, kwargs={"poll_interval": 0.05},
                          name="http-server")
    th.start()
    try:
        selftest(base, 20)
    finally:
        httpd.shutdown()
        th.join()
        httpd.server_close()
    out = os.path.join(tempfile.gettempdir(), "svkt_wsgi_example.svkt")
    svkt.save(out)
    print("saved", out, svkt.stats())
    svkt.shutdown()


if __name__ == "__main__":
    main()

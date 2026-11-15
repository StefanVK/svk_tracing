"""WSGI middleware: one zone per request, covering the application call and the
iteration of the response body (until the server calls ``close()``).

    app = svkt.wsgi_middleware(app)                    # any WSGI app
    flask_app.wsgi_app = svkt.wsgi_middleware(flask_app.wsgi_app)   # Flask

Args recorded: method, path, query (if any), status, remote_addr, and the
exception if the app raised. A request header ``X-SVKT-Flow: <id>`` (decimal or
0x-hex) ends that flow in the request zone, linking e.g. a client process's zone
that sent the request (which called ``z.flow_begin(id)``) to this request.
"""

import sys

from . import _core
from . import _proto as P

FLOW_ENVIRON_KEY = "HTTP_X_SVKT_FLOW"


def _parse_flow_id(text):
    try:
        v = int(str(text).strip(), 0)
    except (TypeError, ValueError):
        return None
    if 0 < v <= P.U64_MASK:
        return v
    return None


class _ResponseBody:
    """Wraps the app's response iterable; ends the request zone on close()."""

    def __init__(self, result, z, status):
        self._result = result
        self._zone = z
        self._status = status
        self._done = False

    def __iter__(self):
        try:
            for chunk in self._result:
                yield chunk
        except BaseException:
            et, ev = sys.exc_info()[:2]
            self._finish(et, ev)
            raise

    def close(self):
        try:
            close = getattr(self._result, "close", None)
            if close is not None:
                close()
        finally:
            self._finish(None, None)

    def _finish(self, et, ev):
        if self._done:
            return
        self._done = True
        if self._status:
            self._zone.arg("status", self._status[0])
        self._zone.__exit__(et, ev, None)


def wsgi_middleware(app, name="wsgi request", level=_core.NORMAL):
    """Wraps a WSGI application so every request is recorded as a zone."""
    key = ("wsgi", id(app), name)
    cache = [None, 0]

    def loc_for(tr):
        if cache[0] is not tr:
            fn = getattr(app, "__qualname__", None) or type(app).__name__
            cache[0], cache[1] = tr, tr.register_loc(key, name, fn, __file__, 0, 0, level)
        return cache[1]

    def middleware(environ, start_response):
        tr = _core._tracer
        if tr is None or level < tr.min_level:
            return app(environ, start_response)
        lid = loc_for(tr)
        z = _core.zone._make(tr, level, lid, None if lid else name)
        z.arg("method", environ.get("REQUEST_METHOD", ""))
        z.arg("path", environ.get("PATH_INFO", "") or "/")
        qs = environ.get("QUERY_STRING")
        if qs:
            z.arg("query", qs)
        ra = environ.get("REMOTE_ADDR")
        if ra:
            z.arg("remote_addr", ra)
        fid = _parse_flow_id(environ.get(FLOW_ENVIRON_KEY)) if FLOW_ENVIRON_KEY in environ else None
        if fid is not None:
            z.flow_end(fid)
        status = []

        def traced_start_response(st, headers, exc_info=None):
            status[:] = [str(st)]
            if exc_info is not None:
                return start_response(st, headers, exc_info)
            return start_response(st, headers)

        z.__enter__()
        try:
            result = app(environ, traced_start_response)
        except BaseException:
            et, ev = sys.exc_info()[:2]
            if status:
                z.arg("status", status[0])
            z.__exit__(et, ev, None)
            raise
        return _ResponseBody(result, z, status)

    try:
        middleware.__wrapped__ = app
        middleware.__name__ = "svkt_wsgi_middleware"
    except AttributeError:  # pragma: no cover
        pass
    return middleware

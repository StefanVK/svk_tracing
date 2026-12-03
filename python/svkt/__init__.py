"""SVKT pure-Python producer client.

Records zones, instants, counters, messages, frames and program-flow arrows
into shared multi-tier in-memory history, streams them live to an SVKT viewer
over TCP (docs/PROTOCOL.md) and saves snapshots as ``.svkt`` or Chrome Trace
Event JSON. Standard library only, Python >= 3.8.

Quick start::

    import svkt
    svkt.init(process_name="my_service")

    with svkt.zone("load", path=p) as z:
        data = load(p)
        z.arg("bytes", len(data))

    @svkt.traced
    async def handle(req): ...

Everything is a cheap no-op before :func:`init` and after :func:`shutdown`.
"""

import atexit
import os
import time

from . import _auth
from . import _core
from . import _proto as P
from ._core import (  # noqa: F401 - public re-exports
    CRITICAL, DETAIL, ERROR, IMPORTANT, INFO, NORMAL, WARNING, Config, __version__, error,
    error_message, flow_begin, flow_end, flow_step, frame, instant, message, new_flow_id,
    now_ticks, plot, set_min_level, set_thread_name, traced, warn, warn_message, zone,
)
from . import _sysinfo
from ._sysinfo import set_system_info  # noqa: F401
from ._wsgi import wsgi_middleware  # noqa: F401
from ._logging import LoggingHandler  # noqa: F401

__all__ = [
    "init", "shutdown", "is_active", "port", "stats", "zone", "traced", "instant", "warn",
    "error", "plot", "message", "warn_message", "error_message", "frame", "flow_begin",
    "flow_step", "flow_end", "new_flow_id", "save", "export_chrome_json", "wsgi_middleware",
    "set_thread_name", "set_min_level", "set_system_info", "now_ticks", "LoggingHandler",
    "Config", "DETAIL", "NORMAL", "IMPORTANT", "CRITICAL", "INFO", "WARNING", "ERROR", "__version__",
]

# init() / shutdown() run under this lock. A _TracerLock: a signal handler that
# calls shutdown() (or init()) while this thread is already inside one of them,
# e.g. a second Ctrl+C while the first shutdown joins the server thread, finds
# the lock held by its own thread and returns instead of deadlocking, and an
# asynchronous exception never leaves it held.
_init_lock = _core._TracerLock()
_atexit_registered = False


def init(process_name=None, port=P.DEFAULT_PORT, **options):
    """Starts recording (and, unless disabled, the streaming server).

    Options (keyword arguments, see :class:`svkt.Config`):

    * ``bind_address`` ("127.0.0.1": only consumers on this machine can connect; the
      stream is not encrypted and, unless ``auth_*`` is set, not authenticated, so
      "0.0.0.0" or an interface address is an explicit choice; for a remote viewer
      prefer an SSH tunnel; "" is refused: no server, a line on stderr),
      ``port`` (47474; 0 = ephemeral), ``port_range`` (16)
    * ``enable_server`` (True), ``enable_discovery`` (True: the local registry file),
      ``discovery_multicast`` (True: also announces by multicast, only on the
      interface(s) ``bind_address`` listens on, PROTOCOL 7.1; False: registry file only)
    * ``tiers``: list of ``(capacity_in_records, min_level)``; shared by all threads.
      Default ``[(100000, DETAIL), (50000, NORMAL), (25000, IMPORTANT)]``.
    * ``min_level`` (DETAIL): runtime recording filter.
    * ``stream_interval_ms`` (10), ``max_live_records`` (200000, per consumer)
    * ``max_consumers`` (4, clamped to 1..64): consumers served at once; one more
      gets ``Error{Busy}`` unless a consumer has been silent for 5 s (it is replaced)
    * ``allow_remote_save`` (True, loopback peers only),
      ``allow_remote_save_from_network`` (False), ``save_directory`` (Windows %TEMP%/svkt;
      POSIX <TMPDIR or /tmp>/svkt-<euid>, private),
      ``save_max_files`` (50), ``save_max_bytes`` (2 GiB)
    * Authentication of consumers (PROTOCOL 3.3; off unless a method is set; every
      method that is set is offered and a consumer needs one of them; not
      encryption: a password or token travels in clear unless tunnelled):
      ``auth_username`` + ``auth_password`` (a fixed pair) or
      ``auth_password_check`` (``callable(username, password) -> bool``);
      ``auth_token`` (fixed) or ``auth_token_check`` (``callable(token) -> bool``);
      ``auth_allowed_keys`` ("ssh-ed25519 AAAA... comment" lines, a single str is
      one line; the consumer proves it holds the private key) and / or
      ``auth_allowed_keys_file`` (an authorized_keys-style file, read at each
      attempt; only its unrestricted ssh-ed25519 lines count);
      ``auth_required`` (False; True: ValueError unless a method is set: use it
      when a credential comes from a file or the environment). ``""`` for a
      credential or path and a key list without a key line raise ValueError.
      Callbacks run on the daemon thread ``svkt-auth``, one call at a time, for
      every attempt of any peer that reaches the port (5 failed checks at once
      per method, then 1 per second); an exception counts as "no"; they may
      block (streaming is not affected, other logins wait) and must not call
      init() / shutdown(). Do not check accounts that lock after failed attempts.

    Returns True if started, False if already active (also when called from a
    signal handler while this thread is inside init() or shutdown()). Raises
    ValueError / TypeError on invalid options, RuntimeError("auth: no random
    source yet") when authentication is set and the OS random source is not
    ready (early boot).
    """
    try:
        return _init_lock.run(_init_locked, process_name, port, options)
    except _core._Reentrant:
        return False


def _init_locked(process_name, port, options):
    global _atexit_registered
    if _core._tracer is not None:
        return False
    cfg = Config(process_name=process_name, port=port, **options)
    if cfg.enable_server and cfg.auth is not None:
        # Fail closed: no server that cannot draw nonces (PROTOCOL 3.3 rule 2).
        try:
            _auth.random_nonce()
        except OSError:
            raise RuntimeError("auth: no random source yet") from None
    tr = _core.Tracer(cfg)
    listener, bound_port = None, 0
    if cfg.enable_server:
        from ._server import bind_listener
        listener, bound_port = bind_listener(cfg)
    announcer = None
    if cfg.enable_server and cfg.enable_discovery and listener is not None:
        from ._discovery import Announcer
        try:
            listen_address = listener.getsockname()[0]
        except OSError:
            listen_address = None
        # Announced only where the listener listens (PROTOCOL 7.1).
        announcer = Announcer(tr, listen_address)
    from ._server import Server
    srv = Server(tr, listener, bound_port, announcer)
    tr.server = srv
    _core._set_tracer(tr)
    srv.start()
    if cfg.install_atexit and not _atexit_registered:
        atexit.register(_atexit_shutdown)
        _atexit_registered = True
    return True


def _atexit_shutdown():
    try:
        shutdown()
    except Exception:  # noqa: BLE001
        pass


def shutdown(timeout=5.0):
    """Stops recording and the server thread (a connected consumer receives the
    remaining live data and Goodbye); removes the registry file.

    Called from a signal handler while this thread is already inside
    shutdown() (or init()), it returns at once: the outer call finishes."""
    try:
        _init_lock.run(_shutdown_locked, timeout)
    except _core._Reentrant:
        pass


def _shutdown_locked(timeout):
    tr = _core._tracer
    if tr is None:
        return
    _core._set_tracer(None)
    tr.active = False
    if tr.server is not None:
        tr.server.stop(timeout)


def is_active():
    return _core._tracer is not None


def port():
    """The TCP port the server listens on (0 if not listening / not active)."""
    tr = _core._tracer
    if tr is None or tr.server is None:
        return 0
    return tr.server.port


def stats():
    """Counters (events written/demoted/discarded/streamed/dropped, tier fill, ...)."""
    tr = _core._tracer
    if tr is None:
        return {}
    return tr.stats()


def _require():
    tr = _core._tracer
    if tr is None:
        raise RuntimeError("svkt is not initialised (call svkt.init() first)")
    return tr


def save(path=None):
    """Saves all retained data (all tiers, open zones, clock log) as a native
    ``.svkt`` file. Without ``path`` a name ``<process>_<pid>_<UTC time>.svkt``
    in the save directory is used. Runs on the calling thread. Returns the path."""
    from ._save import default_save_directory, prepare_save_directory, save_file_name, save_to_path
    tr = _require()
    if path is not None:
        return save_to_path(tr, path, P.SAVE_NATIVE)
    # Default name: created exclusively, never overwriting an earlier save
    # (a numeric tag is added when two saves fall into the same second).
    d = tr.cfg.save_directory or default_save_directory()
    prepare_save_directory(d, not tr.cfg.save_directory)
    when = time.time()
    for i in range(1000):
        name = save_file_name(tr.process_name, tr.pid, str(i) if i else "", P.SAVE_NATIVE, when)
        try:
            return save_to_path(tr, os.path.join(d, name), P.SAVE_NATIVE, exclusive=True)
        except FileExistsError:
            continue
    raise FileExistsError("no free save file name in %s" % d)


def export_chrome_json(path):
    """Exports all retained data as Chrome Trace Event JSON (Perfetto UI,
    chrome://tracing). Returns the path."""
    from ._save import save_to_path
    tr = _require()
    return save_to_path(tr, path, P.SAVE_CHROME_JSON)


def _after_fork_in_child():
    # The child has no server thread and possibly a lock held by a thread that
    # does not exist there: tracing is off in the child until init() is called.
    # The child's copies of the parent's sockets are closed (no traffic), so a
    # long-lived child does not keep the parent's port listening.
    # set_system_info() entries stay (process state); only their lock is renewed.
    global _init_lock
    _init_lock = _core._TracerLock()
    _sysinfo._after_fork_in_child()
    tr = _core._tracer
    _core._set_tracer(None)
    srv = getattr(tr, "server", None)
    if srv is not None:
        try:
            srv.close_fds_after_fork()
        except Exception:  # noqa: BLE001 - never break the child's fork
            pass


if hasattr(os, "register_at_fork"):
    os.register_at_fork(after_in_child=_after_fork_in_child)

"""Snapshots to disk: native ``.svkt`` files (PROTOCOL 8), Chrome Trace Event
JSON (PROTOCOL 9) and the naming / quota / rate-limit rules for consumer
initiated saves (PROTOCOL 6, SaveRequest)."""

import io
import json
import math
import os
import re
import tempfile
import threading
import time

from . import _clock
from . import _proto as P
from ._encode import Encoder, int_text
from ._sysinfo import entries as sysinfo_entries

_SANITIZE_RE = re.compile(r"[^A-Za-z0-9_-]")


def sanitize(text, max_len):
    """Keeps only [A-Za-z0-9_-] and truncates to max_len characters."""
    return _SANITIZE_RE.sub("", str(text))[:max_len]


def default_save_directory():
    """Windows: ``%TEMP%/svkt`` (per user). POSIX: ``<TMPDIR or /tmp>/svkt-<euid>``:
    /tmp is shared, so a fixed name could be pre-created or symlinked by another
    local user (see prepare_save_directory)."""
    if os.name == "nt" or not hasattr(os, "geteuid"):
        return os.path.join(tempfile.gettempdir(), "svkt")
    return os.path.join(tempfile.gettempdir(), "svkt-%d" % os.geteuid())


def prepare_save_directory(d, private):
    """Creates the save directory. ``private`` (the POSIX default directory): it
    is created 0700 and refused unless it is a real directory (not a symbolic
    link) owned by the effective user; group/other permissions are removed.
    Raises OSError with a readable message."""
    if not private or os.name == "nt" or not hasattr(os, "geteuid"):
        os.makedirs(d, exist_ok=True)
        return
    import stat
    try:
        os.mkdir(d, 0o700)
    except FileExistsError:
        pass
    except FileNotFoundError:
        os.makedirs(os.path.dirname(d), exist_ok=True)  # e.g. TMPDIR does not exist yet
        try:
            os.mkdir(d, 0o700)
        except FileExistsError:
            pass
    st = os.lstat(d)
    if not stat.S_ISDIR(st.st_mode):
        raise OSError("save directory %s is not a directory (or is a symbolic link)" % d)
    if st.st_uid != os.geteuid():
        raise OSError("save directory %s is owned by another user" % d)
    if st.st_mode & 0o077:
        os.chmod(d, 0o700)


def save_file_name(process_name, pid, tag, fmt, when=None):
    """``<process>_<pid>_<UTC yyyymmdd-hhmmss>[_<tag>].svkt/.json``."""
    if when is None:
        when = time.time()
    proc = sanitize(process_name, 64) or "process"
    name = "%s_%d_%s" % (proc, pid, time.strftime("%Y%m%d-%H%M%S", time.gmtime(when)))
    t = sanitize(tag, 48)
    if t:
        name += "_" + t
    return name + (".json" if fmt == P.SAVE_CHROME_JSON else ".svkt")


def directory_usage(directory):
    """(file count, total bytes) of .svkt/.json files in directory."""
    count = 0
    total = 0
    try:
        with os.scandir(directory) as it:
            for e in it:
                if e.name.endswith((".svkt", ".json")):
                    try:
                        if e.is_file(follow_symlinks=False):
                            count += 1
                            total += e.stat(follow_symlinks=False).st_size
                    except OSError:
                        continue
    except FileNotFoundError:
        pass
    return count, total


# ---------------------------------------------------------------------- native
def encode_snapshot(tr):
    """All retained data as one stream of wire messages (HistoryBegin reason 1)."""
    tr.clock.tick(force=True)
    history, discards = tr.snapshot()
    open_snap = tr.snapshot_open_zones()
    enc = Encoder(tr)
    enc.hello()
    for s in tr.clock.samples():
        enc.clock_sync(s)
    enc.history(history, discards, open_snap, reason=1)
    return enc.take()


def write_native(tr, f, stream_id=0):
    """Writes a complete .svkt file (header + stream ``stream_id``) to a binary file object."""
    data = encode_snapshot(tr)
    f.write(P.file_header())
    prefix = P.S_U32.pack(stream_id)
    mv = memoryview(data)
    off = 0
    n = len(data)
    while off + 4 <= n:
        size = P.S_U32.unpack_from(data, off)[0]
        end = off + 4 + size
        f.write(prefix)
        f.write(mv[off:end])
        off = end


# ---------------------------------------------------------------------- chrome json
_TWO53 = 1 << 53
_QUICK_CHARS = P.MAX_TEXT_BYTES // 4   # at most 4 UTF-8 bytes per character


def _text(s):
    """A string as the native encoder stores it: at most 4096 UTF-8 bytes, cut
    on a code point boundary, lone surrogates replaced (PROTOCOL 1), so the
    direct export shows the same strings as an export of the .svkt file."""
    if s.__class__ is not str:
        s = str(s)
    if len(s) <= _QUICK_CHARS and s.isascii():
        return s
    return P.encode_text(s)[0].decode("utf-8")


def _jstr(s):
    return json.dumps(_text(s))


def _jnum(v):
    c = v.__class__
    if c is bool:
        return "true" if v else "false"
    if c is int:
        if -_TWO53 <= v <= _TWO53:
            return str(v)
        return json.dumps(int_text(v)[:P.MAX_TEXT_BYTES])
    if c is float:
        if math.isfinite(v):
            return repr(v)
        # PROTOCOL 9: non-finite values as strings, spelled like the C++ exporters.
        return '"NaN"' if v != v else ('"Infinity"' if v > 0 else '"-Infinity"')
    return _jstr(v)


def _jargs(args):
    """Flat (key, value, ...) tuple -> JSON object text."""
    if not args:
        return "{}"
    return "{" + ",".join("%s:%s" % (_jstr(args[i]), _jnum(args[i + 1]))
                          for i in range(0, len(args) - 1, 2)) + "}"


def _us(ns):
    """Relative ns -> µs with exactly 3 decimals."""
    if ns < 0:
        return "-" + _us(-ns)
    q, r = divmod(ns, 1000)
    return "%d.%03d" % (q, r)


_PH = {P.FLOW_BEGIN: "s", P.FLOW_STEP: "t", P.FLOW_END: "f"}

_LEVEL_NAMES = ("detail", "normal", "important", "critical")


def _level_name(level):
    """PROTOCOL 9: the cat of zones / instants / open zones and args.level of messages."""
    return _LEVEL_NAMES[level] if 0 <= level < 4 else "normal"


# PROTOCOL 9: appended to the cat of a Warning / Error record (reserved 3 = Error).
_SEVERITY_CATS = ("", ",warning", ",error", ",error")


def _severity_cat(flags):
    return _SEVERITY_CATS[(flags & P.FLAG_SEVERITY_MASK) >> P.FLAG_SEVERITY_SHIFT]

MESSAGE_NAME_BYTES = 80


def message_event_name(text):
    """PROTOCOL 9: a Message event is named after its text truncated to 80
    UTF-8 bytes on a code point boundary (no ellipsis, like the C++ exporters)."""
    if len(text) * 4 <= MESSAGE_NAME_BYTES:
        return text
    b, trunc = P.encode_text(text, MESSAGE_NAME_BYTES)
    return b.decode("utf-8") if trunc else text


def write_chrome_json(tr, f):
    """Chrome Trace Event JSON of all retained data (PROTOCOL 9). ``f`` is a text
    file object."""
    tr.clock.tick(force=True)
    history, _discards = tr.snapshot()
    open_snap = tr.snapshot_open_zones()
    records = [r for _k, recs in history for r in recs]

    tracks = set()
    origin = None
    for r in records:
        tracks.add(r[2])
        if r[0] == P.REC_FIBER_SLICE:
            tracks.add(r[6])
        if origin is None or r[4] < origin:
            origin = r[4]
    for track, entries in open_snap:
        tracks.add(track)
        for e in entries:
            if origin is None or e[4] < origin:
                origin = e[4]
    if origin is None:
        origin = tr.clock.latest()[0]
    origin_real = tr.clock.to_realtime_ns(origin)
    tids = {t: i + 1 for i, t in enumerate(sorted(tracks))}

    def name_of(lid, rname):
        if rname is not None:
            return rname
        n = tr.loc_name(lid)
        return n if n is not None else "<loc %d>" % lid

    out = []
    w = out.append
    w('{"name":"process_name","ph":"M","pid":1,"tid":0,"args":{"name":%s,"pid":%d,"host":%s,'
      '"instance_id":"0x%016x"}}' % (_jstr(tr.process_name), tr.pid,
                                     _jstr(tr.host_name), tr.instance_id))
    # PROTOCOL 9: the SystemInfo entries as "system" (strings, as the native file has them):
    # the machine's, then the application's in insertion order.
    info = sysinfo_entries()
    system = (',"system":{%s}' % ",".join("%s:%s" % (_jstr(k), _jstr(v)) for k, v in info)
              if info else "")
    w('{"name":"process_labels","ph":"M","pid":1,"tid":0,"args":{"labels":%s,'
      '"svkt_origin_realtime_ns":%s,"svkt_origin_monotonic_ns":%s,"clock_domain_id":%s%s}}'
      % (json.dumps("svkt pid %d" % tr.pid), json.dumps(str(origin_real)),
         _jnum(origin + _clock.MONO_OFFSET),
         json.dumps(tr.clock_domain_id), system))
    w('{"name":"process_sort_index","ph":"M","pid":1,"tid":0,"args":{"sort_index":1}}')
    for track, tid in tids.items():
        info = tr.track_info(track)
        if info is None:
            kind, os_tid, parent, tname = P.TRACK_CUSTOM, 0, 0, "track %d" % track
        else:
            kind, os_tid, parent, tname = info[0], info[1], info[2], info[4]
        if kind == P.TRACK_FIBER:
            tname = "fiber: %s" % (tname or "fiber %d" % track)
        elif kind == P.TRACK_ASYNC:
            tname = "async: %s" % tname
        kind_s = {P.TRACK_THREAD: "thread", P.TRACK_FIBER: "fiber", P.TRACK_ASYNC: "async"}.get(kind, "custom")
        # PROTOCOL 9: track ids as "0x<16 hex>" strings (they may exceed 2^53).
        fiber_like = kind in (P.TRACK_FIBER, P.TRACK_ASYNC)
        extra = (',"parent_track":"0x%016x"' % parent) if fiber_like and parent else ""
        w('{"name":"thread_name","ph":"M","pid":1,"tid":%d,"args":{"name":%s,"track_id":"0x%016x",'
          '"track_kind":"%s","os_thread_id":%d%s}}'
          % (tid, _jstr(tname), track, kind_s, 0 if fiber_like else os_tid, extra))
        w('{"name":"thread_sort_index","ph":"M","pid":1,"tid":%d,"args":{"sort_index":%d}}'
          % (tid, tid))

    def flow_ev(phase, fid, ts, tid, fname):
        ph = _PH.get(phase)
        if ph is None:
            return
        bp = ',"bp":"e"' if ph != "s" else ""
        args = ',"args":{"name":%s}' % _jstr(fname) if fname else ""
        w('{"name":"flow","cat":"svkt.flow","ph":"%s","id":"0x%016x","ts":%s,"pid":1,"tid":%d%s%s}'
          % (ph, fid, _us(ts - origin), tid, bp, args))

    for r in records:
        k = r[0]
        tid = tids[r[2]]
        if k == P.REC_ZONE:
            # (kind, level, track, src, t0, t1, depth, flags, loc, name, flows, args)
            nm = name_of(r[8], r[9])
            w('{"name":%s,"cat":"%s%s","ph":"X","ts":%s,"dur":%s,"pid":1,"tid":%d,"args":%s}'
              % (_jstr(nm), _level_name(r[1]), _severity_cat(r[7]), _us(r[4] - origin),
                 _us(max(0, r[5] - r[4])), tid, _jargs(r[11])))
            fl = r[10]
            if fl:
                for i in range(0, len(fl) - 1, 2):
                    flow_ev(fl[i], fl[i + 1], r[4], tid, None)
        elif k == P.REC_INSTANT:
            # (kind, level, track, src, t, flags, loc, name, flows, args)
            w('{"name":%s,"cat":"%s%s","ph":"i","s":"t","ts":%s,"pid":1,"tid":%d,"args":%s}'
              % (_jstr(name_of(r[6], r[7])), _level_name(r[1]), _severity_cat(r[5]),
                 _us(r[4] - origin), tid, _jargs(r[9])))
        elif k == P.REC_COUNTER:
            w('{"name":%s,"cat":"counter","ph":"C","ts":%s,"pid":1,"tid":%d,"args":{%s:%s}}'
              % (_jstr(r[5]), _us(r[4] - origin), tid, _jstr(r[5]), _jnum(r[6])))
        elif k == P.REC_MESSAGE:
            text = _text(r[8])
            short = message_event_name(text)
            w('{"name":%s,"cat":"message%s","ph":"i","s":"t","ts":%s,"pid":1,"tid":%d,'
              '"args":{"text":%s,"level":"%s"}}'
              % (json.dumps(short), _severity_cat(r[5]), _us(r[4] - origin), tid, json.dumps(text),
                 _level_name(r[1])))
        elif k == P.REC_FRAME:
            w('{"name":%s,"cat":"frame","ph":"i","s":"p","ts":%s,"pid":1,"tid":%d}'
              % (_jstr(r[5]), _us(r[4] - origin), tid))
        elif k == P.REC_FLOW:
            flow_ev(r[5], r[6], r[4], tid, r[8])
        elif k == P.REC_FIBER_SLICE:
            info = tr.track_info(r[6])
            fname = (info[4] if info is not None and info[4] else "fiber %d" % r[6])
            w('{"name":%s,"cat":"fiber","ph":"X","ts":%s,"dur":%s,"pid":1,"tid":%d,'
              '"args":{"fiber_track":"0x%016x"}}'
              % (_jstr(fname), _us(r[4] - origin), _us(max(0, r[5] - r[4])), tid, r[6]))
    for track, entries in open_snap:
        tid = tids[track]
        for level, depth, lid, nm, t0 in entries:
            w('{"name":%s,"cat":"%s","ph":"B","ts":%s,"pid":1,"tid":%d,"args":{"svkt_open":true}}'
              % (_jstr(name_of(lid, nm)), _level_name(level), _us(t0 - origin), tid))

    f.write('{"displayTimeUnit":"ns","traceEvents":[\n')
    for i, line in enumerate(out):
        if i:
            f.write(",\n")
        f.write(line)
    f.write("\n]}\n")


# ---------------------------------------------------------------------- public helpers
def save_to_path(tr, path, fmt=P.SAVE_NATIVE, exclusive=False):
    """Writes a snapshot to ``path`` (atomically via a temp file unless exclusive)."""
    path = os.fspath(path)
    d = os.path.dirname(os.path.abspath(path))
    os.makedirs(d, exist_ok=True)
    if exclusive:
        # Created exclusively: never overwrites anything, also not via a race.
        with open(path, "xb") as fb:
            try:
                _write(tr, fb, fmt)
            except BaseException:
                fb.close()
                try:
                    os.remove(path)
                except OSError:
                    pass
                raise
        return path
    fd, tmp = tempfile.mkstemp(prefix=".svkt-", suffix=".tmp", dir=d)
    try:
        with os.fdopen(fd, "wb") as fb:
            _write(tr, fb, fmt)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise
    return path


def _write(tr, fb, fmt):
    if fmt == P.SAVE_CHROME_JSON:
        tf = io.TextIOWrapper(fb, encoding="utf-8", newline="\n", write_through=False)
        write_chrome_json(tr, tf)
        tf.flush()
        tf.detach()
    else:
        bw = io.BufferedWriter(fb, 1 << 20) if not isinstance(fb, io.BufferedIOBase) else fb
        write_native(tr, bw)
        bw.flush()


class SaveManager:
    """Executes consumer-requested saves on a worker thread, enforcing:
    loopback-only by default, one save in flight, >= min interval between
    saves, quota (file count / bytes) and producer-chosen exclusive file names."""

    def __init__(self, tr):
        self.tr = tr
        cfg = tr.cfg
        self.directory = cfg.save_directory or default_save_directory()
        self._private_dir = not cfg.save_directory
        self.min_interval = float(cfg.save_min_interval_s)
        self._lock = threading.Lock()
        self._busy = False
        self._last_start = None

    def check_peer(self, peer_is_loopback):
        """PROTOCOL 6: loopback peers need allow_remote_save, all other peers
        allow_remote_save_from_network (independently)."""
        cfg = self.tr.cfg
        if peer_is_loopback:
            if not cfg.allow_remote_save:
                return "remote save disabled"
        elif not cfg.allow_remote_save_from_network:
            return "remote save from the network not allowed"
        return None

    def request(self, request_id, fmt, tag, peer_is_loopback, done):
        """Starts a save; ``done(request_id, status, message)`` is called (possibly
        from the worker thread). Refusals are reported synchronously."""
        why = self.check_peer(peer_is_loopback)
        if why is None and fmt not in (P.SAVE_NATIVE, P.SAVE_CHROME_JSON):
            why = "unknown format %d" % fmt
        if why is None:
            with self._lock:
                t = time.monotonic()
                if self._busy:
                    why = "a save is already in progress"
                elif self._last_start is not None and t - self._last_start < self.min_interval:
                    why = "rate limited (min %.1f s between saves)" % self.min_interval
                else:
                    self._busy = True
                    self._last_start = t
        if why is not None:
            done(request_id, P.RESP_REFUSED, why)
            return
        th = threading.Thread(target=self._run, args=(request_id, fmt, tag, done),
                              name="svkt-save", daemon=True)
        th.start()

    def _run(self, request_id, fmt, tag, done):
        try:
            cfg = self.tr.cfg
            try:
                prepare_save_directory(self.directory, self._private_dir)
            except OSError as e:
                done(request_id, P.RESP_FAILED, "cannot create save directory: %s" % e)
                return
            count, total = directory_usage(self.directory)
            if count >= cfg.save_max_files or total >= cfg.save_max_bytes:
                done(request_id, P.RESP_REFUSED,
                     "save quota exceeded (%d files, %d bytes)" % (count, total))
                return
            name = save_file_name(self.tr.process_name, self.tr.pid, tag, fmt)
            path = os.path.join(self.directory, name)
            try:
                save_to_path(self.tr, path, fmt, exclusive=True)
            except FileExistsError:
                done(request_id, P.RESP_FAILED, "file exists: %s" % path)
                return
            except Exception as e:  # noqa: BLE001 - reported to the consumer
                done(request_id, P.RESP_FAILED, "save failed: %s" % e)
                return
            done(request_id, P.RESP_OK, os.path.abspath(path))
        finally:
            with self._lock:
                self._busy = False

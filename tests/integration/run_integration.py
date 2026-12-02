"""SVKT end-to-end integration scenarios (registered with ctest, one test per scenario).

    python run_integration.py SCENARIO --work DIR --svkt PATH --check PATH ... (see main())

Scenarios
  cpp_capture    C++ example (cv_pipeline) streamed to `svkt capture` -> .svkt -> `svkt info` / `svkt convert`
                 -> Chrome JSON validated with the json module; model checks via svkt_integration_check.
  mixed_capture  Python producer + C++ producer captured into ONE file (two streams); both present, both
                 aligned by the shared clock domain, overlapping on the timeline.
  saves          svkt::save() and Python svkt.save()/export_chrome_json() files readable by `svkt info` /
                 `svkt convert`; SaveRequest (native and JSON) through the reader's Connection to both producers;
                 the C++ library's own Chrome JSON export validated.
  multi_process  multi_process example with all its processes captured into one file; complete cross-process
                 flow chains (begin in the parent -> step in a child -> end in the parent) resolved by the model
                 and causally ordered on the shared timeline. Also the per-process snapshot files loaded together.
  viewer         svkt_viewer --open <multi_process capture> --screenshot (Linux: under xvfb-run without DISPLAY).
  auth_cpp       Authentication (PROTOCOL 3.3) against the C++ producer (cv_pipeline offering password, token and
                 key): the C++ reader (svkt_integration_check auth) captures completely with each method, is refused
                 with a wrong token, a wrong password, an unknown user and a key not in the set, and falls back
                 from a refused key to the right password. The key pairs come from the Python test helper, so the
                 reader's key loader and Monocypher's signature are checked against the producer's verifier.
                 Also the producer's auth_failures count.
  auth_python    The same against the Python producer (pure-Python Ed25519 verifier).
  auth_cli_mixed `svkt capture` with SVKT_AUTH_TOKEN and SVKT_AUTH_KEY (configuration directory isolated) of a
                 C++ producer that offers only the token and a Python producer that offers only the key, into one
                 file.

Everything binds 127.0.0.1 with ephemeral ports and discovery disabled. Exit code 0 = pass, 1 = fail,
77 = skipped (ctest SKIP_RETURN_CODE).
"""

import argparse
import atexit
import json
import os
import platform
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

SKIP = 77


class Failure(Exception):
    pass


def log(msg):
    print(msg, flush=True)


_LIVE = []  # every Proc started; killed (with their process groups) when this script ends


def _kill_all():
    for pr in _LIVE:
        pr.kill()


def _on_term(signum, frame):
    _kill_all()
    sys.exit(128 + signum)


class Proc:
    """A child process whose combined stdout/stderr is collected line by line on a thread."""

    def __init__(self, name, cmd, cwd=None, env=None):
        self.name = name
        self.lines = []
        self._q = queue.Queue()
        log("$ " + " ".join(cmd))
        # POSIX: own process group, so a timeout also kills grandchildren (xvfb-run -> svkt_viewer)
        # instead of leaving them orphaned.
        extra = {"start_new_session": True} if os.name == "posix" else {}
        self.p = subprocess.Popen(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  stdin=subprocess.DEVNULL, text=True, errors="replace", **extra)
        _LIVE.append(self)
        self._t = threading.Thread(target=self._pump, daemon=True)
        self._t.start()

    def _pump(self):
        for line in self.p.stdout:
            line = line.rstrip("\r\n")
            self.lines.append(line)
            self._q.put(line)
            print("  [%s] %s" % (self.name, line), flush=True)
        self._q.put(None)

    def wait_for(self, pattern, timeout=30.0):
        """Returns the first match of pattern in a (new) output line."""
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                raise Failure("%s: timed out waiting for /%s/" % (self.name, pattern))
            try:
                line = self._q.get(timeout=left)
            except queue.Empty:
                continue
            if line is None:
                raise Failure("%s exited (rc %s) before printing /%s/" % (self.name, self.p.poll(), pattern))
            m = rx.search(line)
            if m:
                return m

    def finish(self, timeout=60.0, expect_rc=0):
        try:
            rc = self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self._kill_tree()
            raise Failure("%s did not exit within %.0f s" % (self.name, timeout))
        self._t.join(5)
        if expect_rc is not None and rc != expect_rc:
            raise Failure("%s exited with %s (expected %s)" % (self.name, rc, expect_rc))
        return "\n".join(self.lines)

    def _kill_tree(self):
        if os.name == "posix":
            try:
                os.killpg(self.p.pid, signal.SIGKILL)
            except OSError:
                pass
        if self.p.poll() is None:
            self.p.kill()
        try:
            self.p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            pass

    def kill(self):
        if self.p.poll() is None:
            self._kill_tree()


def run(cmd, timeout=180.0, expect_rc=0, name=None, env=None):
    p = Proc(name or os.path.basename(cmd[0]), cmd, env=env)
    return p.finish(timeout=timeout, expect_rc=expect_rc)


def need(cond, what):
    if not cond:
        raise Failure(what)
    log("  ok: " + what)


# ---------------------------------------------------------------------------------------------------------------
# Validation helpers
# ---------------------------------------------------------------------------------------------------------------
def validate_chrome_json(path, min_zones=1, want_flows=False, want_pids=1, process_names=()):
    """Strict JSON parse + structural checks of a Chrome Trace Event file (PROTOCOL 9)."""
    with open(path, "r", encoding="utf-8") as f:
        doc = json.load(f)  # raises on invalid JSON (incl. invalid UTF-8 via the strict codec)
    events = doc["traceEvents"] if isinstance(doc, dict) else doc
    need(isinstance(events, list) and events, "%s: traceEvents is a non-empty list" % os.path.basename(path))
    by_ph = {}
    pids = set()
    names = set()
    for e in events:
        if not isinstance(e, dict) or "ph" not in e:
            raise Failure("%s: event without ph: %r" % (path, e))
        ph = e["ph"]
        by_ph[ph] = by_ph.get(ph, 0) + 1
        if "pid" in e:
            pids.add(e["pid"])
        if ph == "X":
            if not isinstance(e.get("ts"), (int, float)) or not isinstance(e.get("dur"), (int, float)):
                raise Failure("%s: X event without numeric ts/dur: %r" % (path, e))
            if e["dur"] < 0:
                raise Failure("%s: negative duration: %r" % (path, e))
        if ph in ("s", "t", "f"):
            if not (isinstance(e.get("id"), str) and e["id"].startswith("0x")):
                raise Failure("%s: flow event id must be a 0x string: %r" % (path, e))
        if ph == "M" and e.get("name") == "process_name":
            names.add(e.get("args", {}).get("name"))
    log("  %s: %d events %s, pids %s" % (os.path.basename(path), len(events), dict(sorted(by_ph.items())),
                                         sorted(pids)))
    need(by_ph.get("X", 0) >= min_zones, "at least %d complete events (X)" % min_zones)
    if want_flows:
        need(by_ph.get("s", 0) > 0 and by_ph.get("f", 0) > 0, "flow start and finish events present")
    need(len(pids) >= want_pids, "at least %d process(es)" % want_pids)
    for n in process_names:
        need(n in names, "process_name metadata for %s" % n)
    return doc


def check_png(path, min_bytes=10000):
    need(os.path.isfile(path), "screenshot written")
    with open(path, "rb") as f:
        head = f.read(24)
    need(head[:8] == b"\x89PNG\r\n\x1a\n", "PNG signature")
    w = int.from_bytes(head[16:20], "big")
    h = int.from_bytes(head[20:24], "big")
    need(w > 0 and h > 0, "PNG size %dx%d" % (w, h))
    need(os.path.getsize(path) >= min_bytes, "PNG not trivially small (%d bytes)" % os.path.getsize(path))


# ---------------------------------------------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------------------------------------------
LOOPBACK = ["--port", "0", "--bind", "127.0.0.1", "--no-discovery"]
PORT_RX = r"listening on port (\d+)"


def start_cv(a, name, seconds, extra=()):
    p = Proc(name, [a.cv, "--seconds", str(seconds), "--name", name] + LOOPBACK + list(extra))
    return p, int(p.wait_for(PORT_RX).group(1))


def start_py(a, name, seconds, extra=()):
    if not a.python_src:
        raise Failure("--python-src not given")
    p = Proc(name, [sys.executable, os.path.join(a.here, "py_producer.py"), "--python-src", a.python_src,
                    "--seconds", str(seconds), "--name", name] + list(extra))
    return p, int(p.wait_for(r"py_producer: svkt port (\d+)").group(1))


def capture(a, ports, out, seconds=90):
    """`svkt capture` until every producer has shut down (Goodbye) or `seconds` passed."""
    eps = ["127.0.0.1:%d" % p for p in ports]
    return Proc("capture", [a.svkt, "capture"] + eps + ["-o", out, "--seconds", str(seconds)])


def svkt_info(a, path):
    out = run([a.svkt, "info", path, "--tracks"])
    need("malformed 0" in out, "svkt info %s: no malformed messages" % os.path.basename(path))
    return out


def svkt_convert(a, src, dst):
    run([a.svkt, "convert", src, "-o", dst])
    need(os.path.isfile(dst), "svkt convert wrote %s" % os.path.basename(dst))
    return dst


def check_model(a, files, *opts):
    run([a.check, "expect"] + list(files) + list(opts), name="check")


def causal_tolerance_us():
    """Allowed backward step between causally ordered zones of different processes on the shared timeline.

    Each process maps its TSC ticks to the shared monotonic clock by linear interpolation between clock samples
    (live: 10/s; snapshot clock log: 10/s for the last minute). The error between samples is about
    (rate change x spacing / 4): microseconds with Windows QPC or NTP-slewed Linux (<= 500 ppm), but WSL2 (also
    Docker Desktop's WSL2 backend) steps the TSC -> CLOCK_MONOTONIC rate by ~5 %, i.e. up to ~1 ms.
    """
    rel = platform.release().lower()
    return 1000 if ("microsoft" in rel or "wsl" in rel) else 200


def scenario_cpp_capture(a):
    cv, port = start_cv(a, "integ_cv", 4)
    cap = capture(a, [port], os.path.join(a.work, "cv_capture.svkt"))
    try:
        cv.finish(timeout=60)
        cap.finish(timeout=60)
    finally:
        cv.kill()
        cap.kill()
    f = os.path.join(a.work, "cv_capture.svkt")
    info = svkt_info(a, f)
    need("integ_cv" in info, "info lists the producer")
    check_model(a, [f], "--streams", "1", "--process", "integ_cv", "--library", "svkt-cpp", "--min-zones", "1000",
                "--same-domain")
    j = svkt_convert(a, f, os.path.join(a.work, "cv_capture.json"))
    validate_chrome_json(j, min_zones=1000, want_flows=True, process_names=["integ_cv"])


def scenario_mixed_capture(a):
    py, py_port = start_py(a, "integ_py", 5)
    cv, cv_port = start_cv(a, "integ_cv_mixed", 5)
    out = os.path.join(a.work, "mixed_capture.svkt")
    cap = capture(a, [py_port, cv_port], out)
    try:
        py.finish(timeout=60)
        cv.finish(timeout=60)
        cap.finish(timeout=60)
    finally:
        for p in (py, cv, cap):
            p.kill()
    info = svkt_info(a, out)
    need("integ_py" in info and "integ_cv_mixed" in info, "info lists both producers")
    # Same host: both streams share the consumer's clock domain (C++ QPC/TSC vs Python perf_counter_ns).
    check_model(a, [out], "--streams", "2", "--process", "integ_py", "--process", "integ_cv_mixed",
                "--library", "svkt-cpp", "--library", "svkt-python", "--min-zones", "100", "--same-domain",
                "--overlap-ms", "2000")
    j = svkt_convert(a, out, os.path.join(a.work, "mixed_capture.json"))
    validate_chrome_json(j, min_zones=1000, want_flows=True, want_pids=2,
                         process_names=["integ_py", "integ_cv_mixed"])


def scenario_saves(a):
    req_cpp = os.path.join(a.work, "requested_cpp")
    req_py = os.path.join(a.work, "requested_py")
    for d in (req_cpp, req_py):
        os.makedirs(d, exist_ok=True)
    cv_saved = os.path.join(a.work, "cv_saved.svkt")
    py_saved = os.path.join(a.work, "py_saved.svkt")
    py_json = os.path.join(a.work, "py_saved.json")
    cv, cv_port = start_cv(a, "integ_cv_save", 6, ["--save", cv_saved, "--save-dir", req_cpp])
    py, py_port = start_py(a, "integ_py_save", 6, ["--save", py_saved, "--json", py_json, "--save-dir", req_py])
    try:
        time.sleep(1.0)  # let both record a little
        out = run([a.check, "save-request", "127.0.0.1:%d" % cv_port, "--format", "native", "--tag", "integ"],
                  timeout=60, name="saverequest-cpp")
        req_native = re.search(r"saved: (.*)", out).group(1).strip()
        out = run([a.check, "save-request", "127.0.0.1:%d" % py_port, "--format", "json", "--tag", "integ"],
                  timeout=60, name="saverequest-py")
        req_json = re.search(r"saved: (.*)", out).group(1).strip()
        cv_out = cv.finish(timeout=60)
        py_out = py.finish(timeout=60)
    finally:
        cv.kill()
        py.kill()
    need("saved " + cv_saved in cv_out, "svkt::save() reported success")
    need("saved " in py_out, "svkt.save() reported success")
    need(os.path.dirname(os.path.abspath(req_native)) == os.path.abspath(req_cpp),
         "C++ SaveRequest file is in the configured save directory")
    need(os.path.basename(req_native).startswith("integ_cv_save_") and req_native.endswith("_integ.svkt"),
         "C++ SaveRequest file name follows <process>_<pid>_<time>_<tag>.svkt")
    need(os.path.dirname(os.path.abspath(req_json)) == os.path.abspath(req_py) and req_json.endswith("_integ.json"),
         "Python SaveRequest JSON file is in the configured save directory")
    for f in (cv_saved, py_saved, req_native):
        svkt_info(a, f)
        validate_chrome_json(svkt_convert(a, f, f + ".json"), min_zones=100)
    # Producer-side Chrome JSON (Python export and the JSON SaveRequest).
    validate_chrome_json(py_json, min_zones=100, want_flows=True, process_names=["integ_py_save"])
    validate_chrome_json(req_json, min_zones=100, process_names=["integ_py_save"])
    # The C++ library's own Chrome JSON export (coroutines example: fibers + flows).
    coro_json = os.path.join(a.work, "coroutines.json")
    run([a.coro, "--seconds", "2", "--save", coro_json] + LOOPBACK, timeout=60)
    validate_chrome_json(coro_json, min_zones=100, want_flows=True, process_names=["coroutines"])
    # The snapshot and the requested save come from the same process instance: they merge into one stream.
    check_model(a, [cv_saved, req_native, py_saved], "--streams", "2", "--process", "integ_cv_save",
                "--process", "integ_py_save", "--library", "svkt-cpp", "--library", "svkt-python",
                "--min-zones", "100", "--mutually-aligned")


def scenario_multi_process(a):
    prefix = os.path.join(a.work, "mp")
    mp = Proc("multi_process", [a.mp, "--children", "3", "--seconds", "5", "--save", prefix] + LOOPBACK)
    try:
        ports = [int(x) for x in mp.wait_for(r"all producers ready, svkt ports ([\d,]+)").group(1).split(",")]
        need(len(ports) == 4 and all(ports), "parent and 3 children report their svkt ports")
        out = os.path.join(a.work, "mp_capture.svkt")
        cap = capture(a, ports, out)
        try:
            mp_out = mp.finish(timeout=90)
            cap.finish(timeout=60)
        finally:
            cap.kill()
    finally:
        mp.kill()
    need("0 child failures" in mp_out, "all children succeeded")
    info = svkt_info(a, out)
    need(all(n in info for n in ("mp_parent", "mp_child0", "mp_child1", "mp_child2")), "info lists all 4 processes")
    # Flows: dispatch item (parent, begin) -> process item (child, step) -> collect result (parent, end).
    check_model(a, [out], "--streams", "4", "--process", "mp_parent", "--process", "mp_child0", "--process",
                "mp_child1", "--process", "mp_child2", "--min-zones", "100", "--same-domain", "--overlap-ms", "3000",
                "--cross-flows", "100", "--causal-tolerance-us", str(causal_tolerance_us()))
    saved = [prefix + "_" + r + ".svkt" for r in ("parent", "child0", "child1", "child2")]
    for f in saved:
        need(os.path.isfile(f), "per-process snapshot %s" % os.path.basename(f))
    # Saved files: aligned exactly among each other (the consumer check can legitimately fail if the wall clock
    # was stepped since the save, e.g. by WSL2's host time sync).
    check_model(a, saved, "--streams", "4", "--mutually-aligned", "--cross-flows", "100",
                "--causal-tolerance-us", str(causal_tolerance_us()))
    validate_chrome_json(svkt_convert(a, out, os.path.join(a.work, "mp_capture.json")), min_zones=1000,
                         want_flows=True, want_pids=4)
    if a.fixture:
        shutil.copyfile(out, a.fixture)
        log("  fixture for the viewer scenario: " + a.fixture)


def scenario_viewer(a):
    if not a.viewer:
        log("viewer not built: skipped")
        return SKIP
    src = a.fixture
    if not src or not os.path.isfile(src):
        raise Failure("capture fixture %r missing (run the multi_process scenario first)" % src)
    prefix = []
    if sys.platform.startswith("linux") and not os.environ.get("DISPLAY"):
        xvfb = shutil.which("xvfb-run")
        if not xvfb:
            log("no DISPLAY and no xvfb-run: skipped")
            return SKIP
        prefix = [xvfb, "-a", "-s", "-screen 0 1600x1000x24"]
    png = os.path.join(a.work, "viewer_mp_capture.png")
    # Under ASan: the GL driver / X11 libraries leak at exit (not attributable to SVKT; the viewer's
    # own code is leak-checked by the headless viewer_tests), so LeakSanitizer is off for this process.
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=0"  # (ignored without ASan)
    out = run(prefix + [a.viewer, "--open", src, "--screenshot", png, "--width", "1600", "--height", "900",
                        "--no-discovery", "--flows"], timeout=240, name="viewer", env=env)
    need("screenshot: wrote" in out, "viewer reports the screenshot")
    m = re.search(r"\((\d+)x(\d+), (\d+) streams, (\d+) zones\)", out)
    need(m is not None and int(m.group(3)) == 4 and int(m.group(4)) > 1000,
         "viewer loaded 4 streams with zones (%s)" % (m.group(0) if m else "?"))
    check_png(png)


# ---------------------------------------------------------------------------------------------------------------
# Authentication (PROTOCOL 3.3). CMakeLists.txt registers every `def scenario_auth...(a)` as integration_<name>; the
# SCENARIOS key is the function name without "scenario_".
# ---------------------------------------------------------------------------------------------------------------
AUTH_USER = "integ_user"
AUTH_PASSWORD = "integ pw:42"  # a space and a colon: the producers split USER:PASS at the first colon
AUTH_TOKEN = "integ-token-0123456789"
AUTH_ENV = ("SVKT_AUTH_USER", "SVKT_AUTH_PASSWORD", "SVKT_AUTH_TOKEN", "SVKT_AUTH_KEY")


def write_keys(a):
    """Fresh key pairs written by python/tests/helpers.py (the OpenSSH writer the Python tests use): an allowed one,
    whose .pub file is the producers' keys file, and a stranger's that no producer allows. Returns
    (allowed private key, keys file, stranger private key)."""
    if not a.python_src:
        raise Failure("--python-src not given")
    for d in (os.path.join(a.python_src, "tests"), a.python_src):
        d = os.path.abspath(d)
        if d not in sys.path:
            sys.path.insert(0, d)
    import helpers  # noqa: E402  (python/tests; imports svkt from the source tree)
    d = os.path.join(a.work, "keys")
    os.makedirs(d, exist_ok=True)
    allowed = helpers.write_key_pair(d, os.urandom(32), name="id_allowed", comment="integration allowed")
    stranger = helpers.write_key_pair(d, os.urandom(32), name="id_stranger", comment="integration stranger")
    return allowed, allowed + ".pub", stranger


def auth_cmd(a, port, *opts):
    return [a.check, "auth", "127.0.0.1:%d" % port] + list(opts)


def auth_producer_scenario(a, kind):
    """One producer of `kind` ("cpp" / "python") offering all three methods, and the C++ reader against it."""
    allowed, keys_file, stranger = write_keys(a)
    name = "integ_auth_" + kind
    extra = ["--auth-token", AUTH_TOKEN, "--auth-password", AUTH_USER + ":" + AUTH_PASSWORD, "--auth-keys", keys_file]
    prod, port = (start_cv if kind == "cpp" else start_py)(a, name, 6, extra)
    offered = ["--expect-offered", "password,token,key"]
    good = [("key", ["--auth-key", allowed]),
            ("token", ["--auth-token", AUTH_TOKEN]),
            ("password", ["--auth-user", AUTH_USER, "--auth-password", AUTH_PASSWORD])]
    procs = [prod]
    try:
        # A complete capture with each method, side by side (3 of the producer's 4 consumer slots), until Goodbye.
        # Automatic method choice: each run has only the one credential.
        for m, cred in good:
            procs.append(Proc("auth-" + m, auth_cmd(a, port, *cred) + offered + [
                "--expect", "accepted", "--expect-used", m, "--expect-tried", m, "--process", name,
                "--min-zones", "1000" if kind == "cpp" else "100"]))
        # Refusals take no slot. Each is one connection (one method set, so no fallback).
        refusals = [("wrong-token", ["--auth-token", "wrong-token"], "token"),
                    ("wrong-password", ["--auth-user", AUTH_USER, "--auth-password", "wrong password"], "password"),
                    ("unknown-user", ["--auth-user", "intruder", "--auth-password", AUTH_PASSWORD], "password"),
                    ("stranger-key", ["--auth-key", stranger], "key")]
        for label, cred, m in refusals:
            run(auth_cmd(a, port, *cred) + offered + ["--expect", "refused", "--expect-used", m,
                                                      "--expect-tried", m], timeout=60, name="auth-" + label)
        # Fallback: the stranger's key is refused, a second connection with the password is accepted (4th slot).
        run(auth_cmd(a, port, "--auth-key", stranger, "--auth-user", AUTH_USER, "--auth-password", AUTH_PASSWORD)
            + offered + ["--expect", "accepted", "--expect-used", "password", "--expect-tried", "key,password",
                         "--until", "history", "--process", name], timeout=60, name="auth-fallback")
        # The same through a forced method: only the key is tried, so it is refused although a password is set.
        run(auth_cmd(a, port, "--auth-key", stranger, "--auth-user", AUTH_USER, "--auth-password", AUTH_PASSWORD,
                     "--auth-method", "key") + offered + ["--expect", "refused", "--expect-used", "key",
                                                          "--expect-tried", "key"], timeout=60, name="auth-only-key")
        prod_out = prod.finish(timeout=60)
        for p in procs[1:]:
            p.finish(timeout=60)
    finally:
        # After a failed step: the captures before the producer. Killing the producer first lets a capture still
        # running report "connection closed by producer" and a short stream, which reads like a second failure.
        for p in reversed(procs):
            p.kill()
    log("  ok: 3 complete captures (key, token, password), 5 refusals, 1 fallback")
    # AuthFailed answers: 4 refusals, the fallback's key, the forced key (a key not in the set is still refused with
    # AuthFailed and counted; it only costs no budget).
    label = "py_producer" if kind == "python" else "cv_pipeline"
    m = re.search(label + r": auth_failures (\d+)", prod_out)
    need(m is not None and int(m.group(1)) == 6,
         "%s producer counted 6 refused attempts (%s)" % ("Python" if kind == "python" else "C++",
                                                        m.group(1) if m else "?"))


def scenario_auth_cpp(a):
    auth_producer_scenario(a, "cpp")


def scenario_auth_python(a):
    auth_producer_scenario(a, "python")


def scenario_auth_cli_mixed(a):
    allowed, keys_file, _ = write_keys(a)
    cv, cv_port = start_cv(a, "integ_auth_cli_cv", 5, ["--auth-token", AUTH_TOKEN])
    py, py_port = start_py(a, "integ_auth_cli_py", 5, ["--auth-keys", keys_file])
    out = os.path.join(a.work, "auth_cli_mixed.svkt")
    # The CLI also tries the default key (<config>/svkt/id_ed25519): point the configuration directory at an empty
    # one, so a developer's own key never takes part.
    cfg = os.path.join(a.work, "config")
    os.makedirs(cfg)
    env = {k: v for k, v in os.environ.items() if k not in AUTH_ENV}
    for k in ("APPDATA", "XDG_CONFIG_HOME", "HOME"):
        env[k] = cfg
    env["SVKT_AUTH_TOKEN"] = AUTH_TOKEN
    env["SVKT_AUTH_KEY"] = allowed
    cap = Proc("capture", [a.svkt, "capture", "127.0.0.1:%d" % cv_port, "127.0.0.1:%d" % py_port, "-o", out,
                           "--seconds", "90"], env=env)
    try:
        cv.finish(timeout=60)
        py_out = py.finish(timeout=60)
        cap.finish(timeout=60)
    finally:
        for p in (cap, cv, py):  # the capture first (see auth_producer_scenario)
            p.kill()
    need("py_producer: auth_failures 0" in py_out, "Python producer refused nothing")
    info = svkt_info(a, out)
    need("integ_auth_cli_cv" in info and "integ_auth_cli_py" in info, "info lists both producers")
    check_model(a, [out], "--streams", "2", "--process", "integ_auth_cli_cv", "--process", "integ_auth_cli_py",
                "--library", "svkt-cpp", "--library", "svkt-python", "--min-zones", "100", "--same-domain")


SCENARIOS = {
    "cpp_capture": scenario_cpp_capture,
    "mixed_capture": scenario_mixed_capture,
    "saves": scenario_saves,
    "multi_process": scenario_multi_process,
    "viewer": scenario_viewer,
    "auth_cpp": scenario_auth_cpp,
    "auth_python": scenario_auth_python,
    "auth_cli_mixed": scenario_auth_cli_mixed,
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("scenario", choices=sorted(SCENARIOS))
    ap.add_argument("--work", required=True)
    ap.add_argument("--svkt", required=True, help="svkt CLI")
    ap.add_argument("--check", required=True, help="svkt_integration_check")
    ap.add_argument("--cv", help="svkt_example_cv_pipeline")
    ap.add_argument("--mp", help="svkt_example_multi_process")
    ap.add_argument("--coro", help="svkt_example_coroutines")
    ap.add_argument("--viewer", help="svkt_viewer (optional)")
    ap.add_argument("--python-src", help="directory containing the svkt Python package")
    ap.add_argument("--fixture", help="multi_process capture shared with the viewer scenario")
    a = ap.parse_args()
    atexit.register(_kill_all)
    if os.name == "posix":
        signal.signal(signal.SIGTERM, _on_term)
    a.here = os.path.dirname(os.path.abspath(__file__))
    a.work = os.path.abspath(os.path.join(a.work, a.scenario))
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    t0 = time.time()
    try:
        rc = SCENARIOS[a.scenario](a) or 0
    except Failure as e:
        log("FAILED: %s" % e)
        return 1
    log("%s: %s in %.1f s" % (a.scenario, "SKIPPED" if rc == SKIP else "PASSED", time.time() - t0))
    return rc


if __name__ == "__main__":
    sys.exit(main())

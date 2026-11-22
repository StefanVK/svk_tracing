"""Round-4 soak driver: runs soak_app (C++) + py_app (Python) for N minutes while consumers
connect/capture/disconnect/get killed, SaveRequests, misbehaving raw-socket consumers, and
validates every capture/save. Writes <data>/driver.log and <data>/driver_summary.json.
"""
import argparse
import glob
import json
import os
import random
import socket
import struct
import subprocess
import sys
import threading
import time

ap = argparse.ArgumentParser()
ap.add_argument("--bin", required=True)        # dir with soak_app, soak_ctl
ap.add_argument("--cli", required=True)        # svkt CLI
ap.add_argument("--viewer", default="")
ap.add_argument("--repo", required=True)
ap.add_argument("--data", required=True)
ap.add_argument("--minutes", type=float, default=35)
ap.add_argument("--seed", type=int, default=1)
args = ap.parse_args()

EXE = ".exe" if sys.platform == "win32" else ""
os.makedirs(args.data, exist_ok=True)
LOG = open(os.path.join(args.data, "driver.log"), "a", buffering=1)
T0 = time.monotonic()
rng = random.Random(args.seed)
results = {"captures": [], "viewer": [], "misbehave": [], "saverequests": [], "level": [], "validations": [],
           "problems": []}
rlock = threading.Lock()


def log(*a):
    msg = "[%8.1f] %s" % (time.monotonic() - T0, " ".join(str(x) for x in a))
    LOG.write(msg + "\n")
    print(msg, flush=True)


def problem(what):
    log("PROBLEM:", what)
    with rlock:
        results["problems"].append([round(time.monotonic() - T0, 1), what])


def run(cmd, timeout):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
        return p.returncode, p.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired as e:
        return "TIMEOUT", (e.stdout or b"").decode("utf-8", "replace")


# ---------------------------------------------------------------------------------------------
# validation (background)
# ---------------------------------------------------------------------------------------------
vq = []
vcv = threading.Condition()
validated = set()


def validate_file(path, keep=False, truncated_ok=False):
    sz = os.path.getsize(path) if os.path.exists(path) else -1
    rc, out = run([os.path.join(args.bin, "soak_ctl" + EXE), "validate", path, "--edge-ms", "1000"], 900)
    rc2, out2 = run([args.cli, "info", path], 900)
    summary = [l for l in out.splitlines() if l.startswith(("file", "stream", "flows", "nesting", "RESULT", "  ", "LOAD"))]
    entry = {"path": path, "bytes": sz, "rc": rc, "info_rc": rc2, "report": summary[:40]}
    with rlock:
        results["validations"].append(entry)
    log("validated", os.path.basename(path), "%.1f MiB" % (sz / 1048576.0), "rc", rc, "info rc", rc2)
    for l in summary:
        LOG.write("      " + l + "\n")
    bad = rc not in (0,) or rc2 != 0
    if rc == "TIMEOUT" or rc2 == "TIMEOUT":
        problem("validation hang on %s" % path)
    elif bad:
        import re as _re
        mal = sum(int(x) for x in _re.findall(r"malformed (\d+)", out))
        if truncated_ok and rc in (0, 3) and rc2 == 0 and mal == 0 and "UNEXPLAINED pipeline 0" in out.replace("UNEXPLAINED pipeline 0,", "UNEXPLAINED pipeline 0"):
            pass
        else:
            problem("validation failed rc=%s info=%s on %s" % (rc, rc2, path))
            keep = True
    if rc2 != 0:
        LOG.write("      info output: " + out2[-2000:].replace("\n", "\n      ") + "\n")
    if not keep:
        try:
            os.remove(path)
        except OSError:
            pass


def validator_thread():
    while True:
        with vcv:
            while not vq:
                vcv.wait()
            item = vq.pop(0)
        if item is None:
            return
        try:
            validate_file(*item)
        except Exception as e:  # noqa: BLE001
            problem("validator exception %r" % e)


def enqueue_validation(path, keep=False, truncated_ok=False):
    with vcv:
        vq.append((path, keep, truncated_ok))
        vcv.notify()


vt = threading.Thread(target=validator_thread, daemon=True)
vt.start()


def scan_saves(final=False):
    for pat in ("saves/*.svkt", "reqsaves/*.svkt", "pysaves/*.svkt", "pyreqsaves/*.svkt"):
        for p in sorted(glob.glob(os.path.join(args.data, pat))):
            if p in validated:
                continue
            # skip files still being written (size changing)
            s1 = os.path.getsize(p)
            time.sleep(0.5)
            if os.path.getsize(p) != s1 or (time.time() - os.path.getmtime(p) < 3 and not final):
                continue
            validated.add(p)
            enqueue_validation(p, keep=p.endswith("_0.svkt") or p.endswith("final.svkt"))
    for pat in ("saves/*.json", "reqsaves/*.json", "pyreqsaves/*.json"):
        for p in sorted(glob.glob(os.path.join(args.data, pat))):
            if p in validated:
                continue
            if time.time() - os.path.getmtime(p) < 5 and not final:
                continue
            validated.add(p)
            check_json(p)


def check_json(path):
    """Line-wise Chrome JSON check (files can be hundreds of MB)."""
    t = time.monotonic()
    n = bad = 0
    phases = {}
    flows = {}
    try:
        with open(path, "rb") as f:
            head = f.read(4096)
            f.seek(0)
            if len(head) < 2 or head.lstrip()[:1] != b"{":
                problem("json %s: does not start with an object" % path)
                return
            # Try a full parse when small enough.
            sz = os.path.getsize(path)
            if sz < 300 << 20:
                doc = json.load(f)
                evs = doc["traceEvents"] if isinstance(doc, dict) else doc
                for e in evs:
                    n += 1
                    ph = e.get("ph")
                    phases[ph] = phases.get(ph, 0) + 1
                    if ph in ("s", "t", "f"):
                        flows.setdefault(e.get("id"), set()).add(ph)
            else:
                for line in f:
                    s = line.strip().rstrip(b",")
                    if not s.startswith(b"{") or s.startswith(b'{"traceEvents"') or s.startswith(b"{\"displayTimeUnit"):
                        continue
                    try:
                        e = json.loads(s)
                    except ValueError:
                        bad += 1
                        continue
                    n += 1
                    ph = e.get("ph")
                    phases[ph] = phases.get(ph, 0) + 1
    except Exception as e:  # noqa: BLE001
        problem("json %s: parse error %r" % (path, e))
        return
    comp = sum(1 for v in flows.values() if "s" in v and "f" in v)
    log("json", os.path.basename(path), "%.1f MiB" % (os.path.getsize(path) / 1048576.0), "events", n, "bad lines", bad,
        "phases", phases, "flows", len(flows), "complete", comp, "in %.1f s" % (time.monotonic() - t))
    with rlock:
        results["validations"].append({"path": path, "json_events": n, "bad": bad, "phases": phases, "flows": len(flows),
                                       "complete_flows": comp})
    if bad:
        problem("json %s: %d unparsable lines" % (path, bad))
    try:
        os.remove(path)
    except OSError:
        pass


# ---------------------------------------------------------------------------------------------
# processes
# ---------------------------------------------------------------------------------------------
def wait_file(p, timeout):
    t = time.monotonic() + timeout
    while time.monotonic() < t:
        if os.path.exists(p):
            return True
        time.sleep(0.1)
    return False


py_port_file = os.path.join(args.data, "py_ports.json")
py_stop = os.path.join(args.data, "py_stop")
app_port_file = os.path.join(args.data, "app_port.txt")
app_stop = os.path.join(args.data, "app_stop")
for p in (py_port_file, py_stop, app_port_file, app_stop):
    if os.path.exists(p):
        os.remove(p)
py_log = open(os.path.join(args.data, "py_app.log"), "w")
py = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "py_app.py"), "--repo",
                       args.repo, "--out", args.data, "--port-file", py_port_file, "--stop-file", py_stop],
                      stdout=py_log, stderr=subprocess.STDOUT)
if not wait_file(py_port_file, 30):
    problem("py_app did not start")
    sys.exit(1)
pyports = json.load(open(py_port_file))
log("py_app", pyports)
app_log = open(os.path.join(args.data, "soak_app.log"), "w")
app = subprocess.Popen([os.path.join(args.bin, "soak_app" + EXE), "--out", args.data, "--minutes", str(args.minutes + 10),
                        "--py-port", str(pyports["http_port"]), "--port-file", app_port_file, "--stop-file", app_stop],
                       stdout=app_log, stderr=subprocess.STDOUT)
if not wait_file(app_port_file, 30):
    problem("soak_app did not start")
    sys.exit(1)
app_port = int(open(app_port_file).read().strip())
CPP = "127.0.0.1:%d" % app_port
PY = "127.0.0.1:%d" % pyports["svkt_port"]
log("soak_app port", app_port, "pid", app.pid)


def alive_check():
    if app.poll() is not None:
        problem("soak_app exited unexpectedly rc=%s" % app.returncode)
        return False
    if py.poll() is not None:
        problem("py_app exited unexpectedly rc=%s" % py.returncode)
        return False
    return True


# ---------------------------------------------------------------------------------------------
# activities
# ---------------------------------------------------------------------------------------------
def hdr():
    return b"SVKT" + struct.pack("<HH", 1, 1)


def ping(tok):
    return struct.pack("<IB", 17, 0x81) + struct.pack("<QQ", tok, int(time.monotonic() * 1e9))


def consumer_probe(ep):
    """Connects as one more consumer and returns the type of the first message
    ("type 0x01" = Hello: served; "type 0x0e" = Error, e.g. Busy)."""
    host, port = ep.split(":")
    try:
        s = socket.create_connection((host, int(port)), timeout=5)
        s.settimeout(5)
        s.sendall(hdr())
        data = b""
        t = time.monotonic() + 5
        while time.monotonic() < t and len(data) < 8 + 5:
            c = s.recv(4096)
            if not c:
                break
            data += c
        s.close()
        if len(data) >= 13:
            typ = data[12]
            return "type 0x%02x" % typ
        return "short %d bytes" % len(data)
    except Exception as e:  # noqa: BLE001
        return "error %r" % e


cap_idx = [0]


def act_capture(eps=None):
    eps = eps or [CPP, PY]
    i = cap_idx[0]
    cap_idx[0] += 1
    out = os.path.join(args.data, "cap_%d.svkt" % i)
    secs = rng.uniform(60, 180)
    kill_at = rng.uniform(20, secs - 10) if rng.random() < 0.3 else None
    log("capture", i, eps, "secs %.0f" % secs, "kill at %.0f" % kill_at if kill_at else "")
    t = time.monotonic()
    p = subprocess.Popen([args.cli, "capture"] + eps + ["-o", out, "--seconds", "%.1f" % secs], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    probe_done = False
    outbuf = []
    reader = threading.Thread(target=lambda: outbuf.append(p.stdout.read()), daemon=True)
    reader.start()
    killed = False
    while p.poll() is None:
        el = time.monotonic() - t
        if not probe_done and el > 15:
            probe_done = True
            # A producer serves several consumers (max_consumers, default 4): a
            # second one during the capture is served too (its own history snapshot).
            r = consumer_probe(CPP)
            log("  second consumer probe cpp during capture:", r)
            if "0x01" not in r:
                problem("second consumer during capture did not get Hello(0x01): %s" % r)
        if kill_at and el > kill_at:
            p.kill()
            killed = True
            break
        if el > secs + 90:
            problem("capture %d hang (> %.0f s)" % (i, secs + 90))
            p.kill()
            killed = True
            break
        time.sleep(0.2)
    p.wait()
    reader.join(5)
    text = (outbuf[0] if outbuf else b"").decode("utf-8", "replace")
    tail = [l for l in text.splitlines() if l.startswith(("stream", "wrote", "error"))]
    log("  capture %d rc=%s killed=%s %.0f s" % (i, p.returncode, killed, time.monotonic() - t), tail)
    with rlock:
        results["captures"].append({"i": i, "secs": secs, "killed": killed, "rc": p.returncode, "tail": tail})
    if not killed and p.returncode != 0:
        problem("capture %d rc=%s: %s" % (i, p.returncode, tail))
    if os.path.exists(out):
        enqueue_validation(out, keep=(i == 0), truncated_ok=killed)


view_idx = [0]


def act_viewer():
    if not args.viewer:
        return act_capture()
    i = view_idx[0]
    view_idx[0] += 1
    wait = rng.uniform(60, 120)
    kill_at = rng.uniform(15, wait) if rng.random() < 0.35 else None
    png = os.path.join(args.data, "view_%d.png" % i)
    log("viewer", i, "wait %.0f" % wait, "kill at %.0f" % kill_at if kill_at else "")
    t = time.monotonic()
    p = subprocess.Popen([args.viewer, "--connect", CPP, "--connect", PY, "--no-discovery", "--screenshot", png, "--wait",
                          "%.0f" % wait, "--flows"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    outbuf = []
    reader = threading.Thread(target=lambda: outbuf.append(p.stdout.read()), daemon=True)
    reader.start()
    killed = False
    while p.poll() is None:
        el = time.monotonic() - t
        if kill_at and el > kill_at:
            p.kill()
            killed = True
            break
        if el > wait + 180:
            problem("viewer %d hang (> %.0f s)" % (i, wait + 180))
            p.kill()
            killed = True
            break
        time.sleep(0.2)
    p.wait()
    reader.join(5)
    text = (outbuf[0] if outbuf else b"").decode("utf-8", "replace")
    log("  viewer %d rc=%s killed=%s %.0f s png=%s" % (i, p.returncode, killed, time.monotonic() - t, os.path.exists(png)),
        text.strip().splitlines()[-5:])
    with rlock:
        results["viewer"].append({"i": i, "wait": wait, "killed": killed, "rc": p.returncode, "png": os.path.exists(png),
                                  "out": text[-1500:]})
    if not killed and (p.returncode != 0 or not os.path.exists(png)):
        problem("viewer %d rc=%s png=%s: %s" % (i, p.returncode, os.path.exists(png), text[-800:]))


def act_saverequest():
    for ep, json_fmt in ((CPP, rng.random() < 0.25), (PY, rng.random() < 0.25)):
        cmd = [os.path.join(args.bin, "soak_ctl" + EXE), "saverequest", ep] + (["json"] if json_fmt else []) + ["--timeout", "90"]
        t = time.monotonic()
        rc, out = run(cmd, 150)
        log("saverequest", ep, "json" if json_fmt else "native", "rc", rc, "%.1f s" % (time.monotonic() - t), out.strip()[-300:])
        with rlock:
            results["saverequests"].append({"ep": ep, "json": json_fmt, "rc": rc, "out": out[-300:]})
        if rc != 0:
            problem("saverequest %s rc=%s %s" % (ep, rc, out[-300:]))


def act_level():
    ep = rng.choice([CPP, PY])
    lvl = rng.choice([1, 2, 3])
    rc, out = run([os.path.join(args.bin, "soak_ctl" + EXE), "level", ep, str(lvl), "30"], 90)
    log("level stream", ep, lvl, "rc", rc, out.strip()[-200:])
    with rlock:
        results["level"].append({"ep": ep, "level": lvl, "rc": rc, "out": out[-200:]})
    if rc != 0 or "Failed" in out:
        problem("level stream %s rc=%s %s" % (ep, rc, out[-200:]))


MIS_MODES = ["garbage_preheader", "garbage_after", "slowread", "silent", "stall_handshake", "bigmsg", "abort_mid"]


def act_misbehave(mode=None, ep=None):
    mode = mode or rng.choice(MIS_MODES)
    ep = ep or rng.choice([CPP, PY])
    host, port = ep.split(":")
    note = ""
    t = time.monotonic()
    try:
        s = socket.create_connection((host, int(port)), timeout=5)
        s.settimeout(1.0)
        got = 0
        closed_by_peer_at = None

        def rd(n=65536):
            nonlocal got, closed_by_peer_at
            try:
                c = s.recv(n)
                if not c:
                    if closed_by_peer_at is None:
                        closed_by_peer_at = time.monotonic() - t
                    return False
                got += len(c)
            except socket.timeout:
                pass
            except OSError:
                if closed_by_peer_at is None:
                    closed_by_peer_at = time.monotonic() - t
                return False
            return True

        if mode == "garbage_preheader":
            s.sendall(os.urandom(64))
            end = time.monotonic() + 5
            while time.monotonic() < end and rd():
                pass
        elif mode == "garbage_after":
            s.sendall(hdr())
            for _ in range(5):
                rd()
            s.sendall(os.urandom(4096))
            end = time.monotonic() + 8
            while time.monotonic() < end and rd():
                pass
        elif mode == "slowread":
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            s.sendall(hdr())
            end = time.monotonic() + 45
            tok = 1
            while time.monotonic() < end:
                try:
                    s.sendall(ping(tok))
                except OSError:
                    note = "send failed (closed)"
                    break
                tok += 1
                if not rd(2048):
                    break
                time.sleep(1.0)
        elif mode == "silent":
            s.sendall(hdr())
            time.sleep(14)  # neither read nor ping: producer must drop us after 10 s
            end = time.monotonic() + 30
            while time.monotonic() < end and rd():
                pass
            note = "closed by peer at %s s" % closed_by_peer_at
            if closed_by_peer_at is None:
                problem("misbehave silent on %s: producer kept a silent connection > 44 s" % ep)
        elif mode == "stall_handshake":
            time.sleep(12)
            end = time.monotonic() + 15
            while time.monotonic() < end and rd():
                pass
            note = "closed by peer at %s s" % closed_by_peer_at
        elif mode == "bigmsg":
            s.sendall(hdr())
            s.sendall(struct.pack("<IB", 16 << 20, 0x99))
            sent = 0
            try:
                while sent < (3 << 20):
                    s.sendall(os.urandom(65536))
                    sent += 65536
                    rd(65536)
            except OSError:
                note = "send stopped at %d" % sent
            s.sendall(ping(7)) if closed_by_peer_at is None else None
            end = time.monotonic() + 5
            while time.monotonic() < end and rd():
                pass
        elif mode == "abort_mid":
            s.sendall(hdr())
            for _ in range(3):
                rd()
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))  # RST
        s.close()
    except Exception as e:  # noqa: BLE001
        note += " exception %r" % e
    log("misbehave", mode, ep, "recv %d bytes" % got if 'got' in dir() else "", note, "%.1f s" % (time.monotonic() - t))
    with rlock:
        results["misbehave"].append({"mode": mode, "ep": ep, "note": note})
    # the producer must accept a normal consumer right afterwards (allow liveness timeouts)
    time.sleep(1)


# ---------------------------------------------------------------------------------------------
# main loop
# ---------------------------------------------------------------------------------------------
plan = [act_capture, act_saverequest, act_viewer, act_misbehave, act_capture, act_level, act_viewer, act_misbehave,
        act_misbehave]
end_t = T0 + args.minutes * 60
k = 0
while time.monotonic() < end_t:
    if not alive_check():
        break
    act = plan[k % len(plan)]
    k += 1
    try:
        act()
    except Exception as e:  # noqa: BLE001
        problem("activity %s exception %r" % (act.__name__, e))
    scan_saves()
    gap = rng.uniform(3, 15)
    t = time.monotonic() + gap
    while time.monotonic() < t:
        time.sleep(0.5)

log("soak time over; stopping")
# a short final capture checks the producers still serve a consumer after everything above
if alive_check():
    act_capture.__defaults__ = None
    i = cap_idx[0]
    cap_idx[0] += 1
    out = os.path.join(args.data, "cap_final.svkt")
    rc, text = run([args.cli, "capture", CPP, PY, "-o", out, "--seconds", "20"], 120)
    log("final capture rc", rc, [l for l in text.splitlines() if l.startswith(("stream", "wrote", "error"))])
    if rc != 0:
        problem("final capture rc=%s" % rc)
    enqueue_validation(out, keep=True)

open(app_stop, "w").close()
t = time.monotonic()
try:
    app.wait(timeout=300)
    log("soak_app exited rc", app.returncode, "after %.1f s" % (time.monotonic() - t))
    if app.returncode != 0:
        problem("soak_app exit rc=%s" % app.returncode)
except subprocess.TimeoutExpired:
    problem("soak_app did not exit within 300 s after stop (HANG)")
    app.kill()
open(py_stop, "w").close()
try:
    py.wait(timeout=120)
    log("py_app exited rc", py.returncode)
    if py.returncode != 0:
        problem("py_app exit rc=%s" % py.returncode)
except subprocess.TimeoutExpired:
    problem("py_app did not exit within 120 s (HANG)")
    py.kill()
scan_saves(final=True)
with vcv:
    vq.append(None)
    vcv.notify()
vt.join(3600)
with open(os.path.join(args.data, "driver_summary.json"), "w") as f:
    json.dump(results, f, indent=1)
log("DONE problems:", len(results["problems"]))
for p in results["problems"]:
    log("  ", p)

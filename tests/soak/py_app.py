"""Round-4 soak: Python WSGI service traced with the SVKT Python client.

Receives /frame requests from the C++ soak app (X-SVKT-Flow header ends the flow), runs a
few nested zones, plots, messages; a threaded wsgiref server (one thread per request, so
Python thread churn too). Periodic svkt.save(); self-monitors RSS/threads every 10 s.

    python py_app.py --repo REPO --out DIR --port-file F --stop-file S
"""
import argparse
import json
import os
import sys
import threading
import time
from socketserver import ThreadingMixIn
from wsgiref.simple_server import WSGIRequestHandler, WSGIServer, make_server

ap = argparse.ArgumentParser()
ap.add_argument("--repo", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--port-file", required=True)
ap.add_argument("--stop-file", required=True)
ap.add_argument("--save-every", type=float, default=240)
args = ap.parse_args()

sys.path.insert(0, os.path.join(args.repo, "python"))
import svkt  # noqa: E402

os.makedirs(os.path.join(args.out, "pysaves"), exist_ok=True)
os.makedirs(os.path.join(args.out, "pyreqsaves"), exist_ok=True)
svkt.init(process_name="soak_py", bind_address="127.0.0.1", port=0, enable_discovery=False,
          save_directory=os.path.join(args.out, "pyreqsaves"))
svkt.set_thread_name("py main")

T0 = time.monotonic()
served = [0]
lock = threading.Lock()


@svkt.traced
def score(cam, seq):
    with svkt.zone("model.infer", cam=cam) as z:
        acc = 0
        for i in range(2000):
            acc += (i * seq) % 7
        z.arg("acc", acc)
    return acc


def app(environ, start_response):
    path = environ.get("PATH_INFO", "/")
    if path == "/quit":
        open(args.stop_file, "w").close()
        start_response("200 OK", [("Content-Type", "text/plain")])
        return [b"bye\n"]
    q = dict(p.split("=", 1) for p in environ.get("QUERY_STRING", "").split("&") if "=" in p)
    cam = int(q.get("cam", "0"))
    seq = int(q.get("seq", "0"))
    with svkt.zone("handle frame", cam=cam, seq=seq):
        with svkt.zone("decode request"):
            pass
        s = score(cam, seq)
        with svkt.zone("persist", level=svkt.DETAIL):
            time.sleep(0.0005)
    with lock:
        served[0] += 1
        n = served[0]
    svkt.plot("requests served", n)
    if n % 500 == 0:
        svkt.message("served %d requests" % n, level=svkt.IMPORTANT)
    body = json.dumps({"cam": cam, "seq": seq, "score": s}).encode()
    start_response("200 OK", [("Content-Type", "application/json"), ("Content-Length", str(len(body)))])
    return [body]


class QuietHandler(WSGIRequestHandler):
    def log_message(self, *a):
        pass


class ThreadingWSGIServer(ThreadingMixIn, WSGIServer):
    daemon_threads = True


httpd = make_server("127.0.0.1", 0, svkt.wsgi_middleware(app), server_class=ThreadingWSGIServer,
                    handler_class=QuietHandler)
http_port = httpd.server_address[1]
with open(args.port_file + ".tmp", "w") as f:
    json.dump({"svkt_port": svkt.port(), "http_port": http_port, "pid": os.getpid()}, f)
os.replace(args.port_file + ".tmp", args.port_file)
srv_thread = threading.Thread(target=httpd.serve_forever, kwargs={"poll_interval": 0.2}, name="http", daemon=True)
srv_thread.start()


def proc_metrics():
    rss = commit = 0.0
    handles = 0
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        class PMC(ctypes.Structure):
            _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                        ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                        ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
                        ("PrivateUsage", ctypes.c_size_t)]
        pmc = PMC()
        pmc.cb = ctypes.sizeof(PMC)
        k32 = ctypes.WinDLL("kernel32")
        psapi = ctypes.WinDLL("psapi")
        k32.GetCurrentProcess.restype = wintypes.HANDLE
        psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
        k32.GetProcessHandleCount.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        hp = k32.GetCurrentProcess()
        if psapi.GetProcessMemoryInfo(hp, ctypes.byref(pmc), pmc.cb):
            rss = pmc.WorkingSetSize / 1048576.0
            commit = pmc.PrivateUsage / 1048576.0
        hc = wintypes.DWORD()
        if k32.GetProcessHandleCount(hp, ctypes.byref(hc)):
            handles = hc.value
    else:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss = int(line.split()[1]) / 1024.0
                elif line.startswith("RssAnon:"):
                    commit = int(line.split()[1]) / 1024.0
        handles = len(os.listdir("/proc/self/fd"))
    return rss, commit, handles


mon = open(os.path.join(args.out, "monitor_py.csv"), "w")
mon.write("t,rss_mb,commit_mb,handles,py_threads,served,events_written,dropped_stream,svkt_threads,svkt_fibers,tier_records,save_ms,ended_tracks\n")
next_mon = 10.0
next_save = args.save_every
save_idx = 0
last_save_ms = 0.0
save_log = []
while not os.path.exists(args.stop_file):
    time.sleep(0.2)
    t = time.monotonic() - T0
    if t >= next_save:
        next_save += args.save_every
        p = os.path.join(args.out, "pysaves", "py_%d.svkt" % save_idx)
        save_idx += 1
        a = time.monotonic()
        try:
            svkt.save(p)
            ok = True
        except Exception as e:  # noqa: BLE001
            ok = False
            print("py save failed:", e, flush=True)
        last_save_ms = (time.monotonic() - a) * 1000
        save_log.append((t, p, ok, last_save_ms))
        print("[py %.1f] save %s %s %.0f ms" % (t, p, ok, last_save_ms), flush=True)
    if t >= next_mon:
        next_mon += 10
        rss, commit, handles = proc_metrics()
        st = svkt.stats()
        mon.write("%.1f,%.2f,%.2f,%d,%d,%d,%d,%d,%d,%d,%s,%.0f,%d\n" % (
            t, rss, commit, handles, threading.active_count(), served[0], st.get("events_written", 0),
            st.get("events_dropped_stream", 0), st.get("threads", 0), st.get("fibers", 0),
            "/".join(str(x) for x in st.get("tier_records", [])), last_save_ms,
            len(getattr(svkt._core._tracer, "ended_tracks", ()))))
        mon.flush()

httpd.shutdown()
p = os.path.join(args.out, "pysaves", "py_final.svkt")
svkt.save(p)
st = svkt.stats()
with open(os.path.join(args.out, "summary_py.json"), "w") as f:
    json.dump({"stats": st, "served": served[0], "saves": save_log}, f, indent=1)
t = time.monotonic()
svkt.shutdown()
print("[py] shutdown in %.2f s; exit" % (time.monotonic() - t), flush=True)

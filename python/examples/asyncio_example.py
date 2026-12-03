"""asyncio pipeline traced with SVKT: every task is its own fiber track.

Simulates a small vision pipeline: a camera task produces frames, several
worker tasks process them (each frame carries a flow id, so the viewer draws
an arrow from capture to processing), a CPU-heavy step runs in a thread pool
(thread track) and a monitor task plots the queue depth.

Run:
    python examples/asyncio_example.py --seconds 30      # stream to a viewer meanwhile
    python examples/asyncio_example.py --seconds 2 --no-server --out pipe.svkt --json pipe.json
"""

import argparse
import asyncio
import os
import random
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import svkt  # noqa: E402


def cpu_heavy(frame_no):
    # Runs in a worker thread: recorded on that thread's track.
    with svkt.zone("cpu_heavy", frame=frame_no):
        t_end = time.perf_counter() + 0.002
        x = 0
        while time.perf_counter() < t_end:
            x += 1
        return x


@svkt.traced
async def process(frame_no, fid):
    with svkt.zone("process", level=svkt.IMPORTANT, frame=frame_no) as z:
        z.flow_end(fid)
        with svkt.zone("decode"):
            await asyncio.sleep(random.uniform(0.001, 0.004))
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, cpu_heavy, frame_no)
        with svkt.zone("publish"):
            await asyncio.sleep(0.001)


@svkt.traced
async def camera(queue, stop):
    frame_no = 0
    while not stop.is_set():
        svkt.frame("camera0")
        with svkt.zone("capture", frame=frame_no) as z:
            await asyncio.sleep(0.005)  # exposure
            fid = svkt.new_flow_id()
            z.flow_begin(fid)
        await queue.put((frame_no, fid))
        frame_no += 1
    await queue.put(None)


@svkt.traced
async def worker(name, queue):
    while True:
        item = await queue.get()
        if item is None:
            await queue.put(None)  # let the other workers stop too
            return
        await process(*item)


@svkt.traced(level=svkt.DETAIL)
async def monitor(queue, stop):
    while not stop.is_set():
        svkt.plot("queue_depth", queue.qsize())
        await asyncio.sleep(0.01)


async def main(seconds):
    queue = asyncio.Queue(maxsize=8)
    stop = asyncio.Event()
    tasks = [asyncio.ensure_future(camera(queue, stop)),
             asyncio.ensure_future(monitor(queue, stop))]
    tasks += [asyncio.ensure_future(worker("w%d" % i, queue)) for i in range(3)]
    svkt.message("pipeline started", level=svkt.IMPORTANT)
    await asyncio.sleep(seconds)
    stop.set()
    await asyncio.gather(*tasks)
    svkt.message("pipeline stopped", level=svkt.IMPORTANT)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--port", type=int, default=47474)
    ap.add_argument("--no-server", action="store_true")
    ap.add_argument("--no-discovery", action="store_true")
    ap.add_argument("--out", help="save a .svkt snapshot at the end")
    ap.add_argument("--json", help="export Chrome Trace Event JSON at the end")
    # Authentication of consumers (USER_GUIDE "Remote access"). Secrets on the command line show in the
    # process list: fine for a demo, not for production (use a file or the environment there).
    ap.add_argument("--auth-token", metavar="T", help="consumers must send this token")
    ap.add_argument("--auth-password", metavar="USER:PASS", help="consumers must send this user and password")
    ap.add_argument("--auth-keys", metavar="FILE",
                    help="authorized_keys-style file: consumers prove they hold one of its ssh-ed25519 keys")
    a = ap.parse_args()
    auth = {}
    if a.auth_token is not None:
        auth["auth_token"] = a.auth_token
    if a.auth_password is not None:
        user, sep, pw = a.auth_password.partition(":")
        if not sep:
            ap.error("--auth-password needs USER:PASS")
        auth.update(auth_username=user, auth_password=pw)
    if a.auth_keys is not None:
        auth["auth_allowed_keys_file"] = a.auth_keys
    if auth:
        auth["auth_required"] = True
    svkt.init("asyncio_example", port=a.port, enable_server=not a.no_server,
              enable_discovery=not a.no_discovery, **auth)
    if not a.no_server:
        print("SVKT producer listening on port %d" % svkt.port())
    svkt.set_thread_name("event loop")
    asyncio.run(main(a.seconds))
    if a.out:
        print("saved", svkt.save(a.out))
    if a.json:
        print("exported", svkt.export_chrome_json(a.json))
    print(svkt.stats())
    svkt.shutdown()

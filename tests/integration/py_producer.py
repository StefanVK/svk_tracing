"""Small Python SVKT producer used by the integration tests.

Runs a few worker threads and an asyncio loop that record nested zones with args,
cross-thread flows, counters, messages and frames for --seconds, then optionally
saves a snapshot (--save, --json) and shuts down (a connected consumer receives
Goodbye). Prints "py_producer: svkt port N" once the server listens, so the test
driver can connect a consumer. Loopback only, ephemeral port, no discovery.
--auth-token / --auth-password / --auth-keys require consumers to authenticate
(PROTOCOL 3.3); at the end it prints "py_producer: auth_failures N".
"""

import argparse
import asyncio
import os
import queue
import sys
import threading
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--python-src", required=True, help="directory containing the svkt package")
    ap.add_argument("--seconds", type=float, default=4.0)
    ap.add_argument("--name", default="py_producer")
    ap.add_argument("--save", help="svkt.save() to this path at the end")
    ap.add_argument("--json", help="svkt.export_chrome_json() to this path at the end")
    ap.add_argument("--save-dir", help="directory for consumer-requested saves")
    # Consumer authentication (PROTOCOL 3.3; any one of them sets auth_required). Secrets on the command line are
    # for tests only.
    ap.add_argument("--auth-token", metavar="T", help="consumers must send this token")
    ap.add_argument("--auth-password", metavar="USER:PASS", help="consumers must send this user name and password")
    ap.add_argument("--auth-keys", metavar="FILE", help="authorized_keys-style file of the allowed ssh-ed25519 keys")
    args = ap.parse_args()

    sys.path.insert(0, os.path.abspath(args.python_src))
    import svkt  # noqa: E402  (imported from the source tree on purpose)

    opts = dict(bind_address="127.0.0.1", enable_discovery=False)
    if args.save_dir:
        opts["save_directory"] = args.save_dir
    if args.auth_token is not None:
        opts["auth_token"] = args.auth_token
    if args.auth_password is not None:
        user, sep, password = args.auth_password.partition(":")
        if not sep or not user or not password:
            ap.error("--auth-password wants USER:PASS")
        opts["auth_username"] = user
        opts["auth_password"] = password
    if args.auth_keys is not None:
        opts["auth_allowed_keys_file"] = args.auth_keys
    if any(k.startswith("auth_") for k in opts):
        opts["auth_required"] = True
    if not svkt.init(process_name=args.name, port=0, **opts):
        print("py_producer: init failed", flush=True)
        return 1
    print("py_producer: svkt port %d" % svkt.port(), flush=True)

    stop = threading.Event()
    work = queue.Queue(maxsize=256)

    def producer():
        svkt.set_thread_name("py dispatcher")
        n = 0
        while not stop.is_set():
            with svkt.zone("py dispatch", item=n) as z:
                fid = svkt.new_flow_id()
                z.flow_begin(fid)
                work.put((n, fid))
            svkt.frame("py frames")
            n += 1
            time.sleep(0.002)
        for _ in range(2):
            work.put(None)

    def worker(idx):
        svkt.set_thread_name("py worker %d" % idx)
        while True:
            item = work.get()
            if item is None:
                return
            n, fid = item
            with svkt.zone("py process", level=svkt.NORMAL, item=n, worker=idx) as z:
                z.flow_end(fid)
                with svkt.zone("py decode", level=svkt.DETAIL):
                    time.sleep(0.0003)
                with svkt.zone("py compute") as c:
                    c.arg("value", n * 0.5)
                    time.sleep(0.0005)
                svkt.plot("py queue depth", work.qsize())
                if n % 100 == 0:
                    svkt.message("py item %d done" % n, level=svkt.IMPORTANT)

    @svkt.traced
    async def ticker(name):
        while not stop.is_set():
            with svkt.zone("py tick", task=name):
                await asyncio.sleep(0.01)

    def async_thread():
        svkt.set_thread_name("py asyncio")

        async def run():
            await asyncio.gather(ticker("a"), ticker("b"))

        asyncio.run(run())

    threads = [threading.Thread(target=producer), threading.Thread(target=async_thread)]
    threads += [threading.Thread(target=worker, args=(i,)) for i in range(2)]
    for t in threads:
        t.start()
    with svkt.zone("py main loop", level=svkt.IMPORTANT):
        time.sleep(args.seconds)
        stop.set()
        for t in threads:
            t.join()
    if args.save:
        print("saved %s" % svkt.save(args.save), flush=True)
    if args.json:
        svkt.export_chrome_json(args.json)
        print("saved %s" % args.json, flush=True)
    print("py_producer: auth_failures %d" % svkt.stats()["auth_failures"], flush=True)
    svkt.shutdown()
    print("py_producer: done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

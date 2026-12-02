# svkt (Python producer client)

Pure-Python (>= 3.8, standard library only) producer for the SVKT tracing
framework. It records zones, instants, counters, messages, frames and
program-flow arrows into a shared multi-tier in-memory history, streams them
live to the SVKT viewer over TCP, and saves snapshots as native `.svkt` files
or Chrome Trace Event JSON (Perfetto UI / chrome://tracing). Project and
viewer: [github.com/StefanVK/svk_tracing](https://github.com/StefanVK/svk_tracing);
wire format: [docs/PROTOCOL.md](https://github.com/StefanVK/svk_tracing/blob/master/docs/PROTOCOL.md);
component design: [docs/DESIGN.md](https://github.com/StefanVK/svk_tracing/blob/master/docs/DESIGN.md)
section 5.

Install: `pip install svkt`. The only official package is
[pypi.org/project/svkt](https://pypi.org/project/svkt/), released from this repository's version
tags (CONTRIBUTING.md, "Releasing").

Version 0.1 (`svkt.__version__`, kept equal to the C++ library's version and
checked by a test): the API, the wire protocol and the file format may change
before 1.0.

```python
import svkt

svkt.init(process_name="inspection")            # TCP 127.0.0.1:47474 (+15 probing), local registry

with svkt.zone("load_image", path=p) as z:      # kwargs become args
    img = load(p)
    z.arg("bytes", len(img))

@svkt.traced                                     # sync and async functions
def detect(img): ...

@svkt.traced("infer", level=svkt.IMPORTANT)
async def infer(img): ...

svkt.instant("trigger", level=svkt.IMPORTANT, line=3)
svkt.plot("queue_depth", q.qsize())
svkt.message("camera reconnected", level=svkt.CRITICAL)
svkt.warn("exposure clipped", gain=g)            # severity WARNING, level CRITICAL
svkt.error_message("grab failed: timeout")       # severity ERROR, level CRITICAL
svkt.frame("camera0")

fid = svkt.new_flow_id()                         # program flow across threads/processes
with svkt.zone("enqueue") as z:
    z.flow_begin(fid)
    queue.put((img, fid))
# ... elsewhere:
with svkt.zone("process") as z:
    z.flow_end(fid)

svkt.save()                                      # <save dir>/<process>_<pid>_<UTC>.svkt
svkt.export_chrome_json("trace.json")
```

Recording calls are cheap no-ops before `init()` and after `shutdown()`
(`stats()` returns `{}`, `port()` 0). `save()` and `export_chrome_json()` raise
`RuntimeError` then; otherwise they return the path written. (The C++ library
can still save its retained data after `shutdown()`.)

## API

| Function | Notes |
|---|---|
| `init(process_name=None, port=47474, **options)` | Starts recording + the `svkt-server` thread. Options: `bind_address` ("127.0.0.1": this machine only; "0.0.0.0" or an interface address to listen on the network, see ["Remote access"](https://github.com/StefanVK/svk_tracing/blob/master/docs/USER_GUIDE.md#remote-access) in the user guide; "" is refused like an address that cannot be bound: recording without a server, one stderr line), `port_range` (16), `port=0` (ephemeral), `enable_server`, `enable_discovery` (local registry file), `discovery_multicast` (True), `tiers`, `min_level`, `stream_interval_ms`, `max_live_records` (per consumer), `max_consumers` (4; 1..64), `allow_remote_save`, `allow_remote_save_from_network`, `save_directory`, `save_max_files`, `save_max_bytes`; authentication of consumers (see "Authentication" below): `auth_username` + `auth_password` or `auth_password_check`, `auth_token` or `auth_token_check`, `auth_allowed_keys`, `auth_allowed_keys_file`, `auth_required`. Returns False if already active; raises `ValueError` / `TypeError` on invalid options. |
| `shutdown()` | Sends remaining live data + Goodbye, stops the server, removes the registry file. Also registered with `atexit`. |
| `zone(name, level=NORMAL, color=0, severity=INFO, **args)` | Context manager (`with` / `async with`). Methods: `arg(k, v)`, `set_name(n)`, `severity(s)` (marks the zone `WARNING` / `ERROR` like the `severity` keyword, keeps its level; the last call wins), `flow_begin/step/end(fid)` (all chainable). Exceptions escaping the block are recorded as arg `exception` (`"ValueError: msg"`) and re-raised. |
| `traced` / `traced("name", level=..., color=...)` | Decorator for sync and `async def` functions (generator functions are returned unchanged). |
| `instant`, `plot`, `message`, `frame` | Point events, counters, log text (`LoggingHandler` forwards `logging`), frame boundaries. All default to level `NORMAL`; `frame(name="frame", level=NORMAL)` differs from C++ `SVKT_FRAME`, which always records at `Important` (pass `level=svkt.IMPORTANT` to keep frames where a C++ producer's are kept). |
| `warn(name, level=CRITICAL, color=0, **args)`, `error(...)`, `warn_message(text, level=CRITICAL, color=0)`, `error_message(...)` | Instants / messages with severity `WARNING` / `ERROR`. Level `CRITICAL` by default, so they survive tier demotion; an explicit `level` wins, and the level filters (`min_level`, tiers, stream level) apply as to any record. `instant(..., severity=...)` and `message(..., severity=...)` set a severity at any level (so `severity` is not an arg name there). `LoggingHandler` maps `WARNING` to severity `WARNING`, `ERROR` / `CRITICAL` to `ERROR`, all three at level `CRITICAL`. |
| `flow_begin(flow_id=None, name=None, level=NORMAL)`, `flow_step(flow_id, ...)`, `flow_end(flow_id, ...)` | Standalone flow points bound to the innermost open zone of the current context. `flow_begin()` without an id creates one and returns it (also before `init()`, like `new_flow_id()`); `flow_step` / `flow_end` with `None` record nothing and return `None`. |
| `new_flow_id()` | PROTOCOL 5.4 normative formula (`splitmix64(instance_id) + counter * 0x9E3779B97F4A7C15`). |
| `save(path=None)`, `export_chrome_json(path)` | Snapshots of all tiers + open zones + clock log; run on the calling thread. Return the path written; raise `RuntimeError` before `init()` and after `shutdown()`. |
| `wsgi_middleware(app)` | One zone per request (method, path, query, status, remote_addr). Flask: `app.wsgi_app = svkt.wsgi_middleware(app.wsgi_app)`. Header `X-SVKT-Flow: <id>` ends that flow in the request zone. |
| `set_system_info(key, value)` | Adds a line to the SystemInfo (PROTOCOL 4), e.g. `set_system_info("version", "2.3.1")` or the configuration in use: shown with the machine in the viewer and `svkt info`, kept in saves and Chrome exports. Works before `init()`, from any thread, and across `shutdown()` / `init()`. An existing key keeps its place and takes the new value; an empty value (or `None`) removes the key; a connected viewer gets the change at once. Returns False for an empty key, a machine key (`os`, `arch`, `cpu`, `logical_cpus`, `ram_bytes`, `page_size`) or a new key beyond 128 application keys. Non-`str` keys / values are converted with `str()`. |
| `set_thread_name`, `set_min_level`, `stats()`, `port()`, `is_active()` | `stats()["auth_failures"]`: connections refused with a wrong credential since `init()`. |

Levels: `DETAIL` (0), `NORMAL` (1, default), `IMPORTANT` (2), `CRITICAL` (3).
Severities: `INFO` (0, default), `WARNING` (1), `ERROR` (2): what a record is,
independent of its level (how long it is kept); flag bits of the record
(PROTOCOL 5.1), `",warning"` / `",error"` appended to the `cat` in Chrome JSON.

Args: `bool`, `int` (i64, u64; larger integers become strings), `float`, `str`;
anything else is stored as `str(value)`. Names, strings and messages are
truncated to 4096 UTF-8 bytes on a code-point boundary and flagged `TRUNCATED`;
record bodies never exceed 65535 bytes (excess args are dropped, flagged).

## How it works

* **Shared tiers.** All threads write into one set of tiers with a
  record budget each; default `[(100000, DETAIL), (50000, NORMAL), (25000, IMPORTANT)]`.
  When tier *k* is full its oldest record is demoted to tier *k+1* if its level
  qualifies, otherwise discarded (counted per thread, with the time range, for
  `TierCoverage`, whose ranges are record end times like the C++ client's).
  There is no chunk pool, so recording never drops an event for lack of trace
  memory: the C++ client's `events_dropped_no_chunk` (which also counts events
  it drops when its pool lock is not available within the chunk-switch time
  budget) has no counterpart here.
  Application threads only do an atomic `deque.append` into an intake queue;
  the server thread moves records into the tiers (background demotion) every
  `stream_interval_ms`, in batches with the lock released in between. If the
  server falls behind (intake > 8192 records), an application thread moves at
  most 64 records itself, and only if the lock is free at that moment: recording
  never waits for the tracer lock. New threads / tasks / call sites register
  without it as well. Snapshots / streaming drain the intake first under the
  tiers lock, so they never miss a record.
* **Garbage collector.** Records hold only atomic values and flat tuples, and
  the tiers store them in frozen chunks of 512, so CPython's cyclic GC untracks
  them and full collections do not grow with the retained history.
* **Re-entrancy.** Events recorded from `__del__` methods, weakref callbacks or
  signal handlers that run while the same thread is inside tracer code are
  recorded (or, for a brand-new call site, recorded without a source location);
  they never deadlock. A signal handler that raises inside tracer code (Ctrl+C,
  a Jupyter interrupt, caught by the application) leaves no lock or state
  behind, on every supported Python: every lock the client takes on
  application threads (tracer, call sites, clock log, system info,
  `init()` / `shutdown()`) is released inside its section's `try`, because up
  to 3.9 a `with` block's `__exit__` can be skipped (bpo-29988), and a section
  it interrupts half-way is repaired before the lock is released: at most the
  records being moved are lost. (Two such exceptions within a few bytecodes
  can still leave the lock held.) A signal handler that calls `save()` or
  `set_system_info()` while its thread is inside one of these sections gets an
  exception instead of a deadlock; one that calls `init()` or `shutdown()`
  while its thread is already in `init()` / `shutdown()` returns at once
  (`init()` returns False; the outer call finishes).
* **Thread churn.** Metadata of ended threads / tasks is kept while retained
  records refer to it, plus the 65536 most recently ended; the rest is
  forgotten (by the server thread, never on an application thread, with the
  tracer lock held for well under a millisecond at a time), so
  thread-per-request servers stay at flat memory.
* **Contexts and depth.** Threads get thread tracks. Each asyncio task gets its
  own fiber track, created lazily on the task's first event and identified via
  a `contextvars` variable holding `(weakref(task), fiber, tracer)`; a child
  task sees its parent's value, notices the task mismatch and starts its own
  fiber at depth 0 (parent recorded as `parent_track`). `@traced` coroutines
  additionally record `FiberSlice`s (which OS thread ran the task, when).
  A task's metadata (name, parent, creation and end time) stays in the tracer
  while any retained record refers to it, so saves and connect histories name
  every task track and end every ended one with its real end time (the C++
  client needs `FiberEnd` records in trace memory for this; here nothing
  changes).
  Zone ends restore depth by assignment, so non-LIFO ends self-heal; a zone
  ended in another thread or task (also a plain loop callback, or the
  `aclose()` task asyncio runs for an async generator left with `break`) is
  flagged `CROSS_CONTEXT`, disappears from the open zones at once, and the
  owner pops it off its depth stack at its next zone.
  Threads not started by `threading` (native SDK/camera threads calling Python
  through ctypes/cffi/pybind11) keep one track per native thread id, although
  CPython gives each such callback a fresh thread state.
* **Timestamps.** `time.perf_counter_ns()` (QPC on Windows, `CLOCK_MONOTONIC`
  on Linux), `ns_per_tick = 1`. Ticks are the system-wide monotonic clock,
  except on Windows with Python 3.8 / 3.9, where `perf_counter_ns()` counts
  from interpreter start: there the client measures the constant offset to
  the system-wide QPC clock once at import (to about 200 ns: it can only be
  bracketed, not read) and reports `ticks + offset` as
  `monotonic_ns` (ClockSync, Pong, the Chrome export's
  `svkt_origin_monotonic_ns`, `clock_domain_id`); the recording path is
  unchanged. Those ticks are not the monotonic clock, so a live consumer
  holds events back until the next ClockSync: the client then samples every
  100 ms instead of every second (PROTOCOL 2.2), which bounds that wait to
  about 100 ms. Clock samples are retained independent of any consumer
  (init + one per sample interval for 60 s + 1/min ring of 1024) and sent on connect and
  in every saved file. `clock_domain_id`: Linux boot_id, Windows
  `MachineGuid-<boot time s>`.
* **SystemInfo.** Right after Hello, on every connection and in every saved
  file (PROTOCOL 4): `os`, `arch`, `cpu`, `logical_cpus`, `ram_bytes`,
  `page_size`, in the C++ client's formats (Windows version from
  `RtlGetVersion`, architecture from `GetNativeSystemInfo`; Linux
  `/etc/os-release`, `/proc/cpuinfo`, `/proc/meminfo`). Gathered once per
  process at the first connect or save; a key that cannot be determined is
  left out. Then the application's entries (`set_system_info`) in insertion
  order. When an entry changes while a consumer is connected, the server
  thread sends the complete SystemInfo again at its next pass (every
  `stream_interval_ms`; it compares a version counter, and like ClockSync it
  waits while the consumer is backpressured). Chrome JSON: `process_labels`
  args `"system": {...}` with the same entries in the same order.
* **Server.** Up to `max_consumers` consumers at a time (default 4), each with
  its own history snapshot, live queue (`max_live_records`), backpressure and
  `Dropped` accounting, so one that stops reading only loses its own records.
  One more gets `Error{Busy}` right after accept unless a consumer has been
  silent > 5 s (the one silent the longest is replaced). Heartbeat timeout 10 s, a connection whose sends
  make no progress for 5 s *and* that sent nothing for 5 s is closed (a consumer
  that still pings but stopped reading is kept and gets `Dropped` reports),
  TCP keepalive, Windows `SO_EXCLUSIVEADDRUSE`. When a track's open zones are
  all gone an empty OpenZone set is sent (PROTOCOL 5.1). On connect: Hello, SystemInfo, clock log,
  history (oldest tier first, TierCoverage, open zones), then live data.
  Slow consumers get `Dropped` reports instead of stalling the application;
  while 8 MiB are unsent nothing else is queued for them either (no Pongs,
  save Responses, ClockSync or OpenZone sets), so a peer that never reads
  cannot grow memory.
  `SaveRequest`: loopback peers need `allow_remote_save`, other peers
  `allow_remote_save_from_network` (off by default), producer-chosen exclusive file
  name `<process>_<pid>_<UTC yyyymmdd-hhmmss>[_<tag>].svkt/.json` in
  the save directory (default Windows `%TEMP%\svkt`; POSIX `<TMPDIR or /tmp>/svkt-<euid>`,
  created 0700 and refused unless it is a real directory owned by the user),
  1 in flight, >= 5 s apart, quota (50 files / 2 GiB).
* **Discovery.** A registry file
  `<temp>/svkt-registry/<instance_id>.ann` (deleted on exit; written through a
  randomly named O_EXCL temp file; a directory the producer creates is mode
  1777): how viewers on the same machine find the process. Consumers connect to
  127.0.0.1:port for it, so it is written only when the server listens there
  (`bind_address` 127.0.0.1, 0.0.0.0, or a dual-stack "::" except on Windows);
  a producer bound to another address is found by multicast only (PROTOCOL
  7.2). A failed write is repeated at the next announce. Unless
  `discovery_multicast=False`, also a multicast announcement every second
  (239.255.47.73:47473) on the interface(s) the server listens on (PROTOCOL
  7.1, as the C++ client): every up IPv4 interface for
  `bind_address="0.0.0.0"` (re-enumerated every 30 s; Linux via ioctls), only
  127.0.0.1 for `bind_address="127.0.0.1"` (not announced on the network),
  nothing for another loopback address (127.0.0.2, "::1": consumers would
  connect to 127.0.0.1, so such a producer is not discovered), only that
  interface for any other IPv4 address (nothing is sent if it cannot be
  selected; never the default route) and none for a specific IPv6 address.
* **Network exposure.** As the C++ client: the server listens on 127.0.0.1
  unless `bind_address` says otherwise, because the stream is not encrypted
  and, unless authentication is set (below), not authenticated. For a viewer
  on another machine use an SSH tunnel (["Remote access"](https://github.com/StefanVK/svk_tracing/blob/master/docs/USER_GUIDE.md#remote-access)
  in the user guide).
* **Authentication (optional, PROTOCOL 3.3).** Off unless a method is set;
  every method that is set is offered and a consumer needs one of them:

  ```python
  svkt.init("inspection", auth_token=os.environ["SVKT_TOKEN"], auth_required=True)
  svkt.init("inspection", auth_username="viewer", auth_password=pw)           # fixed pair
  svkt.init("inspection", auth_password_check=lambda user, pw: check(user, pw))
  svkt.init("inspection", auth_allowed_keys_file="/home/app/.ssh/authorized_keys")
  svkt.init("inspection", auth_allowed_keys=["ssh-ed25519 AAAAC3Nza... viewer@desk"])
  ```

  A consumer that connects gets the stream header and an `AuthRequest`,
  nothing else (no Hello, no history snapshot, no consumer slot) until its
  one `AuthResponse` is accepted; every refusal is the same
  `Error{AuthFailed, "authentication failed"}`. Keys: OpenSSH `ssh-ed25519`
  lines; the consumer proves it holds the private key (an Ed25519 signature
  over a fresh nonce, verified in pure Python, about 4-5 ms per attempt). The
  keys file is read at each attempt whose key is not in `auth_allowed_keys`
  (so it can change while the application runs) and only its unrestricted
  `ssh-ed25519` lines count (a line with options such as `restrict` or
  `command=` is skipped). Fixed credentials are kept as SHA-512 digests only and compared
  in constant time; Python strings cannot be wiped. `auth_required=True`
  makes `init()` raise `ValueError` when no method is set: use it whenever a
  credential comes from a file or the environment, so an empty value cannot
  silently turn authentication off; `""` for a credential or path raises
  too. Checks run on the daemon thread `svkt-auth`, one at a time, so a slow
  callback or a key check never delays streaming to connected consumers.
  Callbacks are called for every attempt of any peer that reaches the port
  (5 failed checks at once per method, then 1 per second; an exception
  counts as "no"); do not check accounts that lock after failed attempts, and
  do not check directory passwords unless consumers connect through an ssh
  tunnel. It is not encryption: password and token travel in clear unless
  tunnelled, and the producer does not prove its identity to the consumer.
  Connections that have not authenticated: at most 8 (a newcomer closes the
  one with the least progress), 10 s to finish, at most 2 per source address
  on a non-loopback bind; they never get Busy and never replace a consumer.

## Interop: viewing Python and C++ processes together

Python and C++ producers speak the same protocol, so the viewer treats them
alike:

1. Start the processes normally. Each producer listens on the first free port
   of 47474..47489 and registers itself (local registry file), so the
   viewer's Sources panel lists all of them; connect to each (or use
   `svkt capture 127.0.0.1:47474 127.0.0.1:47475 -o session.svkt`).
2. All processes on one machine report the same `clock_domain_id` and use the
   system monotonic clock (Python: `perf_counter_ns`, which is QPC /
   `CLOCK_MONOTONIC`, corrected by a constant offset on Windows with Python
   3.8 / 3.9; C++: TSC calibrated against the same clock), so the
   viewer puts them on one timeline without offset estimation. Processes on
   other machines are aligned with Ping/Pong.
3. Connect work across processes with flow ids: create one with
   `svkt.new_flow_id()` (Python) / `svkt::new_flow_id()` (C++), call
   `flow_begin(fid)` in the sending zone, transmit the id inside your own IPC
   message (e.g. the `X-SVKT-Flow` HTTP header understood by
   `svkt.wsgi_middleware`, a field in a ZeroMQ/gRPC message, ...), and call
   `flow_end(fid)` in the receiving zone. The viewer draws the arrow across
   process groups. Ids from the normative formula do not collide between
   processes (instance ids are random).
4. A saved viewer session stores every process as its own stream in one `.svkt`
   file; each process can also save its own snapshot (`svkt.save()` or the
   viewer's "save on producer").

## Overhead and memory

Retained records are Python tuples: ~210 bytes per static-name zone, ~440
bytes with two args. The default tiers (175k records) therefore use roughly
35-80 MB when full; size `tiers` to your budget.

Measured by `tests/test_overhead.py` (static-name zone enter+exit, CPython,
desktop x86-64): about 2.7-3 µs per zone, ~5 µs with two kwargs args,
~0.5-0.7 µs per zone while tracing is not initialised. Use `level=svkt.DETAIL`
plus `set_min_level()` for very hot code, or `@svkt.traced` on coarser
functions.

## Examples and tests

The examples and tests are in the repository's
[python/](https://github.com/StefanVK/svk_tracing/tree/master/python) directory:

```
cd python                                   # the commands below run from here
python examples/wsgi_server.py [--selftest]
python examples/asyncio_example.py --seconds 10
python -m unittest discover -s tests -v
```

The tests contain an independent pure-Python reference consumer/decoder
(`tests/svkt_decoder.py`) that connects over TCP (127.0.0.1, ephemeral ports;
discovery disabled except in the discovery test, which uses a temp registry and
loopback unicast), decodes and validates every message, and reads `.svkt` files.

## Limitations

* The GIL: the server thread's encoding work (~4 µs per record, e.g. ~0.4 s
  for a 100k-record history sent on connect) competes with application
  threads for the interpreter, so a busy application thread can wait up to the
  interpreter switch interval (`sys.getswitchinterval()`, 5 ms) for it.
  Application threads never block on the network or on the tracer lock.
* Forked children have tracing disabled until they call `init()` again. The
  child closes its copies of the parent's listener, connection and announcer
  sockets at fork (without sending anything), so it never keeps the parent's
  port listening; the registry file stays the parent's.
* `FiberSlice` records are only produced by `@traced` coroutines (asyncio has
  no portable hook for task resumption); zones inside any task still land on
  that task's fiber track.

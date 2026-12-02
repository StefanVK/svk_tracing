# SVKT wire protocol & file format — version 1

Single source of truth for every producer (C++ library, Python client, future
clients in other languages) and every consumer (viewer, CLI tools). Simple
enough to implement with nothing but a socket and a `struct.pack`-style helper.

Shared C++ constants/helpers: `src/common/svkt/protocol.hpp`. If this document
and that header disagree, that is a bug — fix it, don't guess.

Normative keywords: MUST / SHOULD / MAY.

## 1. Conventions

* All integers **little-endian**, byte-packed, no padding.
* `u8/u16/u32/u64`, `i64`; `f64` = IEEE-754 double.
* `str` = `u16 byte_length` + UTF-8 bytes (no terminator). Producers MUST
  truncate on a UTF-8 code-point boundary.
* **Ids**
  * String ids and source-location ids (`u32`, non-zero, 0 = none) are scoped
    to **one connection / one file stream**. A new connection is a new id space.
    A producer MAY forget interned strings (bounded intern table) and later
    re-send the same text with a new id; consumers MUST NOT assume one id per
    text and MUST key per-name aggregation by text.
  * The empty text is a string like any other: a producer sends a `StringDef`
    for `""` when it uses the empty text (a runtime name, an arg key, a counter
    name), and id 0 always means **none**, never the empty string.
  * Track ids (`u64`, non-zero) are stable for the lifetime of a **process
    instance** (`Hello.instance_id`), across reconnects and snapshots, and are
    never reused within an instance.
* Size limits: a message ≤ 16 MiB (producers SHOULD keep `Events` ≤ 256 KiB);
  a record body ≤ 65535 bytes; any text/string value inside a record ≤ 4096
  bytes. Producers truncate and set the `TRUNCATED` flag. A producer may apply a
  lower limit to some values (the C++ client keeps message text ≤ 1024 bytes;
  the Python client uses 4096 for all text), likewise truncated and flagged.

## 2. Time

### 2.1 Producer clocks

Event timestamps are opaque producer **ticks** (`u64`). `monotonic_ns` MUST be
the platform's system-wide monotonic clock so processes on one boot of one host
share a time base:

| Producer | monotonic_ns source |
|----------|---------------------|
| C/C++ on Windows | `QueryPerformanceCounter` c, frequency f: `(c / f) * 1e9 + (c % f) * 1e9 / f` (integer math) — use QPC directly, not a `std::chrono` implementation detail |
| C/C++ on Linux | `clock_gettime(CLOCK_MONOTONIC)` |
| Python (all platforms) | `time.perf_counter_ns()` (QPC-based on Windows with the same integer formula; CLOCK_MONOTONIC on Linux). NOT `time.monotonic_ns()`. On Windows it is system-wide only from Python 3.10; 3.8 / 3.9 subtract the QPC value read at interpreter start, so there the Python client reports `perf_counter_ns() + offset`, the offset to QPC being measured once at import (ticks stay `perf_counter_ns()`). That offset can only be bracketed, not read: it is accurate to about 200 ns (half the measured bracket, rounded up to the 100 ns QPC period), so such a process may be that far off against other processes of the host |

`realtime_ns` = wall clock, ns since Unix epoch.

A producer with no faster tick source uses `monotonic_ns` as ticks with
`ns_per_tick = 1.0` (the Python client does this; on Windows with Python 3.8 / 3.9
its ticks differ from `monotonic_ns` by the constant offset above). The C++ library uses `rdtsc`
when an invariant TSC is available.

### 2.2 ClockSync samples

`ClockSync{ticks, monotonic_ns, realtime_ns}` is a tightly bracketed sample
(producers SHOULD take the minimum-latency of several `tick, clock, tick` reads
and use the midpoint tick).

Producers MUST **retain clock samples independent of any consumer**, covering at
least the retention period of their buffered history (C++: the init sample +
one per 100 ms for the last minute + one per 10 s for the last hour + one per
minute in a 1024-entry ring). On connect and in every snapshot file, **all
retained samples** are sent before any event data. While streaming, a new
sample is sent at least once per second; producers whose ticks are not the
monotonic clock SHOULD send one every 100 ms (the C++ library does, and so does
the Python client on Windows with Python 3.8 / 3.9, 2.1).

Why the density matters: the tick rate is *not* constant against
`monotonic_ns` — NTP slews CLOCK_MONOTONIC (≤ 500 ppm), and WSL2 was measured
changing the TSC→CLOCK_MONOTONIC rate by ~5 % in steps. Linear interpolation
between samples is exact at the samples and errs by at most (rate change ×
spacing) between them; extrapolation beyond the newest sample errs by (rate
change × time since that sample) and jumps when the next sample arrives.

**Consumer mapping**: ticks → stream-local monotonic ns by piecewise-linear
interpolation between the two samples bracketing the tick; extrapolate from the
nearest segment beyond the ends. A stream with a single sample is mapped with
`Hello.ns_per_tick` and flagged "unsynchronised". Consumers SHOULD hold back
`Events` messages containing ticks newer than the stream's newest sample (in
arrival order, together with every later `Events` message of that stream)
until a covering `ClockSync` arrives, and map them by interpolation then; on
HistoryEnd, Goodbye, end of input or after a short bounded wait (the reader
library uses 250 ms) they are mapped by extrapolation. Streams whose ticks are
monotonic ns (`ns_per_tick` 1 and samples with `ticks == monotonic_ns`, e.g. the
Python client, except on Windows with Python 3.8 / 3.9, 2.1) map exactly and need
not wait. A stream whose ticks differ from monotonic ns by a constant (the
Python client on Windows with Python 3.8 / 3.9) is held back like any other
until its next sample, at most about 100 ms with the 100 ms cadence above.
Files recorded by a consumer (`svkt capture`) contain the live interleaving of
samples and events and are read the same way.

### 2.3 Cross-stream alignment

The consumer's unified timeline is **the consumer's own monotonic clock**.

* **Same clock domain**: streams whose `Hello.clock_domain_id` equals the
  consumer's (or each other's, for files) AND whose `(realtime_ns - monotonic_ns)`
  offsets agree within 50 ms map monotonic_ns 1:1 (offset 0 relative to each
  other).
* **Other domains**: offset estimated with Ping/Pong (section 6): the consumer
  sends `Ping{token, consumer_monotonic_ns}`, records receive time; producer
  answers `Pong` with its current monotonic_ns. offset = producer_mono −
  (send+recv)/2 of the minimum-RTT sample. ≥ 4 pings at connect, then ≥ 1/s.
  The offset is frozen once estimated; later refinements are applied only as an
  explicit, logged step.
* If no Ping estimate exists (e.g. some files): fall back to realtime_ns
  alignment and mark the stream "approximately aligned".
* Consumers store stream-local times and apply the per-stream offset at
  query/render time, never baking it into stored data.

`clock_domain_id`: Linux `/proc/sys/kernel/random/boot_id`; Windows
`MachineGuid + "-" + boot time` where boot time = `(realtime_ns − monotonic_ns)`
rounded to whole seconds (round half up), written in decimal (e.g.
`c6ac14d8-…-38e2390685fe-1794430972`). Empty if unknown. Because that rounding
can flip near a .5 s boundary (or after NTP moved the wall clock between two
process starts), consumers MUST treat two ids of the form `<prefix>-<decimal>`
with identical prefixes and suffixes differing by at most 1 as equal; the 50 ms
realtime check above stays decisive.

Notes on the realtime check: within one boot every process shares the
monotonic clock, so the check only guards against id collisions (e.g. a cloned
VM). A wall-clock *step* (NTP step after resume; WSL2's host time sync was seen
stepping by ~0.9 s) changes `realtime − monotonic`, so a file saved before the
step fails the check against a consumer running after it and falls back to
realtime alignment; streams saved before the same step still match **each
other** and stay exactly aligned among themselves.

Sign convention (used by `StreamAlignment`, `TimeOffset` and Ping estimates):
`offset_ns = stream_monotonic − reference_monotonic`;
`timeline = stream_local − alignment.offset_ns + user_offset_ns`, i.e. a
positive `TimeOffset` moves the stream later on the timeline.

## 3. Transport

* The **producer listens** on TCP; the consumer connects.
* The stream is **not encrypted** and, unless the application enables
  authentication (3.3), **not authenticated**. Producers SHOULD listen on the
  loopback interface unless the application configures another address (the C++ and Python
  clients do: `bind_address`, default `127.0.0.1`). A consumer on another machine SHOULD
  reach the producer through an authenticated, encrypted channel that ends on the producer's
  loopback port, e.g. an SSH tunnel (`ssh -L`).
* Default base port **47474**; if busy, producers try up to base+15. Windows
  producers MUST set `SO_EXCLUSIVEADDRUSE` and MUST NOT set `SO_REUSEADDR` on
  the listener (otherwise two producers can share a port). Linux: `SO_REUSEADDR`
  is fine.
* A producer serves up to **N consumers at a time**, N set by the application
  (the C++ and Python clients: `max_consumers`, default 4, 1 .. 64). Each
  connection is independent: its own history (taken at its handshake), its own
  live stream, stream level, backpressure, `Dropped` accounting and request
  ids. Connections that have not sent their stream header yet MAY count towards
  N (the C++ client counts them when authentication is off). A connection beyond N gets a stream header +
  `Error{Busy}` and is closed — unless one of the current connections has been
  silent > 5 s: then the one silent the longest is closed and the new
  connection takes its place. A producer that requires authentication (3.3)
  decides Busy / replace after the authentication succeeded and sends that
  `Error{Busy}` without a second stream header; connections that have not
  authenticated do not count towards N and never replace a consumer.
* **Liveness**: the consumer MUST send a Ping at least every 2 s (1 s
  recommended). The producer MUST close a connection with no inbound bytes for
  10 s. The producer MUST NOT block indefinitely on a dead peer: it sends
  non-blocking, enables TCP keepalive and closes when no bytes were accepted
  for 5 s **and** nothing was received for 5 s. A consumer that keeps pinging
  but stops reading (its queue is full: the intended backpressure path) is
  kept; the producer stops producing for it meanwhile, its buffers lap and the
  loss is reported with `Dropped`. The producer bounds the output it queues for
  a connection (the C++ client: 8 MiB not yet accepted by the socket). While
  over that bound it defers periodic messages (ClockSync, OpenZone sets,
  TrackDef/TrackEnd) and MAY drop replies (Pong, Response) instead of queuing
  them. Consumers must not expect a Pong for every Ping (keep pinging) and
  should treat a missing Response as a failed request.
* Consumers SHOULD treat a connection on which no bytes arrived for 15 s while
  the consumer was reading as dead and close it (producers send a ClockSync at
  least once per second and answer every Ping). Time during which the consumer
  deliberately stops reading (backpressure) does not count.
* Without authentication, `Error{Busy}` (preceded by the stream header) is sent
  right after accept, without waiting for the newcomer's header. Errors after
  the producer's stream header was sent are sent without a second one.
* Application threads never wait on the network: only the producer's server
  thread does socket I/O.

### 3.1 Handshake

1. Consumer connects and sends the 8-byte stream header:
   `"SVKT"` · `u16 version = 1` · `u16 role = 1 (consumer)`.
2. Producer replies `"SVKT"` · `u16 version = 1` · `u16 role = 0 (producer)` and then:
   `Hello` · `SystemInfo` (optional, minor revision 3) · all retained `ClockSync` · `HistoryBegin` · (`TierCoverage`, definitions,
   `Events`, `OpenZone` records…) · `HistoryEnd` · live data. A producer that requires
   authentication sends `AuthRequest` instead of `Hello` and continues with `Hello` only after
   the consumer authenticated (section 3.3).
3. Version mismatch → the detecting side sends `Error{VersionMismatch}` and closes.
   Feature evolution within version 1 uses `Hello.minor_revision` and
   `Hello.capabilities`; consumers send only requests the producer advertises.
4. A consumer sends no message before it has received the producer's first message
   (minor revision 4; consumers before it ping as soon as the producer's stream header arrived).

### 3.2 Message framing

```
u32 size      // bytes that follow (type byte + payload), 1 .. 16 MiB
u8  type
u8  payload[size-1]
```

**Unknown message types MUST be skipped.** Unknown trailing bytes inside a known
message MUST be ignored. A producer MAY skip, without processing, any consumer
message larger than it buffers (the C++ client: > 128 KiB, which covers every
request defined in version 1), in the same way as an unknown type; a size of 0
or above 16 MiB is a framing violation (`Error{Protocol}`). A producer MUST
ignore a known consumer message whose payload is shorter than its defined
fields (including a `str` cut short), like an unknown type: the connection
stays open.

### 3.3 Authentication (optional, minor revision 4)

A producer may require consumers to authenticate. It then answers a valid consumer stream header
with its stream header and `AuthRequest`, and sends nothing else until the consumer has sent one
`AuthResponse` that it accepts; then the stream continues with `Hello` as in 3.1. There is no
"authentication ok" message: `Hello` is the positive answer. Authentication is not encryption: after
it the trace travels in clear, and with the password and token methods so does the credential. The
producer does not authenticate itself to the consumer.

**Messages** (framing as in 3.2):

```
AuthRequest (0x11), producer -> consumer:
  u8  nonce[32]               // fresh from the producer's OS CSPRNG for this connection
  u8  method_count            // 1 .. 255
  u8  methods[method_count]   // method ids the producer accepts, ascending, no duplicates

AuthResponse (0x85), consumer -> producer:
  u8  method, then by method:
  1 Password:  str username · str password      // at most 256 / 1024 bytes
  2 Token:     str token                         // at most 4096 bytes
  3 Ed25519:   u8 public_key[32] · u8 consumer_nonce[32] · u8 signature[64]
```

Example, all three methods offered: `25 00 00 00 11 <32 nonce bytes> 03 01 02 03` (size 0x25 = 37).
The nonce is always present, also when the key method is not offered. Consumers ignore method ids
they do not know and trailing bytes of `AuthRequest`; a `method_count` larger than the remaining
payload makes the message truncated (malformed). The size field of an `AuthResponse` is at most
8192.

Parsing and checking rules:

* Bytes after the fields of the method are ignored (3.2); for Ed25519 that is everything after the
  first 128 bytes following the method byte.
* Username, password and token MUST be valid UTF-8 (no overlong forms, no surrogates, at most
  U+10FFFF) and contain no U+0000; a producer refuses others. Credentials are compared byte for
  byte (no Unicode normalisation, no case folding). An empty password or token is refused; an empty
  username is passed on to the check.
* `consumer_nonce` comes from the consumer's OS CSPRNG. `signature` is a plain Ed25519 signature
  (RFC 8032 section 5.1, SHA-512; no prehash, no context variant) over the 84-byte message
  `M = "SVKT-AUTH-ED25519-1" 0x00 (20 bytes) · nonce (32, from AuthRequest) · consumer_nonce (32)`.
  The context string is the domain separation (an SSH authentication or `SSHSIG` blob never starts
  with `"SVKT"`), the producer nonce binds the signature to the connection, the consumer nonce keeps
  the key from signing a string the producer chose alone. `M` does not contain the producer's
  address or port: a relay is not prevented. Consumers MUST send signatures as RFC 8032 5.1.6
  produces them (canonical `R`, `S < L`).
* **Verification.** A producer accepts an Ed25519 `AuthResponse` iff (1) the 32 public-key bytes
  equal an entry of its allowed set byte for byte (checked first; a key that is not in the set is
  never verified), (2) `S` (the second 32 bytes of the signature, little-endian) is `< L`, (3) `R`
  (the first 32 bytes) decodes to a curve point and (4) `[8][S]B = [8]R + [8][k]A` with
  `k = SHA-512(R bytes ‖ A bytes ‖ M) mod L` (the cofactored equation, RFC 8032 5.1.7). `R` is
  decoded as Monocypher 4.0.2 does: `y` = the 32 bytes as an integer with the top bit cleared,
  reduced mod p (a non-canonical `y >= p` is accepted); `x` from the curve equation, refused if
  there is no square root; the top bit selects the parity of `x`, and `x = 0` with the top bit set
  is taken as `x = 0`. The allowed set never contains a key that does not decode, is not canonically
  encoded (`y >= p`) or has small order (`[8]A` is the identity).

**Producer rules:**

1. The header checks of 3.1 come first and are unchanged.
2. After a valid consumer header the producer draws a fresh nonce, sends its stream header and one
   `AuthRequest`. It sends nothing else, takes no snapshot and assigns no consumer slot until the
   authentication succeeded. If no nonce can be drawn the connection is closed without a message; a
   zero or reused nonce is never sent.
3. The first message the consumer sends must be `AuthResponse`. Anything else (any other type, a
   frame of size 0, or a size above 8192) is answered with `Error{AuthRequired}` (text: which methods
   are accepted and that the consumer is too old to authenticate) and the connection is closed. No
   second stream header.
4. Exactly one `AuthResponse` per connection. It is refused when the method is not offered, the
   payload is short, a length limit is exceeded, a credential is not valid UTF-8 or contains U+0000,
   a password or token is empty, the public key is not in the allowed set, the signature does not
   verify, or the check says no. Every refusal is the same answer, `Error{AuthFailed,
   "authentication failed"}`, then close; it never says which part was wrong.
5. A producer SHOULD limit failed checks per method: a budget of 5 that refills by 1 per second
   (separate for password, token and key; an attempt whose verdict is "ok", and a key that is not in
   the allowed set, cost nothing). An `AuthResponse` that arrives while its method's budget is empty
   is not checked and is answered with `Error{AuthUnavailable}`, then close.
6. A producer SHOULD close a connection that has not authenticated 10 s after accept: without an
   `AuthResponse` by then with `Error{AuthRequired, "authentication timed out"}`; with one whose
   verdict is not ready (a slow check) with `Error{AuthUnavailable}`.
7. On success the connection is admitted like a new connection without authentication (section 3:
   a free slot, else the slot of the consumer silent the longest if that is silent for more than
   5 s, else `Error{Busy}` without a second stream header, then close); its last-receive time is the
   admission time. Then `Hello` and the rest of the stream follow. Bytes the consumer sent after its
   `AuthResponse` are kept and parsed as normal messages once the stream started. A producer MAY
   close, without a message, a connection that sends more than 16 KiB before the verdict (the C++
   and Python clients do).
8. Before the verdict the producer applies neither the heartbeat rule nor the send deadline of
   section 3, only the deadline of rule 6.
9. Connections that have not authenticated SHOULD be bounded: at most 8 at a time (a newcomer that
   finds the table full makes the producer close the one with the least progress: the oldest that
   has not sent its header, else the oldest waiting for its `AuthResponse`; never one whose response
   is being checked); on a bind address that is not loopback, at most 2 from one source address.
   They do not count towards N, never get `Error{Busy}` and never replace a consumer.

**Consumer rules:**

1. A consumer sends no message before it has received the producer's first message (3.1).
2. If the first message is `AuthRequest`, the consumer either sends exactly one `AuthResponse` with
   one of the offered methods, or closes the connection. It then sends nothing until `Hello`; pings
   start when `Hello` has arrived.
3. An `AuthRequest` that is not the first message is ignored. `AuthRequest` is not part of the
   trace: consumers do not store it in files.
4. A consumer never sends credentials unless asked by an `AuthRequest`. To try another method after
   `Error{AuthFailed}` (the answer to its `AuthResponse`, before `Hello`) it opens a new connection;
   an `Error{AuthFailed}` after `Hello` is not such an answer.
5. A consumer SHOULD NOT send a password or token to a peer that is not a loopback address unless
   its user allowed it for that connection (the credential travels in clear).

**Compatibility.** A consumer that predates revision 4 skips `AuthRequest` as an unknown type and
sends its first Ping, which the producer answers with `Error{AuthRequired}` and a close (rule 3);
codes 5 and 6 never reach it. A consumer of revision 4 needs no revision number to know what to
send: only a producer of revision 4 or later sends `AuthRequest`, and the consumer answers only that
message. Against an older producer `Hello` arrives right after the header as before.

## 4. Producer → consumer messages

| type | name | payload |
|------|------|---------|
| 0x01 | Hello | `u16 protocol_version` · `u32 minor_revision` · `u64 capabilities` · `u32 pid` · `u64 instance_id` (random per process run, non-zero) · `f64 ns_per_tick` · `str process_name` · `str host_name` · `str clock_domain_id` · `str client_library` (e.g. `"svkt-cpp 0.1.0"`) |
| 0x02 | ClockSync | `u64 ticks` · `u64 monotonic_ns` · `u64 realtime_ns` |
| 0x03 | StringDef | `u32 id` · `str text` — defines a non-zero id; `text` may be empty, which defines the empty string (distinct from id 0 = none: a zone whose runtime name is defined as `""` has the empty name and does not fall back to its source location's name) |
| 0x04 | SourceLocDef | `u32 id` · `u32 name_str` · `u32 function_str` · `u32 file_str` · `u32 line` · `u32 color` (0xRRGGBB, 0 = automatic) · `u8 level` |
| 0x05 | TrackDef | `u64 track_id` · `u8 track_kind` (0 thread, 1 fiber, 2 custom, 3 async; see below) · `u64 os_thread_id` (0 if n/a) · `u64 parent_track` (0 = none) · `u64 t_create` (ticks, 0 = unknown) · `str name`. May be re-sent (rename). |
| 0x06 | Events | `u64 track_id` · event records (section 5) until end of message |
| 0x07 | Dropped | `u64 source_track` (OS-thread track whose buffer lost data) · `u64 count` (records lost) · `u64 t_from` · `u64 t_to` (ticks bounding the gap: the end times of the last record before and the first record after it; 0 = unknown). A producer that reports a gap before any record after it exists may instead set `t_to` to the latest end time of a lost record; it still bounds every lost record. Consumers may merge overlapping or adjacent Dropped ranges of a thread (counts add up); a range with only one known end may be shown as a point at that end. |
| 0x08 | HistoryBegin | `u8 reason` (0 = on connect, 1 = snapshot file) |
| 0x09 | HistoryEnd | — everything after is live |
| 0x0A | TrackEnd | `u64 track_id` · `u64 t` (ticks; 0 = ended at an unknown time) — the track has ended, see below |
| 0x0B | Pong | `u64 token` · `u64 consumer_ns` (echoed) · `u64 ticks` · `u64 monotonic_ns` · `u64 realtime_ns` |
| 0x0C | Response | `u32 request_id` · `u8 status` (0 ok, 1 refused, 2 failed) · `str message` (e.g. the saved path) |
| 0x0D | Goodbye | — producer shutting down |
| 0x0E | Error | `u32 code` (1 Busy, 2 VersionMismatch, 3 Protocol, 4 AuthRequired: the consumer did not authenticate or not in time, 5 AuthFailed: an `AuthResponse` was refused, 6 AuthUnavailable: the `AuthResponse` was not checked (throttled, or no verdict in time); 4 - 6 are minor revision 4, section 3.3) · `str message` |
| 0x0F | TierCoverage | `u64 source_track` · `u8 tier` · `u8 min_level` · `u64 t_first` · `u64 t_last` · `u64 discarded` — describes retained history: in [t_first, t_last] this thread's data only contains events with level ≥ min_level (`discarded` = running count of this thread's records that were offered to tier `tier` — recorded into tier 0, or demoted out of tier `tier`−1 — and dropped because their level was below its `min_level`; records ageing out of the last tier are not counted). Per thread, a tier-k range starts after the newest record that has already left tier k (retained in an older tier, or discarded on entry to one) and after the thread's records that aged out of the last tier or were otherwise lost: ranges of different tiers of one thread are disjoint, and no range covers time whose data has left the retained history. TierCoverage describes the history of one connection. A consumer that merges several connections of one instance MUST NOT join ranges of different connections across the gap between them, and detail it already received live for a time span supersedes reduced-detail coverage reported for that span by a later connection. |
| 0x10 | SystemInfo | `u16 count` · `count` × (`str key` · `str value`) — facts about the producer's machine and entries its application added (minor revision 3), see below |
| 0x11 | AuthRequest | `u8 nonce[32]` · `u8 method_count` · `u8 methods[method_count]` — the producer requires authentication (minor revision 4, section 3.3); sent only before `Hello`, never stored in files |

**SystemInfo** describes the machine the producer runs on (the keys below) and carries entries the
application adds under keys of its own, such as its version or configuration (C++
`svkt::set_system_info`, Python `svkt.set_system_info`). Producers that send it send it right after
`Hello` (also in files) and again, complete, whenever an entry changes while a consumer is
connected; a consumer reads each SystemInfo as replacing any earlier one of the stream (an entry
missing from the new one was removed). Application keys never use the names in the table below. Values are UTF-8 text; numbers are decimal integers. A producer leaves
out a key it cannot determine; consumers MUST ignore unknown keys (or show them as they are),
treat a number that does not parse as absent, and use the last value of a key that appears twice.
Defined keys:

| key | value |
|-----|-------|
| `os` | operating system name and version, for display (e.g. `"Windows 11 (10.0.26200)"`, `"Ubuntu 24.04.1 LTS (Linux 6.6.87)"`) |
| `arch` | CPU architecture: `"x86_64"`, `"aarch64"`, … |
| `cpu` | CPU model name, for display |
| `logical_cpus` | logical processors of the machine (not limited by the process's affinity) |
| `ram_bytes` | physical memory the OS can use, bytes (the total of `sys.machine.mem.used MiB`) |
| `page_size` | memory page size, bytes |

Track kinds: a **thread** track belongs to an OS thread (`os_thread_id`); a **fiber** track is a
virtual track (coroutine, task, connection) whose zones may run on any thread; an **async** track
(minor revision 1) is a fiber-like track that holds one operation of a group, such as a command or
request, with the group's name as its track name: its zones are recorded like a fiber's (and a
thread may run it in FiberSlices), and consumers SHOULD show the tracks of one name together, like
fibers, with overlapping ones side by side rather than as one track whose zones overlap. A
**custom** track is any other producer-defined track. Consumers MUST treat an unknown
`track_kind` as custom.

`TrackEnd` ends a track for good: consumers MUST treat it as ended (not alive),
e.g. for memory budgets, also when `t = 0` (ended at an unknown time; a consumer
MAY then use the time of the track's last data as its end). A later `TrackDef` for
the same id only re-sends metadata and does not revive the track. Producers SHOULD
send a `TrackEnd`, after the track's records, for every thread / fiber track that a
history (connect or snapshot file) refers to and that is not alive at the snapshot.

A producer MAY lose records instead of blocking a recording thread, e.g. when it
cannot obtain trace memory within a bounded time. Such loss is accounted like any
other: reported with `Dropped` while streaming live, and in the producer's own
statistics.

Capabilities bits (`Hello.capabilities`): bit0 SaveRequest, bit1 SetStreamLevel,
bit2 OpenZone records, bit3 Ping/Pong (MUST be set by all producers).

Definitions (`StringDef`, `SourceLocDef`, `TrackDef`) SHOULD be sent before the
first record referencing them. Consumers MUST tolerate unknown ids (display e.g.
`"<str 17>"`, `"track 0x…"`) and resolve them if a definition arrives later.

## 5. Event records (inside `Events`)

```
u8  kind
u16 body_size      // bytes of body that follow (≤ 65535); unknown kinds are skipped
u8  body[body_size]
```

All records in one `Events` message belong to its `track_id`. Records of a
track are sent roughly in recording order (zones are recorded when they end;
history oldest tier first, then live). Consumers MUST tolerate out-of-order and
duplicate records (see DESIGN, viewer model). The producer's per-record sequence
number is not on the wire, so a consumer can only deduplicate by content and time
within a tolerance (the reference reader uses 1 µs): after a reconnect, an item the
live stream lost that the history re-sends is merged with a stored identical item of
the same track (or flow) within the tolerance. Exact deduplication would need the
sequence number on the wire (a future protocol version).

`level`: 0 Detail, 1 Normal, 2 Important, 3 Critical.

| kind | name | body |
|------|------|------|
| 1 | Zone | `u8 level` · `u16 depth` · `u16 flags` · `u32 loc_id` · `u32 name_id` (0 = loc's name) · `u64 t_begin` · `u64 t_end` · [flows block if HAS_FLOWS] · [args block if HAS_ARGS] |
| 2 | Instant | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 name_id` · `u64 t` · [flows] · [args] |
| 3 | Counter | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 name_id` · `u64 t` · `f64 value` |
| 4 | Message | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 color` · `u64 t` · `str text` |
| 5 | Frame | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 name_id` · `u64 t` — boundary on the named frame set (e.g. one camera image) |
| 6 | Flow | `u8 phase` (1 begin, 2 step, 3 end) · `u8 level` · `u16 flags` · `u16 depth` (0xFFFF = innermost) · `u64 flow_id` · `u32 name_id` (0 = none; the point's name, see 5.4) · `u64 t` — a flow point not attached to a zone record |
| 7 | FiberSlice | `u64 fiber_track` · `u16 depth` · `u64 t_begin` · `u64 t_end` — on an OS-thread track: this thread executed `fiber_track` during the interval, at `depth` in the thread's zone stack. It has no level field: producers and consumers treat it as Normal (tier demotion, SetStreamLevel) |
| 8 | OpenZone | `u8 level` · `u16 depth` · `u32 loc_id` · `u32 name_id` · `u64 t_begin` — a zone still running when this was sent. Superseded by a later Zone with the same (track, depth, t_begin), or by a newer OpenZone set for the track |

Name resolution: `name_id != 0` ? `name_id` : `SourceLocDef(loc_id).name_str`
(a `name_id` defined as `""` is the empty name, see section 1).

`depth` = nesting depth on the record's track when the zone began (0 =
outermost). Well-behaved producers never emit overlapping zones at equal depth on
one track; consumers MUST nevertheless enforce this (overflow lane), see DESIGN.

### 5.1 Flags

| bit | name | meaning |
|-----|------|---------|
| 0x0001 | HAS_ARGS | args block present |
| 0x0002 | TRUNCATED | producer truncated name/args/text |
| 0x0004 | HAS_FLOWS | flows block present (precedes args block) |
| 0x0008 | CROSS_CONTEXT | zone ended in a different execution context than it began (e.g. crossed a `co_await` without a fiber); depth is unreliable — consumers put it in an overflow lane |
| 0x0030 | SEVERITY (bits 4-5) | revision 2: `0` Info, `1` Warning, `2` Error (`3` is reserved; consumers treat it as Error). Valid in the flags of every record kind that has a flags field (Zone, Instant, Counter, Message, Frame, Flow); a producer that predates revision 2 sends 0 = Info. Independent of `level`: the level says how long and at which stream level a record is kept, the severity what it is. Producers' warning / error macros and `Severity` options default to level Critical so such records survive tier demotion, but an explicit level wins. |

For OpenZone records, a set of OpenZones sent for a track at one moment is the
complete set of open zones for that track at that moment (each set begins with
the outermost depth); a consumer replaces the previous provisional set.
**An `Events` message without any record is an empty set** ("no zone of this
track is open any more"): producers send it when a track whose set they sent
before has no open zones left (or all of them are below the connection's
stream level), so a provisional zone whose Zone record was lost (`Dropped`) or
filtered (`SetStreamLevel`) does not stay "running". (Consumers that predate
this rule skip empty messages, which is compatible.)

### 5.2 Flows block

```
u8 count
repeat count: u8 phase (1 begin, 2 step, 3 end) · u64 flow_id
```

A flow point inside a Zone/Instant record is bound exactly to that record.

### 5.3 Args block (Chrome-style key/value arguments)

```
u16 block_size      // bytes that follow in this block (lets consumers skip it)
u8  count
repeat count:
    u32 key_str     // StringDef id; MUST be a defined id (never 0), "" for an empty key
    u8  type
    u16 value_size  // lets consumers skip unknown types
    u8  value[value_size]
```

| type | value | JSON |
|------|-------|------|
| 1 | `i64` | number (string if \|v\| > 2^53) |
| 2 | `u64` | number (string if v > 2^53) |
| 3 | `f64` | number |
| 4 | `u8` 0/1 | bool |
| 5 | UTF-8 bytes (value_size long; no inner length) | string |
| 6 | `u32` string id | string |

Fields appended to Zone/Instant bodies in future revisions go after the args block.

### 5.4 Flow semantics (program flow)

Points sharing a `flow_id` form a chain: `begin → step* → end`, ordered by phase
first, then time among steps (cross-host clock error must not reverse arrows).
Binding: a flow in a zone's flows block binds to that zone. A standalone Flow
record binds to the zone on the same track at `depth` (or the innermost zone if
0xFFFF) whose interval contains `t`, including OpenZones; consumers bind lazily
at query time and never cache failed bindings. If no zone is found the point is
drawn on its own — never silently re-attached to a parent. (No zone was open when
it was recorded, or that zone is not retained; the two cannot be told apart.)

A standalone Flow record MAY carry a name (`name_id`): a label of that point (what
it is), not of the chain; points of one chain usually have different names. Points
in a flows block have none. The C++ client sends the name of the point's source
location when it has one: the `SVKT_FLOW_*` macros give none unless called with a point name
(`SVKT_FLOW_BEGIN(id, "post")`), and `SVKT_NOTE_WAKE` the name the application wrote there, the coroutine support
(`svkt/coro.hpp`) names its points `create`, `await`, `suspend`, `wake`, `done` and
`resume` (DESIGN 1.8), a C location (`svkt_flow`) its own name. The Python client
sends the `name` argument of `flow_begin` / `flow_step` / `flow_end`. Consumers show
the name next to the point; the Chrome mapping puts it into `args.name` (section 9).

`flow_id` is a u64. Clients generate ids with the normative function

```
new_flow_id() = splitmix64(instance_id) + counter * 0x9E3779B97F4A7C15   (mod 2^64)
splitmix64(x): z = x + 0x9E3779B97F4A7C15; z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
               z = (z ^ (z >> 27)) * 0x94D049BB133111EB; return z ^ (z >> 31)
```

where `counter` is a per-process unique non-zero 64-bit integer (C++: per-thread
blocks `(thread_slot << 40) | local_count`; Python: a global counter). Passing a
flow id inside your own IPC messages links work across processes.

### 5.5 Fibers / coroutines

A fiber track (`track_kind = 1`) is a virtual execution context (C++20
coroutine, asyncio task, green thread). Zones recorded in a fiber carry the
fiber's track id and depth regardless of which OS thread ran them. OS-thread
tracks carry `FiberSlice` records for the intervals they executed each fiber.

## 6. Consumer → producer messages

| type | name | payload |
|------|------|---------|
| 0x81 | Ping | `u64 token` · `u64 consumer_ns` (consumer **monotonic** ns) — producer answers with Pong. Also the heartbeat. |
| 0x82 | SaveRequest | `u32 request_id` · `u8 format` (0 native, 1 Chrome JSON) · `str tag` — producer saves a snapshot to its save directory. The producer chooses the file name: `<process>_<pid>_<UTC yyyymmdd-hhmmss>[_<tag>].svkt/.json`, `tag` sanitised to `[A-Za-z0-9_-]{0,48}` and `<process>` to a safe file-name subset (disallowed characters replaced by `_` or dropped — implementation-defined; empty → `process`), created exclusively (never overwrites), subject to quota (count and bytes of `*.svkt`/`*.json` in the save directory; over quota → refused, old files are never deleted) and rate limit (1 in flight, starts ≥ 5 s apart). Loopback peers need the producer's `allow_remote_save`, others `allow_remote_save_from_network`. Answered with Response (message = final path). The default save directory is private to the producer's user. |
| 0x83 | SetStreamLevel | `u8 level` — streaming filter for this connection only: records below `level` are not sent; a `level` above 3 is treated as 3 (Critical). Never changes what is recorded; reset on disconnect. |
| 0x84 | Bye | consumer disconnecting |
| 0x85 | AuthResponse | `u8 method` · method fields (1 password: `str username` · `str password`; 2 token: `str token`; 3 Ed25519: `u8 public_key[32]` · `u8 consumer_nonce[32]` · `u8 signature[64]`) — only as the answer to `AuthRequest`, once per connection (minor revision 4, section 3.3) |

## 7. Discovery

### 7.1 Multicast announcements

Optional; on unless the application turns it off (`discovery_multicast` in the C++ and
Python clients; the local registry of 7.2 does not depend on it). Producers send an
announcement every second to IPv4 multicast
group **239.255.47.73**, UDP port **47473**, TTL 1, `IP_MULTICAST_LOOP` on, on
every up interface the producer listens on (`IP_MULTICAST_IF`): all of them for
a server bound to 0.0.0.0, only the loopback interface (127.0.0.1) for a
bind address of 127.0.0.1, only that interface for any other specific address
(nothing is sent if that interface cannot be selected, never on the default
route; a listener on a specific IPv6 address, possible in the Python client, is
not announced here). A producer bound to another loopback address (127.0.0.2,
`::1`) sends no announcement: consumers connect to 127.0.0.1 for a loopback
source, where it does not listen. A producer restricted to loopback is thus not announced on
the network (local consumers still find it here and through the registry, 7.2).

```
"SVKTANN1" (8 bytes) · u16 protocol_version · u16 tcp_port · u32 pid ·
u64 instance_id · u8 busy (1 = every consumer slot is taken) · str process_name ·
str host_name · str clock_domain_id
```

Each `str` is at most 256 bytes (producers truncate at a UTF-8 boundary), so an
announcement always fits one datagram.

`busy` = 1 means a new connection would currently get `Error{Busy}` (section 3:
as many consumers as the producer serves are streaming); it may still succeed
if one of them has gone silent. Producers that serve a single consumer set it
while that one is connected.

Consumers bind 0.0.0.0:47473 with address reuse and join the group on all
interfaces. Consumers dedupe by `instance_id` and connect to the datagram's
source address, which is connectable because producers announce only where they
listen; once a producer has been seen on loopback (a 127.x source, or its
registry file, 7.2) they prefer 127.0.0.1. A producer on the consumer's machine
seen only from another address (bound to one interface's address, or in a
container) keeps that address.

### 7.2 Local registry (works without any network)

Each producer writes the same announcement bytes to
`<temp>/svkt-registry/<instance_id as 16 hex digits>.ann` (Windows `%TEMP%`, Linux
literally `/tmp`, ignoring `TMPDIR`, so producers and consumers with different environments meet; a producer creating the directory makes it world-writable with the sticky bit) at startup, rewrites it when its port/busy state changes, and deletes it
on clean exit. Consumers list the directory and connect to 127.0.0.1:port, so a
producer writes the file only when it listens there: on 0.0.0.0 or 127.0.0.1 (in
the Python client also on a dual-stack `::`). One bound to another address writes
none: bound to one interface's address it is found by multicast only (7.1); bound
to another loopback address (such as 127.0.0.2) it is not discovered. They
leave out files whose pid is not alive, and delete such a file only when it is
their own user's and at least 60 s old: the pid is the producer's in its own PID
namespace, so a consumer in another one (a container sharing the directory) sees
live producers as dead. Consumers read only regular files of at most 4096 bytes;
on Linux they open them without following links and without blocking (the
directory is writable by every user, who could put a FIFO there).

## 8. File format (`.svkt`)

```
"SVKTFILE" (8 bytes) · u16 version = 1 · u16 reserved · u32 reserved
repeat until EOF:
    u32 stream_id
    <one message exactly as on the wire: u32 size · u8 type · payload>
```

* One or more **streams**, each one producer process instance (own Hello, ids,
  clocks). An application snapshot has one stream (id 0); a viewer session with
  several processes is saved as several streams. A truncated last record MUST be
  tolerated. Consumers may bound what one file (or connection) creates: the C++
  reader reads at most 4096 stream ids and creates at most 4096 streams (Hellos of
  distinct instances) per source; a further Hello of a new instance counts as
  malformed and the messages after it are ignored up to the next Hello.
* Each stream contains: Hello, SystemInfo (if the producer sent one), all retained ClockSync, HistoryBegin{1},
  TierCoverage, definitions, Events (including OpenZone records for zones open at
  save time), HistoryEnd.
* File-only record types:

| type | name | payload |
|------|------|---------|
| 0x20 | TimeOffset | `i64 offset_ns` — additional manual user correction for this stream |
| 0x21 | StreamAlignment | `u8 method` (0 same clock domain, 1 ping, 2 realtime, 3 manual) · `i64 offset_ns` · `u64 rtt_ns` — maps this stream's monotonic_ns onto the file's reference timeline (written by consumers that save sessions) |

## 9. Chrome Trace Event JSON mapping

Exporters (C++ library, reader library, Python client) MUST follow this mapping:

* One synthetic `pid` per stream (1, 2, …) and one synthetic `tid` per track
  (1, 2, … within the pid); real pid / OS thread id / track kind go into
  `"M"` metadata (`process_name`, `thread_name`, `process_sort_index`,
  `thread_sort_index`) and args.
* `ts`/`dur` in µs relative to the earliest exported event, written with 3
  decimals; the absolute origin goes into metadata: a `process_labels` metadata
  event per process with args `svkt_origin_realtime_ns` (realtime of the origin)
  and `svkt_origin_monotonic_ns` (the origin in that process's monotonic clock,
  ns). Exporters may add further keys (`pid`, `host`, `instance_id`,
  `clock_domain_id`, `svkt_alignment`); there is no `svkt_origin_ticks`. A stream with a
  SystemInfo adds its entries to these args as an object `"system": {key: value, …}` (values
  as strings, in message order, a repeated key once with its last value); without one there
  is no `system` key.
* `thread_name` metadata args: `name`; `track_kind`: `"thread"` | `"fiber"` |
  `"async"` | `"custom"`; `os_thread_id` (integer, 0 for fibers and async tracks); `track_id`:
  `"0x<16 hex>"` (a string: track ids exceed 2^53, same format as flow ids); `parent_track`:
  `"0x<16 hex>"` (fibers and async tracks with a parent only).
* Zone → `"ph":"X"`; Instant → `"ph":"i"`, `"s":"t"`; Counter → `"ph":"C"`,
  `"cat":"counter"` (args `{name: value}`); Message → `"ph":"i"`, `"s":"t"`,
  `"cat":"message"`, args `{text, level}` with `level` the level name
  (`"detail"` | `"normal"` | `"important"` | `"critical"`); Frame → `"ph":"i"`,
  `"s":"p"`, `"cat":"frame"`; OpenZone → `"ph":"B"` without matching `"E"`, args
  `{"svkt_open": true}`; FiberSlice → `"ph":"X"` named after the fiber,
  `"cat":"fiber"`, args `fiber_track` (`"0x<16 hex>"`).
* The `cat` of Zones, Instants and OpenZones is their level name (`"detail"`,
  `"normal"`, `"important"`, `"critical"`), so viewers can filter by level. A Zone, Instant,
  Message or Frame with severity Warning or Error gets `",warning"` / `",error"` appended to
  its `cat` (e.g. `"critical,error"`, `"message,warning"`); Info adds nothing. Counter samples
  and flow events keep their plain `cat` whatever their severity: importers key counter series
  by `cat` and name, and flow events by `id`, `cat` and name, so a suffix would split a series or
  break a flow chain. Severity is never an event arg.
* Flows → `"ph":"s"/"t"/"f"`, `"cat":"svkt.flow"`, `"name":"flow"`,
  `"id":"0x<16 hex>"` (string), `"bp":"e"` on `f`/`t`; `ts` = the bound zone's
  begin (s) / the flow point time; the SVKT flow name goes into args.
* Exporters add no keys of their own to event args: a Zone's/Instant's args are
  exactly the record's args (no `svkt_truncated`, `svkt_cross_context`, …), a
  Message's args are exactly `{text, level}`, and the Counter args key is the counter
  name even when it is empty. The only exporter-defined event args are
  `svkt_open` (OpenZone), `fiber_track` (FiberSlice) and the flow name of flow
  events, as listed above. Empty names stay `""` (no placeholder such as
  `"<unnamed>"`).
* Args map 1:1; 64-bit integers with magnitude > 2^53 are written as strings (this includes `svkt_origin_realtime_ns`, which is always above 2^53 and therefore always a string, and `svkt_origin_monotonic_ns`); non-finite floats as the strings `"NaN"`, `"Infinity"`, `"-Infinity"`.
* Message events are named after their text truncated to 80 bytes (on a code-point boundary; `""` for an empty text); the full text is in `args.text`.
* Flow points inside a Zone/Instant flows block have no time of their own: `ts` of their `s`/`t`/`f` events is the zone's begin (the instant's time).
* Fibers become separate tids named `"fiber: <name>"`, async tracks `"async: <name>"`.

## 10. Versioning

* New message types / record kinds / arg types / capability bits may be added
  within version 1 (bump `minor_revision`); consumers skip what they don't know.
* Appending fields to the end of a message or record body is allowed.
* Changing or removing existing fields requires a new `version`.
* Minor revisions: 0 is the first; 1 adds `track_kind` 3 (async; section 4). A consumer that
  predates a revision shows what it adds as described for unknown values (an async track as a
  custom one). 2 adds the severity bits of the record flags (section 5.1); a consumer that predates
  it ignores them and shows every record as Info. 3 adds the `SystemInfo` message (section 4),
  which older consumers skip as an unknown type. 4 adds authentication (section 3.3): the messages
  `AuthRequest` and `AuthResponse`, the Error codes 4, 5 and 6, and the rule that a consumer sends
  nothing before the producer's first message. A producer that requires authentication answers a
  consumer that predates revision 4 with `Error{AuthRequired}`.

# SVKT wire protocol & file format — version 1

This document is the single source of truth for every producer (C++ library,
Python client, future clients in other languages) and every consumer (viewer,
CLI tools). It is deliberately simple enough to be implemented with nothing but
a socket and a `struct.pack`-style helper.

Shared C++ constants/helpers live in `src/common/svkt/protocol.hpp`. If this
document and that header disagree, fix the discrepancy — do not guess.

## 1. Conventions

* All integers are **little-endian**, byte-packed, no alignment padding.
* `u8/u16/u32/u64`, `i64` — fixed width integers. `f64` — IEEE-754 double.
* `str` — `u16 byte_length` followed by that many UTF-8 bytes (no terminator).
* String ids (`u32`) refer to strings defined earlier in the same stream with
  `StringDef`. Id `0` means "no string / empty".
* All ids (string, source location, track) are **scoped to one stream** (one
  producer connection or one recorded process). They are assigned by the
  producer, are non-zero, and never re-used within a stream.

## 2. Timestamps and clocks

Event timestamps are opaque producer **ticks** (`u64`). The producer tells the
consumer how to map ticks to time:

* `Hello.ns_per_tick` — nominal conversion factor.
* `ClockSync{ticks, monotonic_ns, realtime_ns}` — a tightly sampled tuple.
  Sent immediately after `Hello` and then at least once per second while
  streaming, and written into every saved file.

`monotonic_ns` **must** be the platform's system-wide monotonic clock so that
processes on one host share a time base:

| Platform | monotonic_ns source |
|----------|---------------------|
| Windows  | `QueryPerformanceCounter` scaled to ns (`std::chrono::steady_clock` on MSVC; Python `time.perf_counter_ns()`) |
| Linux    | `CLOCK_MONOTONIC` (`std::chrono::steady_clock` on libstdc++/libc++; Python `time.perf_counter_ns()`/`time.monotonic_ns()`) |

`realtime_ns` is wall-clock nanoseconds since the Unix epoch.

**Consumer mapping rule.** ticks → monotonic ns via a linear fit through the
received ClockSync samples (two-point fit between first and latest is
sufficient). Streams whose `Hello.host_id` are equal and non-empty are aligned on
`monotonic_ns` (exact). Streams from different hosts are aligned on
`realtime_ns` (offset = `realtime_ns - monotonic_ns` from the latest sample),
optionally refined by Ping/Pong round-trip estimation and/or a manual user
offset (`TimeOffset` record in files).

A producer that has no fast tick source simply uses `monotonic_ns` as ticks with
`ns_per_tick = 1.0` (the Python client does this).

## 3. Transport

* The **producer (instrumented app) listens** on TCP; the viewer/tool connects.
* Default base port **47474**. If busy, producers try the next ports up to
  base+15, so several processes can run on one host. The actual port is
  announced via discovery (section 7).
* A producer serves **one consumer at a time**. A second connection receives a
  stream header followed by `Error{code=1 "busy"}` and is closed.

### 3.1 Handshake

1. Consumer connects and sends the 8-byte stream header:
   `"SVKT"` (4 bytes) · `u16 version = 1` · `u16 role = 1 (consumer)`.
2. Producer validates and replies with `"SVKT"` · `u16 version = 1` ·
   `u16 role = 0 (producer)`, followed by messages:
   `Hello`, `ClockSync`, definitions, `HistoryBegin`, retained history (oldest
   tier first), `HistoryEnd`, then live data indefinitely.
3. On version mismatch the side detecting it sends `Error{code=2}` and closes.

### 3.2 Message framing

```
u32 size      // number of bytes that follow (type byte + payload), 1..16 MiB
u8  type
u8  payload[size-1]
```

**Unknown message types MUST be skipped** (this is how the protocol evolves).
Unknown trailing bytes inside a known message MUST be ignored.

## 4. Producer → consumer messages

| type | name | payload |
|------|------|---------|
| 0x01 | Hello | `u16 protocol_version` · `u32 pid` · `u64 instance_id` (random per process run) · `f64 ns_per_tick` · `str process_name` · `str host_name` · `str host_id` (machine identity, e.g. Windows MachineGuid / Linux /etc/machine-id; may be empty) · `str client_library` (e.g. `"svkt-cpp 0.1.0"`) |
| 0x02 | ClockSync | `u64 ticks` · `u64 monotonic_ns` · `u64 realtime_ns` |
| 0x03 | StringDef | `u32 id` · `str text` |
| 0x04 | SourceLocDef | `u32 id` · `u32 name_str` · `u32 function_str` · `u32 file_str` · `u32 line` · `u32 color` (0xRRGGBB, 0 = automatic) · `u8 level` |
| 0x05 | TrackDef | `u32 track_id` · `u8 track_kind` (0 = OS thread, 1 = fiber/coroutine, 2 = custom/async) · `u64 os_thread_id` (0 if not a thread) · `u32 parent_track` (0 = none) · `str name`. May be re-sent to rename a track. |
| 0x06 | Events | `u32 track_id` · sequence of event records (section 5) until the end of the message |
| 0x07 | Dropped | `u32 track_id` · `u64 count` (events lost on this track since the previous Dropped, e.g. because the consumer could not keep up) |
| 0x08 | HistoryBegin | `u8 reason` (0 = on connect, 1 = snapshot save) |
| 0x09 | HistoryEnd | — everything after this is live |
| 0x0A | TrackEnd | `u32 track_id` (thread exited / fiber destroyed) |
| 0x0B | Pong | `u64 token` · `u64 consumer_ns` (echoed) · `u64 ticks` · `u64 monotonic_ns` · `u64 realtime_ns` |
| 0x0C | Response | `u32 request_id` · `u8 status` (0 = ok) · `str message` |
| 0x0D | Goodbye | — producer is shutting down |
| 0x0E | Error | `u32 code` · `str message` |

Definitions (`StringDef`, `SourceLocDef`, `TrackDef`) are always sent before the
first record that references them. Consumers SHOULD still tolerate unknown ids
(display e.g. `"<str 17>"`, `"track 5"`).

## 5. Event records (inside `Events`)

Each record:

```
u8  kind
u16 body_size       // bytes of body that follow; lets consumers skip unknown kinds
u8  body[body_size]
```

Within one `Events` message all records belong to `track_id`. A track's records
are sent in the order they were recorded (zones are recorded when they **end**),
history (oldest tier first) before live. Consumers must nevertheless tolerate
out-of-order data.

`level`: 0 = Detail, 1 = Normal, 2 = Important, 3 = Critical.

| kind | name | body |
|------|------|------|
| 1 | Zone | `u8 level` · `u16 depth` · `u16 flags` · `u32 loc_id` · `u32 name_id` (0 = use the source location's name) · `u64 t_begin` · `u64 t_end` · [args if `flags & HAS_ARGS`] |
| 2 | Instant | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 name_id` · `u64 t` · [args] |
| 3 | Counter | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 name_id` · `u64 t` · `f64 value` |
| 4 | Message | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 color` · `u64 t` · `str text` |
| 5 | Frame | `u8 level` · `u16 flags` · `u32 loc_id` · `u32 name_id` · `u64 t` — marks a frame boundary on the named frame set (e.g. one camera image) |
| 6 | Flow | `u8 phase` (1 = begin/out, 2 = step, 3 = end/in) · `u8 level` · `u16 flags` · `u64 flow_id` · `u32 name_id` · `u64 t` |
| 7 | FiberSlice | `u32 fiber_track` · `u64 t_begin` · `u64 t_end` — recorded on an OS-thread track: this thread executed `fiber_track` during the interval |

Name resolution for Zone/Instant/Counter/Frame: `name_id != 0` ? `name_id` :
`SourceLocDef(loc_id).name_str`.

`depth` is the nesting depth on the record's track at the time the zone began
(0 = outermost). Zones with equal depth on one track never overlap, which lets
consumers store them in per-depth arrays sorted by time.

### 5.1 Flags

| bit | name | meaning |
|-----|------|---------|
| 0x0001 | HAS_ARGS | an args block follows the fixed body |
| 0x0002 | TRUNCATED | name/args/text were truncated by the producer |

### 5.2 Args block (Chrome-tracing-style key/value arguments)

```
u8 count
repeat count times:
    u32 key_str        // StringDef id of the key
    u8  type
    value
```

| type | value encoding | JSON mapping |
|------|----------------|--------------|
| 1 | `i64` | number |
| 2 | `u64` | number |
| 3 | `f64` | number |
| 4 | `u8` (0/1) | bool |
| 5 | `str` (inline) | string |
| 6 | `u32` string id | string |

Keys and names are interned (StringDef); string **values** are inline because
they tend to be unique. Producers should avoid unbounded-cardinality *names* —
put varying data into args instead.

### 5.3 Flow semantics (program flow)

A Flow record is a point in time on a track. Consumers bind it to the innermost
Zone on the same track that encloses `t` (if none, it is drawn as a point).
Records sharing `flow_id` are connected in time order: `begin → step* → end`.
`flow_id` is a process-independent u64 chosen by the application (the C++
library offers `svkt::new_flow_id()` which mixes `instance_id` and a counter, so
ids from different processes don't collide). Passing a flow id inside your own
IPC messages links work across processes.

Mapped to Chrome JSON as `"ph":"s"/"t"/"f"` with `"bp":"e"` (enclosing slice).

### 5.4 Fibers / coroutines

A fiber track (`TrackDef.track_kind = 1`) is a virtual execution context (C++20
coroutine, asyncio task, green thread). Zones recorded inside a fiber carry the
fiber's `track_id` and depth even if they start on one OS thread and end on
another. The OS-thread track records `FiberSlice` entries for the intervals in
which it ran each fiber.

## 6. Consumer → producer messages

| type | name | payload |
|------|------|---------|
| 0x81 | Ping | `u64 token` · `u64 consumer_ns` (consumer realtime) — producer answers with Pong |
| 0x82 | SaveRequest | `u32 request_id` · `u8 format` (0 = native .svkt, 1 = Chrome JSON) · `str file_name` — producer saves a snapshot of all retained tiers into its configured save directory (only the base name is used; path components are stripped). Answered with Response. Producers may refuse (config). |
| 0x83 | SetMinLevel | `u8 level` — producer stops recording events below this level |
| 0x84 | Bye | consumer is disconnecting |

## 7. Discovery (UDP)

Producers (if enabled) send an announcement datagram every second to UDP port
**47473** — to the IPv4 broadcast address and to 127.0.0.1:

```
"SVKTANN1" (8 bytes) · u16 protocol_version · u16 tcp_port · u32 pid ·
u64 instance_id · u8 busy (1 = a consumer is connected) · str process_name ·
str host_name
```

Consumers bind 0.0.0.0:47473 with address reuse enabled so several viewers can
listen at once.

## 8. File format (`.svkt`)

```
"SVKTFILE" (8 bytes) · u16 version = 1 · u16 reserved · u32 reserved
repeat until EOF:
    u32 stream_id
    <one message exactly as on the wire: u32 size · u8 type · payload>
```

* A file contains one or more **streams**; each stream is one producer process
  (its own Hello, ids, clock). A snapshot saved by an application has a single
  stream (id 0). A viewer session with several connected processes is saved as
  several streams. Consumers must handle a truncated last record.
* Additional record type usable only in files:

| type | name | payload |
|------|------|---------|
| 0x20 | TimeOffset | `i64 offset_ns` — user/estimated correction added to this stream's mapped time |

## 9. Versioning rules

* New message types / record kinds / arg types may be added in minor revisions
  without bumping `version`; consumers skip what they don't know.
* Appending fields to the end of a message/record body is allowed; consumers
  ignore unknown trailing bytes.
* Changing or removing existing fields requires a new `version`.

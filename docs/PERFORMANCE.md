# SVKT performance on different machines

What a recording call costs, how many events per second threads can record, and how long single
events take, measured with `svkt_bench` on several CPUs; below that the slow path of a recording
thread ([Chunk switch](#chunk-switch)), live streaming, the Python client, and the viewer and
reader ([Viewer and reader](#viewer-and-reader)). What an application thread can rely on:
[USER_GUIDE.md](USER_GUIDE.md#recording-contract).

Every row of the tables below comes from a result file in [`bench/results`](../bench/results),
written by the benchmark together with a description of the machine. The tables are generated:

```
python bench/bench_report.py report "bench/results/*.json" --into docs/PERFORMANCE.md
```

How to add a machine: [CONTRIBUTING](../CONTRIBUTING.md#benchmark-results-of-a-machine).

## How it was measured

* `svkt_bench --quick`, five runs per machine (2026-11-29). Cost per operation and percentiles
  are the median of the runs; maxima and counts cover all runs.
* `ryzen-linux`: a desktop PC with a Ryzen 9 9950X (Zen 5) and Linux on the hardware, the only
  row without a hypervisor. Built there with GCC 15.3, so this row differs from the other Linux
  rows by the compiler too.
* `home-*`: a desktop PC with a Ryzen 5 3600 (Zen 2) that was in use while it was measured (no
  build and no other container running). Windows (MSVC 19.52) runs on the hardware but with
  Hyper-V on; the Linux row is Docker inside the WSL2 virtual machine of the same PC.
* `gcp-*`: Google Cloud virtual machines (KVM), 8 virtual CPUs = 4 cores with 2 threads each,
  as GKE Autopilot pods that each had a node to themselves (Performance class) and no CPU limit.
  `gcp-c2`, `gcp-c3` and `gcp-c3d` were measured twice, on two nodes an hour apart (ten runs).
* The `gcp-*` rows and `home-docker-gcc13` ran the same binary (g++ 13.3, `-O3`, no `-march`),
  so the differences between them are the CPU and the virtual machine, not the compiler.

## What the numbers say

* **A static zone costs 14 to 43 ns, depending on the CPU.** AMD: 14 ns on the Zen 5 desktop,
  19 ns on a Zen 5 server, 21 - 23 ns on Zen 2, Zen 3 and Zen 4. Intel Xeon: 29 ns on Cascade
  Lake, 32 ns on Emerald Rapids, 43 ns on Sapphire Rapids. A zone reads the timestamp counter
  twice, and that read alone takes 7 to 16 ns on these CPUs. The runs of one machine differ by
  0.2 to 3 ns (last column of the cost table), so differences between CPU families are real and
  a few ns within one family are not.
* **A string argument or a runtime name costs 1 - 2 ns on top on Zen 5 and 5 - 15 ns on the older
  AMD CPUs, but 16 ns on Cascade Lake, 28 ns on Emerald Rapids and 38 ns on Sapphire Rapids**
  (60 and 82 ns per zone on the last two). Why the Intel CPUs are so much slower there has not
  been investigated.
* **A zone filtered out by its level costs 1 to 2.5 ns everywhere.**
* **The clock's resolution differs by vendor**: on every AMD CPU measured (Zen 2 to Zen 5, desktop
  and server, with and without a hypervisor) the timestamp counter advances in steps of 10 ns, on
  the Intel CPUs by a tick or two (under 1 ns). A duration in a trace recorded on an AMD CPU is
  a multiple of 10 ns, and so are the latency percentiles below.
* **Throughput** is 23 to 69 million zones per second per thread and grows in proportion up to
  the number of cores. The second thread of a core adds less (the step from 4 to 8 threads on
  the cloud machines, from 16 to 32 on the Zen 5 desktop, where the total falls). Up to about
  360 million zones per second in total next to no event is dropped (at most 3000 of several
  hundred million, with 8 threads); the Zen 5 desktop reaches 500 to 590 million per second with
  8 and 16 threads and then outruns the default pool of 88 MiB: 0.07 % of the events are dropped
  (and counted) at 16 threads and 5 % at 32. That is 19 GB of trace data per second: the whole
  pool is rewritten every 5 ms and a thread fills a chunk every 27 µs, far more than the service
  thread can recycle, so with 16 threads every chunk switch recycles a chunk itself under the
  one pool lock (580 thousand times per second). A thread that does not get the lock within
  50 µs drops the event rather than wait. With 32 threads there is no hardware thread left for
  the one that holds the lock when the scheduler takes it off the CPU (one switch took 5 ms).
* **Latency of single events**: the median is the cost above plus one timestamp read; p99.99 is
  0.2 to 2.8 µs with the pool full and background demotion running, and 0.8 to 4.3 µs while a
  `save()` loop runs as well. Of the 480 million measured zones one took longer than 1 ms:
  2.6 ms, in the Sapphire Rapids virtual machine with the save loop.
* **The tail has two sources.** The library's own slow path is a chunk switch that finds no free
  chunk and recycles one itself. Of 468 thousand chunk switches one took longer than 100 µs
  (102 µs, in the Cascade Lake virtual machine with the save loop) and all others at most 74 µs;
  on the quiet machines the slowest zone of a run usually is exactly that switch (40 µs against
  a slowest switch of 40.1 µs on the Linux PC, for example). Nearly everything above 100 µs is
  the operating system or the hypervisor preempting the thread: the 2.6 ms zone was measured
  where the slowest chunk switch took 11 µs. How often that happens depends on the machine and
  on the day: at most two in 20 million on the Linux PC and on most cloud nodes; 16 to 51 on the
  PC that runs Windows with Hyper-V, whose noise floor shows such gaps with no zone recorded at
  all; and of the two nodes measured for Cascade Lake and for Sapphire Rapids, one had no event
  above 100 µs with the save loop and the other 24 and 92.

* **Measure on your own hardware** before relying on a number
  ([CONTRIBUTING](../CONTRIBUTING.md#benchmark-results-of-a-machine)): a zone reads the timestamp
  counter twice, so its cost depends first on what that read costs on the CPU.

## Chunk switch

Once per ~1000 small events a recording thread switches chunks; after its attach to the pool
(once per thread, [USER_GUIDE.md](USER_GUIDE.md#recording-contract)) that is its only slow path.
It takes no lock in the common case (lock-free free stack and closed list, no syscall).
Only when the free stack is empty does a thread recycle a chunk itself: it spins at most
50 µs for the pool lock (never parks, sleeps or yields) and copies at most 64 KiB; if it
cannot get the lock in time the event is dropped and counted (`events_dropped_no_chunk`)
and the thread backs off for 0.2–2 ms, during which it only takes free chunks lock-free.
Nothing in the library ever wakes another thread on this path. `svkt_switch_latency`
measures it while a bulk lock holder is descheduled for milliseconds under CPU contention
(`--hold-ms`, `--hogs`, `--cpus 4`); it and `svkt_bench` print the slow-path counters:
self-recycles, lock timeouts, backoff drops, coverage ranges applied without the lock,
records lost mid-demotion, the longest closed-list drain and the service thread's current
free-chunk headroom. How long the switches took on each machine: the last two columns of the
latency tables below.

## Live streaming and Python

Live streaming keeps up with about 7.6–10 M events/s (≈ 190–290 MB/s) over loopback; above
that, losses are reported as `Dropped` and the application is unaffected. Python: ≈ 3 µs per
zone (pure Python).

## Viewer and reader

`svkt gen --zones 10000000 --streams 3`: 3 processes × 8 threads + fibers, 10.2 M events,
317 MiB; measured on the Ryzen 5 3600 desktop PC (`home-*`) only, with MSVC 19.38 and WSL2 Ubuntu
22.04 / g++ 11.4, `svkt info --bench` and `svkt_viewer --selftest`:

| | Windows | Linux (Xvfb, llvmpipe software GL) |
|---|---|---|
| generate the file | 1.9 s | 1.6 s |
| load into the model (`svkt info`) | 1.09 s, 9.4 M events/s, 357 MiB (37 B/zone) | 1.18 s, 8.6 M events/s, 356 MiB |
| LOD query, all 468 rows, 1920 px: full range / 1/10 / 1/100 / 1/1000 | 13.5 / 7.5 / 1.7 / 0.29 ms | 13.5 / 7.3 / 1.4 / 0.27 ms |
| open in the viewer (time-sliced ingest) | 1.33 s, frames p50 8.3 / p95 15.2 / max 22 ms | 1.80 s, p50 10.7 / p95 16.4 / max 50 ms |
| `--selftest --zones 1e7`: 600-frame zoom/pan sweep | p50 1.2 ms, p95 5.1 ms (≈ 540 fps) | p50 3.7 ms, p95 6.9 ms (≈ 240 fps) |
| range statistics over 10 M zones / over 1 % | 160 / 2.0 ms | 119 / 2.2 ms |

## Against the design targets

The targets (DESIGN 6) are a static zone ≤ 25 ns and a zone with a runtime name and 2 args
≤ 60 ns. Both are met on the five AMD CPUs measured (the recording hot path is force-inlined,
which removed the ≈ 10 ns of call overhead MSVC used to add). On the three Intel Xeons measured
the first is missed: 29 ns on Cascade Lake, 32 ns on Emerald Rapids and 43 ns on Sapphire
Rapids, where the timestamp read alone takes 16 ns; the second is missed on the two newer ones
(62 and 82 ns). The viewer stays well above 60 fps with 10 M zones in 3 processes.

## What is missing

* An Intel desktop CPU (Core with performance and efficiency cores), and any Intel CPU without a
  hypervisor: the Intel rows are cloud Xeons.
* Windows on a second machine, and Windows without Hyper-V.
* The same machine with each compiler: the Zen 5 desktop is the only GCC 15 row, so how much of
  its lead over the Zen 5 server is the compiler is not known.
* CPUs other than x86-64 are not supported yet (the timestamp would come from the OS clock).

<!-- tables: generated by `bench/bench_report.py report "bench/results/*.json" --into docs/PERFORMANCE.md`, do not edit below this line -->

### Machines

| machine | CPU | cores / threads | OS | compiler | hypervisor | clock | runs | date | note |
|---|---|---|---|---|---|---|---|---|---|
| gcp-c2 | Intel Xeon @ 3.10GHz | 4 / 8 | Ubuntu 24.04.5 LTS (Linux 6.12.105+) | GCC 13.3.0 | KVM | TSC 3.10 GHz, steps of 0.32 ns | 10 | 2026-11-29 | GCP c2-standard-8 (Cascade Lake), two nodes of their own, five runs each |
| gcp-c2d | AMD EPYC 7B13 | 4 / 8 | Ubuntu 24.04.5 LTS (Linux 6.12.105+) | GCC 13.3.0 | KVM | TSC 3.05 GHz, steps of 10 ns | 5 | 2026-11-29 | GCP c2d-highcpu-8 (Zen 3), own node |
| gcp-c3 | Intel Xeon Platinum 8481C @ 2.70GHz | 4 / 8 | Ubuntu 24.04.5 LTS (Linux 6.12.105+) | GCC 13.3.0 | KVM | TSC 2.70 GHz, steps of 0.37 ns | 10 | 2026-11-29 | GCP c3-highcpu-8 (Sapphire Rapids), two nodes of their own, five runs each |
| gcp-c3d | AMD EPYC 9B14 | 4 / 8 | Ubuntu 24.04.5 LTS (Linux 6.12.105+) | GCC 13.3.0 | KVM | TSC 2.60 GHz, steps of 10 ns | 10 | 2026-11-29 | GCP c3d-highcpu-8 (Zen 4), two nodes of their own, five runs each |
| gcp-c4 | INTEL XEON PLATINUM 8581C @ 2.30GHz | 4 / 8 | Ubuntu 24.04.5 LTS (Linux 6.12.105+) | GCC 13.3.0 | KVM | TSC 2.30 GHz, steps of 0.43 ns | 5 | 2026-11-29 | GCP c4-highcpu-8 (Emerald Rapids), own node |
| gcp-c4d | AMD EPYC 9B45 | 4 / 8 | Ubuntu 24.04.5 LTS (Linux 6.12.105+) | GCC 13.3.0 | KVM | TSC 2.70 GHz, steps of 10 ns | 5 | 2026-11-29 | GCP c4d-highcpu-8 (Zen 5), own node |
| home-docker-gcc13 | AMD Ryzen 5 3600 6-Core Processor | 6 / 12 | Ubuntu 24.04.5 LTS (Linux 6.18.58.1-microsoft-standard-WSL2) | GCC 13.3.0 | Hyper-V | TSC 3.60 GHz, steps of 10 ns | 5 | 2026-11-29 | the same PC, Docker in the WSL2 VM |
| home-windows | AMD Ryzen 5 3600 6-Core Processor | 6 / 12 | Windows 11 (10.0.26200) | MSVC 19.52.37029 | Hyper-V | TSC 3.60 GHz, steps of 10 ns | 5 | 2026-11-29 | desktop PC, Windows on the hardware (Hyper-V on for WSL2) |
| ryzen-linux | AMD Ryzen 9 9950X 16-Core Processor | 16 / 32 | openSUSE Leap 16.0 (Linux 6.12.0-160000.41-default) | GCC 15.3.0 | no | TSC 4.29 GHz, steps of 10 ns | 5 | 2026-11-29 | Fast AMD Ryzen PC, Linux on the hardware |

"hypervisor" is what the CPU reports: "no" is bare metal; Windows with Hyper-V features on (WSL2, VBS) reports Hyper-V for the host system too. "cores / threads" in a virtual machine are what the hypervisor shows.

### Cost per operation

Single thread, ns per operation, median of each machine's runs. A zone reads the timestamp twice (begin and end), so its cost follows the cost of a timestamp on that CPU; the two do not simply add up, because a CPU can overlap the read with the recording work.

| machine | timestamp | zone | zone + 2 args | zone + string arg | runtime name + 2 args | `ZONE_NAMED` + 2 args | instant | plot | filtered out | zone, range of runs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| gcp-c2 | 8.0 | 29.1 | 34.8 | 44.9 | 45.5 | 43.1 | 18.4 | 19.1 | 2.1 | 28.6 - 31.1 |
| gcp-c2d | 10.6 | 23.0 | 25.0 | 31.8 | 32.9 | 29.6 | 12.0 | 12.1 | 2.3 | 22.9 - 26.0 |
| gcp-c3 | 16.1 | 43.1 | 49.0 | 81.2 | 82.0 | 53.8 | 22.9 | 23.3 | 1.9 | 42.7 - 45.4 |
| gcp-c3d | 10.3 | 21.1 | 22.1 | 26.9 | 28.1 | 26.5 | 11.0 | 10.8 | 2.4 | 20.9 - 22.0 |
| gcp-c4 | 11.9 | 32.3 | 37.2 | 60.1 | 61.7 | 45.7 | 17.3 | 17.8 | 1.2 | 31.5 - 32.9 |
| gcp-c4d | 9.3 | 18.8 | 19.4 | 19.3 | 19.8 | 19.4 | 9.4 | 9.6 | 1.2 | 18.7 - 19.1 |
| home-docker-gcc13 | 9.5 | 21.3 | 26.0 | 33.8 | 35.9 | 30.3 | 11.8 | 12.8 | 2.3 | 21.0 - 21.4 |
| home-windows | 9.4 | 23.3 | 28.0 | 30.7 | 36.6 | 37.0 | 14.4 | 15.2 | 2.3 | 22.3 - 24.5 |
| ryzen-linux | 7.0 | 14.3 | 15.0 | 15.6 | 16.1 | 16.1 | 7.3 | 7.3 | 0.8 | 14.2 - 14.4 |

### Throughput

Static zones, all threads doing nothing but recording, million zones per second in total (median of the runs). In brackets the events that were dropped and counted at that thread count, over all runs: a thread that needs a new chunk, finds none free and cannot get the pool lock within 50 µs drops the event instead of waiting.

| machine | 1 thr | 2 thr | 4 thr | 8 thr | 16 thr | 32 thr |
|---|---:|---:|---:|---:|---:|---:|
| gcp-c2 | 34 | 69 | 136 | 161 |  |  |
| gcp-c2d | 43 | 87 | 165 | 201 (2989 dropped) |  |  |
| gcp-c3 | 23 | 46 | 91 | 134 (828 dropped) |  |  |
| gcp-c3d | 47 | 93 | 183 | 226 |  |  |
| gcp-c4 | 30 | 54 | 111 | 194 |  |  |
| gcp-c4d | 53 | 106 | 211 | 361 (2341 dropped) |  |  |
| home-docker-gcc13 | 46 | 89 | 157 | 249 (2205 dropped) |  |  |
| home-windows | 42 | 77 | 145 | 230 (1 dropped) |  |  |
| ryzen-linux | 69 | 136 | 269 | 502 (178 dropped) | 588 (0.073 % dropped) | 494 (4.7 % dropped) |

### Latency of single events

4 writer threads, 1000000 events each per run. Percentiles: median of the runs; max and the counts: over all runs. Each sample includes one timestamp read and is a multiple of the clock's step (Machines table). The tail has two sources: the library's slow path, a chunk switch (about once per 1000 events) that finds no free chunk and recycles one itself, shown in the last two columns; and the operating system or hypervisor preempting the thread, which the noise floor of the same machine shows without any zone.

**Noise floor: the same loop with nothing between its two timestamp reads**

| machine | p50 ns | p99 ns | p99.9 ns | p99.99 ns | max µs | > 100 µs | > 1 ms | events |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| gcp-c2 | 11 | 12 | 12 | 96 | 87 | 0 | 0 | 40 M |
| gcp-c2d | 10 | 20 | 20 | 20 | 36 | 0 | 0 | 20 M |
| gcp-c3 | 19 | 22 | 25 | 111 | 84 | 0 | 0 | 40 M |
| gcp-c3d | 10 | 20 | 20 | 75 | 67 | 0 | 0 | 40 M |
| gcp-c4 | 13 | 15 | 17 | 53 | 25 | 0 | 0 | 20 M |
| gcp-c4d | 10 | 10 | 10 | 10 | 28 | 0 | 0 | 20 M |
| home-docker-gcc13 | 10 | 10 | 20 | 80 | 171 | 2 | 0 | 20 M |
| home-windows | 9 | 9 | 19 | 19 | 112 | 1 | 0 | 20 M |
| ryzen-linux | 9 | 10 | 10 | 350 | 11 | 0 | 0 | 20 M |

**Static zone, pool full, background demotion running**

| machine | p50 ns | p99 ns | p99.9 ns | p99.99 ns | max µs | > 100 µs | > 1 ms | events | slowest chunk switch µs | chunk switches > 100 µs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| gcp-c2 | 33 | 69 | 338 | 946 | 94 | 0 | 0 | 40 M | 69 | 0 |
| gcp-c2d | 30 | 40 | 120 | 560 | 60 | 0 | 0 | 20 M | 38 | 0 |
| gcp-c3 | 61 | 80 | 335 | 2770 | 101 | 1 | 0 | 40 M | 46 | 0 |
| gcp-c3d | 30 | 40 | 129 | 460 | 114 | 1 | 0 | 40 M | 36 | 0 |
| gcp-c4 | 44 | 59 | 286 | 726 | 46 | 0 | 0 | 20 M | 35 | 0 |
| gcp-c4d | 30 | 30 | 80 | 210 | 29 | 0 | 0 | 20 M | 29 | 0 |
| home-docker-gcc13 | 30 | 50 | 230 | 570 | 324 | 16 | 0 | 20 M | 59 | 0 |
| home-windows | 29 | 59 | 199 | 499 | 373 | 16 | 0 | 20 M | 43 | 0 |
| ryzen-linux | 20 | 30 | 260 | 771 | 40 | 0 | 0 | 20 M | 40 | 0 |

**Static zone, demotion and a concurrent `save()` loop**

| machine | p50 ns | p99 ns | p99.9 ns | p99.99 ns | max µs | > 100 µs | > 1 ms | events | slowest chunk switch µs | chunk switches > 100 µs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| gcp-c2 | 34 | 100 | 408 | 3088 | 108 | 24 | 0 | 40 M | 102 | 1 |
| gcp-c2d | 30 | 50 | 230 | 4149 | 136 | 2 | 0 | 20 M | 13 | 0 |
| gcp-c3 | 61 | 90 | 1945 | 3390 | 2608 | 92 | 1 | 40 M | 11 | 0 |
| gcp-c3d | 30 | 50 | 264 | 4330 | 93 | 0 | 0 | 40 M | 73 | 0 |
| gcp-c4 | 45 | 79 | 335 | 1582 | 47 | 0 | 0 | 20 M | 7 | 0 |
| gcp-c4d | 30 | 40 | 730 | 791 | 39 | 0 | 0 | 20 M | 7 | 0 |
| home-docker-gcc13 | 30 | 70 | 330 | 2160 | 906 | 51 | 0 | 20 M | 44 | 0 |
| home-windows | 39 | 79 | 239 | 1449 | 246 | 17 | 0 | 20 M | 74 | 0 |
| ryzen-linux | 20 | 39 | 531 | 1152 | 134 | 1 | 0 | 20 M | 9 | 0 |


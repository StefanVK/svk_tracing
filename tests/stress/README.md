# Stress, sanitizer and throughput harnesses

Opt-in (default OFF), not part of the default build or CI. Built against the internal
headers (`src/client`), so they follow the implementation closely and may need updating
when internals change.

| target | what |
|---|---|
| `svkt_stress` | adversarial stress of the lock-free chunk handoff, R1/R2 lock policy, unlocked discard bookkeeping and fiber-metadata retention. Pure + mixed writers, thread churn, fibers hopping between threads, a "descheduled" lock holder, service pause toggling, snapshot checker, saver, reconnecting stream consumer. Checks: no silent holes (missing qualifying records are accounted as drops), coverage ranges disjoint and tier-ordered, per-thread seq order, decodable files/streams without duplicates, pool accounting at checkpoints (every chunk in exactly one place). Options `--seconds=N` etc, see the header of `stress.cpp`. |
| `svkt_hp5` | pinned best-of-N hot-path microbench (static zone, named + 2 args, instant, filtered, in-fiber): `hp5 [rounds] [n] [cpu]` |
| `svkt_tp5` | throughput with slow-path counters: `tp5 reps seconds threads...` (prints drop rate, self-recycles, lost_demote) |
| `svkt_drain_cost` | cost of the closed-list drain |
| `svkt_fm_cost` | per-fiber create/destroy costs, incl. cold ring, nearly-full and full table |

For the lock-latency scenario (a holder descheduled while holding the pool lock, hogs,
`--oncpu`) use the in-tree `svkt_switch_latency` (bench/), which supersedes the round-4
`lat.cpp` + `mkvariants.py` (those patched copies of old commits and are gone).

## Build

    cmake -S . -B build/stress -DSVKT_BUILD_STRESS=ON -DSVKT_ONLY="src/client;tests/stress"   # + -G ... as usual
    cmake --build build/stress --config Release -j 8

(Windows: `-G "Visual Studio 18 2026" -A x64`; WSL: `-G Ninja`, build in `~/`, not `/mnt/d`.)
Standalone: `cmake -S tests/stress -B build/stress`.

## Sanitizers (WSL Ubuntu 22.04)

* TSan: **both** `-DCMAKE_CXX_COMPILER=g++-12 -DCMAKE_C_COMPILER=gcc-12` (a gcc-11 C
  compiler pulls the gcc-11 libtsan and gives false positives), `-DCMAKE_BUILD_TYPE=RelWithDebInfo
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g" -DCMAKE_C_FLAGS="-fsanitize=thread -g"`,
  `TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1 history_size=4 report_signal_unsafe=0"`.
  Expect 12 `-Wtsan` compile notes (the existing `atomic_thread_fence` seqlock pattern).
* ASan+UBSan: `-fsanitize=address,undefined -fno-sanitize-recover=undefined
  -fno-omit-frame-pointer`; never set `fast_unwind_on_malloc=0`;
  `ASAN_OPTIONS=detect_leaks=1`; `LIBGL_ALWAYS_SOFTWARE=1` when the viewer runs.
* Timing gates in the unit tests are disabled under sanitizers.

Run, constrained CPUs (4 CPUs make the lock holder matter):

    taskset -c 0-3 build/stress/bin/svkt_stress --seconds=300
    taskset -c 4-11 build/stress/bin/svkt_tp5 24 3 8        # 24 reps, 3 s, 8 threads
    taskset -c 10 build/stress/bin/svkt_hp5 50 2000000 10    # pinned hot path

Output is a long log; failures print lines starting with `FAIL`, the exit code is non-zero.
Count `WARNING: ThreadSanitizer`, `ERROR: AddressSanitizer`, `runtime error`
and `ERROR: LeakSanitizer` in the log.

## Baselines

2026-11-24, Windows, MSVC 19.52, idle machine, after the CONC-2 fix (3 runs each unless
stated; the round-5 lines below were measured with the CONC-2 bias):

* `svkt_hp5 50 2000000 10` (the harness pins only its writer to CPU 10; do not pin the whole
  process, or the service shares the writer's CPU: ~935 K self-recycles per run): static zone
  22.1-22.3 ns, named + 2 args 33.6-34.3, runtime-named + 2 args 32.8-33.8, instant 12.9-13.0,
  plot 14.2-14.4, filtered 2.24, in fiber 23.3-23.4; over 880 M events self-recycles 0,
  dropped 0.
* `svkt_tp5 24 3 8` (process affinity CPUs 4-11): 194-197 Mz/s; drop rate 0 in 4 of 6 runs,
  mean 0.00002% / 0.00008% (max rep 0.0003%) in the other 2; lost_demote 0 in 144 reps;
  self-recycles bimodal: 0-99 per 24 reps in 4 runs, 23.6 K and 36.8 K in 2 runs (no
  difference in setup or measured load found; STATUS item 3).
* `svkt_drain_cost`: hold median 0.3-2.4 us for K = 16..700, max 5.1 us.
* `svkt_fm_cost 2000000 7 10` (medians): fiber create+destroy 39.4 ns, +1 fiber zone 94-97,
  FiberScope + zone 124, TracedPromise 264-266 (without the creation flow 227, named by
  `svkt_set_site()` 281-283), cold ring with zone 140-141, nearly full table 1.71 us, full table
  23-25 ns.

## Baselines (round 5)

* TSan, g++-12/gcc-12: client tests 0 warnings in every run; 300 s stress of the free stack
  and closed list, ~1.03e9 pop/push operations with concurrent writer, drains and
  service passes: 0 warnings. Two 16-minute `svkt_stress` runs (TSan and ASan, 12 writers + 3
  mixed + 4 fiber workers, 100-chunk pool): 0 TSan warnings, 0 ASan / UBSan reports in the
  library (one LSan report in the harness' `pure_writer`); the silent-hole check failed in both
  (TSan 1 hole, ASan ~13.6k: STATUS item 10, before the round-6 snapshot fixes).
* 2026-11-23 on ab0c5c3 (WSL, TSan g++-12): full ctest 0 warnings; `svkt_stress --seconds=300`
  on 4 CPUs `fails=0`, holes 0, 0 warnings.
* Hot path, pinned, static zone: MSVC 21.2-21.9 ns, g++-11 and g++-12 20.8-21.3 ns;
  named + 2 args MSVC 42-43 ns, g++-12 34-35 ns, g++-11 34 ns (needs `-fno-tree-slp-vectorize`,
  applied automatically); instant 12.3-12.5 ns MSVC; level-filtered 2.2 ns.
* `tp5` 8 writers, 24 runs, accounted drop rate: WSL g++-12 mean 0.0005% (max 0.002%),
  244 Mz/s; Windows MSVC mean 0.009% (max 0.056%); lost_demote 0.
* `hp5` sustained single writer: self-recycles 0 (was 1500-2650 before the lateness-aware
  service period).
* `fm_cost` (per fiber): create+destroy without records 39 ns; +1 fiber zone ~95-110 ns
  (includes the FiberEnd record); TracedPromise ~200-230 ns; full table 23 ns; nearly full
  ~1.1-1.6 us.
  2026-11-21 (Windows, MSVC 19.52, pinned, idle, 3 runs of 7 x 2e6): the TracedPromise
  coroutines are no longer inlined into the loop, because MSVC elided the frame allocation of
  some variants only (about 50 ns), so these numbers include the frame allocation and are not
  comparable with the line above: without the creation flow 291-300 ns (the code as it was
  before: 225-231 ns with the allocation elided), with the creation flow (default) 343-351 ns
  (+50-55 ns: one flow id, two Flow records), also named by `svkt_set_site()` 370-383 ns
  (+25-30 ns: site lookup 6 ns, fiber rename 17 ns). An await flow costs about as much as a
  creation flow plus one record (not measured separately).
* `svkt_switch_latency` (in-tree): 4 writers, holder takes the pool lock 50 ms every 200 ms:
  HEAD (round 4) max event 63.7 ms, 74 events > 1 ms; round 5 max 0.7-5 ms, <= 2 events
  > 1 ms, on-CPU time of the worst event 11 us (the rest is OS preemption), at the price of
  ~16% accounted drops while the holder holds the lock and the free stack is empty.
  Not reproducible on this machine any more: on 2026-11-24 the round-5 commit (487615b) and
  HEAD, interleaved 4 runs each on Windows, both gave max 37-59 ms and 317-351 events > 1 ms per
  20 s (drops 14.4-14.9%); with `--oncpu` the worst on-CPU time of any event > 1 ms was 56-59 us
  in every run of both, so the outliers are preemption by the hogs (OS / machine state), not the
  library. Compare a change with an interleaved A/B on the same day, not with these numbers.

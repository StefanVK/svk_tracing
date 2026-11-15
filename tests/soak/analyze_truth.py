"""Fiber-track metadata of .svkt saves / connect histories, cross-checked against fm_soak's ground truth.

usage: python -I analyze_truth.py <prefix>   (reads <prefix>.truth, <prefix>.saves and every file listed there)

Per file: every fiber track referenced (Events on a fiber track, FiberSlice.fiber, OpenZone sets) is checked:
  * named: a TrackDef with a non-fallback name;
  * correct: the name is one the fiber really had (creation name or a rename), the parent is the creating
    context's track, t_create is within the creation bracket; a mismatch is a misattribution (must be 0);
  * TrackEnd: fibers destroyed well before the save started must be ended; fibers alive after the save
    finished must not be ended ("alive_but_ended", must be 0);
  * anonymous_and_not_ended (consumers would keep them alive forever) and trackdef_after_first_ref (must be 0).
Files *_l*.svkt (history + 1 s of live stream) are checked for names / misattribution only.
"""
import re
import struct
import sys

FIBER_BIT = 1 << 62
FALLBACK = re.compile(r"^fiber \d+$")


def load_truth(path):
    names, parent, tc, tdead = {}, {}, {}, {}
    for line in open(path, encoding="utf-8", errors="replace"):
        parts = line.rstrip("\n").split(" ", 5)
        if len(parts) < 5:
            continue
        k, track, par, t0, t1 = parts[0], int(parts[1]), int(parts[2]), int(parts[3]), int(parts[4])
        name = parts[5] if len(parts) > 5 else ""
        if k == "C":
            names.setdefault(track, set()).add(name)
            parent[track] = par
            tc[track] = (t0, t1)
        elif k == "R":
            names.setdefault(track, set()).add(name)
        elif k == "D":
            tdead[track] = t0
    return names, parent, tc, tdead


def scan(path):
    data = open(path, "rb").read()
    assert data[:8] == b"SVKTFILE", path
    off = 16
    defs, def_index, first_ref, ends = {}, {}, {}, {}
    ns_per_tick = 1.0
    n_msg = 0
    while off + 8 <= len(data):
        _sid, size = struct.unpack_from("<II", data, off)
        if off + 8 + size > len(data):
            break
        mtype = data[off + 8]
        p = off + 9
        end = off + 8 + size
        if mtype == 0x01:
            # u16 version, u32 minor, u64 caps, u32 pid, u64 instance, f64 ns_per_tick
            (ns_per_tick,) = struct.unpack_from("<d", data, p + 2 + 4 + 8 + 4 + 8)
        elif mtype == 0x05:
            track, kind, _tid, par, tcr = struct.unpack_from("<QBQQQ", data, p)
            q = p + 33
            (n,) = struct.unpack_from("<H", data, q)
            name = data[q + 2:q + 2 + n].decode("utf-8", "replace")
            if kind == 1:
                defs[track] = (name, par, tcr)  # a re-sent TrackDef replaces the previous one
                def_index.setdefault(track, n_msg)
        elif mtype == 0x0A:
            track, t = struct.unpack_from("<QQ", data, p)
            if track & FIBER_BIT:
                ends[track] = t
        elif mtype == 0x06:
            (track,) = struct.unpack_from("<Q", data, p)
            q = p + 8
            if track & FIBER_BIT:
                first_ref.setdefault(track, n_msg)
            while q + 3 <= end:
                kind, bs = struct.unpack_from("<BH", data, q)
                if kind == 7:
                    (fib,) = struct.unpack_from("<Q", data, q + 3)
                    first_ref.setdefault(fib, n_msg)
                q = q + 3 + bs
        n_msg += 1
        off = end
    return defs, def_index, first_ref, ends, ns_per_tick


def main():
    prefix = sys.argv[1]
    names, parent, tc, tdead = load_truth(prefix + ".truth")
    files = [l.split() for l in open(prefix + ".saves", encoding="utf-8") if l.strip()]
    tot = {"refs": 0, "named": 0, "mismatch": 0, "anon_alive": 0, "late_def": 0, "missing_end": 0,
           "alive_but_ended": 0, "should_end": 0, "in_truth": 0}
    worst = 100.0
    for path, a, b in files:
        a, b = int(a), int(b)
        for variant in ([path] + ([path.replace("_h", "_l")] if "_h" in path else [])):
            try:
                defs, def_index, first_ref, ends, npt = scan(variant)
            except FileNotFoundError:
                continue
            live = "_l" in variant
            margin = int(50e6 / npt)  # 50 ms in ticks
            refs = set(first_ref)
            named = {t for t in refs if t in defs and not FALLBACK.match(defs[t][0])}
            mism, examples = 0, []
            for t in refs:
                if t not in defs or t not in names:
                    continue
                n, par, tcr = defs[t]
                bad = []
                if not FALLBACK.match(n) and n not in names[t]:
                    bad.append("name %r not in %r" % (n, sorted(names[t])[:3]))
                if not FALLBACK.match(n) and par != parent[t]:
                    bad.append("parent %x != %x" % (par, parent[t]))
                lo, hi = tc[t]
                if not FALLBACK.match(n) and (tcr > hi or (lo and tcr < lo)):
                    bad.append("t_create %d not in [%d, %d]" % (tcr, lo, hi))
                if bad:
                    mism += 1
                    if len(examples) < 3:
                        examples.append("%x: %s" % (t, "; ".join(bad)))
            anon_alive = {t for t in refs if t not in named and t not in ends}
            late = {t for t in refs if t in def_index and def_index[t] > first_ref[t]}
            should_end = {t for t in refs if t in tdead and tdead[t] < a - margin}
            missing_end = {t for t in should_end if t not in ends}
            alive_after = {t for t in refs if t in names and (t not in tdead or tdead[t] > b + margin)}
            alive_but_ended = {t for t in alive_after if t in ends} if not live else set()
            pct = 100.0 * len(named) / max(1, len(refs))
            in_truth = len([t for t in refs if t in names])
            print("%-40s refs %6d (truth %6d) named %6.2f%% mismatched %d anon_not_ended %d late_def %d "
                  "ended_missing %d/%d alive_but_ended %d"
                  % (variant.split("/")[-1].split("\\")[-1], len(refs), in_truth, pct, mism, len(anon_alive), len(late),
                     len(missing_end) if not live else -1, len(should_end), len(alive_but_ended)))
            for e in examples:
                print("    mismatch", e)
            if missing_end and not live:
                ex = sorted(missing_end)[:3]
                print("    not ended:", ", ".join("%x %r" % (t, defs.get(t, ("?",))[0]) for t in ex))
            unnamed = sorted(refs - named)
            if unnamed and "-v" in sys.argv:
                print("    unnamed:", ", ".join("%x %s ended=%s dead_before_save=%s" % (
                    t, sorted(names.get(t, {"?"}))[:2], ends.get(t, "no"),
                    (t in tdead and tdead[t] < a)) for t in unnamed[:6]))
            if anon_alive:
                ex = sorted(anon_alive)[:3]
                print("    anonymous, not ended:", ", ".join("%x %r" % (t, defs.get(t, ("<none>",))[0]) for t in ex))
            worst = min(worst, pct)
            tot["refs"] += len(refs)
            tot["named"] += len(named)
            tot["mismatch"] += mism
            tot["anon_alive"] += len(anon_alive)
            tot["late_def"] += len(late)
            if not live:
                tot["missing_end"] += len(missing_end)
                tot["should_end"] += len(should_end)
            tot["alive_but_ended"] += len(alive_but_ended)
            tot["in_truth"] += in_truth
    print("TOTAL refs %d named %.3f%% (worst file %.2f%%) mismatched %d anon_not_ended %d late_def %d "
          "ended %.3f%% (%d missing of %d) alive_but_ended %d"
          % (tot["refs"], 100.0 * tot["named"] / max(1, tot["refs"]), worst, tot["mismatch"], tot["anon_alive"],
             tot["late_def"], 100.0 * (tot["should_end"] - tot["missing_end"]) / max(1, tot["should_end"]),
             tot["missing_end"], tot["should_end"], tot["alive_but_ended"]))


if __name__ == "__main__":
    main()

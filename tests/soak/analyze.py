import collections
import json
import sys

d = json.load(open(sys.argv[1]))
print("runtime", d["runtime_s"])
print("stats", d["stats"])
print("slow", d["slow_path"])
print("app", d["app"])
for k, v in d["latency"].items():
    print("%-12s n %9d p50<=%6d p99<=%7d p9999<=%9d >100us %5d >1ms %4d max %8.1f us" % (
        k, v["n"], v["p50_le_ns"], v["p99_le_ns"], v["p9999_le_ns"], v["over100us"], v["over1ms"], v["max_us"]))
o = d["outliers_1ms"]
print("outliers >1ms:", len(o))
# entries: [t, cat, wall_us, "cpu_us", cpu, "nvcsw", nv, "nivcsw", niv, "chunk_switch", sw, thread]
cls = collections.Counter()
rows = []
for x in o:
    t, cat, wall, _, cpu, _, nv, _, niv, _, sw, th = x
    if sw:
        kind = "switch"
    else:
        kind = "no-switch"
    if cpu >= 0.5 * wall:
        cpu_k = "on-cpu"
    else:
        cpu_k = "off-cpu"
    ctx = "preempted(niv)" if niv > 0 else ("blocked(nv)" if nv > 0 else "no-ctxsw")
    cls[(cat if cat in ("frame", "baseline") else "svkt-call", kind, cpu_k, ctx)] += 1
    rows.append((wall, t, cat, cpu, nv, niv, sw, th))
for k, v in sorted(cls.items(), key=lambda kv: -kv[1]):
    print("  %-10s %-9s %-7s %-15s %d" % (k + (v,)))
print("top 15 by wall:")
for r in sorted(rows, reverse=True)[:15]:
    print("  wall %8.1f us t %8.1f %-11s cpu %8.1f us nv %d niv %d switch %d %s" % r)

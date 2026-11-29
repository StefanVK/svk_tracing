#!/usr/bin/env python3
"""Collects svkt_bench runs of one machine and renders the runs of several machines as Markdown.

  # on each machine: N runs of svkt_bench into one result file, <out>/<label>.json
  python bench/bench_report.py run --exe build/vs2026/bin/Release/svkt_bench.exe --label home-windows

  # a machine without Python: run `svkt_bench --quick --json rN.json` there a few times, then
  python bench/bench_report.py merge r*.json --label cloud-c3

  # anywhere: tables from any number of result files (also single `svkt_bench --json` documents)
  python bench/bench_report.py report build/bench-results/*.json -o tables.md

Pure standard library, Python >= 3.8. A result file holds what svkt_bench measured plus what it
found out about the machine (CPU, cores, OS, compiler, hypervisor, clock source), so a table row
never depends on somebody remembering where a number came from.

Run the benchmark on an idle machine: a compile or another benchmark on the same cores changes
every number (the `run` command warns when its runs disagree).
"""
import argparse
import glob
import json
import os
import re
import statistics
import subprocess
import sys
import tempfile

SCHEMA = 1
MARKER = "<!-- tables:"  # report --into FILE replaces what follows the line that starts with this

# (key in the svkt_bench document, column header)
COST_COLUMNS = [
    ("now_ticks", "timestamp"),
    ("static_zone", "zone"),
    ("zone_2_args", "zone + 2 args"),
    ("zone_string_arg", "zone + string arg"),
    ("zone_runtime_name_2_args", "runtime name + 2 args"),
    ("zone_named_2_args", "`ZONE_NAMED` + 2 args"),
    ("instant", "instant"),
    ("plot", "plot"),
    ("zone_filtered", "filtered out"),
]

LATENCY_TABLES = [
    ("timing_only", "Noise floor: the same loop with nothing between its two timestamp reads"),
    ("zone_demotion", "Static zone, pool full, background demotion running"),
    ("zone_demotion_save", "Static zone, demotion and a concurrent `save()` loop"),
]


def fail(message):
    print("bench_report: " + message, file=sys.stderr)
    return 1


# ---------------------------------------------------------------------------------------------- run


def cmd_run(args):
    if not re.fullmatch(r"[A-Za-z0-9._-]+", args.label):
        return fail("--label is used as the file name: letters, digits, '.', '_' and '-' only")
    if not os.path.isfile(args.exe):
        return fail("no such file: " + args.exe)
    runs = []
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "run.json")
        for i in range(args.runs):
            cmd = [os.path.abspath(args.exe), "--json", path, "--label", args.label]
            if not args.full:
                cmd.append("--quick")
            done = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
            if done.returncode != 0:
                print(done.stdout)
                return fail("svkt_bench exited with %d in run %d" % (done.returncode, i + 1))
            with open(path, encoding="utf-8") as f:
                runs.append(json.load(f))
            ns = runs[-1]["single_thread"]["ns"]
            print("run %d/%d: timestamp %.1f ns, static zone %.1f ns" % (i + 1, args.runs, ns["now_ticks"],
                                                                         ns["static_zone"]))
    zone = [r["single_thread"]["ns"]["static_zone"] for r in runs]
    if len(zone) > 1 and (max(zone) - min(zone)) > 0.10 * statistics.median(zone):
        print("warning: the static zone differs by %.0f %% between runs: was the machine idle?" %
              (100.0 * (max(zone) - min(zone)) / statistics.median(zone)))
    os.makedirs(args.out, exist_ok=True)
    out = os.path.join(args.out, args.label + ".json")
    write_result(out, args, runs)
    print("wrote " + out)
    return 0


def write_result(path, args, runs):
    doc = {"schema": SCHEMA, "label": args.label}
    if args.note:
        doc["note"] = args.note
    doc["runs"] = runs
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")


# -------------------------------------------------------------------------------------------- merge


def cmd_merge(args):
    """Single `svkt_bench --json` documents (a machine without Python) into one result file."""
    if not re.fullmatch(r"[A-Za-z0-9._-]+", args.label):
        return fail("--label is used as the file name: letters, digits, '.', '_' and '-' only")
    runs = []
    for pattern in args.files:
        for path in sorted(glob.glob(pattern)) or [pattern]:
            try:
                with open(path, encoding="utf-8") as f:
                    doc = json.load(f)
            except (OSError, ValueError) as e:
                return fail("%s: %s" % (path, e))
            for run in doc["runs"] if "runs" in doc else [doc]:
                run["label"] = args.label
                runs.append(run)
    if not runs:
        return fail("no runs")
    os.makedirs(args.out, exist_ok=True)
    out = os.path.join(args.out, args.label + ".json")
    write_result(out, args, runs)
    print("wrote %s (%d runs)" % (out, len(runs)))
    return 0


# ------------------------------------------------------------------------------------------- report


def load_machines(patterns):
    """Returns ([(label, [run document, ...])] in the order the labels first appear, {label: note})."""
    paths = []
    for pattern in patterns:
        found = sorted(glob.glob(pattern))
        paths.extend(found if found else [pattern])
    machines, notes = {}, {}
    for path in paths:
        with open(path, encoding="utf-8") as f:
            doc = json.load(f)
        if doc.get("schema") != SCHEMA:
            raise ValueError("%s: schema %r, this script reads schema %d" % (path, doc.get("schema"), SCHEMA))
        runs = doc["runs"] if "runs" in doc else [doc]
        fallback = os.path.splitext(os.path.basename(path))[0]
        for run in runs:
            label = doc.get("label") or run.get("label") or fallback
            machines.setdefault(label, []).append(run)
            if doc.get("note"):
                notes[label] = doc["note"]
    return list(machines.items()), notes


def median(values):
    return statistics.median(values) if values else None


def cell(value, decimals=1):
    return "" if value is None else "%.*f" % (decimals, value)


def table(header, rows, numeric_from=1):
    lines = ["| " + " | ".join(header) + " |"]
    lines.append("|" + "|".join("---" if i < numeric_from else "---:" for i in range(len(header))) + "|")
    for row in rows:
        lines.append("| " + " | ".join(row) + " |")
    return "\n".join(lines)


HYPERVISORS = {"none": "no", "KVMKVMKVM": "KVM", "Microsoft Hv": "Hyper-V", "VMwareVMware": "VMware",
               "XenVMMXenVMM": "Xen", "TCGTCGTCGTCG": "QEMU"}


def machines_table(machines, notes):
    rows = []
    for label, runs in machines:
        m, first = runs[0].get("machine", {}), runs[0]
        cores = m.get("physical_cores")
        threads = m.get("logical_cpus")
        topology = "%s / %s" % (cores if cores else "?", threads if threads else "?")
        virtual = m.get("hypervisor", "?")
        virtual = HYPERVISORS.get(virtual, virtual)
        quota = m.get("cgroup_cpu_max", "")
        if quota and not quota.startswith("max"):
            virtual += ", CPU quota " + quota
        clock = first.get("clock", {})
        source = clock.get("source", "?")
        if source == "tsc" and clock.get("ns_per_tick"):
            source = "TSC %.2f GHz" % (1.0 / clock["ns_per_tick"])
        step = clock.get("step_ns")
        if step:
            source += ", steps of %s ns" % ("%.0f" % step if step >= 2 else "%.2g" % step)
        dates = sorted(r.get("time_utc", "")[:10] for r in runs)
        cpu = re.sub(r"\((R|TM|tm)\)", "", m.get("cpu", "?"))
        cpu = re.sub(r"\s+", " ", cpu.replace(" CPU ", " ")).strip()
        row = [label, cpu, topology, m.get("os", "?"), first.get("build", {}).get("compiler", "?"), virtual, source,
               str(len(runs)), dates[0] if dates else ""]
        if notes:
            row.append(notes.get(label, ""))
        rows.append(row)
    header = ["machine", "CPU", "cores / threads", "OS", "compiler", "hypervisor", "clock", "runs", "date"]
    return table(header + (["note"] if notes else []), rows, numeric_from=99)


def cost_table(machines):
    header = ["machine"] + [title for _, title in COST_COLUMNS] + ["zone, range of runs"]
    rows = []
    for label, runs in machines:
        ns = [r["single_thread"]["ns"] for r in runs]
        row = [label]
        for key, _ in COST_COLUMNS:
            row.append(cell(median([n[key] for n in ns if key in n])))
        zone = [n["static_zone"] for n in ns]
        row.append("%.1f - %.1f" % (min(zone), max(zone)))
        rows.append(row)
    return table(header, rows)


def throughput_table(machines):
    counts = sorted({t["threads"] for _, runs in machines for r in runs for t in r.get("throughput", [])})
    rows = []
    for label, runs in machines:
        row = [label]
        for n in counts:
            # (million zones per second, dropped events, recorded zones) of every run with n threads
            seen = [(t["mzones_per_s"], t["dropped"], t["mzones_per_s"] * 1e6 * (0.5 if r.get("quick") else 1.0))
                    for r in runs for t in r.get("throughput", []) if t["threads"] == n]
            text = cell(median([s[0] for s in seen]), 0)
            dropped, recorded = sum(s[1] for s in seen), sum(s[2] for s in seen)
            if dropped:
                share = 100.0 * dropped / (dropped + recorded)
                text += " (%.2g %% dropped)" % share if share >= 0.01 else " (%d dropped)" % dropped
            row.append(text)
        rows.append(row)
    return table(["machine"] + ["%d thr" % n for n in counts], rows)


def latency_table(machines, name):
    rows, with_switches = [], False
    for label, runs in machines:
        picked = [x for r in runs for x in r.get("latency", {}).get("runs", []) if x["name"] == name]
        if not picked:
            continue
        events = sum(x["n"] for x in picked)
        row = [label]
        for key in ("p50", "p99", "p99_9", "p99_99"):
            row.append(cell(median([x[key] for x in picked]), 0))
        row.append(cell(max(x["max"] for x in picked) / 1000.0, 0))
        row.append("%d" % sum(x["over_100us"] for x in picked))
        row.append("%d" % sum(x["over_1ms"] for x in picked))
        row.append("%.0f M" % (events / 1e6))
        switches = [x["max_switch_us"] for x in picked if "max_switch_us" in x]
        if switches:  # the runs that record zones: the library's own slow path
            with_switches = True
            row.append(cell(max(switches), 0))
            row.append("%d" % sum(x.get("switches_over_100us", 0) for x in picked))
        rows.append(row)
    header = ["machine", "p50 ns", "p99 ns", "p99.9 ns", "p99.99 ns", "max µs", "> 100 µs", "> 1 ms", "events"]
    if with_switches:
        header += ["slowest chunk switch µs", "chunk switches > 100 µs"]
    return table(header, rows)


def render(machines, notes):
    first = machines[0][1][0]
    lat = first.get("latency", {})
    out = []
    out.append("### Machines\n")
    out.append(machines_table(machines, notes))
    out.append("\n\"hypervisor\" is what the CPU reports: \"no\" is bare metal; Windows with Hyper-V features on "
               "(WSL2, VBS) reports Hyper-V for the host system too. \"cores / threads\" in a virtual machine are "
               "what the hypervisor shows.\n")
    out.append("### Cost per operation\n")
    out.append("Single thread, ns per operation, median of each machine's runs. A zone reads the timestamp twice "
               "(begin and end), so its cost follows the cost of a timestamp on that CPU; the two do not simply add "
               "up, because a CPU can overlap the read with the recording work.\n")
    out.append(cost_table(machines))
    out.append("\n### Throughput\n")
    out.append("Static zones, all threads doing nothing but recording, million zones per second in total (median "
               "of the runs). In brackets the events that were dropped and counted at that thread count, over all "
               "runs: a thread that needs a new chunk, finds none free and cannot get the pool lock within 50 µs "
               "drops the event instead of waiting.\n")
    out.append(throughput_table(machines))
    out.append("\n### Latency of single events\n")
    out.append("%s writer threads, %s events each per run. Percentiles: median of the runs; max and the counts: "
               "over all runs. Each sample includes one timestamp read and is a multiple of the clock's step "
               "(Machines table). The tail has two sources: the library's slow path, a chunk switch (about "
               "once per 1000 events) that finds no free chunk and recycles one itself, shown in the last two "
               "columns; and the operating system or hypervisor preempting the thread, which the noise floor "
               "of the same machine shows without any zone.\n" % (lat.get("writers", "?"),
                                                                   lat.get("events_per_writer", "?")))
    for name, title in LATENCY_TABLES:
        out.append("**%s**\n" % title)
        out.append(latency_table(machines, name))
        out.append("")
    return "\n".join(out)


def cmd_report(args):
    try:
        machines, notes = load_machines(args.files)
    except (OSError, ValueError, KeyError) as e:
        return fail(str(e))
    if not machines:
        return fail("no result files")
    text = render(machines, notes)
    if args.into:
        # Keep the hand-written part of the document, replace the tables below the marker line.
        try:
            with open(args.into, encoding="utf-8") as f:
                head = f.read()
        except OSError as e:
            return fail(str(e))
        at = head.find(MARKER)
        if at < 0:
            return fail("%s has no line starting with %r" % (args.into, MARKER))
        end = head.find("\n", at)
        head = head[:end] if end >= 0 else head
        with open(args.into, "w", encoding="utf-8", newline="\n") as f:
            f.write(head + "\n\n" + text + "\n")
    elif args.output:
        with open(args.output, "w", encoding="utf-8", newline="\n") as f:
            f.write(text + "\n")
    else:
        sys.stdout.reconfigure(encoding="utf-8")
        print(text)
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = parser.add_subparsers(dest="command")
    run = sub.add_parser("run", help="run svkt_bench several times and write <out>/<label>.json")
    run.add_argument("--exe", required=True, help="path of the svkt_bench executable")
    run.add_argument("--label", required=True, help="name of this machine / configuration, e.g. home-windows")
    run.add_argument("--runs", type=int, default=5, help="number of runs (default 5)")
    run.add_argument("--full", action="store_true", help="the long benchmark instead of --quick")
    run.add_argument("--out", default="build/bench-results",
                     help="directory of the result file (default build/bench-results)")
    merge = sub.add_parser("merge", help="single `svkt_bench --json` documents into <out>/<label>.json")
    merge.add_argument("files", nargs="+", help="documents of one machine (wildcards are expanded)")
    merge.add_argument("--label", required=True, help="name of the machine / configuration")
    merge.add_argument("--out", default="build/bench-results", help="directory of the result file")
    for command in (run, merge):
        command.add_argument("--note", help="what the machine is, for the report (the kind of PC, a cloud machine type)")
    report = sub.add_parser("report", help="Markdown tables from result files")
    report.add_argument("files", nargs="+", help="result files (wildcards are expanded)")
    report.add_argument("-o", "--output", help="write to this file instead of stdout")
    report.add_argument("--into", metavar="FILE",
                        help="replace everything below the line starting with '%s' in this Markdown file" % MARKER)
    args = parser.parse_args()
    if args.command == "run":
        return cmd_run(args)
    if args.command == "merge":
        return cmd_merge(args)
    if args.command == "report":
        return cmd_report(args)
    parser.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())

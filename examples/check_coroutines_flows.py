#!/usr/bin/env python3
"""Checks the flows in a Chrome JSON trace saved by the coroutines example.

Every flow begun on a fiber track must end somewhere: a note_wake() whose wake-up is never consumed
(e.g. the next step records with SVKT_FIBER_ZONE without entering the fiber) leaves a dangling
arrow. The example lets all work finish before it saves, so no such flow may be left open.

The flows of TracedPromise must be there too: a creation flow from the creator to the coroutine
(handle_request creates db_lookup: begun on one fiber, ended on another) and an await flow through
the awaited coroutine's completion (begun and ended on the awaiting fiber, with a step on the
awaited one).

  check_coroutines_flows.py TRACE.json
"""
import json
import sys


def main(argv):
    if len(argv) != 2:
        print(__doc__.strip())
        return 2
    with open(argv[1], "r", encoding="utf-8") as f:
        doc = json.load(f)
    events = doc["traceEvents"] if isinstance(doc, dict) else doc
    names = {}
    begins = {}
    ends = {}
    steps = {}
    for e in events:
        ph = e.get("ph")
        if ph == "M" and e.get("name") == "thread_name":
            names[(e.get("pid"), e.get("tid"))] = e.get("args", {}).get("name", "")
        elif ph == "s":
            begins[e["id"]] = (e.get("pid"), e.get("tid"))
        elif ph == "f":
            ends[e["id"]] = (e.get("pid"), e.get("tid"))
        elif ph == "t":
            steps.setdefault(e["id"], []).append((e.get("pid"), e.get("tid")))

    def is_fiber(track):
        return names.get(track, "").startswith("fiber: ")

    fiber_begins = {i: t for i, t in begins.items() if is_fiber(t)}
    legacy = sum(1 for t in fiber_begins.values() if names.get(t, "").startswith("fiber: legacy conn"))
    dangling = sorted(i for i in fiber_begins if i not in ends)
    # created by another coroutine: begun on one fiber, ended on another
    created = sum(1 for i, t in fiber_begins.items() if i in ends and is_fiber(ends[i]) and ends[i] != t)
    # awaited: begun and ended on the same fiber, with a step on another fiber (the awaited coroutine)
    awaited = sum(1 for i, t in fiber_begins.items()
                  if ends.get(i) == t and any(is_fiber(s) and s != t for s in steps.get(i, [])))
    print("flows: %d begins (%d on fibers, %d on legacy connection fibers), %d ends, %d dangling on fibers, "
          "%d fiber -> fiber creations, %d awaits through another fiber"
          % (len(begins), len(fiber_begins), legacy, len(ends), len(dangling), created, awaited))
    for i in dangling[:10]:
        print("  dangling flow %s begun on '%s'" % (i, names.get(fiber_begins[i], "?")))
    if legacy == 0 or not ends:
        print("FAIL: expected waker flows begun on the legacy connection fibers")
        return 1
    if dangling:
        print("FAIL: flows begun on fiber tracks without an end")
        return 1
    if created == 0:
        print("FAIL: expected creation flows from a coroutine to the coroutine it created")
        return 1
    if awaited == 0:
        print("FAIL: expected await flows with a step on the awaited coroutine")
        return 1
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

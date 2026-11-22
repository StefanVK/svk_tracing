"""Shared tiers, demotion on eviction, discards and TierCoverage."""

import threading
import unittest

import svkt
from helpers import TracerTestCase

LEVELS = [svkt.DETAIL, svkt.NORMAL, svkt.IMPORTANT]
TIERS = [(10, svkt.DETAIL), (5, svkt.NORMAL), (3, svkt.IMPORTANT)]


def simulate(levels, tiers):
    """Reference model of the tier policy -> (tier contents, discards per tier, aged out)."""
    contents = [[] for _ in tiers]
    discards = [0] * len(tiers)
    aged = 0
    for i, lvl in enumerate(levels):
        rec = (i, lvl)
        k = 0
        while True:
            contents[k].append(rec)
            if len(contents[k]) <= tiers[k][0]:
                break
            rec = contents[k].pop(0)
            if k + 1 >= len(tiers):
                aged += 1
                break
            if rec[1] < tiers[k + 1][1]:
                discards[k + 1] += 1
                break
            k += 1
    return contents, discards, aged


class TierTests(TracerTestCase):
    init_options = {"tiers": TIERS}

    def test_demotion_matches_reference_model(self):
        levels = [LEVELS[i % 3] for i in range(30)]
        for i, lvl in enumerate(levels):
            with svkt.zone("z%d" % i, level=lvl):
                pass
        contents, discards, aged = simulate(levels, TIERS)
        st = svkt.stats()
        self.assertEqual(st["tier_records"], [len(c) for c in contents])
        self.assertEqual(st["events_discarded"], sum(discards))
        self.assertEqual(st["events_aged_out"], aged)

        m = self.roundtrip()
        got = [z["name"] for z in m.zones()]
        # Snapshot order: oldest tier first.
        expect = ["z%d" % i for tier in reversed(contents) for i, _ in tier]
        self.assertEqual(got, expect)
        # Levels retained per tier
        tier2 = {"z%d" % i for i, _ in contents[2]}
        for z in m.zones():
            if z["name"] in tier2:
                self.assertGreaterEqual(z["level"], svkt.IMPORTANT)

        main_track = m.zones()[0]["track"]
        cov = {c["tier"]: c for c in m.coverage if c["source_track"] == main_track}
        self.assertEqual(sorted(cov), [0, 1, 2])
        for k, (_cap, lvl) in enumerate(TIERS):
            self.assertEqual(cov[k]["min_level"], lvl)
            self.assertEqual(cov[k]["discarded"], discards[k])
        self.assertLessEqual(cov[2]["t_last"], cov[1]["t_first"])
        self.assertLessEqual(cov[1]["t_last"], cov[0]["t_first"])

    def test_tiers_are_shared_by_threads(self):
        def work(n):
            for i in range(n):
                with svkt.zone("w", level=svkt.DETAIL):
                    pass
        ths = [threading.Thread(target=work, args=(20,)) for _ in range(4)]
        for t in ths:
            t.start()
        for t in ths:
            t.join()
        st = svkt.stats()
        self.assertEqual(st["events_written"], 80)
        # One shared budget: tier 0 holds at most its capacity regardless of thread count.
        self.assertEqual(st["tier_records"][0], 10)
        self.assertEqual(st["events_discarded"], 70)
        m = self.roundtrip()
        covered = {c["source_track"] for c in m.coverage}
        self.assertGreaterEqual(len(covered), 1)

    def test_min_level_filter(self):
        svkt.set_min_level(svkt.IMPORTANT)
        with svkt.zone("dropped", level=svkt.NORMAL):
            pass
        with svkt.zone("kept", level=svkt.CRITICAL):
            pass
        svkt.set_min_level(svkt.DETAIL)
        m = self.roundtrip()
        self.assertEqual([z["name"] for z in m.zones()], ["kept"])

    def test_warnings_and_errors_survive_demotion(self):
        """warn / error default to CRITICAL: demoted into the last tier with their
        severity while the NORMAL records around them are discarded; with an
        explicit low level they are demoted (and discarded) like any record."""
        svkt.warn("w", k=1)
        svkt.error_message("em")
        svkt.warn("w normal", level=svkt.NORMAL)
        svkt.instant("i normal", severity=svkt.ERROR)
        for i in range(30):
            with svkt.zone("z%d" % i, level=svkt.NORMAL):
                pass
        m = self.roundtrip()
        self.assertEqual(m.zones()[0]["name"], "z15")   # tier 1 holds z15..z19
        got = {r.get("text", r["name"]): (r["severity"], r["level"])
               for r in m.of_kind("Instant") + m.of_kind("Message")}
        self.assertEqual(got, {"w": ("warning", svkt.CRITICAL), "em": ("error", svkt.CRITICAL)})
        self.assertEqual(m.of_kind("Instant")[0]["args_d"], {"k": 1})

    def test_tier0_level_filters_retention(self):
        self.restart(tiers=[(10, svkt.NORMAL), (5, svkt.IMPORTANT)])
        with svkt.zone("too_detailed", level=svkt.DETAIL):
            pass
        with svkt.zone("retained", level=svkt.NORMAL):
            pass
        st = svkt.stats()
        self.assertEqual((st["events_written"], st["events_discarded"]), (1, 1))
        m = self.roundtrip()
        self.assertEqual([z["name"] for z in m.zones()], ["retained"])
        cov0 = [c for c in m.coverage if c["tier"] == 0][0]
        self.assertEqual((cov0["min_level"], cov0["discarded"]), (svkt.NORMAL, 1))

    def _coverage_property(self, seed, tiers, n=400):
        """Feeds synthetic records with known times (two source threads, long
        zones beginning far back, all levels) and checks the TierCoverage of a
        snapshot against the reference model of the tier policy:
        * a retained record's end lies in a range of its thread, and no range
          containing it claims a min_level above its level;
        * a record discarded on entry to a tier lies in a range claiming a
          min_level above its level, unless it is older than everything
          retained for its thread (indistinguishable from aged out);
        * no range claims detail for the end time of a record that aged out;
        * a tier's range starts after the thread's newest record retained in an
          older tier (no overlap with older data)."""
        import random
        from svkt import _core, _proto as P
        self.restart(tiers=tiers, enable_server=False)
        tr = _core._tracer
        main = tr.thread_ctx().track
        got = []
        ready = threading.Event()
        done = threading.Event()

        def helper():
            got.append(tr.thread_ctx().track)
            ready.set()
            done.wait(30)
        th = threading.Thread(target=helper)
        th.start()
        self.addCleanup(th.join, 30)
        self.addCleanup(done.set)
        self.assertTrue(ready.wait(30))
        srcs = (main, got[0])
        rng = random.Random(seed)
        t = _core.now()
        recs = []   # (name, src, level, end)
        for i in range(n):
            t += 10
            src = srcs[rng.random() < 0.3]
            level = rng.choice((svkt.DETAIL, svkt.DETAIL, svkt.NORMAL, svkt.IMPORTANT, svkt.CRITICAL))
            name = "r%d" % i
            if rng.random() < 0.7:
                b = t - rng.choice((0, 5, 200, 3000))
                tr.append((P.REC_ZONE, level, src, src, b, t, 0, 0, 0, name, None, None))
            else:
                tr.append((P.REC_INSTANT, level, src, src, t, 0, 0, name, None, None))
            recs.append((name, src, level, t))
        # Reference model: tier contents, discards and aged-out records.
        contents = [[] for _ in tiers]
        discarded, aged = set(), set()
        for idx, (_nm, _s, lvl, _e) in enumerate(recs):
            if lvl < tiers[0][1]:
                discarded.add(idx)
                continue
            rec, k = idx, 0
            while True:
                contents[k].append(rec)
                if len(contents[k]) <= tiers[k][0]:
                    break
                rec = contents[k].pop(0)
                if k + 1 >= len(tiers):
                    aged.add(rec)
                    break
                if recs[rec][2] < tiers[k + 1][1]:
                    discarded.add(rec)
                    break
                k += 1
        m = self.roundtrip()
        retained = {r["name"] for r in m.records if r.get("name", "").startswith("r")}
        expect = {recs[i][0] for c in contents for i in c}
        self.assertEqual(retained, expect)
        cov = {}
        for c in m.coverage:
            self.assertLessEqual(c["t_first"], c["t_last"])
            cov.setdefault(c["source_track"], []).append(c)
        tier_of = {i: k for k, c in enumerate(contents) for i in c}
        newest = {}   # (src, tier) -> newest retained end
        for i, k in tier_of.items():
            key = (recs[i][1], k)
            newest[key] = max(newest.get(key, 0), recs[i][3])
        oldest = {}   # src -> oldest retained end
        for i in tier_of:
            s = recs[i][1]
            oldest[s] = min(oldest.get(s, recs[i][3]), recs[i][3])
        for i, (nm, src, lvl, e) in enumerate(recs):
            inside = [c for c in cov.get(src, []) if c["t_first"] <= e <= c["t_last"]]
            if i in tier_of:
                self.assertTrue(inside, "%s retained outside every range" % nm)
                self.assertTrue(all(c["min_level"] <= lvl for c in inside),
                                "%s (level %d) inside %s" % (nm, lvl, inside))
            elif i in aged:
                self.assertFalse([c for c in inside if c["min_level"] <= lvl],
                                 "%s aged out but claimed by %s" % (nm, inside))
            elif src in oldest and e > oldest[src]:
                self.assertTrue([c for c in inside if c["min_level"] > lvl],
                                "%s (level %d) discarded without coverage: %s" % (nm, lvl, cov.get(src)))
        for src, cs in cov.items():
            for c in cs:
                floor = max((newest.get((src, j), 0) for j in range(c["tier"] + 1, len(tiers))),
                            default=0)
                self.assertGreater(c["t_first"], floor, "tier %d range %s" % (c["tier"], c))

    def test_coverage_accounts_for_discards_property(self):
        for seed in range(12):
            with self.subTest(seed=seed, tiers="detail"):
                self._coverage_property(seed, [(24, svkt.DETAIL), (12, svkt.NORMAL), (6, svkt.IMPORTANT)])
            with self.subTest(seed=seed, tiers="normal"):
                self._coverage_property(seed, [(24, svkt.NORMAL), (12, svkt.IMPORTANT), (6, svkt.CRITICAL)])
            with self.subTest(seed=seed, tiers="no aging"):
                self._coverage_property(seed, [(200, svkt.DETAIL), (150, svkt.NORMAL), (400, svkt.IMPORTANT)])

    def test_coverage_uses_end_times(self):
        """A long zone retained in tier 0 does not make tier 0 claim full detail
        from its begin time over data that was demoted or discarded."""
        self.restart(tiers=[(3, svkt.DETAIL), (3, svkt.NORMAL)], enable_server=False)
        with svkt.zone("long", level=svkt.CRITICAL):
            with svkt.zone("n", level=svkt.NORMAL):
                pass
            for i in range(5):
                with svkt.zone("d%d" % i, level=svkt.DETAIL):
                    pass
        # Completion order n, d0..d4, long: tier 1 holds n; d0..d2 were discarded
        # on entry to tier 1; tier 0 holds d3, d4, long.
        m = self.roundtrip()
        self.assertEqual(sorted(z["name"] for z in m.zones()), ["d3", "d4", "long", "n"])
        cov = {c["tier"]: c for c in m.coverage}
        n, d3, long_ = m.zones("n")[0], m.zones("d3")[0], m.zones("long")[0]
        self.assertEqual((cov[1]["discarded"], cov[0]["discarded"]), (3, 0))
        self.assertEqual(cov[1]["t_first"], n["t_end"])
        self.assertGreaterEqual(cov[1]["t_last"], n["t_end"])  # d0..d2 (Detail) are accounted
        self.assertLessEqual(cov[1]["t_last"], d3["t_end"])
        self.assertEqual(cov[0]["t_first"], d3["t_end"])      # not long's begin
        self.assertEqual(cov[0]["t_last"], long_["t_end"])

    def test_invalid_tier_config(self):
        svkt.shutdown()
        with self.assertRaises(ValueError):
            svkt.init("x", port=0, enable_server=False, tiers=[])
        with self.assertRaises(ValueError):
            svkt.init("x", port=0, enable_server=False, tiers=[(0, svkt.DETAIL)])
        with self.assertRaises(TypeError):
            svkt.init("x", port=0, enable_server=False, bogus_option=1)
        self.assertFalse(svkt.is_active())
        self.start()


if __name__ == "__main__":
    unittest.main()

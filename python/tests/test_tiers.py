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

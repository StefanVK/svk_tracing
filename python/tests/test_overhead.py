"""Overhead measurement (reported, with generous sanity bounds)."""

import sys
import time
import unittest

import svkt
from helpers import PERF_GATES, TracerTestCase

N = 50_000


@svkt.traced
def traced_fn():
    pass


def plain_fn():
    pass


@unittest.skipUnless(PERF_GATES, "performance measurement: set SVKT_PERF_GATES=1")
class OverheadTests(TracerTestCase):
    init_options = {"tiers": [(N * 2, svkt.DETAIL)]}

    def measure(self, body):
        best = None
        for _ in range(3):
            t0 = time.perf_counter()
            body()
            dt = (time.perf_counter() - t0) / N
            best = dt if best is None else min(best, dt)
        return best * 1e6

    def test_zone_overhead(self):
        zone = svkt.zone

        def empty():
            for _ in range(N):
                pass

        def static_zone():
            for _ in range(N):
                with zone("z"):
                    pass

        def zone_args():
            for i in range(N):
                with zone("z", a=i, b="x"):
                    pass

        def traced():
            for _ in range(N):
                traced_fn()

        def plain():
            for _ in range(N):
                plain_fn()

        base = self.measure(empty)
        z = self.measure(static_zone) - base
        za = self.measure(zone_args) - base
        tf = self.measure(traced) - self.measure(plain)
        svkt.shutdown()
        off = self.measure(static_zone) - base
        self.start()
        sys.stderr.write(
            "\n[svkt overhead] Python %s: zone %.2f us, zone+2 args %.2f us, @traced %.2f us, "
            "zone while not initialised %.2f us\n" % (sys.version.split()[0], z, za, tf, off))
        self.assertLess(z, 100.0)
        self.assertLess(off, z)


if __name__ == "__main__":
    unittest.main()

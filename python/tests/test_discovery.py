"""Discovery: registry file and announcement datagrams (loopback / temp dir only)."""

import os
import socket
import time
import unittest

import svkt
from helpers import TracerTestCase
from svkt_decoder import Consumer, R


def parse_announcement(data):
    assert data[:8] == b"SVKTANN1", data[:8]
    r = R(data[8:], "announcement")
    version, port, pid, inst, busy = r.unpack("HHIQB")
    names = (r.str(), r.str(), r.str())
    r.done()
    return dict(version=version, port=port, pid=pid, instance_id=inst, busy=busy,
                process_name=names[0], host_name=names[1], clock_domain_id=names[2])


class DiscoveryTests(TracerTestCase):
    def setUp(self):
        super().setUp()
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(self.udp.close)
        self.udp.bind(("127.0.0.1", 0))
        self.udp.settimeout(5)
        self.reg = os.path.join(self.tmp, "registry")
        # Announce to a unicast loopback receiver instead of the real multicast
        # group so the test cannot disturb (or be disturbed by) anything else.
        self.restart(enable_discovery=True, registry_dir=self.reg,
                     discovery_group="127.0.0.1", discovery_port=self.udp.getsockname()[1],
                     discovery_interfaces=["127.0.0.1"])

    def registry_file(self):
        tr = svkt._core.current_tracer()
        return os.path.join(self.reg, "%016x.ann" % tr.instance_id)

    def test_announcement_and_registry(self):
        tr = svkt._core.current_tracer()
        data, _ = self.udp.recvfrom(4096)
        a = parse_announcement(data)
        self.assertEqual((a["version"], a["port"], a["pid"], a["instance_id"], a["busy"]),
                         (1, svkt.port(), os.getpid(), tr.instance_id, 0))
        self.assertEqual(a["process_name"], "svkt_test")
        self.assertEqual(a["clock_domain_id"], tr.clock_domain_id)
        path = self.registry_file()
        deadline = time.monotonic() + 5
        while not os.path.exists(path) and time.monotonic() < deadline:
            time.sleep(0.05)
        with open(path, "rb") as f:
            self.assertEqual(parse_announcement(f.read())["busy"], 0)

        c = Consumer(svkt.port())
        self.addCleanup(c.close)
        self.assertTrue(c.wait_for(lambda m: m.history_end_index is not None))

        def busy_in_file():
            try:
                with open(path, "rb") as f:
                    return parse_announcement(f.read())["busy"] == 1
            except (OSError, AssertionError):
                return False
        self.assertTrue(c.wait_for(lambda m: busy_in_file(), timeout=5, ping_every=0.5))
        # datagrams eventually report busy too
        deadline = time.monotonic() + 5
        busy = False
        while time.monotonic() < deadline and not busy:
            data, _ = self.udp.recvfrom(4096)
            busy = parse_announcement(data)["busy"] == 1
        self.assertTrue(busy)
        svkt.shutdown()
        self.assertFalse(os.path.exists(path), "registry file removed on clean exit")


if __name__ == "__main__":
    unittest.main()

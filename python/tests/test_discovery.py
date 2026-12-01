"""Discovery: registry file and announcement datagrams (loopback / temp dir only)."""

import contextlib
import io
import os
import socket
import sys
import threading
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
        self.restart(enable_discovery=True, discovery_multicast=True, registry_dir=self.reg,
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

        def connect():
            c = Consumer(svkt.port())
            self.addCleanup(c.close)
            self.assertTrue(c.wait_for(lambda m: m.history_end_index is not None))
            return c

        def busy_in_file(want=1):
            try:
                with open(path, "rb") as f:
                    return parse_announcement(f.read())["busy"] == want
            except (OSError, AssertionError):
                return False

        def datagram_busy(want):
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                data, _ = self.udp.recvfrom(4096)
                if parse_announcement(data)["busy"] == want:
                    return True
            return False

        # Busy only once every slot (max_consumers, default 4) is taken.
        self.assertEqual(tr.cfg.max_consumers, 4)
        cs = [connect() for _ in range(tr.cfg.max_consumers - 1)]
        while True:     # datagrams sent before the last handshake
            self.udp.settimeout(0)
            try:
                self.udp.recvfrom(4096)
            except OSError:
                break
        self.udp.settimeout(5)
        data, _ = self.udp.recvfrom(4096)       # announced with all but one slot taken
        self.assertEqual(parse_announcement(data)["busy"], 0)
        self.assertTrue(busy_in_file(0))
        c = connect()
        self.assertTrue(c.wait_for(lambda m: busy_in_file(), timeout=5, ping_every=0.5))
        # datagrams eventually report busy too
        self.assertTrue(datagram_busy(1))
        # a slot frees up: not busy any more
        cs[0].bye()
        self.assertTrue(cs[0].wait_closed())
        self.assertTrue(c.wait_for(lambda m: busy_in_file(0), timeout=5, ping_every=0.5))
        self.assertTrue(datagram_busy(0))
        svkt.shutdown()
        self.assertFalse(os.path.exists(path), "registry file removed on clean exit")


class DefaultExposureTests(TracerTestCase):
    """The defaults keep a producer off the network: loopback listener, registry
    file and multicast on loopback only (the stream is neither authenticated nor
    encrypted); multicast is opt-out."""

    def test_defaults(self):
        from svkt._discovery import announce_interfaces_for_bind
        cfg = svkt.Config()
        self.assertEqual(cfg.bind_address, "127.0.0.1")
        self.assertTrue(cfg.enable_discovery)
        self.assertTrue(cfg.discovery_multicast)
        self.assertEqual(announce_interfaces_for_bind(cfg.bind_address), ["127.0.0.1"])

    def test_empty_bind_address_does_not_listen_everywhere(self):
        # socket.bind(("", p)) would listen on every interface; like the C++ client,
        # an empty address starts no streaming server.
        from svkt._server import bind_listener
        cfg = svkt.Config()
        cfg.bind_address = ""
        cfg.port = 0
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            sock, port = bind_listener(cfg)
        self.assertIsNone(sock)
        self.assertEqual(port, 0)
        self.assertIn("empty bind_address", err.getvalue())

    def test_registry_file_without_multicast(self):
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(udp.close)
        udp.bind(("127.0.0.1", 0))
        udp.settimeout(1.5)
        reg = os.path.join(self.tmp, "registry")
        # Everything a datagram would need is set up, but discovery_multicast is opted out.
        self.restart(enable_discovery=True, discovery_multicast=False, registry_dir=reg, discovery_group="127.0.0.1",
                     discovery_port=udp.getsockname()[1], discovery_interfaces=["127.0.0.1"])
        tr = svkt._core.current_tracer()
        path = os.path.join(reg, "%016x.ann" % tr.instance_id)
        deadline = time.monotonic() + 5
        while not os.path.exists(path) and time.monotonic() < deadline:
            time.sleep(0.05)
        with open(path, "rb") as f:                 # local consumers still find it
            self.assertEqual(parse_announcement(f.read())["port"], svkt.port())
        with self.assertRaises(socket.timeout):     # more than one announce interval
            udp.recvfrom(4096)
        a = tr.server.announcer
        self.assertFalse(a.multicast)
        self.assertIsNone(a._sock, "no UDP socket is opened")
        self.assertFalse(any(t.name == "svkt-ifaces" for t in threading.enumerate()))


class _RecordingSocket:
    """Stands in for the announcer's UDP socket: records the interface choice
    and the sends; selecting `refuse` as multicast interface fails (as for an
    address that is not up)."""

    def __init__(self, refuse=()):
        self.refuse = set(refuse)
        self.iface = None
        self.sent = []

    def setsockopt(self, level, opt, value):
        if opt == socket.IP_MULTICAST_IF:
            addr = socket.inet_ntoa(value)
            if addr in self.refuse:
                raise OSError("cannot select %s" % addr)
            self.iface = addr

    def sendto(self, data, dest):
        self.sent.append(self.iface)

    def close(self):
        pass


class AnnounceInterfaceTests(TracerTestCase):
    """PROTOCOL 7.1: a producer announces only on the interface(s) it listens
    on (same rule as the C++ client's announce_interface_for_bind)."""

    def test_interfaces_for_bind_address(self):
        from svkt._discovery import announce_interfaces_for_bind as f
        for addr in ("", None, "0.0.0.0", "::", "::ffff:0.0.0.0", "not-an-address"):
            self.assertIsNone(f(addr), addr)
        for addr in ("127.0.0.1", "::ffff:127.0.0.1"):
            self.assertEqual(f(addr), ["127.0.0.1"], addr)
        # another loopback address: announced on loopback, consumers would
        # connect to 127.0.0.1:port and be refused, so nothing is sent
        for addr in ("127.1.2.3", "::1", "::ffff:127.0.0.5"):
            self.assertEqual(f(addr), [], addr)
        self.assertEqual(f("192.0.2.7"), ["192.0.2.7"])
        self.assertEqual(f("::ffff:192.0.2.7"), ["192.0.2.7"])
        self.assertEqual(f("2001:db8::1"), [])        # IPv4 announcements only
        self.assertEqual(f("fe80::1%3"), [])

    def announcer(self, **cfg):
        from svkt._discovery import Announcer
        tr = svkt._core.current_tracer()
        for k, v in dict(dict(registry_dir=os.path.join(self.tmp, "registry"),
                              discovery_interfaces=None, discovery_multicast=True), **cfg).items():
            setattr(tr.cfg, k, v)
        return Announcer(tr, cfg.get("bind_address"))

    def test_loopback_bind_announces_on_loopback_only(self):
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(udp.close)
        udp.bind(("127.0.0.1", 0))
        udp.settimeout(5)
        # No discovery_interfaces: the bind address alone limits the announcement.
        self.restart(enable_discovery=True, discovery_multicast=True, bind_address="127.0.0.1",
                     registry_dir=os.path.join(self.tmp, "registry"),
                     discovery_group="127.0.0.1", discovery_port=udp.getsockname()[1])
        a = svkt._core.current_tracer().server.announcer
        self.assertEqual(a.interfaces, ["127.0.0.1"])
        for _ in range(2):                          # two rounds: no enumeration replaces the list
            data, _src = udp.recvfrom(4096)
            self.assertEqual(parse_announcement(data)["port"], svkt.port())
        self.assertEqual(a._ifaces, ["127.0.0.1"])
        self.assertFalse(a._resolving)
        self.assertFalse(any(t.name == "svkt-ifaces" for t in threading.enumerate()))

    def test_unselectable_address_sends_nothing(self):
        a = self.announcer(bind_address="192.0.2.7")
        self.addCleanup(a.close)
        a._sock = sock = _RecordingSocket(refuse={"192.0.2.7"})
        a.announce(1234, False)
        self.assertEqual(sock.sent, [], "never falls back to the default route")
        a._sock = sock = _RecordingSocket()
        a.announce(1234, False)
        self.assertEqual(sock.sent, ["192.0.2.7"])

    def test_failed_registry_write_is_repeated(self):
        # On Windows os.replace fails while a consumer has the .ann file open
        # for reading (the reader opens it without delete sharing). The write
        # must be repeated at the next announce, also when the state did not
        # change since: before the fix the file kept the old state for good.
        from svkt import _discovery
        a = self.announcer(discovery_multicast=False)
        self.addCleanup(a.close)

        def busy_in_file():
            with open(a.registry_path, "rb") as f:
                return parse_announcement(f.read())["busy"]

        a.announce(1234, False)
        self.assertEqual(busy_in_file(), 0)
        real = _discovery.os.replace
        fails = [2]

        def flaky_replace(src, dst):
            if fails[0]:
                fails[0] -= 1
                raise PermissionError(13, "file in use")
            return real(src, dst)
        _discovery.os.replace = flaky_replace
        try:
            a.announce(1234, True)
            self.assertEqual(busy_in_file(), 0)       # failed: the old state is still there
            a.announce(1234, True)                    # fails again
            self.assertEqual(busy_in_file(), 0)
            a.announce(1234, True)                    # same state, retried
            self.assertEqual(busy_in_file(), 1)
        finally:
            _discovery.os.replace = real
        self.assertEqual(fails[0], 0)
        self.assertEqual([n for n in os.listdir(os.path.dirname(a.registry_path))
                          if n.endswith(".tmp")], [], "temporary files are removed")

    def test_failed_first_registry_write_is_repeated(self):
        from svkt import _discovery
        a = self.announcer(discovery_multicast=False)
        self.addCleanup(a.close)
        real = _discovery._ensure_registry_dir

        def no_dir(path):
            raise OSError("cannot create the directory yet")
        _discovery._ensure_registry_dir = no_dir
        try:
            a.announce(1234, False)
        finally:
            _discovery._ensure_registry_dir = real
        self.assertFalse(os.path.exists(a.registry_path))
        a.announce(1234, False)
        self.assertTrue(os.path.exists(a.registry_path))

    def test_registry_only_where_consumers_connect(self):
        # PROTOCOL 7.2: consumers connect to 127.0.0.1:port for a registry
        # file, so a listener elsewhere must not write one (it would be listed
        # and refused). Same rule as the C++ client's registry_for_bind.
        from svkt._discovery import registry_for_address as f
        for addr in ("", None, "0.0.0.0", "::ffff:0.0.0.0", "127.0.0.1", "::ffff:127.0.0.1", "not-an-address"):
            self.assertTrue(f(addr), addr)
        for addr in ("192.0.2.7", "::ffff:192.0.2.7", "127.0.0.2", "127.1.2.3", "::1", "2001:db8::1", "fe80::1%3"):
            self.assertFalse(f(addr), addr)
        self.assertEqual(f("::"), sys.platform != "win32")   # dual-stack unless IPV6_V6ONLY (Windows)
        a = self.announcer(bind_address="192.0.2.7", discovery_multicast=False)
        self.addCleanup(a.close)
        self.assertFalse(a.registry)
        a.announce(1234, False)
        a.announce(1234, True)
        self.assertFalse(os.path.exists(a.registry_path))
        a.close()

    def test_producer_bound_elsewhere_writes_no_registry_file(self):
        reg = os.path.join(self.tmp, "registry_bound")
        self.restart(enable_discovery=True, discovery_multicast=True, bind_address="127.0.0.2", registry_dir=reg)
        tr = svkt._core.current_tracer()
        self.assertNotEqual(svkt.port(), 0)
        self.assertFalse(tr.server.announcer.registry)
        self.assertEqual(tr.server.announcer.interfaces, [])   # no multicast announcement either
        time.sleep(0.3)   # a few server passes (each would write the file)
        self.assertEqual([n for n in os.listdir(reg) if n.endswith(".ann")] if os.path.isdir(reg) else [], [])
        s = socket.create_connection(("127.0.0.2", svkt.port()), timeout=5)   # it does listen there
        s.close()

    def test_explicit_interfaces_and_any_address(self):
        a = self.announcer(bind_address="127.0.0.1", discovery_interfaces=["127.0.0.1", "192.0.2.9"])
        self.addCleanup(a.close)
        self.assertEqual(a.interfaces, ["127.0.0.1", "192.0.2.9"])   # explicit list wins
        b = self.announcer(bind_address="0.0.0.0")
        self.addCleanup(b.close)
        self.assertIsNone(b.interfaces)                               # every up interface


if __name__ == "__main__":
    unittest.main()

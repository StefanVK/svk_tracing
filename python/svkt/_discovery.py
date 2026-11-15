"""Discovery (PROTOCOL 7): multicast announcements and the local registry file."""

import os
import socket
import stat
import struct
import sys
import tempfile
import threading
import time

from ._encode import announcement

IFACE_REFRESH_S = 30.0   # interfaces come and go (DHCP, VPN, cables): re-enumerate


def default_registry_dir():
    # PROTOCOL 7.2: Windows %TEMP%, Linux /tmp.
    if sys.platform == "win32":
        return os.path.join(tempfile.gettempdir(), "svkt-registry")
    return "/tmp/svkt-registry"


# Linux ioctls (linux/sockios.h, linux/if.h).
_SIOCGIFFLAGS = 0x8913
_SIOCGIFADDR = 0x8915
_IFF_UP = 0x1
_IFF_LOOPBACK = 0x8
_IFF_MULTICAST = 0x1000


def _linux_interfaces():
    """IPv4 address of every up, multicast-capable interface (ioctl on each
    name from if_nameindex). None if not available on this platform."""
    if not sys.platform.startswith("linux") or not hasattr(socket, "if_nameindex"):
        return None
    try:
        import fcntl
    except ImportError:  # pragma: no cover
        return None
    out = []
    try:
        names = socket.if_nameindex()
    except OSError:
        return None
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for _idx, name in names:
            req = struct.pack("256s", name.encode("ascii", "replace")[:15])
            try:
                flags = struct.unpack_from("H", fcntl.ioctl(s.fileno(), _SIOCGIFFLAGS, req), 16)[0]
                if not flags & _IFF_UP:
                    continue
                if not flags & (_IFF_MULTICAST | _IFF_LOOPBACK):
                    continue
                addr = socket.inet_ntoa(fcntl.ioctl(s.fileno(), _SIOCGIFADDR, req)[20:24])
            except OSError:
                continue   # no IPv4 address on this interface
            out.append(addr)
    finally:
        s.close()
    return out


def _default_route_address():
    """Source address the OS would use towards the discovery group (no packet
    is sent by connecting a UDP socket)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("239.255.47.73", 47473))
        return s.getsockname()[0]
    except OSError:
        return None
    finally:
        s.close()


def _local_ipv4_addresses():
    """IPv4 addresses of the host's up interfaces, loopback included (PROTOCOL
    7.1: announce on every up interface). Linux: enumerated with ioctls,
    because the host name often only resolves to 127.0.1.1 (Debian/Ubuntu
    /etc/hosts). Elsewhere: the host name's addresses (on Windows these are the
    addresses of all adapters). Plus the default-route source address."""
    addrs = {"127.0.0.1"}
    found = _linux_interfaces()
    if found:
        addrs.update(found)
    else:
        try:
            for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
                addrs.add(info[4][0])
        except OSError:
            pass
    d = _default_route_address()
    if d and d != "0.0.0.0":
        addrs.add(d)
    return sorted(addrs)


def _ensure_registry_dir(path):
    """Creates the registry directory world-writable with the sticky bit
    (PROTOCOL 7.2) so producers of all users can register; an existing
    directory is left as it is."""
    if os.path.isdir(path):
        return
    try:
        os.makedirs(path)
    except FileExistsError:
        return
    if sys.platform != "win32":
        try:
            os.chmod(path, 0o1777)   # makedirs' mode is reduced by the umask
        except OSError:
            pass


class Announcer:
    """Owned by the server thread; all methods are called from it only."""

    def __init__(self, tr):
        self.tr = tr
        cfg = tr.cfg
        self.group = cfg.discovery_group
        self.port = int(cfg.discovery_port)
        self.interfaces = list(cfg.discovery_interfaces) if cfg.discovery_interfaces else None
        self.registry_dir = cfg.registry_dir or default_registry_dir()
        self.registry_path = os.path.join(self.registry_dir, "%016x.ann" % tr.instance_id)
        self._sock = None
        self._last_state = None
        self._ifaces = self.interfaces
        self._resolving = False
        self._next_resolve = 0.0

    def _maybe_resolve(self):
        """Enumerates interfaces on a helper thread (may block on DNS: never on
        the server thread), at start and every IFACE_REFRESH_S."""
        if self.interfaces is not None or self._resolving:
            return
        t = time.monotonic()
        if t < self._next_resolve:
            return
        self._next_resolve = t + IFACE_REFRESH_S
        self._resolving = True
        try:
            threading.Thread(target=self._resolve, name="svkt-ifaces", daemon=True).start()
        except RuntimeError:   # pragma: no cover - interpreter shutting down
            self._resolving = False

    def _resolve(self):
        try:
            self._ifaces = _local_ipv4_addresses()
        except Exception:  # noqa: BLE001 - keep the previous list
            pass
        finally:
            self._resolving = False

    def _socket(self):
        if self._sock is None:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
            try:
                s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
                s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
            except OSError:
                pass
            s.setblocking(False)
            self._sock = s
        return self._sock

    def announce(self, port, busy):
        """Sends one announcement on every interface and refreshes the registry
        file if the port/busy state changed. Never raises."""
        data = announcement(self.tr, port, busy)
        state = (port, busy)
        if state != self._last_state:
            self._write_registry(data)
            self._last_state = state
        self._maybe_resolve()
        try:
            s = self._socket()
        except OSError:
            return
        ifaces = self._ifaces
        if ifaces is None:
            ifaces = [None, "127.0.0.1"]   # None: OS default multicast interface
        for addr in ifaces:
            if addr is not None:
                try:
                    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(addr))
                except OSError:
                    continue
            try:
                s.sendto(data, (self.group, self.port))
            except OSError:
                pass

    def _write_registry(self, data):
        """Atomically replaces <id>.ann. The temporary file is created with a
        random name and O_EXCL (tempfile.mkstemp), so a symlink planted in the
        shared, world-writable directory is never followed; os.replace swaps
        the directory entry itself."""
        tmp = None
        try:
            _ensure_registry_dir(self.registry_dir)
            fd, tmp = tempfile.mkstemp(prefix="%016x." % self.tr.instance_id, suffix=".tmp",
                                       dir=self.registry_dir)
            with os.fdopen(fd, "wb") as f:
                f.write(data)
            if sys.platform != "win32":
                try:
                    os.chmod(tmp, stat.S_IRUSR | stat.S_IWUSR | stat.S_IRGRP | stat.S_IROTH)
                except OSError:
                    pass
            os.replace(tmp, self.registry_path)
            tmp = None
        except OSError:
            pass
        finally:
            if tmp is not None:
                try:
                    os.remove(tmp)
                except OSError:
                    pass

    def close(self):
        try:
            os.remove(self.registry_path)
        except OSError:
            pass
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

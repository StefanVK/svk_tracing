"""Discovery (PROTOCOL 7): multicast announcements and the local registry file."""

import os
import socket
import sys
import tempfile
import threading

from ._encode import announcement


def default_registry_dir():
    # PROTOCOL 7.2: Windows %TEMP%, Linux /tmp.
    if sys.platform == "win32":
        return os.path.join(tempfile.gettempdir(), "svkt-registry")
    return "/tmp/svkt-registry"


def _local_ipv4_addresses():
    addrs = {"127.0.0.1"}
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            addrs.add(info[4][0])
    except OSError:
        pass
    return sorted(addrs)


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
        if self._ifaces is None:
            # Resolving the host's addresses may block on DNS: never on the server
            # thread. Until it finishes, announce on loopback + the default interface.
            threading.Thread(target=self._resolve, name="svkt-ifaces", daemon=True).start()

    def _resolve(self):
        self._ifaces = _local_ipv4_addresses()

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
        try:
            os.makedirs(self.registry_dir, exist_ok=True)
            tmp = self.registry_path + ".tmp"
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, self.registry_path)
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

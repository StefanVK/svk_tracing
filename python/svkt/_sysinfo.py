"""The SystemInfo message's entries (PROTOCOL 4): static facts about the
machine, then the application's own entries (:func:`set_system_info`).

The machine facts are gathered once per process, at the first connect or save
(never on the recording path), with the same formats as the C++ client. A key
that cannot be determined is left out; gathering never raises.

The application entries are process state, independent of init() / shutdown()
(also kept by a forked child). Every effective change bumps a version, which
the server thread compares with the version it last sent to resend the whole
SystemInfo to a connected consumer.
"""

import os
import sys

from ._lock import _TracerLock

_cache = None

# Keys the library reports itself; applications cannot set them (PROTOCOL 4).
MACHINE_KEYS = ("os", "arch", "cpu", "logical_cpus", "ram_bytes", "page_size")
_RESERVED = frozenset(MACHINE_KEYS)
MAX_APP_KEYS = 128

# Taken on application threads (set_system_info, saves): a _TracerLock, so a
# signal handler that re-enters while the same thread is inside a section gets
# _Reentrant instead of a deadlock, and Ctrl+C never leaves it held (which
# would stop the server thread at its next connect).
_app_lock = _TracerLock()
_app = {}            # key -> value; dict order is insertion order, replacing keeps the position
_app_version = 0     # bumped on every effective change; read without the lock (an int load)


def set_system_info(key, value):
    """Adds a line to the SystemInfo the producer sends (PROTOCOL 4), e.g.
    ``set_system_info("version", "2.3.1")`` or the configuration in use: shown
    with the machine in the viewer and ``svkt info``, kept in saves and Chrome
    exports.

    May be called before :func:`svkt.init` and from any thread; the entries
    survive ``shutdown()`` / ``init()``. An existing key keeps its place and
    takes the new value, an empty value (or ``None``) removes the key, and a
    connected viewer gets the change at once (the whole SystemInfo is resent).
    Keys and values that are not ``str`` are converted with ``str()``.

    Returns False for an empty key, a key the library reports itself (``os``,
    ``arch``, ``cpu``, ``logical_cpus``, ``ram_bytes``, ``page_size``), or a new
    key beyond 128 application keys; else True. On the wire key and value are
    UTF-8, each cut to 4096 bytes on a code-point boundary.
    """
    if key.__class__ is not str:
        key = str(key)
    if value is None:
        value = ""
    elif value.__class__ is not str:
        value = str(value)
    if not key or key in _RESERVED:
        return False
    return _app_lock.run(_set_locked, key, value)


def _set_locked(key, value):
    # The version is bumped last: an exception raised before it leaves at most
    # an entry changed without a resend (until the next change).
    global _app_version
    cur = _app.get(key)
    if not value:
        if cur is not None:
            del _app[key]
            _app_version += 1
        return True
    if cur == value:
        return True          # no change: nothing is resent
    if cur is None and len(_app) >= MAX_APP_KEYS:
        return False
    _app[key] = value
    _app_version += 1
    return True


def app_version():
    """Version of the application entries (changes with every effective change)."""
    return _app_version


def _snapshot_locked():
    return _app_version, tuple(_app.items())


def snapshot():
    """(version, entries): all SystemInfo entries as (key, value) strings in message
    order (machine keys, then application keys in insertion order), consistent
    with the version."""
    machine = system_info()
    version, app = _app_lock.run(_snapshot_locked)
    return version, machine + app


def entries():
    """All SystemInfo entries in message order (see :func:`snapshot`)."""
    return snapshot()[1]


def _reset_locked():
    global _app_version
    _app.clear()
    _app_version += 1


def _reset_app_info():
    """Tests only: removes every application entry (a change: bumps the version)."""
    _app_lock.run(_reset_locked)


def _after_fork_in_child():
    # The entries stay (process state); the lock may have been held by a thread
    # that does not exist in the child.
    global _app_lock
    _app_lock = _TracerLock()


def _windows_version():
    """(major, minor, build) from RtlGetVersion, like the C++ client: GetVersionEx
    (behind sys.getwindowsversion) reports the version the executable's manifest
    declares, which differs from the real one in a host exe without one."""
    try:
        import ctypes
        from ctypes import wintypes

        class OSVERSIONINFOW(ctypes.Structure):
            _fields_ = [("dwOSVersionInfoSize", wintypes.DWORD),
                        ("dwMajorVersion", wintypes.DWORD), ("dwMinorVersion", wintypes.DWORD),
                        ("dwBuildNumber", wintypes.DWORD), ("dwPlatformId", wintypes.DWORD),
                        ("szCSDVersion", wintypes.WCHAR * 128)]
        vi = OSVERSIONINFOW()
        vi.dwOSVersionInfoSize = ctypes.sizeof(vi)
        if ctypes.WinDLL("ntdll").RtlGetVersion(ctypes.byref(vi)) == 0:
            return vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber
    except Exception:
        pass
    v = sys.getwindowsversion()
    return v.major, v.minor, v.build


def _windows_os():
    major, minor, build = _windows_version()
    if major == 10:
        # Windows 11 kept major version 10; its builds start at 22000.
        name = "Windows 11" if build >= 22000 else "Windows 10"
    else:
        name = "Windows %d.%d" % (major, minor)
    return "%s (%d.%d.%d)" % (name, major, minor, build)


def _os_release_pretty_name():
    # os-release(5): /etc/os-release, else /usr/lib/os-release (same as the C++ client).
    for path in ("/etc/os-release", "/usr/lib/os-release"):
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                for line in f:
                    line = line.strip()
                    if line.startswith("PRETTY_NAME="):
                        v = line[len("PRETTY_NAME="):].strip()
                        if len(v) >= 2 and v[0] == v[-1] and v[0] in "\"'":
                            v = v[1:-1]
                        return v.strip()
        except OSError:
            continue
        return ""  # the file exists but names nothing
    return ""


def _os_name():
    if sys.platform == "win32":
        return _windows_os()
    import platform
    if sys.platform.startswith("linux"):
        release = platform.release()
        pretty = _os_release_pretty_name()
        return "%s (Linux %s)" % (pretty, release) if pretty else "Linux %s" % release
    return "%s %s" % (platform.system(), platform.release())


_ARCH = {"amd64": "x86_64", "x86_64": "x86_64", "x64": "x86_64",
         "arm64": "aarch64", "aarch64": "aarch64"}


# GetNativeSystemInfo().wProcessorArchitecture (as the C++ client).
_WIN_ARCH = {9: "x86_64", 12: "aarch64", 0: "x86"}


def _windows_native_arch():
    import ctypes
    from ctypes import wintypes

    class SYSTEM_INFO(ctypes.Structure):
        _fields_ = [("wProcessorArchitecture", wintypes.WORD), ("wReserved", wintypes.WORD),
                    ("dwPageSize", wintypes.DWORD), ("lpMinimumApplicationAddress", ctypes.c_void_p),
                    ("lpMaximumApplicationAddress", ctypes.c_void_p),
                    ("dwActiveProcessorMask", ctypes.c_size_t),
                    ("dwNumberOfProcessors", wintypes.DWORD), ("dwProcessorType", wintypes.DWORD),
                    ("dwAllocationGranularity", wintypes.DWORD),
                    ("wProcessorLevel", wintypes.WORD), ("wProcessorRevision", wintypes.WORD)]
    si = SYSTEM_INFO()
    ctypes.WinDLL("kernel32").GetNativeSystemInfo(ctypes.byref(si))
    return _WIN_ARCH.get(si.wProcessorArchitecture, "")


def _arch():
    if sys.platform == "win32":
        # Not platform.machine(): from Python 3.12 it asks WMI, which can take long.
        try:
            a = _windows_native_arch()
            if a:
                return a
        except Exception:
            pass
    import platform
    m = platform.machine().strip().lower()
    return _ARCH.get(m, m)


def _proc_field(path, key):
    """Value after ':' of the first line of ``path`` whose name is ``key``."""
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            name, sep, value = line.partition(":")
            if sep and name.strip() == key:
                return value.strip()
    return ""


def _cpu():
    if sys.platform == "win32":
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
            return str(winreg.QueryValueEx(k, "ProcessorNameString")[0]).strip()
    if sys.platform.startswith("linux"):
        return _proc_field("/proc/cpuinfo", "model name")
    return ""


def _ram_bytes():
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        class MEMORYSTATUSEX(ctypes.Structure):
            _fields_ = [("dwLength", wintypes.DWORD), ("dwMemoryLoad", wintypes.DWORD),
                        ("ullTotalPhys", ctypes.c_uint64), ("ullAvailPhys", ctypes.c_uint64),
                        ("ullTotalPageFile", ctypes.c_uint64),
                        ("ullAvailPageFile", ctypes.c_uint64),
                        ("ullTotalVirtual", ctypes.c_uint64), ("ullAvailVirtual", ctypes.c_uint64),
                        ("ullAvailExtendedVirtual", ctypes.c_uint64)]
        st = MEMORYSTATUSEX()
        st.dwLength = ctypes.sizeof(st)
        if not ctypes.WinDLL("kernel32").GlobalMemoryStatusEx(ctypes.byref(st)):
            return 0
        return st.ullTotalPhys
    if sys.platform.startswith("linux"):
        v = _proc_field("/proc/meminfo", "MemTotal").split()
        if v and v[0].isdigit() and (len(v) < 2 or v[1] == "kB"):
            return int(v[0]) * 1024
    return 0


def _page_size():
    import mmap
    return mmap.PAGESIZE


def _gather():
    out = []

    def add(key, fn, number=False):
        try:
            v = fn()
        except Exception:   # any failure only omits the key
            return
        if number:
            if v is None or v.__class__ is not int or v <= 0:
                return
            v = str(v)
        elif not v:
            return
        out.append((key, v))

    add("os", _os_name)
    add("arch", _arch)
    add("cpu", _cpu)
    add("logical_cpus", os.cpu_count, number=True)
    add("ram_bytes", _ram_bytes, number=True)
    add("page_size", _page_size, number=True)
    return tuple(out)


def system_info():
    """The machine's SystemInfo entries as a tuple of (key, value) strings, in
    message order (without the application's entries: see :func:`entries`)."""
    global _cache
    info = _cache
    if info is None:
        try:
            info = _gather()
        except Exception:
            info = ()
        _cache = info
    return info

"""Static facts about the machine for the SystemInfo message (PROTOCOL 4).

Gathered once per process, at the first connect or save (never on the
recording path), with the same formats as the C++ client. A key that cannot
be determined is left out; gathering never raises.
"""

import os
import sys

_cache = None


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
    """The SystemInfo entries as a tuple of (key, value) strings, in message order."""
    global _cache
    info = _cache
    if info is None:
        try:
            info = _gather()
        except Exception:
            info = ()
        _cache = info
    return info

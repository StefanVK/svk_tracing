"""The Python client's version against the C++ library's include/svkt/version.h."""

import os
import re
import unittest

import svkt
from svkt import _core

HERE = os.path.dirname(os.path.abspath(__file__))
VERSION_H = os.path.join(HERE, "..", "..", "include", "svkt", "version.h")
PYPROJECT = os.path.join(HERE, "..", "pyproject.toml")


def header_version():
    """(major, minor, patch) from version.h, or None when the C++ tree is not next to the client."""
    if not os.path.exists(VERSION_H):
        return None
    with open(VERSION_H, encoding="ascii") as f:
        text = f.read()
    parts = []
    for name in ("MAJOR", "MINOR", "PATCH"):
        m = re.search(r"^#define SVKT_VERSION_%s (\d+)\s*$" % name, text, re.M)
        if not m:
            raise AssertionError("SVKT_VERSION_%s not found in %s" % (name, VERSION_H))
        parts.append(int(m.group(1)))
    return tuple(parts)


class VersionTests(unittest.TestCase):
    def test_version_matches_cpp_header(self):
        v = header_version()
        if v is None:
            self.skipTest("no C++ source tree next to the Python client")
        self.assertEqual(svkt.__version__, "%d.%d.%d" % v,
                         "python/svkt/_core.py __version__ vs include/svkt/version.h")

    def test_pyproject_matches_package(self):
        if not os.path.exists(PYPROJECT):
            self.skipTest("no pyproject.toml next to the tests")
        with open(PYPROJECT, encoding="utf-8") as f:
            text = f.read()
        # the [project] table's version (tomllib needs Python 3.11)
        m = re.search(r"^\[project\]\s*$(.*?)(?=^\[|\Z)", text, re.M | re.S)
        self.assertIsNotNone(m, "no [project] table in pyproject.toml")
        mv = re.search(r'^version\s*=\s*"([^"]+)"\s*$', m.group(1), re.M)
        self.assertIsNotNone(mv, "no version in the [project] table of pyproject.toml")
        self.assertEqual(mv.group(1), svkt.__version__)

    def test_client_library_string(self):
        self.assertEqual(_core.CLIENT_LIBRARY, "svkt-python " + svkt.__version__)


if __name__ == "__main__":
    unittest.main()

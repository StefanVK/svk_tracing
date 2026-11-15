"""Shared test helpers: start/stop the tracer with test-safe settings."""

import os
import shutil
import tempfile
import unittest

import svkt
from svkt_decoder import read_file


class TracerTestCase(unittest.TestCase):
    """Starts svkt per test: loopback only, ephemeral port, no discovery."""

    init_options = {}

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="svkt-test-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.start()

    def start(self, **overrides):
        opts = dict(port=0, bind_address="127.0.0.1", enable_discovery=False,
                    install_atexit=False, save_directory=os.path.join(self.tmp, "saves"))
        opts.update(self.init_options)
        opts.update(overrides)
        name = opts.pop("process_name", "svkt_test")
        self.assertTrue(svkt.init(name, **opts))
        self.addCleanup(svkt.shutdown)

    def restart(self, **overrides):
        svkt.shutdown()
        self.start(**overrides)

    def roundtrip(self):
        """save() -> decode with the reference decoder -> Model of stream 0."""
        path = os.path.join(self.tmp, "roundtrip.svkt")
        svkt.save(path)
        models = read_file(path)
        self.assertEqual(list(models), [0])
        m = models[0]
        self.assertEqual(m.undefined, [], "references before definitions")
        return m

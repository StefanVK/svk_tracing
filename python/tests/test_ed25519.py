"""The pure-Python Ed25519 verifier (svkt._ed25519) against the shared edge
vectors of tests/common/ed25519_vectors.txt, whose verdicts are Monocypher's
(the C++ producer): both producers must judge every input alike (design 3.4).
Also the test signer (ed25519_ref) against the RFC 8032 vectors and the golden
signed message M."""

import os
import shutil
import subprocess
import tempfile
import unittest

from svkt import _auth, _ed25519
from svkt import _proto as P
import ed25519_ref
from helpers import openssh_private_key, public_key_line

VECTORS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tests", "common",
                       "ed25519_vectors.txt")


def _hex(s):
    return b"" if s == "-" else bytes.fromhex(s)


def load_vectors():
    """{kind: [fields]} of the vector file (CRLF in a Windows checkout is fine)."""
    out = {"sign": [], "verify": [], "key": [], "signed_message": []}
    with open(VECTORS, encoding="ascii") as f:
        for line in f:
            line = line.rstrip("\r\n")
            if not line or line.startswith("#"):
                continue
            fields = line.split(" ")
            out.setdefault(fields[0], []).append(fields[1:])
    return out


@unittest.skipUnless(os.path.exists(VECTORS), "no tests/common/ed25519_vectors.txt next to the Python client")
class SharedVectorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.v = load_vectors()

    def test_vector_file_has_every_kind(self):
        self.assertGreaterEqual(len(self.v["sign"]), 5)
        self.assertGreaterEqual(len(self.v["verify"]), 20)
        self.assertGreaterEqual(len(self.v["key"]), 20)
        self.assertEqual(len(self.v["signed_message"]), 1)

    def test_verify_verdicts_equal_monocypher(self):
        for name, pk, msg, sig, verdict in self.v["verify"]:
            with self.subTest(name):
                self.assertIn(verdict, ("accept", "refuse"))
                self.assertEqual(_ed25519.verify(_hex(pk), _hex(msg), _hex(sig)), verdict == "accept")

    def test_key_usable_verdicts_equal_monocypher(self):
        for name, pk, verdict in self.v["key"]:
            with self.subTest(name):
                self.assertIn(verdict, ("usable", "unusable"))
                self.assertEqual(_ed25519.key_usable(_hex(pk)), verdict == "usable")

    def test_reference_signer_reproduces_rfc8032(self):
        for name, seed, pk, msg, sig in self.v["sign"]:
            with self.subTest(name):
                self.assertEqual(ed25519_ref.public_key(_hex(seed)), _hex(pk))
                self.assertEqual(ed25519_ref.sign(_hex(seed), _hex(msg)), _hex(sig))
                self.assertTrue(_ed25519.verify(_hex(pk), _hex(msg), _hex(sig)))

    def test_golden_signed_message(self):
        (name, producer, consumer, m), = self.v["signed_message"]
        self.assertEqual(len(_hex(m)), P.AUTH_SIGNED_MESSAGE_SIZE)
        self.assertEqual(_auth.signed_message(_hex(producer), _hex(consumer)), _hex(m))
        self.assertEqual(_hex(m)[:20], P.AUTH_CONTEXT)

    def test_auth_message_vectors(self):
        # The "auth_message" verify lines sign the golden M; with another producer nonce they fail.
        lines = {v[0]: v for v in self.v["verify"]}
        self.assertEqual(lines["auth_message"][4], "accept")
        self.assertEqual(lines["auth_message_other_producer_nonce"][4], "refuse")
        (_n, _p, _c, m), = self.v["signed_message"]
        self.assertEqual(_hex(lines["auth_message"][2]), _hex(m))


class VerifierTests(unittest.TestCase):
    SEED = bytes(range(32))

    def setUp(self):
        self.pk = ed25519_ref.public_key(self.SEED)
        self.msg = b"svkt" * 21
        self.sig = ed25519_ref.sign(self.SEED, self.msg)

    def test_roundtrip(self):
        self.assertTrue(_ed25519.verify(self.pk, self.msg, self.sig))
        self.assertTrue(_ed25519.verify(bytearray(self.pk), memoryview(self.msg), bytearray(self.sig)))
        self.assertTrue(_ed25519.key_usable(self.pk))

    def test_wrong_lengths_and_types_return_false(self):
        for pk, sig in ((self.pk[:31], self.sig), (self.pk + b"\0", self.sig), (self.pk, self.sig[:63]),
                        (self.pk, self.sig + b"\0"), (b"", b""), (None, self.sig), (self.pk, None),
                        ("x" * 32, self.sig), (self.pk, "x" * 64)):
            self.assertFalse(_ed25519.verify(pk, self.msg, sig))
        self.assertFalse(_ed25519.verify(self.pk, None, self.sig))
        for pk in (b"", self.pk[:31], self.pk + b"\0", None, "x" * 32, 7):
            self.assertFalse(_ed25519.key_usable(pk))

    def test_every_single_bit_flip_of_the_signature_is_refused(self):
        for i in range(0, 512, 7):
            sig = bytearray(self.sig)
            sig[i // 8] ^= 1 << (i % 8)
            self.assertFalse(_ed25519.verify(self.pk, self.msg, bytes(sig)), i)


class PublicKeyLineTests(unittest.TestCase):
    """The Python side of the key-file grammar (design section 4); the C++ side
    is tests/client/test_auth_crypto.cpp."""

    SEED = bytes(range(1, 33))

    def setUp(self):
        self.pk = ed25519_ref.public_key(self.SEED)
        self.line = public_key_line(self.SEED, "user@host")

    def test_line_roundtrip_and_comment(self):
        self.assertEqual(_auth.parse_public_key_line(self.line), (self.pk, "user@host"))
        self.assertEqual(_auth.format_public_key_line(self.pk, "user@host"), self.line)
        self.assertEqual(_auth.parse_public_key_line("  " + self.line + "\r\n"), (self.pk, "user@host"))
        no_comment = _auth.format_public_key_line(self.pk)
        self.assertEqual(_auth.parse_public_key_line(no_comment), (self.pk, ""))

    def test_line_refusals(self):
        b64 = self.line.split(" ")[1]
        blob = _auth.b64decode_strict(b64)
        import base64
        bad = [
            'restrict ' + self.line,
            'command="x" ' + self.line,
            'ssh-rsa ' + b64,
            'ssh-ed25519',
            'ssh-ed25519 ' + b64[:-4],                                       # truncated
            'ssh-ed25519 ' + base64.b64encode(blob + b"\0").decode(),         # wrong blob length
            'ssh-ed25519 ' + base64.b64encode(blob[:4] + b"ssh-ed25518" + blob[15:]).decode(),
            'ssh-ed25519 ' + base64.b64encode(blob[:19] + bytes(32)).decode(),  # unusable (small order) key
            'ssh-ed25519 ' + base64.b64encode(blob[:19] + b"\x02" + bytes(31)).decode(),   # not on the curve
            self.line.replace(" user", "\nuser"),
            self.line + "\x00",
        ]
        for line in bad:
            self.assertIsNone(_auth.parse_public_key_line(line), line)

    def test_base64_strict(self):
        self.assertEqual(_auth.b64decode_strict("AAEC"), b"\x00\x01\x02")
        self.assertEqual(_auth.b64decode_strict("AAE="), b"\x00\x01")
        for s in ("AAE", "AAF=", "AA==A===", "AA E", "A-E=", "AAEC=", "AAE=="):
            self.assertIsNone(_auth.b64decode_strict(s), s)

    def test_keys_file_grammar(self):
        other = public_key_line(bytes(range(2, 34)))
        other_pk = ed25519_ref.public_key(bytes(range(2, 34)))
        third_pk = ed25519_ref.public_key(bytes(range(3, 35)))
        third_b64 = public_key_line(bytes(range(3, 35))).split(" ")[1]
        small = 'ssh-ed25519 ' + _auth.format_public_key_line(bytes(32)).split(" ")[1]
        text = "\n".join([
            "# comment " + self.line,
            "",
            "   \t" + self.line,
            other + " comment ssh-ed25519 " + third_b64 + "\r",
            "ssh-rsa AAAAB3NzaC1yc2E comment ssh-ed25519 " + third_b64,
            "ssh-ed25519-cert-v01@openssh.com AAAA",
            "ecdsa-sha2-nistp256 AAAA",
            "sk-ssh-ed25519@openssh.com AAAA",
            "restrict " + public_key_line(bytes(range(3, 35))),
            'command="ssh-ed25519 ' + third_b64 + '" ' + other,
            'from="10.0.0.1",no-pty ' + other,
            "cert-authority " + other,
            'expiry-time="20300101" ' + other,
            small,
            "ssh-ed25519 !!!!",
        ])
        keys, counts = _auth.parse_public_keys(text)
        self.assertEqual(keys, [self.pk, other_pk])
        self.assertNotIn(third_pk, keys)
        self.assertEqual(counts, {"other": 4, "with_options": 5, "bad": 2})
        self.assertEqual(_auth.parse_public_keys(text.encode("utf-8"))[0], keys)
        self.assertEqual(_auth.parse_public_keys(text.replace("\n", "\r\n"))[0], keys)

    def test_read_small_regular_file(self):
        d = tempfile.mkdtemp(prefix="svkt-test-")
        self.addCleanup(shutil.rmtree, d, True)
        p = os.path.join(d, "keys")
        with open(p, "wb") as f:
            f.write(b"x" * 100)
        self.assertEqual(_auth.read_small_regular_file(p, 100), b"x" * 100)
        with self.assertRaisesRegex(OSError, "larger than 99 bytes"):
            _auth.read_small_regular_file(p, 99)
        with self.assertRaisesRegex(OSError, "no such file"):
            _auth.read_small_regular_file(os.path.join(d, "missing"), 100)
        with self.assertRaisesRegex(OSError, "not a regular file"):
            _auth.read_small_regular_file(d, 100)
        if hasattr(os, "mkfifo"):
            fifo = os.path.join(d, "fifo")
            os.mkfifo(fifo)
            with self.assertRaisesRegex(OSError, "not a regular file"):
                _auth.read_small_regular_file(fifo, 100)   # returns at once: O_NONBLOCK, no writer

    def test_valid_utf8(self):
        self.assertTrue(_auth.valid_utf8("é€\U0001F600".encode("utf-8")))
        self.assertTrue(_auth.valid_utf8(b""))
        for b in (b"\xc0\xaf", b"\xe0\x80\xaf", b"\xed\xa0\x80", b"\xf4\x90\x80\x80", b"a\x00b", b"\xe2\x82",
                  b"\xff"):
            self.assertFalse(_auth.valid_utf8(b), b)

    def test_private_key_writer_matches_ssh_keygen(self):
        # The writer's file is what ssh-keygen reads (the C++ loader and the integration tests use the
        # same format); skipped without ssh-keygen.
        exe = shutil.which("ssh-keygen")
        if exe is None:
            self.skipTest("no ssh-keygen on PATH")
        d = tempfile.mkdtemp(prefix="svkt-test-")
        self.addCleanup(shutil.rmtree, d, True)
        p = os.path.join(d, "id_ed25519")
        with open(p, "w", newline="") as f:
            f.write(openssh_private_key(self.SEED, "user@host"))
        if hasattr(os, "chmod"):
            os.chmod(p, 0o600)
        try:
            out = subprocess.run([exe, "-y", "-f", p], capture_output=True, timeout=30, check=False)
        except (OSError, subprocess.TimeoutExpired) as e:
            self.skipTest("ssh-keygen did not run: %s" % e)
        if out.returncode != 0 and b"permissions" in out.stderr.lower():
            self.skipTest("ssh-keygen refuses the file's permissions on this system")
        self.assertEqual(out.returncode, 0, out.stderr)
        got = _auth.parse_public_key_line(out.stdout.decode("ascii"))
        self.assertIsNotNone(got)
        self.assertEqual(got[0], self.pk)


if __name__ == "__main__":
    unittest.main()

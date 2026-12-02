"""Ed25519 signature verification (RFC 8032 section 5.1, SHA-512) for the key
method of consumer authentication (PROTOCOL 3.3).

Written from the description in RFC 8032 section 5.1 with Python integers
and extended twisted Edwards coordinates. It implements exactly the
verification rule of PROTOCOL 3.3, which is that of Monocypher 4.0.2 (the C++
producer's library), so both producers judge every input alike (checked by
the shared vectors in tests/common/ed25519_vectors.txt):

* ``R`` and ``A`` are decoded with ``y`` reduced mod p (a non-canonical
  ``y >= p`` is accepted), and ``x = 0`` with the sign bit set is taken as 0;
* ``S >= L`` is refused;
* accepted iff ``[8]([S]B - [k]A - R)`` is the identity (the cofactored
  equation), ``k = SHA-512(R . A . M) mod L``.

Not constant-time: it only sees public data (public keys, signatures,
nonces). Signing is not here (tests/ed25519_ref.py has a test-only signer).
"""

import hashlib

_P = 2**255 - 19
_L = 2**252 + 27742317777372353535851937790883648493
_D = (-121665 * pow(121666, _P - 2, _P)) % _P
_D2 = (2 * _D) % _P
_SQRT_M1 = pow(2, (_P - 1) // 4, _P)

_IDENTITY = (0, 1, 1, 0)


def _add(p, q):
    """Unified addition in extended coordinates (X, Y, Z, T), x = X/Z,
    y = Y/Z, x*y = T/Z (a = -1). Complete: also doubles and handles the
    identity and points of small order."""
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    a = (y1 - x1) * (y2 - x2) % _P
    b = (y1 + x1) * (y2 + x2) % _P
    c = t1 * _D2 * t2 % _P
    d = 2 * z1 * z2 % _P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % _P, g * h % _P, f * g % _P, e * h % _P)


def _double(p):
    x1, y1, z1, _t1 = p
    a = x1 * x1 % _P
    b = y1 * y1 % _P
    c = 2 * z1 * z1 % _P
    h = a + b
    e = h - (x1 + y1) * (x1 + y1)
    g = a - b
    f = c + g
    return (e * f % _P, g * h % _P, f * g % _P, e * h % _P)


def _neg(p):
    x, y, z, t = p
    return (-x % _P, y, z, -t % _P)


def _mul(s, p):
    """[s]p, double-and-add from the most significant bit (s >= 0)."""
    q = _IDENTITY
    for i in range(s.bit_length() - 1, -1, -1):
        q = _double(q)
        if (s >> i) & 1:
            q = _add(q, p)
    return q


def _is_identity(p):
    x, y, z, _t = p
    return x % _P == 0 and (y - z) % _P == 0


def _decode(b):
    """32 bytes -> point, or None if there is no x for the y (PROTOCOL 3.3
    decoding: y reduced mod p; x = 0 with the sign bit set is taken as 0)."""
    v = int.from_bytes(b, "little")
    sign = v >> 255
    y = (v & ((1 << 255) - 1)) % _P
    u = (y * y - 1) % _P
    w = (_D * y * y + 1) % _P      # never 0: -1/d is not a square mod p
    x2 = u * pow(w, _P - 2, _P) % _P
    if x2 == 0:
        x = 0
    else:
        x = pow(x2, (_P + 3) // 8, _P)
        if (x * x - x2) % _P != 0:
            x = x * _SQRT_M1 % _P
            if (x * x - x2) % _P != 0:
                return None
        if (x & 1) != sign:
            x = _P - x
    return (x, y, 1, x * y % _P)


def _gx():
    y = 4 * pow(5, _P - 2, _P) % _P
    return _decode(y.to_bytes(32, "little"))   # sign bit 0: the even x


_B = _gx()


def _bytes32(v):
    return isinstance(v, (bytes, bytearray, memoryview)) and len(v) == 32


def verify(public_key, message, signature):
    """True iff ``signature`` (64 bytes) is a valid Ed25519 signature of
    ``message`` by ``public_key`` (32 bytes) under the rule above. Returns
    False (never raises) for wrong types or lengths and for anything that does
    not decode."""
    try:
        if not _bytes32(public_key) or not isinstance(signature, (bytes, bytearray, memoryview)) \
                or len(signature) != 64:
            return False
        public_key = bytes(public_key)
        signature = bytes(signature)
        message = bytes(message)
        a = _decode(public_key)
        if a is None:
            return False
        r_bytes = signature[:32]
        r = _decode(r_bytes)
        if r is None:
            return False
        s = int.from_bytes(signature[32:], "little")
        if s >= _L:
            return False
        k = int.from_bytes(hashlib.sha512(r_bytes + public_key + message).digest(), "little") % _L
        q = _add(_mul(s, _B), _neg(_add(_mul(k, a), r)))
        q = _double(_double(_double(q)))
        return _is_identity(q)
    except Exception:  # noqa: BLE001 - a verifier answers, it does not raise
        return False


def key_usable(public_key):
    """True iff ``public_key`` (32 bytes) decodes, is canonically encoded
    (y < p) and is not of small order ([8]A is not the identity): the keys an
    allowed set may hold (PROTOCOL 3.3)."""
    try:
        if not _bytes32(public_key):
            return False
        v = int.from_bytes(bytes(public_key), "little") & ((1 << 255) - 1)
        if v >= _P:
            return False
        a = _decode(bytes(public_key))
        if a is None:
            return False
        return not _is_identity(_double(_double(_double(a))))
    except Exception:  # noqa: BLE001
        return False

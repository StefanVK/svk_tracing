"""Test-only Ed25519 key derivation and signing (RFC 8032 section 5.1.5 and
5.1.6), for the Python test consumer of the key method. Not shipped in the
package: not constant-time. Uses the curve arithmetic of svkt._ed25519; the
RFC 8032 section 7.1 vectors (tests/common/ed25519_vectors.txt, "sign" lines)
check the result byte for byte."""

import hashlib

from svkt import _ed25519 as E


def _encode(p):
    x, y, z, _t = p
    zi = pow(z, E._P - 2, E._P)
    x = x * zi % E._P
    y = y * zi % E._P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _expand(seed):
    if len(seed) != 32:
        raise ValueError("an Ed25519 seed is 32 bytes")
    h = hashlib.sha512(bytes(seed)).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def public_key(seed):
    """The 32-byte public key of a 32-byte seed (the private key of RFC 8032)."""
    a, _prefix = _expand(seed)
    return _encode(E._mul(a, E._B))


def sign(seed, message):
    """The 64-byte RFC 8032 signature of ``message`` by ``seed``."""
    a, prefix = _expand(seed)
    message = bytes(message)
    pk = _encode(E._mul(a, E._B))
    r = int.from_bytes(hashlib.sha512(prefix + message).digest(), "little") % E._L
    r_bytes = _encode(E._mul(r, E._B))
    k = int.from_bytes(hashlib.sha512(r_bytes + pk + message).digest(), "little") % E._L
    s = (r + k * a) % E._L
    return r_bytes + s.to_bytes(32, "little")

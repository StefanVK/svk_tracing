#!/usr/bin/env python3
"""Generates tests/common/ed25519_vectors.txt, the shared Ed25519 edge vectors of the consumer authentication.

Read by tests/client/test_auth_crypto.cpp (Monocypher, the C++ reference) and python/tests/test_ed25519.py (the
pure-Python verifier); both must agree with every line. The verdicts written here follow the verification rule of
PROTOCOL 3.3 as Monocypher 4.0.2 implements it (decode A and R with y reduced mod p and x = 0 kept when its sign bit
is set, refuse S >= L, accept iff [8]([S]B - [k]A - R) is the identity); the C++ test checks that Monocypher gives
exactly these verdicts, so a line where the two differ fails there, not silently here.

Self-contained (standard library only): the curve arithmetic and the signer below are written from the description
in RFC 8032 section 5.1, not copied from its sample code. Only the RFC 8032 section 7.1 test vectors are data from
outside, and the generator checks that its own signer reproduces them.

    python tests/common/gen_ed25519_vectors.py > tests/common/ed25519_vectors.txt

Deterministic: running it again gives the same file.
"""

import hashlib
import sys

P = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = (-121665 * pow(121666, P - 2, P)) % P
SQRT_M1 = pow(2, (P - 1) // 4, P)
IDENTITY = (0, 1)


def inv(x):
    return pow(x, P - 2, P)


def add(p1, p2):
    """Affine twisted Edwards addition (a = -1); complete for Ed25519."""
    x1, y1 = p1
    x2, y2 = p2
    t = D * x1 * x2 * y1 * y2 % P
    x3 = (x1 * y2 + x2 * y1) * inv(1 + t) % P
    y3 = (y1 * y2 + x1 * x2) * inv(1 - t) % P
    return (x3, y3)


def neg(p):
    return ((-p[0]) % P, p[1])


def mul(n, p):
    q = IDENTITY
    while n > 0:
        if n & 1:
            q = add(q, p)
        p = add(p, p)
        n >>= 1
    return q


def recover_x(y, sign):
    """x for y (already reduced mod p) with the given parity; None if there is no square root. x = 0 is kept when
    the sign bit is set (Monocypher; RFC 8032 would refuse)."""
    u = (y * y - 1) % P
    v = (D * y * y + 1) % P
    x2 = u * inv(v) % P
    if x2 == 0:
        return 0
    x = pow(x2, (P + 3) // 8, P)
    if (x * x - x2) % P != 0:
        x = x * SQRT_M1 % P
    if (x * x - x2) % P != 0:
        return None
    if (x & 1) != sign:
        x = P - x
    return x


def decode(b):
    """Point from 32 bytes as Monocypher decodes it (y reduced mod p, so non-canonical encodings decode)."""
    assert len(b) == 32
    n = int.from_bytes(b, "little")
    sign = n >> 255
    y = (n & ((1 << 255) - 1)) % P
    x = recover_x(y, sign)
    return None if x is None else (x, y)


def encode(p):
    x, y = p
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def encode_raw(y, sign):
    return (y | (sign << 255)).to_bytes(32, "little")


B = (recover_x(4 * inv(5) % P, 0), 4 * inv(5) % P)


def sha512_int(*parts):
    return int.from_bytes(hashlib.sha512(b"".join(parts)).digest(), "little")


def expand(seed):
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def public_key(seed):
    a, _ = expand(seed)
    return encode(mul(a, B))


def sign(seed, msg):
    a, prefix = expand(seed)
    pk = encode(mul(a, B))
    r = sha512_int(prefix, msg) % L
    rb = encode(mul(r, B))
    k = sha512_int(rb, pk, msg) % L
    s = (r + k * a) % L
    return rb + s.to_bytes(32, "little")


def verify(pk, msg, sig):
    """The rule of PROTOCOL 3.3 steps 2-4 (cofactored), as Monocypher 4.0.2 applies it."""
    if len(pk) != 32 or len(sig) != 64:
        return False
    a = decode(pk)
    r = decode(sig[:32])
    s = int.from_bytes(sig[32:], "little")
    if a is None or r is None or s >= L:
        return False
    k = sha512_int(sig[:32], pk, msg) % L
    q = add(add(mul(s, B), neg(mul(k, a))), neg(r))
    return mul(8, q) == IDENTITY


def verify_cofactorless(pk, msg, sig):
    a = decode(pk)
    r = decode(sig[:32])
    s = int.from_bytes(sig[32:], "little")
    if a is None or r is None or s >= L:
        return False
    k = sha512_int(sig[:32], pk, msg) % L
    return add(add(mul(s, B), neg(mul(k, a))), neg(r)) == IDENTITY


def key_usable(pk):
    n = int.from_bytes(pk, "little")
    if (n & ((1 << 255) - 1)) >= P:
        return False  # non-canonical
    a = decode(pk)
    return a is not None and mul(8, a) != IDENTITY


# RFC 8032 section 7.1 (seed, public key, message, signature).
RFC = [
    ("rfc8032_test1",
     "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
     "",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46b"
     "d25bf5f0595bbe24655141438e7a100b"),
    ("rfc8032_test2",
     "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
     "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
     "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c"
     "387b2eaeb4302aeeb00d291612bb0c00"),
    ("rfc8032_test3",
     "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
     "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
     "af82",
     "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc659"
     "4a7c15e9716ed28dc027beceea1ec40a"),
    ("rfc8032_test1024",
     "f5e5767cf153319517630f226876b86c8160cc583bc013744c6bf255f5cc0ee5",
     "278117fc144c72340f67d0f2316e8386ceffbf2b2428c9c51fef7c597f1d426e",
     "08b8b2b733424243760fe426a4b54908632110a66c2f6591eabd3345e3e4eb98fa6e264bf09efe12ee50f8f54e9f77b1"
     "e355f6c50544e23fb1433ddf73be84d879de7c0046dc4996d9e773f4bc9efe5738829adb26c81b37c93a1b270b20329d"
     "658675fc6ea534e0810a4432826bf58c941efb65d57a338bbd2e26640f89ffbc1a858efcb8550ee3a5e1998bd177e93a"
     "7363c344fe6b199ee5d02e82d522c4feba15452f80288a821a579116ec6dad2b3b310da903401aa62100ab5d1a36553e"
     "06203b33890cc9b832f79ef80560ccb9a39ce767967ed628c6ad573cb116dbefefd75499da96bd68a8a97b928a8bbc10"
     "3b6621fcde2beca1231d206be6cd9ec7aff6f6c94fcd7204ed3455c68c83f4a41da4af2b74ef5c53f1d8ac70bdcb7ed1"
     "85ce81bd84359d44254d95629e9855a94a7c1958d1f8ada5d0532ed8a5aa3fb2d17ba70eb6248e594e1a2297acbbb39d"
     "502f1a8c6eb6f1ce22b3de1a1f40cc24554119a831a9aad6079cad88425de6bde1a9187ebb6092cf67bf2b13fd65f270"
     "88d78b7e883c8759d2c4f5c65adb7553878ad575f9fad878e80a0c9ba63bcbcc2732e69485bbc9c90bfbd62481d9089b"
     "eccf80cfe2df16a2cf65bd92dd597b0707e0917af48bbb75fed413d238f5555a7a569d80c3414a8d0859dc65a46128ba"
     "b27af87a71314f318c782b23ebfe808b82b0ce26401d2e22f04d83d1255dc51addd3b75a2b1ae0784504df543af8969b"
     "e3ea7082ff7fc9888c144da2af58429ec96031dbcad3dad9af0dcbaaaf268cb8fcffead94f3c7ca495e056a9b47acdb7"
     "51fb73e666c6c655ade8297297d07ad1ba5e43f1bca32301651339e22904cc8c42f58c30c04aafdb038dda0847dd988d"
     "cda6f3bfd15c4b4c4525004aa06eeff8ca61783aacec57fb3d1f92b0fe2fd1a85f6724517b65e614ad6808d6f6ee34df"
     "f7310fdc82aebfd904b01e1dc54b2927094b2db68d6f903b68401adebf5a7e08d78ff4ef5d63653a65040cf9bfd4aca7"
     "984a74d37145986780fc0b16ac451649de6188a7dbdf191f64b5fc5e2ab47b57f7f7276cd419c17a3ca8e1b939ae49e4"
     "88acba6b965610b5480109c8b17b80e1b7b750dfc7598d5d5011fd2dcc5600a32ef5b52a1ecc820e308aa342721aac09"
     "43bf6686b64b2579376504ccc493d97e6aed3fb0f9cd71a43dd497f01f17c0e2cb3797aa2a2f256656168e6c496afc5f"
     "b93246f6b1116398a346f1a641f3b041e989f7914f90cc2c7fff357876e506b50d334ba77c225bc307ba537152f3f161"
     "0e4eafe595f6d9d90d11faa933a15ef1369546868a7f3a45a96768d40fd9d03412c091c6315cf4fde7cb68606937380d"
     "b2eaaa707b4c4185c32eddcdd306705e4dc1ffc872eeee475a64dfac86aba41c0618983f8741c5ef68d3a101e8a3b8ca"
     "c60c905c15fc910840b94c00a0b9d0",
     "0aab4c900501b3e24d7cdf4663326a3a87df5e4843b2cbdb67cbf6e460fec350aa5371b1508f9f4528ecea23c436d94b"
     "5e8fcd4f681e30a6ac00a9704a188a03"),
    ("rfc8032_test_sha_abc",
     "833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
     "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
     "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd"
     "454d4423643ce80e2a9ac94fa54ca49f",
     "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b58909351fc9ac90b3ecfdfbc7c66431e030"
     "3dca179c138ac17ad9bef1177331a704"),
]

AUTH_CONTEXT = b"SVKT-AUTH-ED25519-1\x00"


def hx(b):
    return b.hex() if b else "-"


def flip(b, byte, bit):
    a = bytearray(b)
    a[byte] ^= 1 << bit
    return bytes(a)


def find_order8_point():
    y = 2
    while True:
        x = recover_x(y, 0)
        if x is not None:
            t = mul(L, (x, y))  # the torsion component
            if mul(4, t) != IDENTITY:
                return t
        y += 1


def main():
    out = []
    w = out.append
    w("# Shared Ed25519 edge vectors of the consumer authentication (PROTOCOL 3.3, design section 3.4).")
    w("# Generated by tests/common/gen_ed25519_vectors.py; do not edit by hand. Read by")
    w("# tests/client/test_auth_crypto.cpp (Monocypher) and python/tests/test_ed25519.py; both must agree with every")
    w("# line. Fields are separated by one space; byte strings are lowercase hex, '-' is the empty string.")
    w("#   sign NAME SEED PUBLIC_KEY MESSAGE SIGNATURE        RFC 8032 key derivation and signature from the seed")
    w("#   verify NAME PUBLIC_KEY MESSAGE SIGNATURE accept|refuse")
    w("#   key NAME PUBLIC_KEY usable|unusable                 decodes, canonical (y < p), not of small order")
    w("#   signed_message NAME PRODUCER_NONCE CONSUMER_NONCE M  M = context (20 bytes) . producer . consumer nonce")

    # RFC 8032 7.1: the signer here must reproduce them.
    for name, seed, pk, msg, sig in RFC:
        seed_b, pk_b, msg_b, sig_b = (bytes.fromhex(x) for x in (seed, pk, msg, sig))
        assert public_key(seed_b) == pk_b, name
        assert sign(seed_b, msg_b) == sig_b, name
        assert verify(pk_b, msg_b, sig_b), name
        w("sign %s %s %s %s %s" % (name, seed, pk, hx(msg_b), sig))
    for name, seed, pk, msg, sig in RFC:
        w("verify %s %s %s %s accept" % (name, pk, hx(bytes.fromhex(msg)), sig))

    def case(name, pk, msg, sig, expect=None):
        v = verify(pk, msg, sig)
        if expect is not None:
            assert v == expect, (name, v)
        w("verify %s %s %s %s %s" % (name, pk.hex(), hx(msg), sig.hex(), "accept" if v else "refuse"))

    # Bit flips in message, signature (R and S) and key.
    _, _, pk2, msg2, sig2 = RFC[1]
    pk2, msg2, sig2 = bytes.fromhex(pk2), bytes.fromhex(msg2), bytes.fromhex(sig2)
    _, _, pk3, msg3, sig3 = RFC[2]
    pk3, msg3, sig3 = bytes.fromhex(pk3), bytes.fromhex(msg3), bytes.fromhex(sig3)
    case("flip_message_bit0", pk2, flip(msg2, 0, 0), sig2, False)
    case("flip_message_bit7", pk3, flip(msg3, 1, 7), sig3, False)
    case("flip_signature_r_byte0", pk2, msg2, flip(sig2, 0, 0), False)
    case("flip_signature_r_byte17", pk3, msg3, flip(sig3, 17, 3), False)
    case("flip_signature_s_byte32", pk2, msg2, flip(sig2, 32, 0), False)
    case("flip_signature_s_byte50", pk3, msg3, flip(sig3, 50, 5), False)
    case("flip_key_byte0", flip(pk2, 0, 0), msg2, sig2, False)
    case("flip_key_byte31_sign", flip(pk3, 31, 7), msg3, sig3, False)
    case("flip_key_byte20", flip(pk3, 20, 2), msg3, sig3, False)

    # S >= L: S + L of a valid signature, and S with high bits set.
    s2 = int.from_bytes(sig2[32:], "little")
    case("s_plus_l", pk2, msg2, sig2[:32] + (s2 + L).to_bytes(32, "little"), False)
    case("s_bit255_set", pk2, msg2, sig2[:32] + (s2 | (1 << 255)).to_bytes(32, "little"), False)
    case("s_bit253_set", pk2, msg2, sig2[:32] + (s2 | (1 << 253)).to_bytes(32, "little"), False)
    case("s_equal_l", pk2, msg2, sig2[:32] + L.to_bytes(32, "little"), False)

    # Constructed cases with a fixed key of our own (seed = SHA-512 of a label, first 32 bytes).
    seed = hashlib.sha512(b"svkt ed25519 edge vectors").digest()[:32]
    a, _ = expand(seed)
    pk = public_key(seed)
    msg = b"SVKT edge vector"
    w("sign svkt_fixed_key %s %s %s %s" % (seed.hex(), pk.hex(), hx(msg), sign(seed, msg).hex()))
    case("svkt_fixed_key", pk, msg, sign(seed, msg), True)

    # A small-order point added to R, S computed with the private scalar: accepted only by the cofactored rule.
    t8 = find_order8_point()
    r = sha512_int(b"svkt small order r") % L
    rb = encode(add(mul(r, B), t8))
    k = sha512_int(rb, pk, msg) % L
    sig = rb + ((r + k * a) % L).to_bytes(32, "little")
    assert not verify_cofactorless(pk, msg, sig)
    case("small_order_point_added_to_r", pk, msg, sig, True)

    # R = identity (r = 0), canonical 01 00..00 and non-canonical y = 1 + p (EE FF..FF 7F); S = k a mod L.
    for name, rb in (("r_identity_canonical", encode_raw(1, 0)), ("r_identity_noncanonical", encode_raw(1 + P, 0))):
        k = sha512_int(rb, pk, msg) % L
        case(name, pk, msg, rb + (k * a % L).to_bytes(32, "little"), True)

    # The decoding rule "x = 0 with the sign bit set is taken as x = 0" (PROTOCOL 3.3; RFC 8032 5.1.3 would refuse
    # such an encoding). The only points with x = 0 are the identity (y = 1) and the point of order 2 (y = p - 1);
    # their sign-bit encodings are 01 00..00 80, EE FF..FF FF (y = 1 + p) and EC FF..FF FF. As R, with S = k a mod L,
    # [S]B - [k]A - R = -R has small order, so the cofactored rule accepts, but only if R decodes. As A (small order,
    # never usable as a key, but the primitive must still decode it alike), R = identity and S = 0 give
    # [8](-[k]A) = identity: accepted iff A decodes. A decoder that refuses these encodings fails every such line.
    for name, rb in (("r_identity_sign_bit", encode_raw(1, 1)),
                     ("r_identity_noncanonical_sign_bit", encode_raw(1 + P, 1)),
                     ("r_order2_canonical", encode_raw(P - 1, 0)),
                     ("r_order2_sign_bit", encode_raw(P - 1, 1))):
        assert decode(rb) is not None and decode(rb)[0] == 0
        k = sha512_int(rb, pk, msg) % L
        case(name, pk, msg, rb + (k * a % L).to_bytes(32, "little"), True)
    for name, ab in (("small_order_key_identity_sign_bit", encode_raw(1, 1)),
                     ("small_order_key_identity_noncanonical_sign_bit", encode_raw(1 + P, 1)),
                     ("small_order_key_order2_sign_bit", encode_raw(P - 1, 1))):
        assert decode(ab) is not None and decode(ab)[0] == 0
        case(name + "_zero_signature", ab, msg, encode_raw(1, 0) + bytes(32), True)

    # R that does not decode (no square root for x): the smallest such y.
    y = 2
    while recover_x(y, 0) is not None:
        y += 1
    sig_ok = sign(seed, msg)
    case("r_not_on_curve", pk, msg, encode_raw(y, 0) + sig_ok[32:], False)
    case("key_not_on_curve", encode_raw(y, 0), msg, sig_ok, False)

    # The all-zero key (y = 0: a point of order 4) with R = 00..00 and S = 0: the primitive accepts any message;
    # ed25519_key_usable refuses the key, so no producer ever has it in its allowed set.
    zero = bytes(32)
    case("zero_key_zero_signature", zero, msg, zero + zero, True)
    case("zero_key_zero_signature_empty_message", zero, b"", zero + zero, True)

    # The authentication message M of PROTOCOL 3.3 and a signature over it; replayed with another producer nonce.
    pn = bytes(range(0x00, 0x20))
    cn = bytes(range(0xA0, 0xC0))
    m = AUTH_CONTEXT + pn + cn
    assert len(m) == 84
    w("signed_message svkt_golden %s %s %s" % (pn.hex(), cn.hex(), m.hex()))
    case("auth_message", pk, m, sign(seed, m), True)
    m2 = AUTH_CONTEXT + flip(pn, 5, 1) + cn
    case("auth_message_other_producer_nonce", pk, m2, sign(seed, m), False)

    # key_usable cases.
    def key(name, b, expect):
        assert key_usable(b) == expect, name
        w("key %s %s %s" % (name, b.hex(), "usable" if expect else "unusable"))

    for name, _, pkx, _, _ in RFC:
        key(name, bytes.fromhex(pkx), True)
    key("svkt_fixed_key", pk, True)
    # The 8 points of small order (multiples of a point of order 8), canonical, plus every other encoding that
    # decodes to them: sign bit set where x = 0, and y + p where that still fits in 255 bits.
    seen = set()
    for i in range(8):
        pt = mul(i, t8)
        x, yy = pt
        encs = [("canonical", encode(pt))]
        if x == 0:
            encs.append(("sign_bit", encode_raw(yy, 1)))
        if yy + P < 2**255:
            encs.append(("y_plus_p", encode_raw(yy + P, x & 1)))
            if x == 0:
                encs.append(("y_plus_p_sign_bit", encode_raw(yy + P, 1)))
        for label, b in encs:
            if b in seen:
                continue
            seen.add(b)
            assert decode(b) == pt
            key("small_order_%d_%s" % (i, label), b, False)
    # A non-canonical encoding (y + p) of a point that is neither small order nor undecodable.
    y = 2
    while y < 19 and not (recover_x(y, 0) is not None and mul(8, decode(encode_raw(y, 0))) != IDENTITY):
        y += 1
    if y < 19:
        b = encode_raw(y + P, 0)
        assert decode(b) is not None and mul(8, decode(b)) != IDENTITY
        key("noncanonical_y_plus_p_of_valid_point", b, False)
        key("canonical_of_that_point", encode_raw(y, 0), True)
    else:
        sys.exit("no y < 19 on the curve outside the small-order subgroup")
    y = 2
    while recover_x(y, 0) is not None:
        y += 1
    key("not_on_curve", encode_raw(y, 0), False)
    key("all_ones", b"\xff" * 32, False)
    key("flipped_rfc_key", flip(pk2, 0, 0), key_usable(flip(pk2, 0, 0)))

    sys.stdout.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()

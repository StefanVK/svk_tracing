"""SVKT wire protocol constants and small (de)serialisation helpers.

Mirrors ``src/common/svkt/protocol.hpp``; the normative description is
``docs/PROTOCOL.md``. Everything is little-endian and byte-packed.
"""

import struct

STREAM_MAGIC = b"SVKT"
FILE_MAGIC = b"SVKTFILE"
ANNOUNCE_MAGIC = b"SVKTANN1"
VERSION = 1
MINOR_REVISION = 4          # 1: TRACK_ASYNC, 2: severity flag bits, 3: SystemInfo, 4: authentication (PROTOCOL 10)
DEFAULT_PORT = 47474
PORT_RANGE = 16
DISCOVERY_PORT = 47473
DISCOVERY_GROUP = "239.255.47.73"
MAX_RECORD_BODY = 0xFFFF
MAX_TEXT_BYTES = 4096
EVENTS_SPLIT_SIZE = 256 * 1024
FLOW_DEPTH_INNERMOST = 0xFFFF
MAX_MESSAGE_SIZE = 16 * 1024 * 1024
STREAM_HEADER_SIZE = 8
FILE_HEADER_SIZE = 16

ROLE_PRODUCER = 0
ROLE_CONSUMER = 1

# Producer -> consumer messages
MSG_HELLO = 0x01
MSG_CLOCK_SYNC = 0x02
MSG_STRING_DEF = 0x03
MSG_SOURCE_LOC_DEF = 0x04
MSG_TRACK_DEF = 0x05
MSG_EVENTS = 0x06
MSG_DROPPED = 0x07
MSG_HISTORY_BEGIN = 0x08
MSG_HISTORY_END = 0x09
MSG_TRACK_END = 0x0A
MSG_PONG = 0x0B
MSG_RESPONSE = 0x0C
MSG_GOODBYE = 0x0D
MSG_ERROR = 0x0E
MSG_TIER_COVERAGE = 0x0F
MSG_SYSTEM_INFO = 0x10       # revision 3
MSG_AUTH_REQUEST = 0x11      # revision 4 (PROTOCOL 3.3); never stored in files
# File only
MSG_TIME_OFFSET = 0x20
MSG_STREAM_ALIGNMENT = 0x21
# Consumer -> producer
MSG_PING = 0x81
MSG_SAVE_REQUEST = 0x82
MSG_SET_STREAM_LEVEL = 0x83
MSG_BYE = 0x84
MSG_AUTH_RESPONSE = 0x85     # revision 4 (PROTOCOL 3.3)

# Event record kinds
REC_ZONE = 1
REC_INSTANT = 2
REC_COUNTER = 3
REC_MESSAGE = 4
REC_FRAME = 5
REC_FLOW = 6
REC_FIBER_SLICE = 7
REC_OPEN_ZONE = 8

TRACK_THREAD = 0
TRACK_FIBER = 1
TRACK_CUSTOM = 2
TRACK_ASYNC = 3             # one operation of a group, fiber-like (PROTOCOL 4); not sent by Python

FLOW_BEGIN = 1
FLOW_STEP = 2
FLOW_END = 3

ARG_I64 = 1
ARG_U64 = 2
ARG_F64 = 3
ARG_BOOL = 4
ARG_STR_INLINE = 5
ARG_STR_ID = 6

SAVE_NATIVE = 0
SAVE_CHROME_JSON = 1

ERR_BUSY = 1
ERR_VERSION_MISMATCH = 2
ERR_PROTOCOL = 3
ERR_AUTH_REQUIRED = 4        # the consumer did not authenticate (or not in time); revision 4
ERR_AUTH_FAILED = 5          # an AuthResponse was refused
ERR_AUTH_UNAVAILABLE = 6     # the AuthResponse was not checked: throttled, or no verdict in time

# Authentication (revision 4, PROTOCOL 3.3)
AUTH_PASSWORD = 1            # AuthMethod ids
AUTH_TOKEN = 2
AUTH_ED25519 = 3
AUTH_NONCE_SIZE = 32
AUTH_PUBLIC_KEY_SIZE = 32
AUTH_SIGNATURE_SIZE = 64
MAX_AUTH_USER_BYTES = 256
MAX_AUTH_PASSWORD_BYTES = 1024
MAX_AUTH_TOKEN_BYTES = 4096
MAX_AUTH_RESPONSE_SIZE = 8192    # largest value of the size field of an AuthResponse
# Domain separation of the signed message M = AUTH_CONTEXT (20 bytes, with the 0x00) + nonce + consumer nonce
AUTH_CONTEXT = b"SVKT-AUTH-ED25519-1\x00"
AUTH_SIGNED_MESSAGE_SIZE = len(AUTH_CONTEXT) + 2 * AUTH_NONCE_SIZE   # 84

RESP_OK = 0
RESP_REFUSED = 1
RESP_FAILED = 2

CAP_SAVE_REQUEST = 1 << 0
CAP_SET_STREAM_LEVEL = 1 << 1
CAP_OPEN_ZONES = 1 << 2
CAP_PING_PONG = 1 << 3

FLAG_HAS_ARGS = 0x0001
FLAG_TRUNCATED = 0x0002
FLAG_HAS_FLOWS = 0x0004
FLAG_CROSS_CONTEXT = 0x0008
# Severity: bits 4-5 of the flags of every record kind that has flags (revision 2).
FLAG_SEVERITY_SHIFT = 4
FLAG_SEVERITY_MASK = 0x0030

# Severities (PROTOCOL 5.1). 3 is reserved (consumers show it as Error); never sent.
SEVERITY_INFO = 0
SEVERITY_WARNING = 1
SEVERITY_ERROR = 2

LEVEL_DETAIL = 0
LEVEL_NORMAL = 1
LEVEL_IMPORTANT = 2
LEVEL_CRITICAL = 3

U64_MASK = (1 << 64) - 1

# Pre-compiled struct packers (little-endian, no padding).
S_U8 = struct.Struct("<B")
S_U16 = struct.Struct("<H")
S_U32 = struct.Struct("<I")
S_U64 = struct.Struct("<Q")
S_I64 = struct.Struct("<q")
S_F64 = struct.Struct("<d")
S_MSG_HDR = struct.Struct("<IB")          # u32 size, u8 type
S_REC_HDR = struct.Struct("<BH")          # u8 kind, u16 body_size
S_STREAM_HDR = struct.Struct("<4sHH")     # magic, version, role


def utf8_truncate(data, max_bytes):
    """Largest prefix of the UTF-8 byte string ``data`` that is <= max_bytes and
    does not split a code point. Returns (bytes, truncated)."""
    if len(data) <= max_bytes:
        return data, False
    n = max_bytes
    # Step back over continuation bytes (10xxxxxx) so we cut before a lead byte.
    while n > 0 and (data[n] & 0xC0) == 0x80:
        n -= 1
    return data[:n], True


def encode_text(text, max_bytes=MAX_TEXT_BYTES):
    """str -> (utf-8 bytes truncated on a code point boundary, truncated flag).
    Lone surrogates (possible in Python strings) are replaced, never emitted."""
    if text.__class__ is not str:
        text = str(text)
    b = text.encode("utf-8", "replace")
    return utf8_truncate(b, max_bytes)


def pack_str(text, max_bytes=MAX_TEXT_BYTES):
    """Wire ``str``: u16 length + UTF-8 bytes. Returns (bytes, truncated)."""
    b, trunc = encode_text(text, min(max_bytes, 0xFFFF))
    return S_U16.pack(len(b)) + b, trunc


def splitmix64(x):
    """Normative splitmix64 (PROTOCOL 5.4), mod 2^64."""
    z = (x + 0x9E3779B97F4A7C15) & U64_MASK
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & U64_MASK
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & U64_MASK
    return z ^ (z >> 31)


def make_flow_id(instance_id, counter):
    """new_flow_id() = splitmix64(instance_id) + counter * 0x9E3779B97F4A7C15 (mod 2^64)."""
    return (splitmix64(instance_id) + counter * 0x9E3779B97F4A7C15) & U64_MASK


def stream_header(role):
    return S_STREAM_HDR.pack(STREAM_MAGIC, VERSION, role)


def file_header():
    return FILE_MAGIC + struct.pack("<HHI", VERSION, 0, 0)


def frame(msg_type, payload=b""):
    """A complete framed message: u32 size (type + payload) · u8 type · payload."""
    return S_MSG_HDR.pack(len(payload) + 1, msg_type) + payload

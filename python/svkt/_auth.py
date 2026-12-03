"""Optional consumer authentication (PROTOCOL 3.3): configuration checks,
OpenSSH public keys, the parsing of ``AuthResponse``, the per-method throttle
and the ``svkt-auth`` worker thread that runs the checks.

The server thread (``_server.py``) owns the connections; it frames the one
``AuthResponse`` of a connection, applies the checks that need no secret
(:func:`parse_response`), takes a token of the method's bucket
(:class:`Throttle`) and hands a job to :class:`AuthWorker`. The worker runs
the application's callback, the digest compare of a fixed credential, or the
key check (keys file, membership, signature), one job at a time, and leaves a
verdict that the server thread collects on its next pass. The server thread
never waits for it, so neither a slow callback nor a 5 ms Ed25519
verification delays streaming to connected consumers.

Fixed credentials are kept only as SHA-512 digests and compared with
``hmac.compare_digest`` (both fields of a pair always). Python strings cannot
be wiped: the configured values are dropped after validation and the bytes a
job holds are dropped after the check, nothing more.
"""

import base64
import binascii
import collections
import hashlib
import hmac
import os
import stat
import struct
import sys
import threading
import time

from . import _ed25519
from . import _proto as P

METHOD_NAMES = {P.AUTH_PASSWORD: "password", P.AUTH_TOKEN: "token", P.AUTH_ED25519: "key"}
KEYS_FILE_MAX_BYTES = 64 * 1024
PENDING_INPUT_MAX = 16 * 1024      # input buffered from a connection before its verdict
DEFAULT_BUDGET = 5
DEFAULT_REFILL_S = 1.0
DEFAULT_TIMEOUT_S = 10.0
PENDING_PER_SOURCE = 2             # on a bind address that is not loopback

# Verdicts of the worker.
OK = "ok"
REFUSED = "refused"
NOT_MEMBER = "not_member"          # key method: the key is not in the allowed set (nothing verified)
EXCEPTION = "exception"            # the callback raised: refused

AUTH_FAILED_TEXT = "authentication failed"
THROTTLED_TEXT = "too many failed authentication attempts; try again in a few seconds"
TIMED_OUT_TEXT = "authentication timed out"
NOT_IN_TIME_TEXT = "the credentials could not be checked in time"

_KEY_TYPE = b"ssh-ed25519"
_BLOB_PREFIX = struct.pack(">I", len(_KEY_TYPE)) + _KEY_TYPE + struct.pack(">I", 32)   # + 32 key bytes
_CERT_SUFFIX = b"-cert-v01@openssh.com"


def methods_text(methods):
    """'password, token, key' for the offered method ids."""
    return ", ".join(METHOD_NAMES.get(m, "method %d" % m) for m in methods)


def too_old_text(methods):
    return ("authentication required (%s): this consumer is too old to authenticate (needs protocol "
            "revision 4); update svkt / svkt_viewer" % methods_text(methods))


# --------------------------------------------------------------------------- primitives
def valid_utf8(b):
    """Strict UTF-8 (no overlong forms, no surrogates, at most U+10FFFF; Python's
    decoder refuses all of them) without U+0000."""
    if b"\x00" in b:
        return False
    try:
        bytes(b).decode("utf-8", "strict")
    except UnicodeDecodeError:
        return False
    return True


def digest(b):
    return hashlib.sha512(bytes(b)).digest()


def random_nonce(n=P.AUTH_NONCE_SIZE):
    """n bytes from the OS CSPRNG, never blocking. Linux: getrandom() without
    blocking (BlockingIOError: the pool is not initialised yet, early boot);
    elsewhere os.urandom(). Raises OSError (BlockingIOError included) when no
    random bytes are available; never returns all zero bytes."""
    getrandom = getattr(os, "getrandom", None)
    if getrandom is not None and sys.platform.startswith("linux"):
        out = b""
        while len(out) < n:
            try:
                out += getrandom(n - len(out), os.GRND_NONBLOCK)
            except InterruptedError:
                continue
    else:
        out = os.urandom(n)
    if len(out) != n or not any(out):
        raise OSError("no random bytes")
    return out


def signed_message(producer_nonce, consumer_nonce):
    """M = context (20 bytes, with the 0x00) . producer nonce . consumer nonce (84 bytes)."""
    return P.AUTH_CONTEXT + bytes(producer_nonce) + bytes(consumer_nonce)


def b64decode_strict(s):
    """Standard alphabet, padding required, canonical (unused bits zero). None if not."""
    if isinstance(s, str):
        try:
            s = s.encode("ascii")
        except UnicodeEncodeError:
            return None
    s = bytes(s)
    if len(s) % 4:
        return None
    try:
        out = base64.b64decode(s, validate=True)
    except (binascii.Error, ValueError):
        return None
    if base64.b64encode(out) != s:
        return None
    return out


# --------------------------------------------------------------------------- OpenSSH public keys
def _split_field(s):
    """(first run of non-blank bytes after leading blanks, rest)."""
    i = 0
    while i < len(s) and s[i] in b" \t":
        i += 1
    j = i
    while j < len(s) and s[j] not in b" \t":
        j += 1
    return s[i:j], s[j:]


def _key_from_blob_b64(b64):
    blob = b64decode_strict(b64)
    if blob is None or len(blob) != len(_BLOB_PREFIX) + 32 or not blob.startswith(_BLOB_PREFIX):
        return None
    key = blob[len(_BLOB_PREFIX):]
    return key if _ed25519.key_usable(key) else None


def _other_key_type(f):
    if len(f) > len(_CERT_SUFFIX) and f.endswith(_CERT_SUFFIX):
        return True
    if f in (b"ssh-rsa", b"ssh-dss", b"ssh-ed448"):
        return True
    return f.startswith(b"ecdsa-sha2-") or f.startswith(b"sk-")


def parse_public_key_line(line):
    """Exactly ``ssh-ed25519 <base64> [comment]`` (no options; blanks and CR / LF
    around the line ignored) holding a usable key -> (key, comment), else None."""
    if isinstance(line, str):
        try:
            line = line.encode("utf-8")
        except UnicodeEncodeError:
            return None
    line = bytes(line).strip(b" \t\r\n")
    if b"\r" in line or b"\n" in line or b"\x00" in line:
        return None
    kind, rest = _split_field(line)
    if kind != _KEY_TYPE:
        return None
    b64, rest = _split_field(rest)
    if not b64:
        return None
    key = _key_from_blob_b64(b64)
    if key is None:
        return None
    return key, rest.lstrip(b" \t").decode("utf-8", "replace")


def format_public_key_line(key, comment=""):
    line = "ssh-ed25519 " + base64.b64encode(_BLOB_PREFIX + bytes(key)).decode("ascii")
    return line + " " + comment if comment else line


def parse_public_keys(text):
    """authorized_keys text (bytes or str) -> (keys, counts): the usable keys of
    unrestricted ``ssh-ed25519`` lines, and the counts of skipped lines
    {"other": other key types, "with_options": lines with options (skipped
    whole: SVKT cannot honour sshd's restrictions), "bad": ssh-ed25519 lines
    whose key is malformed or unusable}. The grammar is PROTOCOL-normative for
    both producers (design section 4)."""
    if isinstance(text, str):
        text = text.encode("utf-8", "surrogateescape")
    keys = []
    counts = {"other": 0, "with_options": 0, "bad": 0}
    for line in bytes(text).split(b"\n"):
        if line.endswith(b"\r"):
            line = line[:-1]
        line = line.lstrip(b" \t")
        if not line or line.startswith(b"#"):
            continue
        kind, rest = _split_field(line)
        if kind == _KEY_TYPE:
            key = _key_from_blob_b64(_split_field(rest)[0])
            if key is None:
                counts["bad"] += 1
            else:
                keys.append(key)
        elif _other_key_type(kind):
            counts["other"] += 1
        else:
            counts["with_options"] += 1
    return keys, counts


def file_has_key(text, key):
    """True if ``key`` (32 bytes) is one of the keys parse_public_keys(text)
    returns, decided from the bytes alone: the strict base64 decode is
    canonical, so a line holds the key exactly when its base64 field equals
    the encoding of the key's blob. The curve check (key_usable) runs once, for
    a matching key only, not once per line: a key attempt costs a read and a
    scan of the file, not a parse of every key in it (a key that is not allowed
    uses no budget)."""
    if isinstance(text, str):
        text = text.encode("utf-8", "surrogateescape")
    key = bytes(key)
    if len(key) != 32:
        return False
    want = base64.b64encode(_BLOB_PREFIX + key)
    for line in bytes(text).split(b"\n"):
        if want not in line:
            continue
        if line.endswith(b"\r"):
            line = line[:-1]
        line = line.lstrip(b" \t")
        if not line or line.startswith(b"#"):
            continue
        kind, rest = _split_field(line)
        if kind == _KEY_TYPE and _split_field(rest)[0] == want:
            return _ed25519.key_usable(key)
    return False


def read_small_regular_file(path, max_bytes):
    """The bytes of a regular file of at most max_bytes, never blocking on a
    FIFO or device. Raises OSError with a short reason otherwise; a larger file
    is refused, never cut."""
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_CLOEXEC", 0) \
        | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOINHERIT", 0)
    try:
        fd = os.open(path, flags)
    except FileNotFoundError:
        raise OSError("no such file")
    except IsADirectoryError:
        raise OSError("not a regular file")
    except OSError as e:
        if os.path.isdir(path):
            raise OSError("not a regular file")
        raise OSError("cannot open (%s)" % (e.strerror or e.__class__.__name__))
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise OSError("not a regular file")
        if st.st_size > max_bytes:
            raise OSError("larger than %d bytes" % max_bytes)
        chunks = []
        n = 0
        while n <= max_bytes:
            b = os.read(fd, max_bytes + 1 - n)
            if not b:
                break
            chunks.append(b)
            n += len(b)
        if n > max_bytes:
            raise OSError("larger than %d bytes" % max_bytes)
        return b"".join(chunks)
    finally:
        os.close(fd)


# --------------------------------------------------------------------------- configuration
def _credential(name, value, limit):
    """A fixed credential option -> its UTF-8 bytes (TypeError / ValueError
    never quote the value)."""
    if not isinstance(value, str):
        raise TypeError("auth: %s must be a str" % name)
    if value == "":
        raise ValueError("auth: %s is set but empty" % name)
    try:
        b = value.encode("utf-8")
    except UnicodeEncodeError:
        raise ValueError("auth: %s is not valid UTF-8" % name)
    if b"\x00" in b:
        raise ValueError("auth: %s contains U+0000" % name)
    if len(b) > limit:
        raise ValueError("auth: %s is longer than %d bytes" % (name, limit))
    return b


class AuthSettings:
    """The validated authentication configuration of a Config (None when off)."""

    def __init__(self):
        self.methods = ()               # offered method ids, ascending
        self.user_digest = None         # fixed pair
        self.password_digest = None
        self.password_check = None
        self.token_digest = None        # fixed token
        self.token_check = None
        self.keys = frozenset()         # allowed keys from the configuration (32 bytes each)
        self.keys_file = None


def settings_from_config(cfg):
    """Validates the auth_* options of ``cfg`` (TypeError / ValueError, as for the
    other options; messages never contain a credential), replaces the fixed
    credentials by their digests and returns AuthSettings, or None when no method
    is set. Afterwards cfg.auth_username / auth_password / auth_token are None."""
    s = AuthSettings()
    user, pw, tok = cfg.auth_username, cfg.auth_password, cfg.auth_token
    if cfg.auth_password_check is not None and not callable(cfg.auth_password_check):
        raise TypeError("auth: auth_password_check must be callable")
    if cfg.auth_token_check is not None and not callable(cfg.auth_token_check):
        raise TypeError("auth: auth_token_check must be callable")
    if cfg.auth_password_check is not None and (user is not None or pw is not None):
        raise ValueError("auth: set either auth_password_check or auth_username / auth_password, not both")
    if (user is None) != (pw is None):
        raise ValueError("auth: auth_username and auth_password must be set together")
    if cfg.auth_token_check is not None and tok is not None:
        raise ValueError("auth: set either auth_token_check or auth_token, not both")
    methods = []
    if user is not None:
        s.user_digest = digest(_credential("auth_username", user, P.MAX_AUTH_USER_BYTES))
        s.password_digest = digest(_credential("auth_password", pw, P.MAX_AUTH_PASSWORD_BYTES))
    s.password_check = cfg.auth_password_check
    if s.user_digest is not None or s.password_check is not None:
        methods.append(P.AUTH_PASSWORD)
    if tok is not None:
        s.token_digest = digest(_credential("auth_token", tok, P.MAX_AUTH_TOKEN_BYTES))
    s.token_check = cfg.auth_token_check
    if s.token_digest is not None or s.token_check is not None:
        methods.append(P.AUTH_TOKEN)
    keys = cfg.auth_allowed_keys
    if keys is not None:
        if isinstance(keys, (str, bytes)):
            keys = [keys]
        try:
            lines = list(keys)
        except TypeError:
            raise TypeError("auth: auth_allowed_keys must be a str or an iterable of str")
        parsed = []
        for i, line in enumerate(lines):
            if not isinstance(line, (str, bytes)):
                raise TypeError("auth: auth_allowed_keys entry %d is not a str" % i)
            if not line.strip():
                continue
            got = parse_public_key_line(line)
            if got is None:
                raise ValueError("auth: auth_allowed_keys entry %d is not a usable 'ssh-ed25519 <base64> "
                                 "[comment]' line (no options)" % i)
            parsed.append(got[0])
        if not parsed:
            raise ValueError("auth: auth_allowed_keys is set but holds no key line")
        s.keys = frozenset(parsed)
    path = cfg.auth_allowed_keys_file
    if path is not None:
        if not isinstance(path, (str, bytes, os.PathLike)):
            raise TypeError("auth: auth_allowed_keys_file must be a path")
        path = os.fspath(path)
        if not path:
            raise ValueError("auth: auth_allowed_keys_file is set but empty")
        s.keys_file = path
    if s.keys or s.keys_file is not None:
        methods.append(P.AUTH_ED25519)
    # Python strings cannot be wiped; at least the Config keeps no copy.
    cfg.auth_username = cfg.auth_password = cfg.auth_token = None
    if not methods:
        if cfg.auth_required:
            raise ValueError("auth: required but no method is configured")
        return None
    s.methods = tuple(methods)
    return s


# --------------------------------------------------------------------------- AuthResponse
def _take_str(payload, off):
    if len(payload) - off < 2:
        return None, off
    n = P.S_U16.unpack_from(payload, off)[0]
    off += 2
    if len(payload) - off < n:
        return None, off
    return bytes(payload[off:off + n]), off + n


def parse_response(payload, methods):
    """The payload of an AuthResponse -> (method, credentials) for a job, or
    None when it is refused without a check (method not offered, truncated,
    above a length limit, not valid UTF-8 / U+0000, empty password or token).
    Bytes after the method's fields are ignored."""
    if len(payload) < 1:
        return None
    method = payload[0]
    if method not in methods:
        return None
    if method == P.AUTH_PASSWORD:
        user, off = _take_str(payload, 1)
        if user is None:
            return None
        pw, off = _take_str(payload, off)
        if pw is None or not pw or len(user) > P.MAX_AUTH_USER_BYTES \
                or len(pw) > P.MAX_AUTH_PASSWORD_BYTES or not valid_utf8(user) or not valid_utf8(pw):
            return None
        return method, (user, pw)
    if method == P.AUTH_TOKEN:
        tok, _off = _take_str(payload, 1)
        if tok is None or not tok or len(tok) > P.MAX_AUTH_TOKEN_BYTES or not valid_utf8(tok):
            return None
        return method, (tok,)
    if method == P.AUTH_ED25519:
        n = P.AUTH_PUBLIC_KEY_SIZE + P.AUTH_NONCE_SIZE + P.AUTH_SIGNATURE_SIZE
        if len(payload) < 1 + n:
            return None
        b = bytes(payload[1:1 + n])
        return method, (b[:32], b[32:64], b[64:128])
    return None


# --------------------------------------------------------------------------- throttle
class Throttle:
    """One bucket per method: ``budget`` tokens, refilled by one per
    ``refill_s``. Server-thread state. Whenever the budget or the refill
    interval differ from the values used last, every bucket is refilled to the
    budget (tests change them)."""

    def __init__(self):
        self._tokens = {}
        self._t = {}
        self._params = None

    def _refresh(self, method, now, budget, refill_s):
        if self._params != (budget, refill_s):
            self._params = (budget, refill_s)
            self._tokens = {}
            self._t = {}
        if method not in self._tokens:
            self._tokens[method] = float(budget)
            self._t[method] = now
            return
        elapsed = max(0.0, now - self._t[method])
        self._t[method] = now
        if refill_s > 0:
            self._tokens[method] = min(float(budget), self._tokens[method] + elapsed / refill_s)
        else:
            self._tokens[method] = float(budget)

    def take(self, method, now, budget, refill_s):
        self._refresh(method, now, budget, refill_s)
        if self._tokens[method] < 1:
            return False
        self._tokens[method] -= 1
        return True

    def refund(self, method, now, budget, refill_s):
        self._refresh(method, now, budget, refill_s)
        self._tokens[method] = min(float(budget), self._tokens[method] + 1)


# --------------------------------------------------------------------------- worker
class _Job:
    __slots__ = ("conn_id", "method", "deadline", "creds", "nonce")

    def __init__(self, conn_id, method, deadline, creds, nonce):
        self.conn_id = conn_id
        self.method = method
        self.deadline = deadline
        self.creds = creds
        self.nonce = nonce


class AuthWorker:
    """The ``svkt-auth`` daemon thread: one check at a time from a FIFO of jobs
    (at most one per pending connection, so at most 8). The server thread
    submits, cancels (a job not taken yet) and polls results; it never waits.
    A job whose deadline has passed when it is taken is dropped unchecked."""

    def __init__(self, settings, check_delay_s=0.0):
        self.settings = settings
        self.check_delay_s = check_delay_s
        self._cv = threading.Condition(threading.Lock())
        self._jobs = collections.deque()
        self._results = []
        self._stop = False
        self.queue_max = 0
        self.callback_exceptions = 0
        self.keys_file_errors = 0
        self.checks = 0                 # jobs checked (callback / compare / key)
        self.expired = 0                # jobs dropped unchecked: deadline passed
        self._thread = threading.Thread(target=self._run, name="svkt-auth", daemon=True)

    def start(self):
        self._thread.start()

    def submit(self, conn_id, method, deadline, creds, nonce):
        with self._cv:
            self._jobs.append(_Job(conn_id, method, deadline, creds, nonce))
            self.queue_max = max(self.queue_max, len(self._jobs))
            self._cv.notify()

    def cancel(self, conn_id):
        """Removes the connection's job if the worker has not taken it yet.
        Returns True if one was removed."""
        with self._cv:
            for j in self._jobs:
                if j.conn_id == conn_id:
                    self._jobs.remove(j)
                    j.creds = None
                    return True
        return False

    def take_results(self):
        with self._cv:
            if not self._results:
                return ()
            r, self._results = self._results, []
            return r

    def stop(self):
        with self._cv:
            self._stop = True
            self._jobs.clear()
            self._cv.notify_all()

    def join(self, timeout):
        if self._thread.is_alive() and threading.current_thread() is not self._thread:
            self._thread.join(timeout)

    def _run(self):
        while True:
            with self._cv:
                while not self._jobs and not self._stop:
                    self._cv.wait()
                if self._stop:
                    return
                job = self._jobs.popleft()
            if self.check_delay_s > 0:
                time.sleep(self.check_delay_s)   # test hook: a slow check
            if time.monotonic() >= job.deadline:
                job.creds = None
                self.expired += 1
                continue
            try:
                verdict = self._check(job)
            except BaseException:  # noqa: BLE001 - a failing check is a "no"; the worker keeps running
                verdict = EXCEPTION
            job.creds = None
            self.checks += 1
            with self._cv:
                self._results.append((job.conn_id, job.method, verdict))

    def _check(self, job):
        s = self.settings
        if job.method == P.AUTH_PASSWORD:
            user, pw = job.creds
            if s.password_check is not None:
                return self._call(s.password_check, user.decode("utf-8"), pw.decode("utf-8"))
            ok_user = hmac.compare_digest(digest(user), s.user_digest)
            ok_pw = hmac.compare_digest(digest(pw), s.password_digest)
            return OK if ok_user & ok_pw else REFUSED
        if job.method == P.AUTH_TOKEN:
            (tok,) = job.creds
            if s.token_check is not None:
                return self._call(s.token_check, tok.decode("utf-8"))
            return OK if hmac.compare_digest(digest(tok), s.token_digest) else REFUSED
        if job.method == P.AUTH_ED25519:
            key, consumer_nonce, sig = job.creds
            member = key in s.keys
            if not member and s.keys_file is not None:
                # Read at each attempt whose key is not a configured one (keys
                # can be added or removed while the application runs); a
                # missing, non-regular or too large file gives no keys and is
                # counted. Membership is a byte compare (file_has_key), not a
                # parse of every key: a key that is not allowed costs little
                # CPU, which is why it uses no budget.
                try:
                    data = read_small_regular_file(s.keys_file, KEYS_FILE_MAX_BYTES)
                except OSError:
                    self.keys_file_errors += 1
                else:
                    member = file_has_key(data, key)
            if not member:
                return NOT_MEMBER
            m = signed_message(job.nonce, consumer_nonce)
            return OK if _ed25519.verify(key, m, sig) else REFUSED
        return REFUSED

    def _call(self, fn, *args):
        try:
            ok = bool(fn(*args))
        except BaseException:  # noqa: BLE001 - "no"; SystemExit & co. must not end the worker either
            self.callback_exceptions += 1
            return EXCEPTION
        return OK if ok else REFUSED

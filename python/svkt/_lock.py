"""The lock class of the client's locks: not re-entrant to its users, exact
about whether the calling thread holds it, never left held by an asynchronous
exception (see ``_TracerLock``). Its own module so that ``_clock`` and
``_sysinfo``, which ``_core`` imports, can use it too."""

import threading


class _Reentrant(Exception):
    """Raised by ``_TracerLock.run`` / ``__enter__`` when the calling thread
    already holds the lock (instrumentation re-entered from a finalizer / signal
    handler)."""


# The tracer lock's base: the C RLock (its owner bookkeeping and C-level
# release), or the pure Python one where there is no C version.
_RLockBase = getattr(threading, "_CRLock", None) or threading._PyRLock


def _undo_acquire(lock):
    """Gives ``lock`` back if this thread owns it. Called on every exceptional
    exit from a locked section: an asynchronous exception (a signal handler
    raising ``KeyboardInterrupt``, ``PyThreadState_SetAsyncExc``) raised right
    after ``acquire()`` returned or anywhere inside the section, the only kind
    of exception a section can raise. Before releasing, the lock's ``repair``
    (if set) restores the invariants the interrupted section may have left
    half-updated. A further asynchronous exception arriving in here is dropped
    (the first one propagates) and the step repeated (``repair`` at most three
    times), so the lock is never left behind."""
    repairs = 0
    while True:
        try:
            if lock._is_owned():
                if repairs < 3:
                    repairs += 1
                    repair = getattr(lock, "repair", None)
                    if repair is not None:
                        repair()
                    repairs = 3
                lock.release()
            return
        except BaseException:   # noqa: BLE001 - see docstring
            continue


def _noop():
    pass


class _TracerLock(_RLockBase):
    """The tracer lock: not re-entrant to its users, exact about whether the
    calling thread holds it, and never left held by an asynchronous exception.

    Python code can run inside any locked section on the same thread: the
    cyclic GC runs ``__del__`` methods and weakref callbacks on whatever thread
    allocates, and signal handlers (and, from 3.12, finalizers) run at the
    interpreter's eval-breaker checks, so also between the underlying acquire
    returning and the next statement. If such code records an SVKT event, a
    blocking re-acquire would deadlock this thread and then every application
    thread. Callers on paths reachable from instrumentation therefore either
    ``try_run`` (never waits) or check ``held_by_me`` first; ``run`` raises
    ``_Reentrant`` instead of deadlocking.

    It is a C ``RLock`` used for its owner bookkeeping, never acquired
    recursively (every entry point checks ownership first): acquire and release
    update the owner inside the same C call that takes / gives back the lock,
    so ``held_by_me()`` is exact at every bytecode boundary and there is no
    separate "inside" mark that a signal handler raising (Ctrl+C) between two
    statements could leave stale.

    Locked sections are ``run`` / ``try_run``, never ``with lock`` or
    ``try: ... finally: release()``: up to Python 3.9 the interpreter also
    checks for pending signals right after a ``try`` / ``with`` block has been
    popped and before its ``finally`` / ``__exit__`` runs (bpo-29988, fixed in
    3.10), so an exception raised there skips the release. ``run`` releases
    the lock as the last call *inside* its ``try`` and gives it back from the
    ``except`` path (``_undo_acquire``) whenever an exception, wherever it was
    raised, leaves the section with the lock still owned. The one remaining
    window, on every version, is a second asynchronous exception raised at the
    first bytecode of that ``except`` path, before ``_undo_acquire`` is called
    (two exceptions within a few bytecodes). ``__enter__`` / ``try_acquire``
    remain for diagnostics and tests; they are only safe against asynchronous
    exceptions from Python 3.10.

    An asynchronous exception can also end a section in the middle of an
    update. ``repair`` (optional, called with the lock held before it is
    given back) restores the invariants that later code relies on, so such an
    exception costs at most the records being moved, never a later failure."""
    __slots__ = ("repair",)

    held_by_me = _RLockBase._is_owned

    def run(self, fn, *args):
        """Returns ``fn(*args)``, called holding the lock (waits for it). Raises
        ``_Reentrant`` if this thread already holds it."""
        if self._is_owned():
            raise _Reentrant()
        try:
            self.acquire()
            r = fn(*args)
            self.release()      # inside the try: see the class docstring
        except BaseException:
            _undo_acquire(self)
            raise
        return r

    def try_run(self, fn, *args):
        """Calls ``fn(*args)`` holding the lock if it is free right now and not
        held by this thread; never waits. Returns whether ``fn`` ran."""
        if self._is_owned():
            return False
        try:
            if not self.acquire(False):
                return False
            fn(*args)
            self.release()      # inside the try: see the class docstring
        except BaseException:
            _undo_acquire(self)
            raise
        return True

    def locked(self):
        """Whether any thread holds the lock (diagnostics and tests only)."""
        if self._is_owned():
            return True
        return not self.try_run(_noop)

    def try_acquire(self):
        """Acquires the lock if it is free right now and not held by this
        thread; never waits. Diagnostics and tests only: up to Python 3.9 an
        asynchronous exception can leave the lock held right after this
        returns True (the client uses ``try_run``)."""
        if self._is_owned():
            return False
        try:
            return self.acquire(False)
        except BaseException:
            _undo_acquire(self)
            raise

    def __enter__(self):
        """``with lock``: diagnostics and tests only, see ``try_acquire``."""
        if self._is_owned():
            raise _Reentrant()
        try:
            self.acquire()
        except BaseException:   # KeyboardInterrupt while waiting, or right after
            _undo_acquire(self)
            raise
        return self

    # release() and __exit__ are inherited unchanged (C).

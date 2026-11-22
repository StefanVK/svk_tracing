"""``logging`` integration: forwards log records as SVKT messages."""

import logging

from . import _core

_COLORS = {
    _core.DETAIL: 0x808080,
    _core.NORMAL: 0,
    _core.IMPORTANT: 0xE0A000,
    _core.CRITICAL: 0xE03030,
}


_SEVERITY_COLORS = {
    _core.WARNING: 0xE0A000,
    _core.ERROR: 0xE03030,
}


def _level_for(levelno):
    # Warnings and errors are CRITICAL so they survive tier demotion, like
    # svkt.warn() / svkt.error(); their severity tells them apart.
    if levelno >= logging.WARNING:
        return _core.CRITICAL
    if levelno >= logging.INFO:
        return _core.NORMAL
    return _core.DETAIL


def _severity_for(levelno):
    if levelno >= logging.ERROR:
        return _core.ERROR
    if levelno >= logging.WARNING:
        return _core.WARNING
    return _core.INFO


class LoggingHandler(logging.Handler):
    """``logging.getLogger().addHandler(svkt.LoggingHandler())``: every log
    record becomes a Message event: DEBUG->DETAIL, INFO->NORMAL, WARNING->
    CRITICAL with severity WARNING, ERROR / CRITICAL->CRITICAL with severity
    ERROR (warnings and errors survive tier demotion, as with svkt.warn)."""

    def emit(self, record):
        if _core._tracer is None:
            return
        try:
            lvl = _level_for(record.levelno)
            sev = _severity_for(record.levelno)
            color = _SEVERITY_COLORS.get(sev) or _COLORS.get(lvl, 0)
            _core.message(self.format(record), level=lvl, color=color, severity=sev)
        except Exception:  # noqa: BLE001 - logging handlers must not raise
            self.handleError(record)

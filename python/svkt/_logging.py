"""``logging`` integration: forwards log records as SVKT messages."""

import logging

from . import _core

_COLORS = {
    _core.DETAIL: 0x808080,
    _core.NORMAL: 0,
    _core.IMPORTANT: 0xE0A000,
    _core.CRITICAL: 0xE03030,
}


def _level_for(levelno):
    if levelno >= logging.ERROR:
        return _core.CRITICAL
    if levelno >= logging.WARNING:
        return _core.IMPORTANT
    if levelno >= logging.INFO:
        return _core.NORMAL
    return _core.DETAIL


class LoggingHandler(logging.Handler):
    """``logging.getLogger().addHandler(svkt.LoggingHandler())``: every log
    record becomes a Message event (DEBUG->DETAIL, INFO->NORMAL,
    WARNING->IMPORTANT, ERROR/CRITICAL->CRITICAL)."""

    def emit(self, record):
        if _core._tracer is None:
            return
        try:
            lvl = _level_for(record.levelno)
            _core.message(self.format(record), level=lvl, color=_COLORS.get(lvl, 0))
        except Exception:  # noqa: BLE001 - logging handlers must not raise
            self.handleError(record)

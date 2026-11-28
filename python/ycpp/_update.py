from __future__ import annotations

from . import _ycpp


def get_state(update: bytes) -> bytes:
    """The state vector an update covers."""
    return _ycpp.get_state(update)


def get_update(update: bytes, state: bytes) -> bytes:
    """The part of one update a peer at `state` is missing."""
    return _ycpp.get_update(update, state)


def merge_updates(*updates: bytes) -> bytes:
    """One update holding the structs and deletions of every argument."""
    return _ycpp.merge_updates(list(updates))

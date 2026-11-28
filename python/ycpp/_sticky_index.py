"""pycrdt's StickyIndex and Assoc: a Yjs relative position plus the sequence it was made from."""

from __future__ import annotations

import json
from dataclasses import dataclass
from enum import IntEnum

from . import _ycpp


class Assoc(IntEnum):
    """Which side of the position later inserts land on: pycrdt.Assoc."""

    AFTER = 0
    BEFORE = -1


@dataclass
class StickyIndex:
    """A position that follows edits, shaped like pycrdt's StickyIndex."""

    _sticky_index: bytes
    _sequence: object = None
    _assoc: int = 0

    @classmethod
    def new(cls, sequence, index: int, assoc: Assoc = Assoc.AFTER) -> StickyIndex:
        data = sequence.integrated.sticky_index(index, int(assoc))
        return cls(data, sequence, int(assoc))

    @classmethod
    def decode(cls, data: bytes, sequence=None) -> StickyIndex:
        raw = bytes(data)
        return cls(raw, sequence, _ycpp.sticky_assoc(raw))

    @classmethod
    def from_json(cls, data, sequence=None) -> StickyIndex:
        text = data if isinstance(data, str) else json.dumps(data)
        raw = _ycpp.sticky_from_json(text)
        return cls(raw, sequence, _ycpp.sticky_assoc(raw))

    def get_index(self, transaction=None) -> int:
        # Without a sequence the position needs a transaction to name the document it resolves in.
        if self._sequence is not None:
            return self._sequence._doc._doc.sticky_offset(self._sticky_index)
        if transaction is None:
            raise RuntimeError("No transaction available")
        return transaction._doc._doc.sticky_offset(self._sticky_index)

    @property
    def assoc(self) -> Assoc:
        return Assoc(self._assoc)

    def encode(self) -> bytes:
        return self._sticky_index

    def to_json(self) -> dict:
        return json.loads(_ycpp.sticky_json(self._sticky_index))

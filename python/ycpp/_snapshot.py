from __future__ import annotations

from dataclasses import dataclass

from . import _ycpp


@dataclass
class Snapshot:
    """A point in a document's history, shaped like pycrdt's Snapshot.

    A snapshot keeps the delete set and the state vector of a document at one moment: what was
    deleted then, and how far each client had got. ``Doc.from_snapshot`` rebuilds a document as it
    was at that moment, which needs a document that keeps deleted content (``skip_gc=True``).
    """

    _snapshot: _ycpp.Snapshot

    @classmethod
    def from_doc(cls, doc) -> "Snapshot":
        return cls(doc._doc.snapshot())

    def encode(self) -> bytes:
        return self._snapshot.encode()

    @classmethod
    def decode(cls, data: bytes) -> "Snapshot":
        return cls(_ycpp.Snapshot.decode(data))

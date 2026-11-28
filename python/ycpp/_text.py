from __future__ import annotations

from . import _ycpp
from ._event import Subscription, arg_count
from ._sticky_index import Assoc, StickyIndex
from ._stream import EventStreams


def _merged(delta: list) -> list[tuple]:
    """Yjs's toDelta reports one chunk per text run.

    ycpp splits a run into one operation per item, and formatting splits items
    into single characters, so neighbouring one-character operations are glued
    back together. A longer insert is an embed and is never glued: the engine
    has no other reason to leave two adjacent text operations unmerged.
    """
    chunks: list[tuple] = []
    splittable: list[bool] = []
    for operation in delta:
        if "insert" not in operation:
            continue
        value, attributes = operation["insert"], operation.get("attributes")
        piece = isinstance(value, str) and len(value) == 1
        if chunks and splittable[-1] and piece and chunks[-1][1] == attributes:
            chunks[-1] = (chunks[-1][0] + value, attributes)
            continue
        chunks.append((value, attributes))
        splittable.append(piece)
    return chunks


class Text(EventStreams):
    """A shared text, shaped like pycrdt's Text. Positions count UTF-16 code units."""

    def __init__(self, init: str | None = None, *, _doc=None, _integrated=None) -> None:
        self._doc = _doc
        self._prelim = None if _integrated is not None else init
        self._ref = _integrated
        self._subscriptions = []
        self._init_event_streams()

    def _integrate(self, doc, ref) -> None:
        prelim, self._prelim = self._prelim, None
        self._doc = doc
        self._ref = ref
        if prelim:
            self._apply(lambda: ref.insert(0, prelim))

    @property
    def doc(self):
        if self._doc is None:
            raise RuntimeError("Not integrated in a document yet")
        return self._doc

    @property
    def integrated(self):
        if self._ref is None:
            raise RuntimeError("Not integrated in a document yet")
        return self._ref

    @property
    def is_prelim(self) -> bool:
        return self._prelim is not None

    @property
    def is_integrated(self) -> bool:
        return self._ref is not None

    @property
    def prelim(self):
        return self._prelim

    @property
    def type_name(self) -> str:
        return "text"

    def _apply(self, operation):
        doc = self.doc
        try:
            return operation()
        finally:
            doc._raise_observer_errors()

    def insert(self, index: int, value: str, attrs: dict | None = None) -> None:
        self._apply(lambda: self.integrated.insert(index, value, attrs))

    def insert_embed(self, index: int, value, attrs: dict | None = None) -> None:
        from ._array import Array
        from ._map import Map

        ref = self.integrated
        integrate = None
        if isinstance(value, Map):
            integrate = ref.insert_map
        elif isinstance(value, Text):
            integrate = ref.insert_text
        elif isinstance(value, Array):
            integrate = ref.insert_array
        if integrate is None:
            self._apply(lambda: ref.insert_embed(index, value, attrs))
            return
        self._apply(lambda: value._integrate(self.doc, integrate(index)))
        if attrs:
            # The shared type itself is written unformatted; the attributes still tag that position.
            self.format(index, index + 1, attrs)

    def format(self, start: int, stop: int, attrs: dict) -> None:
        start, stop = self._range(slice(start, stop))
        length = stop - start
        if length > 0:
            self._apply(lambda: self.integrated.format(start, length, attrs))

    def apply_delta(self, delta, sanitize: bool = True) -> None:
        self._apply(lambda: self.integrated.apply_delta(delta, sanitize))

    def cleanup_formatting(self) -> int:
        return self._apply(self.integrated.cleanup_formatting)

    def clear(self) -> None:
        del self[:]

    def diff(self) -> list[tuple]:
        return _merged(self._live_delta(self.integrated.to_delta()))

    def _live_delta(self, delta: list) -> list:
        """An embedded shared type comes back as a handle, the way pycrdt's YText.diff gives it."""
        from ._array import Array
        from ._map import Map

        handled = {_ycpp.MapRef: Map, _ycpp.TextRef: Text, _ycpp.ArrayRef: Array}
        position = 0
        for operation in delta:
            value = operation.get("insert")
            if value is None:
                continue
            if isinstance(value, str):
                position += len(value.encode("utf-16-le")) // 2
                continue
            embed = self.integrated.embed(position)
            if embed is not None:
                operation["insert"] = handled[type(embed)](
                    _doc=self._doc, _integrated=embed
                )
            position += 1
        return delta

    def to_py(self):
        if self._ref is None:
            return self._prelim
        return str(self)

    def __str__(self) -> str:
        return self.integrated.to_string()

    def __len__(self) -> int:
        return len(self.integrated)

    def __getitem__(self, key):
        return str(self)[key]

    def __contains__(self, value) -> bool:
        return value in str(self)

    def __setitem__(self, key, value) -> None:
        if isinstance(key, int):
            if len(value) != 1:
                raise RuntimeError(
                    f"Single item assigned value must have a length of 1, not {len(value)}"
                )
            self._apply(
                lambda: (
                    self.integrated.erase(key, 1),
                    self.integrated.insert(key, value),
                )
            )
            return
        if isinstance(key, slice):
            start, stop = self._range(key)
            self._apply(
                lambda: (
                    self.integrated.erase(start, stop - start),
                    self.integrated.insert(start, value),
                )
            )
            return
        raise RuntimeError(f"Index not supported: {key}")

    def __delitem__(self, key) -> None:
        if isinstance(key, int):
            self._apply(lambda: self.integrated.erase(key, 1))
            return
        if isinstance(key, slice):
            start, stop = self._range(key)
            if stop > start:
                self._apply(lambda: self.integrated.erase(start, stop - start))
            return
        raise RuntimeError(f"Index not supported: {key}")

    def __iadd__(self, value: str):
        self._apply(lambda: self.integrated.insert(len(self), value))
        return self

    def __eq__(self, other) -> bool:
        if isinstance(other, Text):
            return str(self) == str(other)
        if isinstance(other, str):
            return str(self) == other
        return NotImplemented

    def __repr__(self) -> str:
        return f"Text({str(self)!r})"

    def _range(self, key: slice) -> tuple[int, int]:
        if key.step is not None:
            raise RuntimeError("Step not supported")
        if key.start is None:
            start = 0
        elif key.start < 0:
            raise RuntimeError("Negative start not supported")
        else:
            start = key.start
        if key.stop is None:
            stop = len(self)
        elif key.stop < 0:
            raise RuntimeError("Negative stop not supported")
        else:
            stop = key.stop
        return start, stop

    def observe(self, callback) -> Subscription:
        doc = self.doc
        observer = doc._observe_text(self.integrated)
        doc._text_observers[observer] = (self, callback, arg_count(callback))
        subscription = Subscription(doc, observer)
        self._subscriptions.append(subscription)
        return subscription

    def observe_deep(self, callback) -> Subscription:
        doc = self.doc
        observer = doc._observe_deep_text(self.integrated)
        doc._deep_observers[observer] = (callback, arg_count(callback))
        subscription = Subscription(doc, observer)
        self._subscriptions.append(subscription)
        return subscription

    def sticky_index(self, index: int, assoc: Assoc = Assoc.AFTER) -> StickyIndex:
        return StickyIndex.new(self, index, assoc)

    def unobserve(self, subscription) -> None:
        self._subscriptions.remove(subscription)
        subscription.drop()

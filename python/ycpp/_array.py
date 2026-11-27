from __future__ import annotations

from . import _ycpp


class Array:
    """A shared list, shaped like pycrdt's Array."""

    def __init__(self, init=None, *, _doc=None, _integrated=None) -> None:
        self._doc = _doc
        self._prelim = None if _integrated is not None else list(init or [])
        self._ref = _integrated

    def _integrate(self, doc, ref) -> None:
        prelim, self._prelim = self._prelim, None
        self._doc = doc
        self._ref = ref
        if prelim:
            with doc.transaction():
                self._ref.insert(0, prelim)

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
        return "array"

    def to_py(self):
        if self._ref is None:
            return [
                item.to_py() if hasattr(item, "to_py") else item
                for item in (self._prelim or [])
            ]
        return [self._ref.get(index) for index in range(len(self._ref))]

    def insert(self, index: int, value) -> None:
        """Insert one item, like pycrdt: `insert(i, [1, 2])` stores a list as one element."""
        doc = self.doc
        try:
            self._ref.insert(index, [value])
        finally:
            doc._raise_observer_errors()

    def append(self, value) -> None:
        self.insert(len(self), value)

    def extend(self, values) -> None:
        doc = self.doc
        try:
            items = list(values)
            if items:
                self._ref.insert(len(self), items)
        finally:
            doc._raise_observer_errors()

    def __len__(self) -> int:
        return len(self.integrated)

    def __getitem__(self, index):
        length = len(self)
        if isinstance(index, slice):
            start, stop, _ = index.indices(length)
            return self.integrated.slice(start, stop)
        if not isinstance(index, int):
            raise TypeError("array indices must be integers or slices")
        if index < 0:
            index += length
        if index < 0 or index >= length:
            raise IndexError("array index out of range")
        return self.integrated.get(index)

    def __setitem__(self, index, value) -> None:
        doc = self.doc
        try:
            if isinstance(index, slice):
                start, stop, _ = index.indices(len(self))
                self._replace(start, stop, value)
            elif isinstance(index, int):
                position = index + len(self) if index < 0 else index
                if position < 0 or position >= len(self):
                    raise IndexError("array index out of range")
                self._replace(position, position + 1, [value])
            else:
                raise TypeError("array indices must be integers or slices")
        finally:
            doc._raise_observer_errors()

    def _replace(self, start: int, stop: int, values) -> None:
        if stop > start:
            self._ref.erase(start, stop - start)
        items = list(values)
        if items:
            self._ref.insert(start, items)

    def __delitem__(self, index) -> None:
        doc = self.doc
        try:
            if isinstance(index, slice):
                start, stop, _ = index.indices(len(self))
                if stop > start:
                    self._ref.erase(start, stop - start)
            elif isinstance(index, int):
                position = index + len(self) if index < 0 else index
                if position < 0 or position >= len(self):
                    raise IndexError("array index out of range")
                self._ref.erase(position, 1)
            else:
                raise TypeError("array indices must be integers or slices")
        finally:
            doc._raise_observer_errors()

    def __iter__(self):
        for index in range(len(self)):
            yield self.integrated.get(index)

    def __eq__(self, other) -> bool:
        if isinstance(other, Array):
            return self.to_py() == other.to_py()
        if isinstance(other, list):
            return self.to_py() == other
        return NotImplemented

    def __str__(self) -> str:
        return str(self.integrated.to_json())

    def __repr__(self) -> str:
        return f"Array({self.to_py()!r})"

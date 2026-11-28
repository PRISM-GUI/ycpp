from __future__ import annotations

from . import _ycpp
from ._event import Subscription, arg_count
from ._map import _ARRAY, _DOC, _MAP, _MISSING, _TEXT, _VALUE, Map, _subdoc_class
from ._sticky_index import Assoc, StickyIndex
from ._text import Text
from ._xml import XmlFragment, _is_fragment


def _nested(value) -> bool:
    return isinstance(value, (Map, Text, Array))


def _container(value) -> bool:
    """A value the list stores as one element of its own, not as a plain value."""
    return _nested(value) or _is_fragment(value) or isinstance(value, _subdoc_class())


def _replay(doc, ref, item, index: int) -> bool:
    """Insert one preliminary container or subdocument; False when the item is a plain value."""
    if isinstance(item, Map):
        item._integrate(doc, ref.insert_map(index))
    elif isinstance(item, Text):
        item._integrate(doc, ref.insert_text(index))
    elif isinstance(item, Array):
        item._integrate(doc, ref.insert_array(index))
    elif _is_fragment(item):
        item._integrate(doc, ref.insert_xml_fragment(index))
        item._init()
    elif isinstance(item, _subdoc_class()):
        ref.insert_doc(index, item._doc)
    else:
        return False
    return True


class Array:
    """A shared list, shaped like pycrdt's Array."""

    def __init__(self, init=None, *, _doc=None, _integrated=None) -> None:
        self._doc = _doc
        self._prelim = None if _integrated is not None else list(init or [])
        self._ref = _integrated
        self._subscriptions = []

    def _integrate(self, doc, ref) -> None:
        prelim, self._prelim = self._prelim, None
        self._doc = doc
        self._ref = ref
        if not prelim:
            return
        with doc.transaction():
            for position, item in enumerate(prelim):
                if not _replay(doc, ref, item, position):
                    ref.insert(position, [item])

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

    def _value_at(self, index: int):
        """The element at ``index``: a plain value, or a live wrapper for a nested type."""
        fragment = self.integrated.child_xml_fragment(index)
        if fragment.connected():
            return XmlFragment(_doc=self._doc, _integrated=fragment)
        kind, value = self.integrated.lookup(index)
        if kind == _VALUE:
            return value
        if kind == _MISSING:
            return None
        if kind == _MAP:
            return Map(_doc=self._doc, _integrated=value)
        if kind == _TEXT:
            return Text(_doc=self._doc, _integrated=value)
        if kind == _DOC:
            return _subdoc_class()._wrapped(value)
        return Array(_doc=self._doc, _integrated=value)

    def _child(self, index: int):
        value = self._value_at(index)
        return value if isinstance(value, (Map, Text, Array)) else None

    def to_py(self):
        if self._ref is None:
            return [
                item.to_py() if hasattr(item, "to_py") else item
                for item in (self._prelim or [])
            ]
        values = []
        for index in range(len(self._ref)):
            value = self._value_at(index)
            values.append(
                value.to_py() if isinstance(value, (Map, Text, Array)) else value
            )
        return values

    def insert(self, index: int, value) -> None:
        """Insert one item, like pycrdt: `insert(i, [1, 2])` stores a list as one element."""
        doc = self.doc
        try:
            if _container(value):
                doc_ref = self._ref
                if _nested(value) and value.is_integrated:
                    raise ValueError(
                        "cannot insert a container that is already in a document"
                    )
                _replay(doc, doc_ref, value, min(index, len(self)))
            else:
                self._ref.insert_one(index, value)
        finally:
            doc._raise_observer_errors()

    def append(self, value) -> None:
        if _container(value):
            self.insert(len(self), value)
            return
        doc = self.doc
        try:
            self._ref.append_one(value)
        finally:
            doc._raise_observer_errors()

    def extend(self, values) -> None:
        doc = self.doc
        items = list(values)
        try:
            if not items:
                return
            if any(_container(item) for item in items):
                for offset, item in enumerate(items):
                    self.insert(len(self) + offset, item)
            else:
                self._ref.insert(len(self), items)
        finally:
            doc._raise_observer_errors()

    def __iadd__(self, values):
        self.extend(values)
        return self

    def __len__(self) -> int:
        return len(self.integrated)

    def __getitem__(self, index):
        length = len(self)
        if isinstance(index, slice):
            start, stop, _ = index.indices(length)
            return [self._value_at(position) for position in range(start, stop)]
        if not isinstance(index, int):
            raise TypeError("array indices must be integers or slices")
        if index < 0:
            index += length
        if index < 0 or index >= length:
            raise IndexError("array index out of range")
        return self._value_at(index)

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
        for offset, item in enumerate(values):
            if not _replay(self.doc, self._ref, item, start + offset):
                self._ref.insert(start + offset, [item])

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
            yield self[index]

    def observe(self, callback) -> Subscription:
        observer = self.doc._observe_array(self.integrated)
        subscription = Subscription(self.doc, observer)
        self._doc._array_observers[observer] = (self, callback, arg_count(callback))
        self._subscriptions.append(subscription)
        return subscription

    def observe_deep(self, callback) -> Subscription:
        observer = self.doc._observe_deep_array(self.integrated)
        subscription = Subscription(self.doc, observer)
        self._doc._deep_observers[observer] = (callback, arg_count(callback))
        self._subscriptions.append(subscription)
        return subscription

    def sticky_index(self, index: int, assoc: Assoc = Assoc.AFTER) -> StickyIndex:
        return StickyIndex.new(self, index, assoc)

    def unobserve(self, subscription) -> None:
        self._subscriptions.remove(subscription)
        subscription.drop()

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

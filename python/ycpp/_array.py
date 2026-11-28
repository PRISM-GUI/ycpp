from __future__ import annotations

from typing import Generic, TypeVar

from . import _ycpp
from ._event import Subscription, arg_count
from ._map import _ARRAY, _DOC, _MAP, _MISSING, _TEXT, _VALUE, Map, _subdoc_class
from ._sticky_index import Assoc, StickyIndex
from ._stream import EventStreams
from ._text import Text
from ._xml import XmlFragment, _is_fragment

T = TypeVar("T")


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


class Array(EventStreams, Generic[T]):
    """A shared list, shaped like pycrdt's Array."""

    def __init__(self, init=None, *, _doc=None, _integrated=None) -> None:
        self._doc = _doc
        self._prelim = None if _integrated is not None else init
        self._ref = _integrated
        self._subscriptions = []
        self._init_event_streams()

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
            return self._prelim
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

    def clear(self) -> None:
        del self[:]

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

    def __add__(self, values):
        if not isinstance(values, list):
            return NotImplemented
        self.extend(values)
        return self

    def __radd__(self, values):
        if not isinstance(values, list):
            return NotImplemented
        for offset, item in enumerate(values):
            self._insert_at(offset, item)
        return self

    def pop(self, index: int = -1):
        doc = self.doc
        try:
            index = self._check_index(index)
            value = self[index]
            if isinstance(value, (Map, Text, Array)):
                value = value.to_py()
            del self[index]
            return value
        finally:
            doc._raise_observer_errors()

    def _check_index(self, index: int) -> int:
        if not isinstance(index, int):
            raise RuntimeError("Index must be of type integer")
        length = len(self)
        if index < 0:
            index += length
        if index < 0 or index >= length:
            raise IndexError("Array index out of range")
        return index

    def _insert_at(self, position: int, item) -> None:
        if not _replay(self.doc, self._ref, item, position):
            self._ref.insert_one(position, item)

    def __len__(self) -> int:
        return len(self.integrated)

    def __getitem__(self, index):
        length = len(self)
        if isinstance(index, slice):
            start, stop, step = index.indices(length)
            return [self._value_at(position) for position in range(start, stop, step)]
        if not isinstance(index, int):
            raise RuntimeError("Index must be of type integer")
        return self._value_at(self._check_index(index))

    def __setitem__(self, index, value) -> None:
        doc = self.doc
        try:
            if isinstance(index, int):
                position = self._check_index(index)
                self._ref.erase(position, 1)
                self._insert_at(position, value)
            elif isinstance(index, slice):
                if index.step is not None:
                    raise RuntimeError("Step not supported")
                if index.start != index.stop:
                    raise RuntimeError("Start and stop must be equal")
                if index.start > len(self) or index.start < 0:
                    raise RuntimeError("Index out of range")
                for offset, item in enumerate(value):
                    self._insert_at(index.start + offset, item)
            else:
                raise RuntimeError("Index must be of type integer")
        finally:
            doc._raise_observer_errors()

    def _replace(self, start: int, stop: int, values) -> None:
        if stop > start:
            self._ref.erase(start, stop - start)
        for offset, item in enumerate(values):
            self._insert_at(start + offset, item)

    def __delitem__(self, index) -> None:
        doc = self.doc
        try:
            if isinstance(index, int):
                self._ref.erase(self._check_index(index), 1)
            elif isinstance(index, slice):
                if index.step is not None:
                    raise RuntimeError("Step not supported")
                if index.start is None:
                    start = 0
                elif index.start < 0:
                    raise RuntimeError("Negative start not supported")
                else:
                    start = index.start
                if index.stop is None:
                    length = len(self) - start
                elif index.stop < 0:
                    raise RuntimeError("Negative stop not supported")
                else:
                    length = index.stop - start
                if length > 0:
                    self._ref.erase(start, length)
            else:
                raise TypeError(
                    f"Array indices must be integers or slices, not {type(index).__name__}"
                )
        finally:
            doc._raise_observer_errors()

    def __contains__(self, item) -> bool:
        return item in list(self)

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

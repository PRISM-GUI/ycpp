from __future__ import annotations

from typing import Generic, TypeVar

from . import _ycpp
from ._event import Subscription, arg_count
from ._stream import EventStreams

_MISSING, _VALUE, _MAP, _TEXT, _ARRAY, _DOC = range(6)
_NESTED = None
T = TypeVar("T")


def _subdoc_class():
    from ._doc import Doc

    return Doc


def nested_types():
    """(Map, Text, Array), imported once the sibling modules have finished loading.

    Text and Array are not imported at module scope: `_array` imports Map, so whichever of the two
    loads first would see a half-built module. Nothing here runs before the package is imported.
    """
    global _NESTED
    if _NESTED is None:
        from ._array import Array
        from ._text import Text

        _NESTED = (Map, Text, Array)
    return _NESTED


class Map(EventStreams, Generic[T]):
    """A shared map, dict-like and shaped like pycrdt's Map."""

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
        self._init(prelim)

    def _init(self, value) -> None:
        if value is None:
            return
        with self.doc.transaction():
            for key, item in value.items():
                self._set(key, item)

    def _set(self, key, value) -> None:
        ref = self._ref
        from ._xml import _is_fragment

        if isinstance(value, _subdoc_class()):
            # A map set replaces the key itself, so nothing has to be erased first: erasing would
            # lose the old value when the store is refused because the document already has a parent.
            ref.set_doc(key, value._doc)
            return
        if _is_fragment(value):
            if ref.contains(key):
                ref.erase(key)
            value._integrate(self._doc, ref.make_xml_fragment(key))
            value._init()
            return
        types = _NESTED or nested_types()
        if not isinstance(value, types):
            ref.set(key, value)
            return
        _, text_type, array_type = types
        if ref.contains(key):
            ref.erase(key)
        if isinstance(value, text_type):
            value._integrate(self._doc, ref.make_text(key))
        elif isinstance(value, array_type):
            value._integrate(self._doc, ref.make_array(key))
        else:
            value._integrate(self._doc, ref.make_child(key))

    def _check_key(self, key) -> None:
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        if not self.integrated.contains(key):
            raise KeyError(key)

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
        return "map"

    def to_py(self):
        if self._ref is None:
            if self._prelim is None:
                return None
            return {
                key: item.to_py() if isinstance(item, Map) else item
                for key, item in self._prelim.items()
            }
        return self._ref.as_dict()

    def __len__(self) -> int:
        return len(self.integrated)

    def __str__(self) -> str:
        return self.integrated.to_json()

    def __delitem__(self, key) -> None:
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        ref = self._ref
        if ref is None:
            raise RuntimeError("Not integrated in a document yet")
        if not ref.contains(key):
            raise KeyError(key)
        doc = self._doc
        try:
            ref.erase(key)
        finally:
            doc._raise_observer_errors()

    def __getitem__(self, key):
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        ref = self._ref
        if ref is None:
            raise RuntimeError("Not integrated in a document yet")
        from ._xml import XmlFragment

        fragment = ref.child_xml_fragment(key)
        if fragment.connected():
            return XmlFragment(_doc=self._doc, _integrated=fragment)
        kind, value = ref.lookup(key)
        if kind == _VALUE:
            return value
        if kind == _MISSING:
            raise KeyError(key)
        if kind == _DOC:
            return _subdoc_class()._wrapped(value)
        if kind == _MAP:
            return Map(_doc=self._doc, _integrated=value)
        _, text_type, array_type = _NESTED or nested_types()
        if kind == _TEXT:
            return text_type(_doc=self._doc, _integrated=value)
        return array_type(_doc=self._doc, _integrated=value)

    def __setitem__(self, key, value) -> None:
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        ref = self._ref
        if ref is None:
            raise RuntimeError("Not integrated in a document yet")
        doc = self._doc
        try:
            from ._xml import _is_fragment

            if (
                isinstance(value, _NESTED or nested_types())
                or isinstance(value, _subdoc_class())
                or _is_fragment(value)
            ):
                self._set(key, value)
            else:
                ref.set(key, value)
        finally:
            doc._raise_observer_errors()

    def __iter__(self):
        return self.keys()

    def __contains__(self, key) -> bool:
        return isinstance(key, str) and self.integrated.contains(key)

    def get(self, *args):
        key, *default = args
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        kind, value = self.integrated.lookup(key)
        if kind == _VALUE:
            return value
        if kind == _MISSING:
            return default[0] if default else None
        return self[key]

    def pop(self, *args):
        key, *default = args
        if not self.__contains__(key):
            if not default:
                raise KeyError(key)
            return default[0]
        value = self[key]
        if isinstance(value, nested_types()):
            value = value.to_py()
        del self[key]
        return value

    def keys(self):
        return iter(self.integrated.keys())

    def values(self):
        for key in self.integrated.keys():
            yield self[key]

    def items(self):
        for key in self.integrated.keys():
            yield key, self[key]

    def clear(self) -> None:
        ref = self.integrated
        doc = self._doc
        try:
            ref.clear()
        finally:
            doc._raise_observer_errors()

    def update(self, value) -> None:
        self._init(value)

    def observe(self, callback) -> Subscription:
        observer = self._doc._observe_map(self.integrated)
        self._doc._map_observers[observer] = (self, callback, arg_count(callback))
        subscription = Subscription(self._doc, observer)
        self._subscriptions.append(subscription)
        return subscription

    def observe_deep(self, callback) -> Subscription:
        observer = self._doc._observe_deep_map(self.integrated)
        self._doc._deep_observers[observer] = (callback, arg_count(callback))
        subscription = Subscription(self._doc, observer)
        self._subscriptions.append(subscription)
        return subscription

    def unobserve(self, subscription) -> None:
        self._subscriptions.remove(subscription)
        subscription.drop()

    def __repr__(self) -> str:
        return f"Map({self.to_py()!r})"

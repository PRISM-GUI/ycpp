from __future__ import annotations

from . import _ycpp
from ._event import Subscription, arg_count


class Map:
    """A shared map, dict-like and shaped like pycrdt's Map."""

    def __init__(self, init=None, *, _doc=None, _integrated=None) -> None:
        self._doc = _doc
        self._prelim = None if _integrated is not None else init
        self._ref = _integrated
        self._subscriptions = []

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
        if isinstance(value, Map):
            if self._ref.contains(key):
                self._ref.erase(key)
            value._integrate(self._doc, self._ref.make_child(key))
        else:
            self._ref.set(key, value)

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
        self._check_key(key)
        with self.doc.transaction():
            self.integrated.erase(key)

    def __getitem__(self, key):
        self._check_key(key)
        child = self.integrated.child(key)
        if child.connected():
            return Map(_doc=self._doc, _integrated=child)
        return self.integrated.get(key)

    def __setitem__(self, key, value) -> None:
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        with self.doc.transaction():
            self._set(key, value)

    def __iter__(self):
        return self.keys()

    def __contains__(self, key) -> bool:
        return isinstance(key, str) and self.integrated.contains(key)

    def get(self, *args):
        key, *default = args
        with self.doc.transaction():
            if self.__contains__(key):
                return self[key]
            return default[0] if default else None

    def pop(self, *args):
        key, *default = args
        with self.doc.transaction():
            if not self.__contains__(key):
                if not default:
                    raise KeyError(key)
                return default[0]
            value = self[key]
            if isinstance(value, Map):
                value = value.to_py()
            del self[key]
            return value

    def keys(self):
        with self.doc.transaction():
            return iter(self.integrated.keys())

    def values(self):
        with self.doc.transaction():
            for key in self.integrated.keys():
                yield self[key]

    def items(self):
        with self.doc.transaction():
            for key in self.integrated.keys():
                yield key, self[key]

    def clear(self) -> None:
        with self.doc.transaction():
            self.integrated.clear()

    def update(self, value) -> None:
        self._init(value)

    def observe(self, callback) -> Subscription:
        observer = self._doc._observe_map(self.integrated)
        self._doc._map_observers[observer] = (self, callback, arg_count(callback))
        subscription = Subscription(self._doc, observer)
        self._subscriptions.append(subscription)
        return subscription

    def unobserve(self, subscription) -> None:
        self._subscriptions.remove(subscription)
        subscription.drop()

    def __repr__(self) -> str:
        return f"Map({self.to_py()!r})"

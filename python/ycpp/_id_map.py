"""Attributed id ranges (pycrdt's IdMap, ContentAttribute and AttrRange).

An id map is what a delete set becomes once each range carries metadata: Yjs uses it to record who
deleted what. The coverage is kept per client as sorted, non-overlapping ranges.
"""

from __future__ import annotations

import json
import math

from . import _ycpp
from ._undo import IdSet

# Integers inside the JS safe range come back from Yjs as floats, larger ones as ints.
_SAFE_INT = 2**53

_MAGIC = b"YIDM\x01"


def _js_number(value: int) -> int | float:
    return float(value) if -_SAFE_INT < value < _SAFE_INT else value


def _normalize(value):
    if value is None or isinstance(value, (str, bool)):
        return value
    if isinstance(value, int):
        return _js_number(value)
    if isinstance(value, float):
        if not math.isfinite(value):
            raise ValueError("attribute values must be finite numbers")
        return value
    if isinstance(value, (list, tuple)):
        return [_normalize(item) for item in value]
    if isinstance(value, dict):
        return {_string_key(key): _normalize(item) for key, item in value.items()}
    raise TypeError(f"unsupported attribute value type: {type(value)!r}")


def _string_key(key) -> str:
    if not isinstance(key, str):
        raise TypeError(f"attribute value keys must be strings, got {type(key)!r}")
    return key


class ContentAttribute:
    """One metadata entry: a name and a JSON-compatible value."""

    __slots__ = ("_name", "_value", "_key")

    def __init__(self, name: str, value) -> None:
        if not isinstance(name, str):
            raise TypeError(f"attribute name must be a string, got {type(name)!r}")
        self._name = name
        self._value = _normalize(value)
        # Sorted keys make dict comparison independent of insertion order.
        self._key = (
            name,
            json.dumps(self._value, sort_keys=True, separators=(",", ":")),
        )

    @property
    def name(self) -> str:
        return self._name

    @property
    def value(self):
        return self._value

    def __eq__(self, other) -> bool:
        if not isinstance(other, ContentAttribute):
            return NotImplemented
        return self._key == other._key

    def __hash__(self) -> int:
        return hash(self._key)

    def __repr__(self) -> str:
        return f"ContentAttribute({self._name!r}, {self._value!r})"


class AttrRange:
    """A clock range [start, end) and the attributes covering it."""

    __slots__ = ("_start", "_end", "_attributes")

    def __init__(self, start: int, end: int, attributes) -> None:
        self._start = start
        self._end = end
        self._attributes = list(attributes)

    @property
    def start(self) -> int:
        return self._start

    @property
    def end(self) -> int:
        return self._end

    @property
    def attributes(self) -> list[ContentAttribute]:
        return self._attributes

    def __eq__(self, other) -> bool:
        if not isinstance(other, AttrRange):
            return NotImplemented
        return (self._start, self._end, self._attributes) == (
            other._start,
            other._end,
            other._attributes,
        )

    def __repr__(self) -> str:
        return f"AttrRange({self._start}, {self._end}, {self._attributes!r})"


# Ranges are (start, length, attributes) triples, sorted by start.


def _subtract(ranges, clock: int, length: int):
    end = clock + length
    kept = []
    for start, span, attributes in ranges:
        stop = start + span
        if stop <= clock or start >= end:
            kept.append((start, span, attributes))
            continue
        if start < clock:
            kept.append((start, clock - start, attributes))
        if stop > end:
            kept.append((end, stop - end, attributes))
    return kept


def _normalized(ranges):
    merged = []
    for start, span, attributes in sorted(ranges):
        if merged:
            last_start, last_span, last_attributes = merged[-1]
            if last_attributes == attributes and last_start + last_span == start:
                merged[-1] = (last_start, last_span + span, last_attributes)
                continue
        merged.append((start, span, attributes))
    return merged


def _intersection(ranges, other):
    kept = []
    for start, span, attributes in ranges:
        end = start + span
        for other_start, other_span, _ in other:
            low = max(start, other_start)
            high = min(end, other_start + other_span)
            if low < high:
                kept.append((low, high - low, attributes))
    return _normalized(kept)


def _set(clients: dict, client: int, clock: int, length: int, attributes) -> None:
    if length <= 0 or not attributes:
        return
    ranges = _subtract(clients.get(client, ()), clock, length)
    ranges.append((clock, length, tuple(attributes)))
    clients[client] = _normalized(ranges)


class IdMap:
    """Ranges of ids, each covered by a list of ContentAttribute."""

    __slots__ = ("_clients",)

    def __init__(self, _clients=None) -> None:
        self._clients = {} if _clients is None else _clients

    def is_empty(self) -> bool:
        return not self._clients

    def __bool__(self) -> bool:
        return not self.is_empty()

    def contains(self, client: int, clock: int) -> bool:
        return any(
            start <= clock < start + span
            for start, span, _ in self._clients.get(client, ())
        )

    def insert(self, client: int, clock: int, length: int, attributes) -> None:
        _set(self._clients, client, clock, length, attributes)

    def remove(self, client: int, clock: int, length: int) -> None:
        if client not in self._clients:
            return
        kept = _subtract(self._clients[client], clock, length)
        if kept:
            self._clients[client] = kept
        else:
            del self._clients[client]

    def attributions(self, client: int, clock: int, length: int) -> list[AttrRange]:
        end = clock + length
        ranges = []
        position = clock
        for start, span, attributes in self._clients.get(client, ()):
            stop = start + span
            if stop <= position or start >= end:
                continue
            low = max(start, position)
            high = min(stop, end)
            if low > position:
                ranges.append(AttrRange(position, low, []))
            ranges.append(AttrRange(low, high, attributes))
            position = high
        if position < end:
            ranges.append(AttrRange(position, end, []))
        return ranges

    def entries(self) -> list[tuple[int, AttrRange]]:
        return [
            (client, AttrRange(start, start + span, attributes))
            for client, ranges in sorted(self._clients.items())
            for start, span, attributes in ranges
        ]

    def __iter__(self):
        return iter(self.entries())

    def merge_with(self, other: IdMap) -> None:
        for client, ranges in list(other._clients.items()):
            for start, span, attributes in list(ranges):
                _set(self._clients, client, start, span, attributes)

    @classmethod
    def merge_many(cls, maps) -> IdMap:
        merged = cls()
        for id_map in maps:
            merged.merge_with(id_map)
        return merged

    def intersect_with(self, other: IdMap) -> None:
        if not isinstance(other, IdMap):
            raise TypeError(f"cannot intersect an IdMap with {type(other)!r}")
        self._clients = {
            client: _intersection(ranges, other._clients.get(client, ()))
            for client, ranges in self._clients.items()
            if client in other._clients
        }
        self._clients = {
            client: ranges for client, ranges in self._clients.items() if ranges
        }

    def diff_with(self, other) -> None:
        if isinstance(other, IdMap):
            coverage = other._clients
        elif isinstance(other, IdSet):
            coverage = _clients_from_id_set(other)
        else:
            raise TypeError(f"cannot subtract {type(other)!r} from an IdMap")
        for client, ranges in coverage.items():
            for start, span, _ in ranges:
                self.remove(client, start, span)

    def filter(self, predicate) -> IdMap:
        kept = IdMap()
        for client, ranges in self._clients.items():
            for start, span, attributes in ranges:
                if predicate(list(attributes)):
                    kept.insert(client, start, span, attributes)
        return kept

    def as_id_set(self) -> IdSet:
        id_set = IdSet()
        for client, ranges in self._clients.items():
            for start, span, _ in ranges:
                id_set._set.add(client, start, span)
        return id_set

    @classmethod
    def from_set(cls, id_set: IdSet, attributes) -> IdMap:
        id_map = cls()
        attributes = list(attributes)
        for client, ranges in _clients_from_id_set(id_set).items():
            for start, span, _ in ranges:
                id_map.insert(client, start, span, attributes)
        return id_map

    def encode(self) -> bytes:
        payload = [
            [
                client,
                [
                    [start, span, [[a.name, a.value] for a in attributes]]
                    for start, span, attributes in ranges
                ],
            ]
            for client, ranges in sorted(self._clients.items())
        ]
        return _MAGIC + json.dumps(payload, separators=(",", ":")).encode()

    @classmethod
    def decode(cls, data: bytes) -> IdMap:
        if not data.startswith(_MAGIC):
            raise ValueError("not an encoded IdMap")
        try:
            payload = json.loads(data[len(_MAGIC) :])
            id_map = cls()
            for client, ranges in payload:
                for start, span, attributes in ranges:
                    id_map.insert(
                        client,
                        start,
                        span,
                        [ContentAttribute(name, value) for name, value in attributes],
                    )
        except (TypeError, ValueError) as error:
            raise ValueError("malformed IdMap") from error
        return id_map

    def __eq__(self, other) -> bool:
        if not isinstance(other, IdMap):
            return NotImplemented
        return self._clients == other._clients

    def __or__(self, other) -> IdMap:
        if not isinstance(other, IdMap):
            return NotImplemented
        union = IdMap()
        union.merge_with(self)
        union.merge_with(other)
        return union

    def __ior__(self, other) -> IdMap:
        if not isinstance(other, IdMap):
            return NotImplemented
        self.merge_with(other)
        return self

    def __and__(self, other) -> IdMap:
        if not isinstance(other, IdMap):
            return NotImplemented
        intersection = IdMap()
        intersection.merge_with(self)
        intersection.intersect_with(other)
        return intersection

    def __iand__(self, other) -> IdMap:
        if not isinstance(other, IdMap):
            return NotImplemented
        self.intersect_with(other)
        return self

    def __sub__(self, other) -> IdMap:
        if not isinstance(other, (IdMap, IdSet)):
            return NotImplemented
        difference = IdMap()
        difference.merge_with(self)
        difference.diff_with(other)
        return difference

    def __isub__(self, other) -> IdMap:
        if not isinstance(other, (IdMap, IdSet)):
            return NotImplemented
        self.diff_with(other)
        return self

    def __repr__(self) -> str:
        return f"IdMap({self.entries()!r})"


def _clients_from_id_set(id_set: IdSet) -> dict:
    clients: dict = {}
    for client, clock, length in id_set._set.ranges():
        # A native delete set is a plain coverage: no attributes on its ranges.
        if length:
            clients.setdefault(client, []).append((clock, length, ()))
    return {client: _normalized(ranges) for client, ranges in clients.items()}

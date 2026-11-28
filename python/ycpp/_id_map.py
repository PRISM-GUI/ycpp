"""Attributed id ranges (pycrdt's IdMap, ContentAttribute and AttrRange).

An id map is what a delete set becomes once each range carries metadata: Yjs uses it to record who
deleted what. The coverage is kept per client as sorted, non-overlapping ranges.
"""

from __future__ import annotations

import json
import math
import struct

from . import _ycpp
from ._sync import write_var_uint
from ._undo import IdSet

# Integers inside the JS safe range come back from Yjs as floats, larger ones as ints.
_SAFE_INT = 2**53

# The bytes of yrs' IdMap codec, as pycrdt 0.14.13 (yrs 0.28.1) writes them.
_TAG_UNDEFINED = 127
_TAG_NULL = 126
_TAG_INTEGER = 125
_TAG_FLOAT32 = 124
_TAG_FLOAT64 = 123
_TAG_BIGINT = 122
_TAG_FALSE = 121
_TAG_TRUE = 120
_TAG_STRING = 119
_TAG_MAP = 118
_TAG_ARRAY = 117

# The C++ Any decoder's max_any_depth: nesting past it is malformed input, not data to buffer.
_MAX_DEPTH = 32
# lib0 counts in JavaScript numbers: nothing beyond the safe integer range is a valid count.
_MAX_SAFE_INTEGER = 2**53 - 1


def _js_number(value: int) -> int | float:
    return float(value) if -_SAFE_INT < value < _SAFE_INT else value


def _canonical_number(value):
    """The number as Rust's Number compares it: an int that is exactly a double is that double."""
    if isinstance(value, bool) or not isinstance(value, int):
        return value
    try:
        number = float(value)
    except OverflowError:
        return value
    return number if math.isfinite(number) and int(number) == value else value


def _canonical(value):
    if isinstance(value, list):
        return [_canonical(item) for item in value]
    if isinstance(value, dict):
        return {key: _canonical(item) for key, item in value.items()}
    return _canonical_number(value)


def _write_string(out: bytearray, text: str) -> None:
    data = text.encode()
    out.extend(write_var_uint(len(data)))
    out.extend(data)


def _write_float(out: bytearray, value: float) -> None:
    try:
        packed = struct.pack(">f", value)
    except OverflowError:
        packed = b""
    if packed and struct.unpack(">f", packed)[0] == value:
        out.append(_TAG_FLOAT32)
        out.extend(packed)
    else:
        out.append(_TAG_FLOAT64)
        out.extend(struct.pack(">d", value))


def _write_integer(out: bytearray, value: int) -> None:
    if not -(2**63) <= value < 2**63:
        raise ValueError("attribute integer out of the 64-bit range")
    try:
        number = float(value)
    except OverflowError:
        number = math.inf
    if math.isfinite(number) and int(number) == value:
        _write_float(out, number)
    else:
        out.append(_TAG_BIGINT)
        out.extend(struct.pack(">q", value))


def _write_value(out: bytearray, value) -> None:
    if value is None:
        out.append(_TAG_NULL)
    elif value is True:
        out.append(_TAG_TRUE)
    elif value is False:
        out.append(_TAG_FALSE)
    elif isinstance(value, str):
        out.append(_TAG_STRING)
        _write_string(out, value)
    elif isinstance(value, int):
        _write_integer(out, value)
    elif isinstance(value, float):
        _write_float(out, value)
    elif isinstance(value, list):
        out.append(_TAG_ARRAY)
        out.extend(write_var_uint(len(value)))
        for item in value:
            _write_value(out, item)
    elif isinstance(value, dict):
        out.append(_TAG_MAP)
        out.extend(write_var_uint(len(value)))
        for key, item in value.items():
            _write_string(out, key)
            _write_value(out, item)
    else:
        raise TypeError(f"unsupported attribute value type: {type(value)!r}")


class _Reader:
    """A bounded reader over an encoded IdMap: malformed bytes raise ValueError."""

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.position = 0

    def byte(self) -> int:
        if self.position >= len(self.data):
            raise ValueError("malformed IdMap")
        value = self.data[self.position]
        self.position += 1
        return value

    def var_uint(self) -> int:
        value = 0
        for index in range(8):
            byte = self.byte()
            value |= (byte & 127) << (7 * index)
            if byte < 128:
                if value > _MAX_SAFE_INTEGER:
                    raise ValueError("malformed IdMap")
                return value
        raise ValueError("malformed IdMap")

    def string(self) -> str:
        length = self.var_uint()
        end = self.position + length
        if end > len(self.data):
            raise ValueError("malformed IdMap")
        text = self.data[self.position : end].decode()
        self.position = end
        return text

    def var_int(self) -> int:
        byte = self.byte()
        negative = bool(byte & 0x40)
        value = byte & 0x3F
        shift = 6
        count = 1
        while byte & 0x80:
            if count == 8:
                raise ValueError("malformed IdMap")
            byte = self.byte()
            value |= (byte & 0x7F) << shift
            shift += 7
            count += 1
        if value > _MAX_SAFE_INTEGER:
            raise ValueError("malformed IdMap")
        return -value if negative else value

    def value(self, depth: int = 0):
        if depth > _MAX_DEPTH:
            raise ValueError("malformed IdMap")
        tag = self.byte()
        if tag == _TAG_UNDEFINED or tag == _TAG_NULL:
            return None
        if tag == _TAG_TRUE:
            return True
        if tag == _TAG_FALSE:
            return False
        if tag == _TAG_STRING:
            return self.string()
        if tag == _TAG_FLOAT32:
            return struct.unpack(">f", self.take(4))[0]
        if tag == _TAG_FLOAT64:
            return struct.unpack(">d", self.take(8))[0]
        if tag == _TAG_BIGINT:
            return struct.unpack(">q", self.take(8))[0]
        if tag == _TAG_INTEGER:
            return _js_number(self.var_int())
        if tag == _TAG_ARRAY:
            return [self.value(depth + 1) for _ in range(self.var_uint())]
        if tag == _TAG_MAP:
            return {
                self.string(): self.value(depth + 1) for _ in range(self.var_uint())
            }
        raise ValueError("malformed IdMap")

    def take(self, length: int) -> bytes:
        end = self.position + length
        if end > len(self.data):
            raise ValueError("malformed IdMap")
        data = self.data[self.position : end]
        self.position = end
        return data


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
        # Sorted keys make dict comparison independent of insertion order, and numbers compare like
        # Rust's Number, where an integer that a double represents exactly equals that double.
        self._key = (
            name,
            json.dumps(_canonical(self._value), sort_keys=True, separators=(",", ":")),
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
        """Encodes the map as yrs' IdMap codec, byte-compatible with pycrdt/Yjs.

        Clients are sorted and their ids delta-encoded; attribute values and names are interned as
        dense ids in first-seen order, as yrs does.
        """
        out = bytearray()
        out.extend(write_var_uint(len(self._clients)))
        attributions: list[ContentAttribute] = []
        names: list[str] = []
        previous_client = 0
        for client, ranges in sorted(self._clients.items()):
            out.extend(write_var_uint(client - previous_client))
            previous_client = client
            out.extend(write_var_uint(len(ranges)))
            for start, span, attributes in ranges:
                out.extend(write_var_uint(start))
                out.extend(write_var_uint(span))
                out.extend(write_var_uint(len(attributes)))
                for attribute in attributes:
                    try:
                        attribute_id = attributions.index(attribute)
                    except ValueError:
                        attribute_id = len(attributions)
                        attributions.append(attribute)
                        out.extend(write_var_uint(attribute_id))
                        try:
                            name_id = names.index(attribute.name)
                        except ValueError:
                            name_id = len(names)
                            names.append(attribute.name)
                            out.extend(write_var_uint(name_id))
                            _write_string(out, attribute.name)
                        else:
                            out.extend(write_var_uint(name_id))
                        _write_value(out, attribute.value)
                    else:
                        out.extend(write_var_uint(attribute_id))
        return bytes(out)

    @classmethod
    def decode(cls, data: bytes) -> IdMap:
        """Decodes yrs' IdMap codec, as pycrdt/Yjs encodes it."""
        reader = _Reader(data)
        try:
            clients: dict = {}
            client = 0
            attributions: list[ContentAttribute] = []
            names: list[str] = []
            for _ in range(reader.var_uint()):
                client += reader.var_uint()
                range_count = reader.var_uint()
                if range_count == 0:
                    clients.setdefault(client, [])
                    continue
                for _ in range(range_count):
                    start = reader.var_uint()
                    span = reader.var_uint()
                    attributes = []
                    for _ in range(reader.var_uint()):
                        attribute_id = reader.var_uint()
                        if attribute_id < len(attributions):
                            attributes.append(attributions[attribute_id])
                            continue
                        if attribute_id != len(attributions):
                            raise ValueError("malformed IdMap")
                        name_id = reader.var_uint()
                        if name_id < len(names):
                            name = names[name_id]
                        elif name_id == len(names):
                            name = reader.string()
                            names.append(name)
                        else:
                            raise ValueError("malformed IdMap")
                        attribute = ContentAttribute(name, reader.value())
                        attributions.append(attribute)
                        attributes.append(attribute)
                    _set(clients, client, start, span, attributes)
            return cls(clients)
        except (
            struct.error,
            UnicodeDecodeError,
            RecursionError,
            TypeError,
            IndexError,
        ) as error:
            raise ValueError("malformed IdMap") from error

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

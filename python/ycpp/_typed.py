"""Typed containers: pycrdt's typed layer over Doc, Array and Map (python/tests/pycrdt_suite/test_typed.py)."""

from __future__ import annotations

from types import UnionType
from typing import Any, Generic, TypeVar, Union, get_args, get_origin, get_type_hints

from ._array import Array
from ._doc import Doc
from ._map import Map

T = TypeVar("T")


class Typed:
    """Maps attribute access onto a shared container: the annotations name the fields."""

    _: Any

    def __init__(self) -> None:
        self.__dict__["annotations"] = {
            name: kind
            for name, kind in get_type_hints(type(self).mro()[0]).items()
            if name != "_"
        }

    def __getattr__(self, key: str) -> Any:
        annotations = self.__dict__["annotations"]
        if key not in annotations:
            raise AttributeError(f'"{type(self).mro()[0]}" has no attribute "{key}"')
        expected_type = annotations[key]
        if hasattr(expected_type, "mro") and Typed in expected_type.mro():
            return expected_type(self._[key])
        return self._[key]

    def __setattr__(self, key: str, value: Any) -> None:
        if key == "_":
            self.__dict__["_"] = value
            return
        annotations = self.__dict__["annotations"]
        if key not in annotations:
            raise AttributeError(f'"{type(self).mro()[0]}" has no attribute "{key}"')
        expected_type = annotations[key]
        origin = get_origin(expected_type)
        if origin in (Union, UnionType):
            expected_types = get_args(expected_type)
        elif origin is not None:
            expected_type = origin
            expected_types = (expected_type,)
        else:
            expected_types = (expected_type,)
        if type(value) not in expected_types:
            raise TypeError(
                f'Incompatible types in assignment (expression has type "{expected_type}", '
                f'variable has type "{type(value)}")'
            )
        self._[key] = value._ if isinstance(value, Typed) else value


class TypedArray(Typed, Generic[T]):
    """An Array whose items are wrapped as the `type` annotation says."""

    type: T
    _: Array

    def __init__(self, array: TypedArray | Array | None = None) -> None:
        super().__init__()
        if isinstance(array, TypedArray):
            array = array._
        elif array is None:
            array = Array()
        self._ = array
        self.__dict__["type"] = self.__dict__["annotations"]["type"]

    def __getitem__(self, key):
        return self.__dict__["type"](self._[key])

    def __setitem__(self, key, value) -> None:
        self._[key] = value._ if isinstance(value, Typed) else value

    def append(self, value) -> None:
        self._.append(value._ if isinstance(value, Typed) else value)

    def extend(self, values) -> None:
        self._.extend(
            [value._ if isinstance(value, Typed) else value for value in values]
        )

    def __len__(self) -> int:
        return len(self._)


class TypedMap(Typed):
    """A Map whose keys are the annotations of the subclass."""

    _: Map

    def __init__(self, map: TypedMap | Map | None = None) -> None:
        super().__init__()
        if isinstance(map, TypedMap):
            map = map._
        elif map is None:
            map = Map()
        self._ = map


class TypedDoc(Typed):
    """A Doc whose root types are the annotations of the subclass, created on construction."""

    _: Doc

    def __init__(self, doc: TypedDoc | Doc | None = None) -> None:
        super().__init__()
        if isinstance(doc, TypedDoc):
            doc = doc._
        elif doc is None:
            doc = Doc()
        assert isinstance(doc, Doc)
        self._ = doc
        for name, kind in self.__dict__["annotations"].items():
            root = kind()
            doc[name] = root._ if isinstance(root, Typed) else root

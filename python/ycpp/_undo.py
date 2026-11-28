from __future__ import annotations

import itertools

from . import _ycpp

# A manager's own token is a negative counter; a document's origin tokens start at 1, so the two
# cannot collide.
_manager_origins = itertools.count(1)

# Stack item metadata is a Python object, so it lives here, keyed by the native item's uid: a copy of
# an item a manager keeps still names the same metadata.
_METAS: dict = {}


class IdSet:
    """The ids one stack item replaces or restores, in their encoded form (pycrdt's IdSet)."""

    __slots__ = ("_set",)

    def __init__(self, _set=None) -> None:
        self._set = _ycpp.IdSet() if _set is None else _set

    def encode(self) -> bytes:
        return self._set.encode()

    @classmethod
    def decode(cls, data: bytes) -> "IdSet":
        return cls(_ycpp.IdSet.decode(data))

    def __repr__(self) -> str:
        return f"IdSet({self.encode()!r})"


class StackItem:
    """One undo step: what it deletes to undo, and what it must put back.

    pycrdt keeps a step's metadata as one arbitrary Python object; it is kept here, keyed by the key
    the native item carries, so an item read back from a manager still reports it.
    """

    __slots__ = ("_item", "_key", "_meta")

    def __init__(self, doc, deletions, insertions, meta=None) -> None:
        self._item = _ycpp.StackItem(_raw_id_set(deletions), _raw_id_set(insertions))
        self._key = self._item.uid()
        self._meta = None
        self.meta = meta

    @classmethod
    def _wrap(cls, item: _ycpp.StackItem) -> "StackItem":
        wrapped = cls.__new__(cls)
        wrapped._item = item
        wrapped._key = item.uid()
        wrapped._meta = _METAS.get(wrapped._key)
        return wrapped

    @property
    def meta(self):
        return self._meta

    @meta.setter
    def meta(self, value) -> None:
        self._meta = value
        _METAS[self._key] = value

    @property
    def deletions(self) -> IdSet:
        return IdSet(self._item.deletions())

    @property
    def insertions(self) -> IdSet:
        return IdSet(self._item.insertions())

    @classmethod
    def __class_getitem__(cls, item):
        return cls

    @staticmethod
    def merge(left: "StackItem", right: "StackItem", handler=None) -> "StackItem":
        """Fold two steps into one; without a handler the left item's metadata wins."""
        merged = StackItem._wrap(_ycpp.StackItem.merge(left._item, right._item))
        merged.meta = (
            handler(left.meta, right.meta) if handler is not None else left.meta
        )
        return merged


def _raw_id_set(value):
    return value._set if isinstance(value, IdSet) else value


class UndoManager:
    """Records the edits its scopes make, and puts them back on undo (pycrdt's UndoManager).

    ``timestamp`` is called to date a stack item, with the document locked: it must not touch this
    document, and reaching into another document can deadlock two documents that do so at the same
    time. Read a clock and return the value.
    """

    def __init__(
        self,
        *,
        doc=None,
        scopes=(),
        capture_timeout_millis: int = 500,
        timestamp=None,
        undo_stack=None,
        redo_stack=None,
    ) -> None:
        scopes = list(scopes)
        self._doc = doc if doc is not None else (scopes[0].doc if scopes else None)
        self._origin = -next(_manager_origins)
        # Origins a caller asked to track, by token; empty means "track every origin".
        self._origins: set[int] = set()
        self._tracked_refs: list = []
        self._native_origins = {None}
        self._capture_timeout = capture_timeout_millis
        self._timestamp = timestamp
        self._handle = None
        if self._doc is not None:
            self._handle = _ycpp.UndoManager(
                self._doc._doc,
                capture_timeout_millis,
                timestamp,
                [item._item for item in (undo_stack or ())],
                [item._item for item in (redo_stack or ())],
            )
            self._handle.set_origin(self._origin)
            for scope in scopes:
                self._check_scope(scope)
                self._handle.add_scope(scope._ref)

    def _check_scope(self, scope) -> None:
        if scope.doc is not self._doc:
            raise ValueError("scope must belong to the manager's document")

    def _ensure(self) -> _ycpp.UndoManager:
        if self._handle is None:
            if self._doc is None:
                raise RuntimeError("the undo manager has no document")
            self._handle = _ycpp.UndoManager(
                self._doc._doc, self._capture_timeout, self._timestamp, [], []
            )
            self._handle.set_origin(self._origin)
            self._sync_origins()
        return self._handle

    @property
    def origin(self) -> int:
        return self._origin

    def expand_scope(self, scope) -> None:
        self._check_scope(scope)
        self._ensure().expand_scope(scope._ref)

    def include_origin(self, origin) -> None:
        token = self._doc._origin_token(origin)
        self._origins.add(token)
        self._tracked_refs.append(origin)
        self._sync_origins()

    def exclude_origin(self, origin) -> None:
        self._origins.discard(self._doc._origin_token(origin))
        self._sync_origins()

    def _sync_origins(self) -> None:
        handle = self._handle
        if handle is None:
            return
        # No origin asked for means every origin is tracked, which is the null origin alone: a
        # transaction a peer applies carries no origin on this side.
        wanted = set(self._origins) if self._origins else {None}
        for token in self._native_origins - wanted:
            handle.remove_tracked_origin(token)
        for token in wanted - self._native_origins:
            handle.add_tracked_origin(token)
        self._native_origins = wanted

    def can_undo(self) -> bool:
        return self._ensure().can_undo()

    def can_redo(self) -> bool:
        return self._ensure().can_redo()

    def undo(self) -> bool:
        return self._ensure().undo()

    def redo(self) -> bool:
        return self._ensure().redo()

    def clear(self) -> None:
        self._ensure().clear()

    @property
    def undo_stack(self) -> list:
        return [StackItem._wrap(item) for item in self._ensure().undo_stack()]

    @property
    def redo_stack(self) -> list:
        return [StackItem._wrap(item) for item in self._ensure().redo_stack()]

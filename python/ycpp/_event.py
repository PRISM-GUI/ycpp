from __future__ import annotations

from inspect import signature


class Subscription:
    def __init__(self, doc, observer: int) -> None:
        self._doc = doc
        self._observer = observer
        self._active = observer != 0

    def drop(self) -> None:
        if self._active:
            self._active = False
            self._doc._unobserve(self._observer)

    def __repr__(self) -> str:
        state = "active" if self._active else "dropped"
        return f"Subscription({state})"


class _Event:
    """What the four event kinds share: a transaction built on first access.

    A one-argument callback, the common case, never asks for it, so the event costs no Transaction.
    """

    __slots__ = ()

    @property
    def transaction(self):
        transaction = self._transaction
        if transaction is None:
            transaction = self._transaction = self._doc._event_transaction()
        return transaction


class MapEvent(_Event):
    """A map change, shaped like pycrdt's: ``keys`` maps a key to its action and values."""

    __slots__ = ("target", "keys", "path", "_doc", "_transaction")

    def __init__(self, target, keys, doc) -> None:
        self.target = target
        self.keys = keys
        self.path = []
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return f"{{keys: {self.keys}, path: {self.path}}}"


class TextEvent(_Event):
    """A text change: ``delta`` is Yjs's delta list (insert/retain/delete operations)."""

    __slots__ = ("target", "delta", "path", "_doc", "_transaction")

    def __init__(self, target, delta, doc) -> None:
        self.target = target
        self.delta = delta
        self.path = []
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return f"{{delta: {self.delta}, path: {self.path}}}"


class ArrayEvent(_Event):
    """An array change: ``delta`` is Yjs's YArrayEvent delta (retain/insert/delete operations)."""

    __slots__ = ("target", "delta", "path", "_doc", "_transaction")

    def __init__(self, target, delta, doc) -> None:
        self.target = target
        self.delta = delta
        self.path = []
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return f"{{delta: {self.delta}, path: {self.path}}}"


class TransactionEvent(_Event):
    """A document update.

    ``before_state`` and ``after_state`` are state vectors encoded like pycrdt's, captured around
    the operation that produced the update.
    """

    __slots__ = ("update", "before_state", "after_state", "_doc", "_transaction")

    def __init__(self, update, before_state, after_state, doc) -> None:
        self.update = update
        self.before_state = before_state
        self.after_state = after_state
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return f"{{update: {self.update.hex()}}}"


def arg_count(callback) -> int:
    try:
        return len(signature(callback).parameters)
    except (TypeError, ValueError):
        return 1


def invoke(doc, callback, argc: int, event) -> None:
    try:
        if argc >= 2:
            callback(event, event.transaction)
        elif argc == 1:
            callback(event)
        else:
            callback()
    except Exception as exc:
        # pycrdt collects observer errors on the doc and raises them when the transaction exits.
        doc._add_exception(exc)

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


class MapEvent:
    """A map change, shaped like pycrdt's: ``keys`` maps a key to its action and values."""

    __slots__ = ("target", "keys", "path", "transaction")

    def __init__(self, target, keys, transaction) -> None:
        self.target = target
        self.keys = keys
        self.path = []
        self.transaction = transaction

    def __str__(self) -> str:
        return f"{{keys: {self.keys}, path: {self.path}}}"


class TextEvent:
    """A text change: ``delta`` is Yjs's delta list (insert/retain/delete operations)."""

    __slots__ = ("target", "delta", "path", "transaction")

    def __init__(self, target, delta, transaction) -> None:
        self.target = target
        self.delta = delta
        self.path = []
        self.transaction = transaction

    def __str__(self) -> str:
        return f"{{delta: {self.delta}, path: {self.path}}}"


class ArrayEvent:
    """An array change: ``delta`` is Yjs's YArrayEvent delta (retain/insert/delete operations)."""

    __slots__ = ("target", "delta", "path", "transaction")

    def __init__(self, target, delta, transaction) -> None:
        self.target = target
        self.delta = delta
        self.path = []
        self.transaction = transaction

    def __str__(self) -> str:
        return f"{{delta: {self.delta}, path: {self.path}}}"


class TransactionEvent:
    """A document update.

    ``before_state`` and ``after_state`` are state vectors encoded like pycrdt's, captured around
    the operation that produced the update.
    """

    __slots__ = ("update", "before_state", "after_state", "transaction")

    def __init__(self, update, before_state, after_state, transaction) -> None:
        self.update = update
        self.before_state = before_state
        self.after_state = after_state
        self.transaction = transaction

    def __str__(self) -> str:
        return f"{{update: {self.update.hex()}}}"


def arg_count(callback) -> int:
    try:
        return len(signature(callback).parameters)
    except (TypeError, ValueError):
        return 1


def invoke(doc, callback, argc: int, event) -> None:
    params = (event, event.transaction)
    try:
        callback(*params[:argc])
    except Exception as exc:
        # pycrdt collects observer errors on the doc and raises them when the transaction exits.
        doc._add_exception(exc)

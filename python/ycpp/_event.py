from __future__ import annotations

from inspect import iscoroutinefunction, signature


class _AsyncCallbackInSyncTransaction(RuntimeError):
    """Collected like an observer error, but the transaction exit raises it on the caller's side as
    pycrdt's async wrapper does: a sync transaction cannot have async observers at all."""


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

    def __init__(self, target, keys, doc, path=None) -> None:
        self.target = target
        self.keys = keys
        self.path = [] if path is None else path
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return (
            f"{{target: {self.target}, keys: {self.keys}, path: {self.path}, "
            f"transaction: {self.transaction}}}"
        )


class TextEvent(_Event):
    """A text change: ``delta`` is Yjs's delta list (insert/retain/delete operations)."""

    __slots__ = ("target", "delta", "path", "_doc", "_transaction")

    def __init__(self, target, delta, doc, path=None) -> None:
        self.target = target
        self.delta = delta
        self.path = [] if path is None else path
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return (
            f"{{target: {self.target}, delta: {self.delta}, path: {self.path}, "
            f"transaction: {self.transaction}}}"
        )


class ArrayEvent(_Event):
    """An array change: ``delta`` is Yjs's YArrayEvent delta (retain/insert/delete operations)."""

    __slots__ = ("target", "delta", "path", "_doc", "_transaction")

    def __init__(self, target, delta, doc, path=None) -> None:
        self.target = target
        self.delta = delta
        self.path = [] if path is None else path
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return (
            f"{{target: {self.target}, delta: {self.delta}, path: {self.path}, "
            f"transaction: {self.transaction}}}"
        )


class SubdocsEvent(_Event):
    """The subdocuments a transaction added, removed or loaded.

    ``added``, ``removed`` and ``loaded`` are lists of guids, as pycrdt's SubdocsEvent.
    """

    __slots__ = ("added", "removed", "loaded", "_doc", "_transaction")

    def __init__(self, added, removed, loaded, doc) -> None:
        self.added = added
        self.removed = removed
        self.loaded = loaded
        self._doc = doc
        self._transaction = None

    def __str__(self) -> str:
        return (
            f"{{added: {self.added}, removed: {self.removed}, loaded: {self.loaded}, "
            f"transaction: {self.transaction}}}"
        )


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


def _call(doc, callback, *args) -> None:
    """Run one observer callback: a coroutine function joins the async transaction's task group.

    anyio rather than asyncio, so the same code runs under trio as pycrdt's does.
    """
    if iscoroutinefunction(callback):
        task_group = doc._task_group
        if task_group is None:
            raise _AsyncCallbackInSyncTransaction(
                "Async callback in non-async transaction"
            )
        task_group.start_soon(callback, *args)
        return
    callback(*args)


def invoke(doc, callback, argc: int, event) -> None:
    try:
        if argc >= 2:
            _call(doc, callback, event, event.transaction)
        elif argc == 1:
            _call(doc, callback, event)
        else:
            _call(doc, callback)
    except Exception as exc:
        # pycrdt collects observer errors on the doc and raises them when the transaction exits.
        doc._add_exception(exc)


def invoke_deep(doc, callback, argc: int, events) -> None:
    """observeDeep: the callback receives the list of events, then the transaction."""
    try:
        if argc >= 2:
            _call(doc, callback, events, doc._event_transaction())
        elif argc == 1:
            _call(doc, callback, events)
        else:
            _call(doc, callback)
    except Exception as exc:
        doc._add_exception(exc)

from __future__ import annotations

import os
import threading
import uuid
import weakref
from functools import partial
from typing import Generic, TypeVar, get_origin

from anyio import (
    BrokenResourceError,
    ClosedResourceError,
    Lock as AsyncLock,
    create_memory_object_stream,
)
from anyio.streams.memory import MemoryObjectSendStream

from . import _ycpp
from ._stream import UnsubscribableStream, _with_unsubscribe
from ._event import (
    ArrayEvent,
    MapEvent,
    _AsyncCallbackInSyncTransaction,
    SubdocsEvent,
    Subscription,
    TextEvent,
    TransactionEvent,
    arg_count,
    invoke,
    invoke_deep,
)
from ._array import Array
from ._map import Map
from ._text import Text
from ._transaction import NewTransaction, ReadTransaction, Transaction
from ._xml import XmlElement, XmlEvent, XmlFragment, XmlText

T = TypeVar("T")


def _new_client_id() -> int:
    return int.from_bytes(os.urandom(4), "little")


def _live_delta(target, delta: list) -> list:
    """Yjs deltas name a nested type by position; pycrdt hands out the live wrapper instead."""
    position = 0
    for operation in delta:
        if "insert" in operation:
            values = operation["insert"]
            for offset, value in enumerate(values):
                if isinstance(value, dict) and not value:
                    values[offset] = target._value_at(position + offset)
            position += len(values)
        elif "retain" in operation:
            position += operation["retain"]
    return delta


def _empty_root(root):
    """An empty root of the same kind, so a restored document names its roots like the origin."""
    if isinstance(root, Text):
        return Text()
    if isinstance(root, Array):
        return Array()
    if type(root) is XmlFragment:
        return XmlFragment()
    return Map()


class _Dispatcher:
    """Routes low-level observer calls back to the owning Doc.

    The low-level doc holds this object, so it must not hold the Doc: a strong reference would make
    the Doc <-> extension pair an uncollectable cycle. The weak reference always resolves while an
    event can fire, since an event only fires from a call on the Doc.
    """

    __slots__ = ("_doc",)

    def __init__(self, doc: "Doc") -> None:
        self._doc = weakref.ref(doc)

    def doc_event(
        self, observer: int, update: bytes, before: bytes, after: bytes
    ) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_doc(observer, update, before, after)

    def map_event(self, observer: int, payload: dict) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_map(observer, payload)

    def text_event(self, observer: int, delta: list) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_text(observer, delta)

    def array_event(self, observer: int, delta: list) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_array(observer, delta)

    def deep_event(self, observer: int, payloads: list) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_deep(observer, payloads)

    def xml_event(self, observer: int, payload: dict) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_xml(observer, payload)

    def subdocs_event(self, observer: int, payload: dict) -> None:
        doc = self._doc()
        if doc is not None:
            doc._dispatch_subdocs(observer, payload)


class Doc(Generic[T]):
    """A shared document, shaped like pycrdt's Doc."""

    def __init__(
        self,
        init: dict | None = None,
        *,
        client_id: int | None = None,
        skip_gc: bool | None = None,
        guid: str | None = None,
        doc=None,
        Model=None,
        allow_multithreading: bool = False,
    ) -> None:
        if doc is not None:
            raise TypeError("wrapping an existing document is not supported by ycpp")
        if guid is not None and not isinstance(guid, str):
            raise ValueError("guid must be a string")
        if client_id is not None:
            if not isinstance(client_id, int) or isinstance(client_id, bool):
                raise ValueError(f"client_id must be an int, got {type(client_id)}")
            if client_id >= 2**53:
                raise ValueError("client_id cannot overflow 53 bits")
        if skip_gc is not None and not isinstance(skip_gc, bool):
            raise ValueError(f"skip_gc must be a bool, got {type(skip_gc)}")
        # Generated eagerly: a subdocument's guid is read from the native document when a parent
        # commits, before anyone asks the Python wrapper for it.
        if guid is None:
            guid = str(uuid.uuid4())
        low = _ycpp.Doc(
            _new_client_id() if client_id is None else client_id, not bool(skip_gc)
        )
        low.set_guid(guid)
        self._setup(low, guid, allow_multithreading)
        for key, value in (init or {}).items():
            self[key] = value
        self._Model = Model

    def _setup(self, low, guid, allow_multithreading=False) -> None:
        self._doc = low
        self._guid = guid
        self._local = threading.local()
        # Present from the start: reading a threading.local attribute that does not exist costs an
        # AttributeError inside the C implementation, which is slower than the check it feeds.
        self._local.errors = []
        self._subscriptions = []
        self._roots = {}
        self._Model = None
        self._dispatcher = _Dispatcher(self)
        # One token per distinct origin value: two origins compare with == and never share a token,
        # whatever their hashes are. A transaction carries the token natively, so an undo manager
        # tracks exactly the origins a caller named.
        self._origin_tokens: dict = {}
        # The Python object behind each token, so an event delivered outside any Python block can
        # report the origin the write carried.
        self._origin_values: dict = {}
        self._next_origin_token = 0
        # The origins of the transactions currently open, keyed by hash, as pycrdt's Doc._origins.
        self._origins: dict = {}
        self._allow_multithreading = allow_multithreading
        self._txn_lock = threading.Lock()
        self._txn_async_lock = AsyncLock()
        # A document that does not allow multithreading runs one transaction at a time across every
        # thread: this counts the natively open ones, whichever thread opened each.
        self._txn_count_lock = threading.Lock()
        self._open_transactions = 0
        # A handle onto a subdocument inside another one: every root it has was started before it
        # was nested, so none of them reads as None the way a root only seen in an update does.
        self._subdoc = False
        # The anyio task group an async transaction runs its observer coroutines in, shared with the
        # event callbacks like pycrdt's Doc._task_group.
        self._task_group = None
        self._doc_observers = {}
        self._map_observers = {}
        self._text_observers = {}
        self._array_observers = {}
        self._deep_observers = {}
        self._xml_observers = {}
        self._subdoc_observers = {}
        self._send_streams: dict[
            bool, set[MemoryObjectSendStream[TransactionEvent | SubdocsEvent]]
        ] = {False: set(), True: set()}
        self._event_subscription: dict[bool, Subscription] = {}
        # Events are produced on the writer's thread and consumed from other ones; events() and
        # unsubscribe mutate these maps while _send_event iterates them.
        self._events_lock = threading.Lock()

    @classmethod
    def _wrapped(cls, low) -> "Doc":
        """A subdocument handle: the binding owns the document, this wrapper carries the same one."""
        wrapped = cls.__new__(cls)
        wrapped._setup(low, low.guid())
        wrapped._subdoc = True
        return wrapped

    @classmethod
    def from_snapshot(cls, snapshot, doc: "Doc") -> "Doc":
        """A new document as it was at the snapshot, with the origin's client id, gc and guid."""
        restored = cls.__new__(cls)
        low = _ycpp.Doc.from_snapshot(snapshot._snapshot, doc._doc)
        restored._setup(low, low.guid())
        for key, root in doc._roots.items():
            restored[key] = _empty_root(root)
        return restored

    @property
    def client_id(self) -> int:
        return self._doc.client_id()

    @property
    def guid(self) -> str:
        # Generated on first read: a Doc that never exposes its identifier does not pay for a
        # uuid4 (an os.urandom call) at construction.
        value = self._guid
        if value is None:
            value = self._guid = str(uuid.uuid4())
        return value

    def _stack(self) -> list:
        stack = getattr(self._local, "stack", None)
        if stack is None:
            stack = self._local.stack = []
        return stack

    def _origin_token(self, origin) -> int:
        """The native token for a Python origin: equal origins share one, unequal ones never do."""
        try:
            token = self._origin_tokens.get(origin)
        except TypeError as error:
            raise TypeError("Origin must be hashable") from error
        if token is None:
            self._next_origin_token += 1
            token = self._next_origin_token
            self._origin_tokens[origin] = token
            self._origin_values[token] = origin
        return token

    def _current_transaction(self):
        return self._txn

    @property
    def _txn(self):
        """The transaction open on this thread, as pycrdt's Doc._txn: a second block joins it.

        The stack holds weak references, so a Transaction dropped without leaving its block can be
        committed by its finalizer instead of staying open until the document dies.
        """
        stack = self._stack()
        while stack:
            current = stack[-1]()
            if current is not None:
                return current
            stack.pop()
        return None

    def transaction(self, origin=None) -> Transaction:
        current = self._txn
        if current is not None:
            if origin is not None and origin != current.origin:
                raise RuntimeError(
                    "Nested transactions must have same origin as root transaction"
                )
            return current
        return Transaction(self, origin)

    def new_transaction(self, origin=None, timeout=None) -> NewTransaction:
        return NewTransaction(self, origin, timeout=timeout)

    def _read_transaction(self, transaction) -> ReadTransaction:
        return ReadTransaction(self, transaction.origin)

    def _begin_transaction(self, origin) -> int:
        # A document that does not allow multithreading refuses a transaction opened while another
        # one is still running, in any thread, as Yrs does; the caller gets a plain error.
        counted = False
        if not self._allow_multithreading:
            with self._txn_count_lock:
                if self._open_transactions:
                    raise RuntimeError("Already in a transaction")
                self._open_transactions += 1
            counted = True
        try:
            self._doc.set_local_origin(
                None if origin is None else self._origin_token(origin)
            )
            return self._doc.begin_transaction()
        except BaseException:
            if counted:
                self._release_transaction_slot()
            raise

    def _end_transaction(self, token) -> None:
        self._doc.end_transaction(token)
        if not self._allow_multithreading:
            self._release_transaction_slot()

    def _release_transaction_slot(self) -> None:
        with self._txn_count_lock:
            if self._open_transactions:
                self._open_transactions -= 1

    def _errors(self) -> list:
        errors = getattr(self._local, "errors", None)
        if errors is None:
            errors = self._local.errors = []
        return errors

    def _add_exception(self, error) -> None:
        self._errors().append(error)

    def _raise_observer_errors(self) -> None:
        # The common call has nothing to raise. Another thread has no list until one of its observer
        # callbacks fails, hence the try.
        try:
            errors = self._local.errors
        except AttributeError:
            return
        if errors:
            exceptions = tuple(errors)
            errors.clear()
            for error in exceptions:
                # An async observer reached from a sync transaction raises on the caller's side, as
                # pycrdt's async wrapper does, instead of joining the collected group.
                if isinstance(error, _AsyncCallbackInSyncTransaction):
                    raise error
            raise ExceptionGroup("Observer callback error", exceptions)

    def _unobserve(self, observer: int) -> None:
        self._doc_observers.pop(observer, None)
        self._map_observers.pop(observer, None)
        self._text_observers.pop(observer, None)
        self._array_observers.pop(observer, None)
        self._deep_observers.pop(observer, None)
        self._xml_observers.pop(observer, None)
        self._subdoc_observers.pop(observer, None)
        self._doc.unobserve(observer)

    def _observe_map(self, ref) -> int:
        return self._doc.observe_map(ref, self._dispatcher.map_event)

    def _observe_text(self, ref) -> int:
        return self._doc.observe_text(ref, self._dispatcher.text_event)

    def _observe_array(self, ref) -> int:
        return self._doc.observe_array(ref, self._dispatcher.array_event)

    def _observe_deep_map(self, ref) -> int:
        return self._doc.observe_deep_map(ref, self._dispatcher.deep_event)

    def _observe_deep_text(self, ref) -> int:
        return self._doc.observe_deep_text(ref, self._dispatcher.deep_event)

    def _observe_deep_array(self, ref) -> int:
        return self._doc.observe_deep_array(ref, self._dispatcher.deep_event)

    def _dispatch_doc(self, observer: int, update, before, after) -> None:
        entry = self._doc_observers.get(observer)
        if entry is None:
            return
        callback, argc = entry
        event = TransactionEvent(update, before, after, self)
        invoke(self, callback, argc, event)

    def _dispatch_map(self, observer: int, payload: dict) -> None:
        entry = self._map_observers.get(observer)
        if entry is None:
            return
        target, callback, argc = entry
        event = MapEvent(target, self._wrap_map_values(payload), self)
        invoke(self, callback, argc, event)

    def _event_transaction(self) -> Transaction:
        current = self._current_transaction()
        if current is not None:
            return current
        # No Python transaction block is open: the origin the write carried natively is the one an
        # undo or redo ran under, and an observer must see it.
        token = self._doc.event_origin()
        if token is None:
            return Transaction._from_native(self, None)
        return Transaction._from_native(self, self._origin_values.get(token, token))

    def _dispatch_text(self, observer: int, delta: list) -> None:
        entry = self._text_observers.get(observer)
        if entry is None:
            return
        target, callback, argc = entry
        event = TextEvent(target, delta, self)
        invoke(self, callback, argc, event)

    def _dispatch_array(self, observer: int, delta: list) -> None:
        entry = self._array_observers.get(observer)
        if entry is None:
            return
        target, callback, argc = entry
        event = ArrayEvent(target, _live_delta(target, delta), self)
        invoke(self, callback, argc, event)

    def _wrap_target(self, target):
        if isinstance(target, _ycpp.MapRef):
            return Map(_doc=self, _integrated=target)
        if isinstance(target, _ycpp.TextRef):
            return Text(_doc=self, _integrated=target)
        if isinstance(target, _ycpp.XmlFragmentRef):
            return XmlFragment(_doc=self, _integrated=target)
        if isinstance(target, _ycpp.XmlElementRef):
            return XmlElement(_doc=self, _integrated=target)
        if isinstance(target, _ycpp.XmlTextRef):
            return XmlText(_doc=self, _integrated=target)
        return Array(_doc=self, _integrated=target)

    def _dispatch_deep(self, observer: int, payloads: list) -> None:
        entry = self._deep_observers.get(observer)
        if entry is None:
            return
        callback, argc = entry
        events = []
        for payload in payloads:
            target = self._wrap_target(payload["target"])
            path = payload["path"]
            if payload["kind"] == "map":
                events.append(
                    MapEvent(target, self._wrap_map_values(payload["keys"]), self, path)
                )
            elif payload["kind"] == "text":
                events.append(TextEvent(target, payload["delta"], self, path))
            elif payload["kind"] == "xml":
                events.append(
                    XmlEvent(
                        target,
                        payload["children_changed"],
                        self._wrap_map_values(payload["keys"]),
                        payload["delta"],
                        self,
                        path,
                    )
                )
            else:
                events.append(ArrayEvent(target, payload["delta"], self, path))
        invoke_deep(self, callback, argc, events)

    def _dispatch_xml(self, observer: int, payload: dict) -> None:
        entry = self._xml_observers.get(observer)
        if entry is None:
            return
        node, callback, argc = entry
        event = XmlEvent(
            node,
            payload["children_changed"],
            self._wrap_map_values(payload["keys"]),
            payload["delta"],
            self,
        )
        invoke(self, callback, argc, event)

    def _wrap_map_values(self, payload: dict) -> dict:
        for change in payload.values():
            value = change.get("newValue")
            if isinstance(value, _ycpp.MapRef):
                change["newValue"] = Map(_doc=self, _integrated=value)
        return payload

    def _dispatch_subdocs(self, observer: int, payload: dict) -> None:
        entry = self._subdoc_observers.get(observer)
        if entry is None:
            return
        callback, argc = entry
        event = SubdocsEvent(
            list(payload["added"]),
            list(payload["removed"]),
            list(payload["loaded"]),
            self,
        )
        invoke(self, callback, argc, event)

    def get_state(self) -> bytes:
        return self._doc.state()

    def get_update(self, state: bytes | None = None) -> bytes:
        return self._doc.update(state)

    def _copy_doc(self) -> "Doc":
        """A fresh document with the same root names and kinds."""
        return Doc({key: _empty_root(root) for key, root in self._roots.items()})

    def _validate(self, candidate) -> None:
        values = {name: candidate[name].to_py() for name in self._Model.model_fields}
        self._Model(**values)

    def apply_update(self, update) -> None:
        if self._Model is not None:
            # Validation runs on the state the document would have: its own, local writes included,
            # plus this update. A rejected update or a failed decode never reaches the real document.
            candidate = self._copy_doc()
            candidate.apply_update(self.get_update())
            candidate.apply_update(update)
            self._validate(candidate)
        self._doc.apply_update(update)

    def _root(self, key: str) -> Map:
        root = self._roots.get(key)
        if root is None:
            root = Map(_doc=self, _integrated=self._doc.get_map(key))
            self._roots[key] = root
        return root

    def _array(self, key: str) -> Array:
        array = self._roots.get(key)
        if array is None:
            array = Array(_doc=self, _integrated=self._doc.get_array(key))
            self._roots[key] = array
        return array

    def _text(self, key: str) -> Text:
        text = self._roots.get(key)
        if text is None:
            text = Text(_doc=self, _integrated=self._doc.get_text(key))
            self._roots[key] = text
        return text

    def _fragment(self, key: str) -> XmlFragment:
        fragment = self._roots.get(key)
        if fragment is None:
            fragment = XmlFragment()
            fragment._get_or_insert(self, key)
            fragment._init()
            self._roots[key] = fragment
        return fragment

    def __setitem__(self, key, value) -> None:
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        if isinstance(value, Text):
            value._integrate(self, self._doc.get_text(key))
        elif isinstance(value, Array):
            value._integrate(self, self._doc.get_array(key))
        elif isinstance(value, Map):
            value._integrate(self, self._doc.get_map(key))
        else:
            from ._xml import _XmlBase

            if not isinstance(value, _XmlBase):
                raise TypeError(
                    "ycpp supports Map, Text, Array and XmlFragment root types only"
                )
            # XmlText and XmlElement refuse this with a ValueError, as pycrdt does.
            value._get_or_insert(self, key)
            value._init()
        self._roots[key] = value

    def _started_root(self, key: str):
        """A subdocument handle wraps the roots it already holds: nesting them started them all."""
        kinds = dict(self._doc.root_types())
        if key not in kinds:
            return None
        kind = kinds[key]
        if kind == 0:
            return self._array(key)
        if kind == 1:
            return self._root(key)
        if kind == 2:
            return self._text(key)
        return self._fragment(key)

    def __getitem__(self, key):
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        root = self._roots.get(key)
        if root is None and key not in self._doc.root_names():
            raise KeyError(key)
        if root is None and self._subdoc:
            root = self._started_root(key)
        return root

    def __iter__(self):
        return iter(self.keys())

    def __contains__(self, key) -> bool:
        return key in self._roots or key in self._doc.root_names()

    def get(self, key: str, *, type: type = Map):
        # A generic alias (`Array[bool]`) is not a class: dispatch on its origin.
        type = get_origin(type) or type
        if type is Text:
            return self._text(key)
        if type is Array:
            return self._array(key)
        if type is XmlFragment:
            return self._fragment(key)
        if type is not Map:
            raise TypeError(
                "ycpp supports Map, Text, Array and XmlFragment root types only"
            )
        return self._root(key)

    def keys(self):
        # The native roots, so a root that arrived through an update is listed too.
        return self._doc.root_names()

    def values(self):
        return [self[key] for key in self._doc.root_names()]

    def items(self):
        return [(key, self[key]) for key in self._doc.root_names()]

    def observe(self, callback) -> Subscription:
        observer = self._doc.observe(self._dispatcher.doc_event)
        self._doc_observers[observer] = (callback, arg_count(callback))
        subscription = Subscription(self, observer)
        self._subscriptions.append(subscription)
        return subscription

    def observe_subdocs(self, callback) -> Subscription:
        observer = self._doc.observe_subdocs(self._dispatcher.subdocs_event)
        self._subdoc_observers[observer] = (callback, arg_count(callback))
        subscription = Subscription(self, observer)
        self._subscriptions.append(subscription)
        return subscription

    def _observe_xml(self, ref) -> int:
        return self._doc.observe_xml(ref, self._dispatcher.xml_event)

    def _observe_deep_xml(self, ref) -> int:
        return self._doc.observe_deep_xml(ref, self._dispatcher.deep_event)

    def events(
        self,
        subdocs: bool = False,
        max_buffer_size: float = float("inf"),
        async_transactions: bool = False,
    ) -> UnsubscribableStream[TransactionEvent | SubdocsEvent]:
        """Iterates over the document events through a buffer, instead of a callback.

        Unsubscribing stops collecting and leaves the buffered events readable.
        """
        observe = self.observe_subdocs if subdocs else self.observe
        with self._events_lock:
            if not self._send_streams[subdocs]:
                send = (
                    partial(self._async_send_event, subdocs)
                    if async_transactions
                    else partial(self._send_event, subdocs)
                )
                self._event_subscription[subdocs] = observe(send)
            send_stream, receive_stream = create_memory_object_stream[
                TransactionEvent | SubdocsEvent
            ](max_buffer_size=max_buffer_size)
            self._send_streams[subdocs].add(send_stream)
        return _with_unsubscribe(
            receive_stream, partial(self._unsubscribe_events, subdocs, send_stream)
        )

    def _unsubscribe_events(self, subdocs, send_stream) -> None:
        with self._events_lock:
            send_streams = self._send_streams[subdocs]
            if send_stream not in send_streams:
                return
            send_streams.remove(send_stream)
            send_stream.close()
            subscription = (
                self._event_subscription.pop(subdocs) if not send_streams else None
            )
        if subscription is not None:
            self.unobserve(subscription)

    def _send_event(self, subdocs: bool, event) -> None:
        with self._events_lock:
            send_streams = tuple(self._send_streams[subdocs])
        to_remove: list[MemoryObjectSendStream] = []
        for send_stream in send_streams:
            try:
                send_stream.send_nowait(event)
            except (BrokenResourceError, ClosedResourceError):
                to_remove.append(send_stream)
        for send_stream in to_remove:
            self._unsubscribe_events(subdocs, send_stream)

    async def _async_send_event(self, subdocs: bool, event) -> None:
        with self._events_lock:
            send_streams = tuple(self._send_streams[subdocs])
        to_remove: list[MemoryObjectSendStream] = []
        for send_stream in send_streams:
            try:
                # A clone keeps an in-flight send alive when unsubscribe closes the original.
                async with send_stream.clone() as stream:
                    await stream.send(event)
            except (BrokenResourceError, ClosedResourceError):
                to_remove.append(send_stream)
        for send_stream in to_remove:
            self._unsubscribe_events(subdocs, send_stream)

    def unobserve(self, subscription) -> None:
        self._subscriptions.remove(subscription)
        subscription.drop()

    def __repr__(self) -> str:
        return f"Doc(client_id={self.client_id}, guid={self.guid!r})"

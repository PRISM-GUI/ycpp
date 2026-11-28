from __future__ import annotations

import os
import threading
import uuid
import weakref
from functools import partial

from anyio import (
    BrokenResourceError,
    ClosedResourceError,
    create_memory_object_stream,
)
from anyio.streams.memory import MemoryObjectSendStream

from . import _ycpp
from ._stream import UnsubscribableStream, _with_unsubscribe
from ._event import (
    ArrayEvent,
    MapEvent,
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
from ._transaction import Transaction
from ._xml import XmlElement, XmlEvent, XmlFragment, XmlText


def _new_client_id() -> int:
    return int.from_bytes(os.urandom(4), "little")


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


class Doc:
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
        # Generated eagerly: a subdocument's guid is read from the native document when a parent
        # commits, before anyone asks the Python wrapper for it.
        if guid is None:
            guid = str(uuid.uuid4())
        low = _ycpp.Doc(
            _new_client_id() if client_id is None else client_id, not bool(skip_gc)
        )
        low.set_guid(guid)
        self._setup(low, guid)
        for key, value in (init or {}).items():
            self[key] = value

    def _setup(self, low, guid) -> None:
        self._doc = low
        self._guid = guid
        self._local = threading.local()
        # Present from the start: reading a threading.local attribute that does not exist costs an
        # AttributeError inside the C implementation, which is slower than the check it feeds.
        self._local.errors = []
        self._subscriptions = []
        self._roots = {}
        self._dispatcher = _Dispatcher(self)
        # One token per distinct origin value: two origins compare with == and never share a token,
        # whatever their hashes are. A transaction carries the token natively, so an undo manager
        # tracks exactly the origins a caller named.
        self._origin_tokens: dict = {}
        self._next_origin_token = 0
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

    @classmethod
    def _wrapped(cls, low) -> "Doc":
        """A subdocument handle: the binding owns the document, this wrapper carries the same one."""
        wrapped = cls.__new__(cls)
        wrapped._setup(low, low.guid())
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
        return token

    def _current_transaction(self):
        stack = self._stack()
        return stack[-1] if stack else None

    def transaction(self, origin=None) -> Transaction:
        current = self._current_transaction()
        if current is not None:
            if origin is not None and origin != current.origin:
                raise RuntimeError(
                    "Nested transactions must have same origin as root transaction"
                )
            return current
        return Transaction(self, origin)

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
        return Transaction(self, self._doc.event_origin())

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
        event = ArrayEvent(target, delta, self)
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

    def apply_update(self, update) -> None:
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

    def __getitem__(self, key):
        if not isinstance(key, str):
            raise RuntimeError("Key must be of type string")
        return self._root(key)

    def __iter__(self):
        return iter(self.keys())

    def __contains__(self, key) -> bool:
        return key in self._roots

    def get(self, key: str, *, type: type = Map):
        if type is Text:
            return self._text(key)
        if type is Array:
            return self._array(key)
        if type is not Map:
            raise TypeError("ycpp supports Map, Text and Array root types only")
        return self._root(key)

    def keys(self):
        return self._roots.keys()

    def values(self):
        return self._roots.values()

    def items(self):
        return self._roots.items()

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
        send_streams = self._send_streams[subdocs]
        if send_stream in send_streams:
            send_streams.remove(send_stream)
            send_stream.close()
            if not send_streams:
                self.unobserve(self._event_subscription.pop(subdocs))

    def _send_event(self, subdocs: bool, event) -> None:
        to_remove: list[MemoryObjectSendStream] = []
        for send_stream in self._send_streams[subdocs]:
            try:
                send_stream.send_nowait(event)
            except BrokenResourceError:
                to_remove.append(send_stream)
        for send_stream in to_remove:
            self._unsubscribe_events(subdocs, send_stream)

    async def _async_send_event(self, subdocs: bool, event) -> None:
        to_remove: list[MemoryObjectSendStream] = []
        for send_stream in tuple(self._send_streams[subdocs]):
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

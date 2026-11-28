"""Streams that carry a document's events to async code, as pycrdt 0.14.13's _stream.py."""

from __future__ import annotations

from functools import partial
from typing import TYPE_CHECKING, Callable, TypeVar, cast

from anyio import BrokenResourceError, create_memory_object_stream
from anyio.streams.memory import MemoryObjectReceiveStream

E = TypeVar("E")


class UnsubscribableStream(MemoryObjectReceiveStream[E]):
    """A receive stream with an unsubscribe method.

    Unsubscribing stops collecting items while leaving buffered items available to receive.
    Iteration ends once the buffer is drained.
    """

    unsubscribe: Callable[[], None]
    """Stop collecting items. Repeated calls have no effect."""

    if TYPE_CHECKING:

        def clone(self) -> UnsubscribableStream[E]: ...


class EventStreams:
    """Asynchronous iteration over one shared type's events, as pycrdt's BaseType.events."""

    def _init_event_streams(self) -> None:
        self._send_streams: dict[bool, set] = {False: set(), True: set()}
        self._event_subscription: dict[bool, object] = {}

    def events(
        self,
        deep: bool = False,
        max_buffer_size: float = float("inf"),
    ) -> UnsubscribableStream:
        """Collects this type's events in a buffer, so a slow reader misses nothing."""
        observe = self.observe_deep if deep else self.observe
        if not self._send_streams[deep]:
            self._event_subscription[deep] = observe(partial(self._send_event, deep))
        send_stream, receive_stream = create_memory_object_stream[object](
            max_buffer_size=max_buffer_size
        )
        self._send_streams[deep].add(send_stream)
        return _with_unsubscribe(
            receive_stream, partial(self._unsubscribe_events, deep, send_stream)
        )

    def _unsubscribe_events(self, deep: bool, send_stream) -> None:
        send_streams = self._send_streams[deep]
        if send_stream in send_streams:
            send_streams.remove(send_stream)
            send_stream.close()
            if not send_streams:
                self.unobserve(self._event_subscription.pop(deep))

    def _send_event(self, deep: bool, event) -> None:
        to_remove = []
        for send_stream in self._send_streams[deep]:
            try:
                send_stream.send_nowait(event)
            except BrokenResourceError:
                to_remove.append(send_stream)
        for send_stream in to_remove:
            self._unsubscribe_events(deep, send_stream)


def _with_unsubscribe(
    stream: MemoryObjectReceiveStream[E], unsubscribe: Callable[[], None]
) -> UnsubscribableStream[E]:
    stream = cast(UnsubscribableStream[E], stream)
    stream.unsubscribe = unsubscribe
    original_clone = stream.clone
    stream.clone = lambda: _with_unsubscribe(original_clone(), unsubscribe)  # type: ignore[method-assign]
    return stream

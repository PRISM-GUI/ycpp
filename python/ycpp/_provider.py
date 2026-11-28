"""The pure-Python websocket provider of pycrdt 0.14.13, over a transport-agnostic Channel. It
carries sync messages both ways and forwards every document update as it is produced."""

from __future__ import annotations

from contextlib import AsyncExitStack, asynccontextmanager
from logging import Logger, getLogger
from sys import exc_info
from typing import AsyncIterator, Protocol, TYPE_CHECKING

from anyio import TASK_STATUS_IGNORED, Event, Lock, TaskHandle, create_task_group
from anyio.abc import TaskGroup, TaskStatus

from ._event import TransactionEvent
from ._stream import UnsubscribableStream
from ._sync import (
    YMessageType,
    YSyncMessageType,
    create_sync_message,
    create_update_message,
    handle_sync_message,
)

if TYPE_CHECKING:
    from ._doc import Doc


class Channel(Protocol):
    """A transport-agnostic stream used to synchronize a document through a provider.

    Messages can be received through the channel using an async iterator, until the connection is
    closed, or directly by calling `recv()`.
    """

    @property
    def path(self) -> str:
        """A string identifying the other endpoint."""
        ...

    def __aiter__(self) -> Channel:
        return self

    async def __anext__(self) -> bytes:
        return await self.recv()

    async def send(self, message: bytes) -> None:
        """Send a message through the channel."""
        ...

    async def recv(self) -> bytes:
        """Receive a message from the channel."""
        ...


class Provider:
    """A provider synchronizes a document through a channel."""

    def __init__(self, doc: Doc, channel: Channel, log: Logger | None = None) -> None:
        self._doc = doc
        self._channel = channel
        self.log = log or getLogger(__name__)
        self.started = Event()
        self.synced = Event()
        self._start_lock = Lock()
        self._task_group: TaskGroup | None = None
        self._events: UnsubscribableStream[TransactionEvent] | None = None
        self._updates_task: TaskHandle[None] | None = None

    async def _run(self) -> None:
        async for message in self._channel:
            if len(message) < 2 or message[0] != YMessageType.SYNC:
                if len(message) < 2:
                    self.log.warning(
                        "Skipping malformed message from endpoint: %s", self._channel.path
                    )
                continue
            try:
                name = YSyncMessageType(message[1]).name
            except ValueError:
                self.log.warning(
                    "Skipping message with unknown type %s from endpoint: %s",
                    message[1],
                    self._channel.path,
                )
                continue
            self.log.debug(
                "Received %s message from endpoint: %s", name, self._channel.path
            )
            try:
                reply = handle_sync_message(message[1:], self._doc)
            except Exception:
                # One bad frame must not end the connection: y-websocket logs and reads on.
                self.log.warning(
                    "Skipping malformed %s message from endpoint: %s",
                    name,
                    self._channel.path,
                    exc_info=True,
                )
                continue
            if message[1] == YSyncMessageType.SYNC_STEP2:
                self.synced.set()
            if reply is not None:
                self.log.debug(
                    "Sending %s message to endpoint: %s",
                    YSyncMessageType.SYNC_STEP2.name,
                    self._channel.path,
                )
                await self._channel.send(reply)

    async def _send_updates(self) -> None:
        assert self._events is not None
        async with self._events as events:
            try:
                self.log.debug(
                    "Sending %s message to endpoint: %s",
                    YSyncMessageType.SYNC_STEP1.name,
                    self._channel.path,
                )
                await self._channel.send(create_sync_message(self._doc))
                async for event in events:
                    await self._channel.send(create_update_message(event.update))
            finally:
                events.unsubscribe()

    async def __aenter__(self) -> Provider:
        async with AsyncExitStack() as exit_stack:
            self._task_group = await exit_stack.enter_async_context(
                self._get_or_create_task_group()
            )
            await self._task_group.start(self.start)
            self._exit_stack = exit_stack.pop_all()
        return self

    async def __aexit__(self, exc_type, exc_value, exc_tb):
        if exc_type is None:
            try:
                assert self._events is not None
                self._events.unsubscribe()
                assert self._updates_task is not None
                await self._updates_task
            except BaseException:
                await self.stop()
                await self._exit_stack.__aexit__(*exc_info())
                raise
        await self.stop()
        return await self._exit_stack.__aexit__(exc_type, exc_value, exc_tb)

    @asynccontextmanager
    async def _get_or_create_task_group(self) -> AsyncIterator[TaskGroup]:
        if self._task_group is not None:
            yield self._task_group
            return

        async with create_task_group() as tg:
            yield tg

    async def start(
        self, *, task_status: TaskStatus[None] = TASK_STATUS_IGNORED
    ) -> None:
        """Start the provider."""
        async with self._start_lock:
            if self._events is not None:
                raise RuntimeError("Provider already started")
            async with self._get_or_create_task_group() as self._task_group:
                self._events = self._doc.events()
                self._updates_task = self._task_group.start_soon(self._send_updates)
                task_status.started()
                self.started.set()
                self._task_group.start_soon(self._run)

    async def stop(self) -> None:
        """Stop the provider immediately, discarding pending updates."""
        if self._events is None:
            raise RuntimeError("Provider not started")
        self._events.unsubscribe()
        self._events = None
        self._updates_task = None
        assert self._task_group is not None
        self._task_group.cancel_scope.cancel()
        self._task_group = None

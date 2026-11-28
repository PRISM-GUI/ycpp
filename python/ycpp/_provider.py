"""The pure-Python websocket provider of pycrdt 0.14.13, over a transport-agnostic Channel.
Implementation lands in this task's implementation step; the names and signatures are already the
public surface."""

from __future__ import annotations

from contextlib import AsyncExitStack, asynccontextmanager
from logging import Logger
from typing import AsyncIterator, Protocol, TYPE_CHECKING

from anyio import TASK_STATUS_IGNORED
from anyio.abc import TaskGroup, TaskStatus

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
        raise NotImplementedError

    async def _run(self) -> None:
        raise NotImplementedError

    async def _send_updates(self) -> None:
        raise NotImplementedError

    async def __aenter__(self) -> Provider:
        raise NotImplementedError

    async def __aexit__(self, exc_type, exc_value, exc_tb):
        raise NotImplementedError

    @asynccontextmanager
    async def _get_or_create_task_group(self) -> AsyncIterator[TaskGroup]:
        raise NotImplementedError
        yield  # pragma: no cover

    async def start(
        self, *, task_status: TaskStatus[None] = TASK_STATUS_IGNORED
    ) -> None:
        """Start the provider."""
        raise NotImplementedError

    async def stop(self) -> None:
        """Stop the provider immediately, discarding pending updates."""
        raise NotImplementedError

"""The y-protocols awareness layer, as pycrdt 0.14.13's _awareness.py. Implementation lands in this
task's implementation step; the names and signatures are already the public surface."""

from __future__ import annotations

from typing import Any, Callable, TYPE_CHECKING

from anyio import TASK_STATUS_IGNORED
from anyio.abc import TaskStatus

if TYPE_CHECKING:
    from ._doc import Doc


class Awareness:
    """The states a set of clients publishes, with the clock and timestamp kept per client."""

    def __init__(self, ydoc: Doc, *, outdated_timeout: int = 30000) -> None:
        raise NotImplementedError

    @property
    def meta(self) -> dict[int, dict[str, Any]]:
        raise NotImplementedError

    @property
    def states(self) -> dict[int, dict[str, Any]]:
        raise NotImplementedError

    def _get_time(self) -> int:
        raise NotImplementedError

    async def start(
        self, *, task_status: TaskStatus[None] = TASK_STATUS_IGNORED
    ) -> None:
        raise NotImplementedError

    async def _start(self) -> None:
        raise NotImplementedError

    async def stop(self) -> None:
        raise NotImplementedError

    def get_local_state(self) -> dict[str, Any] | None:
        raise NotImplementedError

    def set_local_state(self, state: dict[str, Any] | None) -> None:
        raise NotImplementedError

    def set_local_state_field(self, field: str, value: Any) -> None:
        raise NotImplementedError

    def remove_awareness_states(self, client_ids: list[int], origin: Any) -> None:
        raise NotImplementedError

    def encode_awareness_update(self, client_ids: list[int]) -> bytes:
        raise NotImplementedError

    def apply_awareness_update(self, update: bytes, origin: Any) -> None:
        raise NotImplementedError

    def observe(
        self, callback: Callable[[str, tuple[dict[str, Any], Any]], None]
    ) -> str:
        raise NotImplementedError

    def unobserve(self, id: str) -> None:
        raise NotImplementedError


def is_awareness_disconnect_message(message: bytes) -> bool:
    """Whether the message carries exactly one awareness entry, and that entry removes its state."""
    raise NotImplementedError

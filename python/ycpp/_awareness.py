"""The y-protocols awareness layer, as pycrdt 0.14.13's _awareness.py. Clocks only ever move
forward: a state with a clock at or below the one already held is ignored."""

from __future__ import annotations

import copy
import json
import threading
from time import time
from typing import Any, Callable, Literal, cast, TYPE_CHECKING
from uuid import uuid4

from anyio import TASK_STATUS_IGNORED, create_task_group, sleep
from anyio.abc import TaskGroup, TaskStatus

from ._sync import Decoder, Encoder

if TYPE_CHECKING:
    from ._doc import Doc


class Awareness:
    """The states a set of clients publishes, with the clock and timestamp kept per client."""

    client_id: int
    _meta: dict[int, dict[str, Any]]
    _states: dict[int, dict[str, Any]]
    _subscriptions: dict[str, Callable[[str, tuple[dict[str, Any], Any]], None]]
    _subscriptions_lock: threading.Lock
    _task_group: TaskGroup | None

    def __init__(self, ydoc: Doc, *, outdated_timeout: int = 30000) -> None:
        if outdated_timeout <= 0:
            raise ValueError("outdated_timeout must be positive")
        self.client_id = ydoc.client_id
        self._outdated_timeout = outdated_timeout
        self._meta = {}
        self._states = {}
        self._subscriptions = {}
        self._subscriptions_lock = threading.Lock()
        self._task_group = None
        self.set_local_state({})

    @property
    def meta(self) -> dict[int, dict[str, Any]]:
        """The clients' metadata."""
        return self._meta

    @property
    def states(self) -> dict[int, dict[str, Any]]:
        """The client states."""
        return self._states

    def _emit(
        self,
        topic: Literal["change", "update"],
        added: list[int],
        updated: list[int],
        removed: list[int],
        origin: Any,
    ) -> None:
        with self._subscriptions_lock:
            callbacks = tuple(self._subscriptions.values())
        for callback in callbacks:
            callback(
                topic,
                ({"added": added, "updated": updated, "removed": removed}, origin),
            )

    def _get_time(self) -> int:
        return int(time() * 1000)

    async def start(
        self, *, task_status: TaskStatus[None] = TASK_STATUS_IGNORED
    ) -> None:
        """Starts updating the awareness periodically."""
        if self._task_group is not None:
            raise RuntimeError("Awareness already started")

        async with create_task_group() as tg:
            self._task_group = tg
            task_status.started()
            tg.start_soon(self._start)

    async def _start(self) -> None:
        while True:
            await sleep(self._outdated_timeout / 1000 / 10)
            now = self._get_time()
            if (
                self.get_local_state() is not None
                and self._outdated_timeout / 2
                <= now - self._meta[self.client_id]["lastUpdated"]
            ):
                self.set_local_state(self.get_local_state())
            remove: list[int] = []
            for client_id, meta in self._meta.items():
                if (
                    client_id != self.client_id
                    and self._outdated_timeout <= now - meta["lastUpdated"]
                    and client_id in self._states
                ):
                    remove.append(client_id)
            if remove:
                self.remove_awareness_states(remove, "timeout")

    async def stop(self) -> None:
        """Stops updating the awareness periodically."""
        if self._task_group is None:
            raise RuntimeError("Awareness not started")
        self._task_group.cancel_scope.cancel()
        self._task_group = None

    def get_local_state(self) -> dict[str, Any] | None:
        """Returns the local state, if any."""
        return self._states.get(self.client_id)

    def set_local_state(self, state: dict[str, Any] | None) -> None:
        """Updates the local state and meta, and reports the change to subscribers."""
        client_id = self.client_id
        curr_local_meta = self._meta.get(client_id)
        clock = 0 if curr_local_meta is None else curr_local_meta["clock"] + 1
        prev_state = self._states.get(client_id)
        if prev_state is not None:
            prev_state = copy.deepcopy(prev_state)
        if state is None:
            if client_id in self._states:
                del self._states[client_id]
        else:
            self._states[client_id] = state
        timestamp = self._get_time()
        self._meta[client_id] = {"clock": clock, "lastUpdated": timestamp}
        added = []
        updated = []
        filtered_updated = []
        removed = []
        if state is None:
            removed.append(client_id)
        elif prev_state is None:
            added.append(client_id)
        else:
            updated.append(client_id)
            if prev_state != state:
                filtered_updated.append(client_id)
        if added or filtered_updated or removed:
            self._emit("change", added, filtered_updated, removed, "local")
        self._emit("update", added, updated, removed, "local")

    def set_local_state_field(self, field: str, value: Any) -> None:
        """Sets a local state field, if there is a local state."""
        state = self.get_local_state()
        if state is not None:
            state = copy.deepcopy(state)
            state[field] = value
            self.set_local_state(state)

    def remove_awareness_states(self, client_ids: list[int], origin: Any) -> None:
        """Removes the states of the given clients, if they have one."""
        removed = []
        for client_id in client_ids:
            if client_id in self._states:
                del self._states[client_id]
                if client_id == self.client_id:
                    cur_meta = self._meta[client_id]
                    self._meta[client_id] = {
                        "clock": cur_meta["clock"] + 1,
                        "lastUpdated": self._get_time(),
                    }
                removed.append(client_id)
        if removed:
            self._emit("change", [], [], removed, origin)
            self._emit("update", [], [], removed, origin)

    def encode_awareness_update(self, client_ids: list[int]) -> bytes:
        """Creates an encoded awareness update of the clients given by their IDs."""
        encoder = Encoder()
        encoder.write_var_uint(len(client_ids))
        for client_id in client_ids:
            state = self._states.get(client_id)
            clock = cast(int, self._meta.get(client_id, {}).get("clock"))
            encoder.write_var_uint(client_id)
            encoder.write_var_uint(clock)
            encoder.write_var_string(json.dumps(state, separators=(",", ":")))
        return encoder.to_bytes()

    def apply_awareness_update(self, update: bytes, origin: Any) -> None:
        """Applies the binary update and notifies subscribers with changes."""
        # Decoded whole first: one malformed entry refuses the update instead of applying its prefix,
        # and an empty state string is malformed (JSON.parse("") throws) rather than a removal.
        entries = []
        decoder = Decoder(update)
        length = decoder.read_var_uint()
        for _ in range(length):
            client_id = decoder.read_var_uint()
            clock = decoder.read_var_uint()
            state_str = decoder.read_var_string()
            if not state_str:
                raise ValueError("Y protocol error: empty awareness state")
            entries.append((client_id, clock, json.loads(state_str)))

        timestamp = self._get_time()
        added = []
        updated = []
        filtered_updated = []
        removed = []
        for client_id, clock, state in entries:
            client_meta = self._meta.get(client_id)
            prev_state = self._states.get(client_id)
            curr_clock = 0 if client_meta is None else client_meta["clock"]
            if curr_clock < clock or (
                curr_clock == clock and state is None and client_id in self._states
            ):
                if state is None:
                    # Never let a remote client remove this local state: bump the clock instead, so
                    # the peers learn that this client still exists.
                    if (
                        client_id == self.client_id
                        and self.get_local_state() is not None
                    ):
                        clock += 1
                    elif client_id in self._states:
                        del self._states[client_id]
                else:
                    self._states[client_id] = state
                self._meta[client_id] = {"clock": clock, "lastUpdated": timestamp}
                if client_meta is None and state is not None:
                    added.append(client_id)
                elif client_meta is not None and state is None:
                    removed.append(client_id)
                elif state is not None:
                    if state != prev_state:
                        filtered_updated.append(client_id)
                    updated.append(client_id)
        if added or filtered_updated or removed:
            self._emit("change", added, filtered_updated, removed, origin)
        if added or updated or removed:
            self._emit("update", added, updated, removed, origin)

    def observe(
        self, callback: Callable[[str, tuple[dict[str, Any], Any]], None]
    ) -> str:
        """Registers the given callback to awareness changes."""
        id = str(uuid4())
        with self._subscriptions_lock:
            self._subscriptions[id] = callback
        return id

    def unobserve(self, id: str) -> None:
        """Unregisters the given subscription ID from awareness changes."""
        with self._subscriptions_lock:
            del self._subscriptions[id]


def is_awareness_disconnect_message(message: bytes) -> bool:
    """Whether the message body is exactly one length-prefixed awareness entry and that entry
    removes its state."""
    try:
        decoder = Decoder(message)
        payload = decoder.read_message()
        if payload is None or decoder.length != 0:
            return False
        inner = Decoder(payload)
        if inner.read_var_uint() != 1:
            return False
        inner.read_var_uint()
        inner.read_var_uint()
        return inner.read_var_string() == "null" and inner.length == 0
    except RuntimeError:
        return False

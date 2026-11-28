"""The y-protocols sync layer, as pycrdt 0.14.13's _sync.py. Implementation lands in this task's
implementation step; the names and signatures are already the public surface."""

from __future__ import annotations

from enum import IntEnum
from typing import Iterator, TYPE_CHECKING

if TYPE_CHECKING:
    from ._doc import Doc


class YMessageType(IntEnum):
    """A generic Y message type."""

    SYNC = 0
    AWARENESS = 1


class YSyncMessageType(IntEnum):
    """A message type used for synchronizing documents."""

    SYNC_STEP1 = 0
    SYNC_STEP2 = 1
    SYNC_UPDATE = 2


def write_var_uint(num: int) -> bytes:
    """Encodes a payload length."""
    raise NotImplementedError


def create_awareness_message(data: bytes) -> bytes:
    """Creates an AWARENESS message."""
    raise NotImplementedError


def create_message(data: bytes, msg_type: int) -> bytes:
    """Creates a SYNC message."""
    raise NotImplementedError


def create_sync_step1_message(data: bytes) -> bytes:
    """Creates a SYNC_STEP1 message consisting of a document state."""
    raise NotImplementedError


def create_sync_step2_message(data: bytes) -> bytes:
    """Creates a SYNC_STEP2 message in reply to a SYNC_STEP1 message."""
    raise NotImplementedError


def create_update_message(data: bytes) -> bytes:
    """Creates a SYNC_UPDATE message that contains a document update."""
    raise NotImplementedError


class Encoder:
    """An encoder capable of writing messages to a binary stream."""

    stream: list[bytes]

    def __init__(self) -> None:
        raise NotImplementedError

    def write_var_uint(self, num: int) -> None:
        """Encodes a number."""
        raise NotImplementedError

    def write_var_string(self, text: str) -> None:
        """Encodes a string."""
        raise NotImplementedError

    def to_bytes(self) -> bytes:
        """Returns the binary stream."""
        raise NotImplementedError


class Decoder:
    """A decoder capable of reading messages from a byte stream."""

    def __init__(self, stream: bytes):
        raise NotImplementedError

    def read_var_uint(self) -> int:
        """Decodes the current message length."""
        raise NotImplementedError

    def read_message(self) -> bytes | None:
        """Reads a message from the byte stream, ready to read the next message if any."""
        raise NotImplementedError

    def read_messages(self) -> Iterator[bytes]:
        """A generator that reads messages from the byte stream."""
        raise NotImplementedError

    def read_var_string(self) -> str:
        """Reads a message as an UTF-8 string from the byte stream."""
        raise NotImplementedError


def read_message(stream: bytes) -> bytes:
    """Reads a message from a byte stream."""
    raise NotImplementedError


def write_message(stream: bytes) -> bytes:
    """Writes a stream in a message."""
    raise NotImplementedError


def handle_sync_message(message: bytes, ydoc: Doc) -> bytes | None:
    """Processes a synchronization message on a document."""
    raise NotImplementedError


def create_sync_message(ydoc: Doc) -> bytes:
    """Creates a SYNC_STEP1 message that contains the state of a Doc."""
    raise NotImplementedError

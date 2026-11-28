"""The y-protocols sync layer, as pycrdt 0.14.13's _sync.py. Every access to a document goes through
Doc's public methods, so this layer is transport only."""

from __future__ import annotations

from enum import IntEnum
from typing import Iterator, TYPE_CHECKING

if TYPE_CHECKING:
    from ._doc import Doc


# lib0 caps a variable-length integer at eight bytes and at the largest JS safe integer.
_MAX_VAR_UINT_BYTES = 8
_MAX_VAR_UINT = 2**53 - 1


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
    res = []
    while num > 127:
        res.append(128 | (127 & num))
        num >>= 7
    res.append(num)
    return bytes(res)


def create_awareness_message(data: bytes) -> bytes:
    """Creates an AWARENESS message."""
    return bytes([YMessageType.AWARENESS]) + write_message(data)


def create_message(data: bytes, msg_type: int) -> bytes:
    """Creates a SYNC message."""
    return bytes([YMessageType.SYNC, msg_type]) + write_message(data)


def create_sync_step1_message(data: bytes) -> bytes:
    """Creates a SYNC_STEP1 message consisting of a document state."""
    return create_message(data, YSyncMessageType.SYNC_STEP1)


def create_sync_step2_message(data: bytes) -> bytes:
    """Creates a SYNC_STEP2 message in reply to a SYNC_STEP1 message."""
    return create_message(data, YSyncMessageType.SYNC_STEP2)


def create_update_message(data: bytes) -> bytes:
    """Creates a SYNC_UPDATE message that contains a document update."""
    return create_message(data, YSyncMessageType.SYNC_UPDATE)


class Encoder:
    """An encoder capable of writing messages to a binary stream."""

    stream: list[bytes]

    def __init__(self) -> None:
        self.stream = []

    def write_var_uint(self, num: int) -> None:
        """Encodes a number."""
        self.stream.append(write_var_uint(num))

    def write_var_string(self, text: str) -> None:
        """Encodes a string, prefixed with its UTF-8 byte count."""
        encoded = text.encode()
        self.stream.append(write_var_uint(len(encoded)))
        self.stream.append(encoded)

    def to_bytes(self) -> bytes:
        """Returns the binary stream."""
        return b"".join(self.stream)


class Decoder:
    """A decoder capable of reading messages from a byte stream."""

    def __init__(self, stream: bytes):
        self.stream = stream
        self.length = len(stream)
        self.i0 = 0

    def read_var_uint(self) -> int:
        """Decodes the current message length."""
        if self.length <= 0:
            raise RuntimeError("Y protocol error")
        uint = 0
        shift = 0
        for _ in range(_MAX_VAR_UINT_BYTES):
            if self.length <= 0:
                raise RuntimeError("Y protocol error")
            byte = self.stream[self.i0]
            uint += (byte & 127) << shift
            shift += 7
            self.i0 += 1
            self.length -= 1
            if byte < 128:
                if uint > _MAX_VAR_UINT:
                    raise RuntimeError("Y protocol error")
                return uint
        raise RuntimeError("Y protocol error")

    def read_message(self) -> bytes | None:
        """Reads a message from the byte stream, ready to read the next message if any."""
        if self.length == 0:
            return None
        length = self.read_var_uint()
        if length > self.length:
            raise RuntimeError("Y protocol error")
        if length == 0:
            return b""
        i1 = self.i0 + length
        message = self.stream[self.i0 : i1]
        self.i0 = i1
        self.length -= length
        return message

    def read_messages(self) -> Iterator[bytes]:
        """A generator that reads messages from the byte stream."""
        while True:
            message = self.read_message()
            if message is None:
                return
            yield message

    def read_var_string(self) -> str:
        """Reads a message as an UTF-8 string from the byte stream."""
        message = self.read_message()
        if message is None:
            return ""
        return message.decode("utf-8")


def read_message(stream: bytes) -> bytes:
    """Reads a message from a byte stream."""
    message = Decoder(stream).read_message()
    assert message is not None
    return message


def write_message(stream: bytes) -> bytes:
    """Writes a stream in a message."""
    return write_var_uint(len(stream)) + stream


def handle_sync_message(message: bytes, ydoc: Doc) -> bytes | None:
    """Processes a synchronization message on a document."""
    if not message:
        raise RuntimeError("Y protocol error")
    message_type = message[0]
    msg = message[1:]

    if message_type == YSyncMessageType.SYNC_STEP1:
        state = read_message(msg)
        if state is None:
            raise RuntimeError("Y protocol error")
        update = ydoc.get_update(state)
        return create_sync_step2_message(update)

    if message_type in (
        YSyncMessageType.SYNC_STEP2,
        YSyncMessageType.SYNC_UPDATE,
    ):
        update = read_message(msg)
        if update is None:
            raise RuntimeError("Y protocol error")
        # An empty update is the two-byte header of a document state with no clients.
        if update != b"\x00\x00":
            ydoc.apply_update(update)

    return None


def create_sync_message(ydoc: Doc) -> bytes:
    """Creates a SYNC_STEP1 message that contains the state of a Doc."""
    return create_sync_step1_message(ydoc.get_state())

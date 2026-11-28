"""Reproducers for the sync/awareness review of e1531f3.

Each test fails on the reviewed code and pins the fix: bounded varints, UTF-8 string lengths, an
awareness update refused whole on an empty state, one accepted frame shape for a disconnect, a
provider that survives a bad frame and refuses a second start, and a positive outdated timeout.
"""

from __future__ import annotations

import pytest
from anyio import Event, fail_after, sleep_forever

from ycpp import (
    YMessageType,
    YSyncMessageType,
    Awareness,
    Decoder,
    Doc,
    Encoder,
    Provider,
    create_message,
    create_sync_step1_message,
    create_update_message,
    is_awareness_disconnect_message,
    write_message,
    write_var_uint,
)


def disconnect_update(client: int = 8, clock: int = 1) -> bytes:
    encoder = Encoder()
    encoder.write_var_uint(1)
    encoder.write_var_uint(client)
    encoder.write_var_uint(clock)
    encoder.write_var_string("null")
    return encoder.to_bytes()


# Decoder bounds


def test_read_var_uint_refuses_a_truncated_varint():
    with pytest.raises(RuntimeError, match="Y protocol error"):
        Decoder(b"\x80").read_var_uint()


def test_read_var_uint_refuses_more_than_eight_bytes():
    with pytest.raises(RuntimeError, match="Y protocol error"):
        Decoder(b"\x80" * 8 + b"\x00").read_var_uint()


def test_read_var_uint_refuses_a_value_past_the_safe_integer_range():
    with pytest.raises(RuntimeError, match="Y protocol error"):
        Decoder(write_var_uint(2**53)).read_var_uint()


def test_read_var_uint_accepts_the_largest_safe_integer():
    assert Decoder(write_var_uint(2**53 - 1)).read_var_uint() == 2**53 - 1


def test_read_message_refuses_a_length_past_the_stream():
    with pytest.raises(RuntimeError, match="Y protocol error"):
        Decoder(b"\x05abc").read_message()


def test_write_var_string_counts_utf8_bytes():
    encoder = Encoder()
    encoder.write_var_string("Jürgen")
    assert encoder.to_bytes() == b"\x07J\xc3\xbcrgen"
    assert Decoder(encoder.to_bytes()).read_var_string() == "Jürgen"


# Awareness


def test_an_empty_awareness_state_is_refused_with_the_whole_update():
    doc = Doc(client_id=1)
    awareness = Awareness(doc)
    encoder = Encoder()
    encoder.write_var_uint(2)
    encoder.write_var_uint(2)
    encoder.write_var_uint(1)
    encoder.write_var_string('{"ok":1}')
    encoder.write_var_uint(3)
    encoder.write_var_uint(1)
    encoder.write_var_string("")
    with pytest.raises(ValueError):
        awareness.apply_awareness_update(encoder.to_bytes(), None)
    # Neither entry was applied: the first one was only parsed, never committed.
    assert awareness.states == {1: {}}


def test_is_awareness_disconnect_message_requires_the_length_prefixed_shape():
    update = disconnect_update()
    framed = write_message(update)
    assert is_awareness_disconnect_message(framed)
    assert not is_awareness_disconnect_message(update)
    assert not is_awareness_disconnect_message(bytes([YMessageType.AWARENESS]) + framed)
    assert not is_awareness_disconnect_message(framed + b"\x00")


@pytest.mark.parametrize("timeout", [0, -1])
def test_awareness_refuses_a_non_positive_outdated_timeout(timeout):
    with pytest.raises(ValueError):
        Awareness(Doc(), outdated_timeout=timeout)


# Provider


class ScriptedChannel:
    """A channel that replays a fixed list of frames, then waits forever."""

    def __init__(self, messages: list[bytes]) -> None:
        self._messages = list(messages)
        self.sent: list[bytes] = []
        self.replied = Event()

    @property
    def path(self) -> str:
        return "scripted"

    def __aiter__(self):
        return self

    async def __anext__(self) -> bytes:
        if self._messages:
            return self._messages.pop(0)
        await sleep_forever()

    async def send(self, message: bytes) -> None:
        self.sent.append(message)
        if len(self.sent) > 1:
            self.replied.set()

    async def recv(self) -> bytes:
        return await self.__anext__()


@pytest.mark.anyio
async def test_provider_survives_malformed_frames():
    doc = Doc()
    channel = ScriptedChannel(
        [
            b"",
            b"\x00",
            create_message(b"", 9),
            create_update_message(b"\xff\xff"),
            create_sync_step1_message(doc.get_state()),
        ]
    )
    provider = Provider(doc, channel)
    with fail_after(5):
        async with provider:
            await channel.replied.wait()
    assert any(
        message[:2] == bytes([YMessageType.SYNC, YSyncMessageType.SYNC_STEP1])
        for message in channel.sent
    )
    assert any(
        message[:2] == bytes([YMessageType.SYNC, YSyncMessageType.SYNC_STEP2])
        for message in channel.sent
    )


@pytest.mark.anyio
async def test_provider_refuses_a_second_start():
    provider = Provider(Doc(), ScriptedChannel([]))
    with fail_after(5):
        async with provider:
            with pytest.raises(RuntimeError, match="already started"):
                async with provider:
                    pass


@pytest.mark.anyio
async def test_provider_stop_before_start_is_a_clean_error():
    provider = Provider(Doc(), ScriptedChannel([]))
    with pytest.raises(RuntimeError, match="not started"):
        await provider.stop()

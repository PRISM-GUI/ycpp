"""Reproducers for the last review of f7a0444: the pydantic twin, text diff, transactions, events.

Each test fails on the reviewed code and pins its fix.
"""

from __future__ import annotations

import gc
import sys
import threading
import time

import pytest
from anyio import create_task_group, move_on_after, sleep
from pydantic import BaseModel, ValidationError, model_validator

from ycpp import Array, Doc, IdMap, Map, Text, UndoManager


def mapping_of(doc, name="data"):
    return doc.get(name, type=Map)


def store(parent, child, key="child"):
    parent.get("m", type=Map)[key] = child


# The pydantic twin


class Ordered(BaseModel):
    low: tuple[int, ...] = ()
    high: tuple[int, ...] = ()

    @model_validator(mode="after")
    def _low_above_high(self):
        if self.low and self.high and self.low[0] > self.high[0]:
            raise ValueError("low is greater than high")
        return self


def test_twin_keeps_the_accepted_state_after_a_rejection():
    source = Doc({"low": Array([1]), "high": Array([5])})
    local = Doc({"low": Array(), "high": Array()}, Model=Ordered)
    local.apply_update(source.get_update())

    source["high"][0] = 0  # 1 > 0: the update alone breaks the model
    with pytest.raises(ValidationError):
        local.apply_update(source.get_update())
    assert list(local["high"]) == [5]

    # Another peer, so the next update does not carry the rejected change: it only knows the low
    # value, which is 9 > 5 against the state the local document really holds.
    peer = Doc()
    peer.apply_update(local.get_update())
    peer.get("low", type=Array)[0] = 9
    with pytest.raises(ValidationError):
        local.apply_update(peer.get_update(local.get_state()))
    assert list(local["low"]) == [1]


def test_twin_follows_local_writes():
    local = Doc({"low": Array([1]), "high": Array([5])}, Model=Ordered)
    local["low"][0] = 9  # a local write nobody validated: 9 > 5

    peer = Doc()
    peer.apply_update(local.get_update())
    peer.get("high", type=Array)[0] = 8  # only invalid together with the local write
    with pytest.raises(ValidationError):
        local.apply_update(peer.get_update(local.get_state()))
    assert list(local["high"]) == [5]


# Text diff


def diff_seconds(text, repeats=3):
    best = float("inf")
    for _ in range(repeats):
        start = time.perf_counter()
        text.diff()
        best = min(best, time.perf_counter() - start)
    return best


def text_with_embeds(count):
    doc = Doc()
    text = doc.get("t", type=Text)
    for index in range(count):
        text.insert_embed(index, Map({"i": index}))
    return text


def test_diff_scales_with_the_number_of_embeds():
    small = text_with_embeds(2000)
    large = text_with_embeds(10000)
    assert len(small.diff()) == 2000
    assert len(large.diff()) == 10000

    quick = diff_seconds(small)
    slow = diff_seconds(large)
    # Resolving each embed with a walk from the start costs #embeds x #items; one walk costs
    # #items. The floor keeps a fast machine from making the ratio meaningless.
    assert slow < 10 * quick + 0.02, (quick, slow)


# Transactions


def test_an_exit_from_another_thread_is_ignored():
    doc = Doc(allow_multithreading=True)
    mapping = doc.get("m", type=Map)
    events = []
    doc.observe(lambda event: events.append(event))

    transaction = doc.transaction()
    transaction.__enter__()
    try:
        rogue = threading.Thread(target=transaction.__exit__, args=(None, None, None))
        rogue.start()
        rogue.join()

        assert doc._txn is transaction
        mapping["a"] = 1
    finally:
        transaction.__exit__(None, None, None)

    assert len(events) == 1
    assert mapping.to_py() == {"a": 1}
    with doc.new_transaction(timeout=1.0):
        pass


def test_an_extra_exit_does_not_release_a_lock_it_does_not_hold():
    doc = Doc(allow_multithreading=True)
    doc.get("m", type=Map)

    transaction = doc.transaction()
    transaction.__exit__(None, None, None)  # never entered

    with doc.new_transaction(timeout=1.0):
        pass


def test_a_transaction_dropped_without_exiting_does_not_freeze_the_document():
    doc = Doc()
    mapping = doc.get("m", type=Map)
    events = []
    doc.observe(lambda event: events.append(event))

    transaction = doc.transaction()
    transaction.__enter__()
    del transaction
    gc.collect()

    mapping["a"] = 1
    assert len(events) == 1


def test_a_read_transaction_does_not_hide_the_open_one():
    doc = Doc()
    doc.get("m", type=Map)

    transaction = doc.transaction()
    with transaction:
        read = doc._read_transaction(transaction)
        with read:
            assert doc._txn is transaction
        assert doc._txn is transaction


@pytest.mark.anyio
async def test_a_cancelled_new_transaction_does_not_leak_the_lock():
    doc = Doc(allow_multithreading=True)
    doc.get("m", type=Map)
    doc._txn_lock.acquire()
    try:
        with move_on_after(0.1):
            async with doc.new_transaction():
                pass  # pragma: no cover - cancelled while the lock is taken
    finally:
        doc._txn_lock.release()

    # The abandoned acquire wins the race now that the lock is free; it must hand it back.
    await sleep(0.2)
    with doc.new_transaction(timeout=0.5):
        pass


@pytest.mark.anyio
async def test_a_new_transaction_waits_for_a_plain_async_one():
    doc = Doc()
    mapping = doc.get("m", type=Map)

    async def slow():
        async with doc.transaction():
            await sleep(0.2)
            mapping["a"] = 1

    async with create_task_group() as tasks:
        tasks.start_soon(slow)
        await sleep(0.05)
        async with doc.new_transaction():
            mapping["b"] = 2

    assert mapping.to_py() == {"a": 1, "b": 2}


# Events across handles


def test_an_undo_origin_reaches_an_observer_on_another_handle():
    parent = Doc()
    child = Doc()
    mapping_of(child)["x"] = 0
    store(parent, child)

    mapping = parent.get("m", type=Map)
    first = mapping["child"]
    second = mapping["child"]
    observed = second.get("data", type=Map)
    manager = UndoManager(doc=second, scopes=[observed])

    seen = []
    mapping_of(first).observe(lambda event: seen.append(event.transaction.origin))
    observed["x"] = 1
    assert manager.undo()

    assert seen[-1] == manager.origin


def test_a_deep_observer_sees_the_undo_origin():
    doc = Doc()
    observed = doc.get("data", type=Map)
    observed["x"] = 0
    manager = UndoManager(doc=doc, scopes=[observed])

    seen = []
    observed.observe_deep(lambda events, transaction: seen.append(transaction.origin))
    observed["x"] = 1
    assert manager.undo()

    assert seen[-1] == manager.origin


def test_unobserving_while_another_thread_delivers():
    if sys._is_gil_enabled():
        pytest.skip("free-threaded only: the GIL serializes delivery and unobserve")

    doc = Doc(allow_multithreading=True)
    mapping = doc.get("m", type=Map)
    errors = []
    barrier = threading.Barrier(3)

    def write():
        try:
            barrier.wait()
            for _ in range(200):
                mapping["x"] = 1
                mapping["x"] = 0
        except BaseException as error:  # pragma: no cover - reported below
            errors.append(error)

    threads = [threading.Thread(target=write) for _ in range(2)]
    for thread in threads:
        thread.start()
    try:
        barrier.wait()
        for _ in range(200):
            subscription = mapping.observe(lambda event: None)
            # A write through the same handle queues an event the delivering thread may find
            # already unobserved.
            mapping["x"] = 1
            subscription.drop()
    finally:
        for thread in threads:
            thread.join()

    assert not errors


# IdMap decoding


def test_id_map_rejects_a_client_beyond_the_safe_integer_range():
    data = bytes([1]) + bytes([0x80] * 7 + [0x10]) + bytes([0])  # 2**53 as a var_uint
    with pytest.raises(ValueError, match="malformed IdMap"):
        IdMap.decode(data)


def test_id_map_rejects_a_varint_longer_than_eight_bytes():
    value = bytes([125]) + bytes([0x80] * 10) + bytes([0])
    data = bytes([1, 0, 1, 0, 1, 1, 0, 0, 0]) + value
    with pytest.raises(ValueError, match="malformed IdMap"):
        IdMap.decode(data)


def test_id_map_rejects_deeply_nested_values():
    header = bytes([1, 0, 1, 0, 1, 1, 0, 0, 0])
    nested = bytes([117, 1]) * 10000 + bytes([126])
    with pytest.raises(ValueError, match="malformed IdMap"):
        IdMap.decode(header + nested)


def test_id_map_rejects_truncated_data():
    with pytest.raises(ValueError, match="malformed IdMap"):
        IdMap.decode(bytes([1]))

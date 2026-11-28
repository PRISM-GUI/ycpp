"""Reproducers for the review of b38baf4 that only show from Python.

L3: one C++ document must have one lock and one event queue whatever wrapper reaches it.
D8: storing a document that already has a parent is refused, and the target key survives.
L2: destroying the last wrapper cannot pull observers out from under a running operation.
"""

from __future__ import annotations

import gc
import threading

import pytest

from ycpp import Doc, Map


def mapping_of(doc, name="data"):
    return doc.get(name, type=Map)


def store(parent, child, key="child"):
    parent.get("m", type=Map)[key] = child


def test_two_handles_on_one_subdocument_share_their_events():
    parent = Doc()
    child = Doc()
    mapping_of(child)["x"] = 0
    store(parent, child)

    mapping = parent.get("m", type=Map)
    first = mapping["child"]
    second = mapping["child"]
    seen = []
    first.observe(lambda event: seen.append(event))

    mapping_of(second)["x"] = 1

    # The change is on the same document the observer was registered on, whichever handle made it.
    assert seen


def test_a_subdocument_change_is_visible_through_every_handle():
    parent = Doc()
    child = Doc()
    mapping_of(child)["x"] = 0
    store(parent, child)

    mapping = parent.get("m", type=Map)
    first = mapping["child"]
    second = mapping["child"]
    mapping_of(second)["y"] = 1

    assert mapping_of(first)["y"] == 1
    assert first.get_state() == second.get_state()


def test_storing_a_document_that_already_has_a_parent_is_refused():
    parent = Doc()
    child = Doc()
    other = Doc()
    store(other, child)

    mapping = parent.get("m", type=Map)
    mapping["child"] = "keep"
    with pytest.raises(ValueError):
        mapping["child"] = child
    # The refused store must not have erased the key it was going to replace.
    assert mapping["child"] == "keep"


def test_a_document_cannot_be_stored_inside_itself():
    doc = Doc()
    mapping = doc.get("m", type=Map)
    with pytest.raises(ValueError):
        mapping["self"] = doc
    assert "self" not in mapping


def test_destroying_a_wrapper_while_another_thread_updates_is_safe():
    doc = Doc()
    mapping_of(doc)["x"] = 0
    child = Doc()
    mapping_of(child)["y"] = 0
    store(doc, child)
    mapping = doc.get("m", type=Map)

    stop = threading.Event()
    errors = []

    def update():
        try:
            while not stop.is_set():
                mapping_of(doc)["x"] = 1
                mapping_of(doc)["x"] = 0
        except Exception as error:  # pragma: no cover - a failure is reported below
            errors.append(error)

    thread = threading.Thread(target=update)
    thread.start()
    try:
        for _ in range(200):
            handle = mapping["child"]
            handle.observe(lambda event: None)
            del handle
            gc.collect()
    finally:
        stop.set()
        thread.join()

    assert not errors

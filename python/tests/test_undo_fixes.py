"""Reproducers for the review of 3bec6bb that only show from Python.

F3.5: undo from inside an observer is refused, as every other write is.
F3.4: a manager's teardown waits for the document lock, and a timestamp callable cannot
re-enter the document it is called from (free-threaded builds only).
F4.6: the decoders refuse trailing bytes.
"""

from __future__ import annotations

import subprocess
import sys
import sysconfig
import threading

import pytest

from ycpp import Doc, IdSet, Map, Snapshot, Text, UndoManager

FREE_THREADED = bool(sysconfig.get_config_var("Py_GIL_DISABLED"))
free_threaded_only = pytest.mark.skipif(
    not FREE_THREADED,
    reason="only a free-threaded build serializes on the document lock",
)

READ_ONLY = "Read-only transaction cannot be used to modify document structure"


def make_text():
    doc = Doc()
    text = Text()
    doc["t"] = text
    manager = UndoManager(scopes=[text], capture_timeout_millis=0)
    return doc, text, manager


def test_undo_from_an_observer_is_refused():
    doc, text, manager = make_text()
    text += "abc"
    seen = []

    def observer(_event):
        for action in (manager.undo, manager.redo, manager.clear):
            try:
                action()
            except RuntimeError as error:
                seen.append(str(error))

    doc.observe(observer)
    text += "d"

    assert seen == [READ_ONLY, READ_ONLY, READ_ONLY]


def test_trailing_bytes_after_a_state_vector_are_refused():
    doc = Doc()
    doc.get("m", type=Map)["k"] = 1
    with pytest.raises(ValueError):
        doc.get_update(doc.get_state() + b"\x00")


def test_trailing_bytes_after_a_delete_set_are_refused():
    assert IdSet.decode(b"\x00").encode() == b"\x00"
    with pytest.raises(ValueError):
        IdSet.decode(b"\x00\x00")


def test_trailing_bytes_after_a_snapshot_are_refused():
    doc = Doc(skip_gc=True)
    doc.get("m", type=Map)["k"] = 1
    encoded = Snapshot.from_doc(doc).encode()
    assert Snapshot.decode(encoded).encode() == encoded
    with pytest.raises(ValueError):
        Snapshot.decode(encoded + b"\x00")


@free_threaded_only
def test_destroying_a_manager_waits_for_the_document_lock():
    import time

    doc = Doc()
    text = Text()
    doc["t"] = text

    def timestamp():
        # Runs inside the transaction cleanup, with the document lock held and the GIL released by
        # the sleep: another thread's teardown has to wait for this to finish.
        time.sleep(0.5)
        return 0

    holders = {
        "plain": UndoManager(scopes=[text], capture_timeout_millis=0),
        "timed": UndoManager(
            scopes=[text], capture_timeout_millis=0, timestamp=timestamp
        ),
    }

    worker = threading.Thread(target=lambda: text.__iadd__("a"))
    start = time.monotonic()
    worker.start()
    time.sleep(0.15)
    holders.pop("plain")
    blocked_for = time.monotonic() - start
    worker.join(20)

    assert str(text) == "a"
    assert blocked_for > 0.3


@free_threaded_only
def test_a_timestamp_callable_cannot_reenter_the_document():
    script = """
import sys

from ycpp import Doc, Map, Text, UndoManager

doc = Doc()
text = Text()
doc["t"] = text
mapping = Map()
doc["m"] = mapping


def timestamp():
    mapping["x"] = 1
    return 0


manager = UndoManager(scopes=[text], capture_timeout_millis=0, timestamp=timestamp)
try:
    text += "a"
except RuntimeError as error:
    print(error)
    sys.exit(0)
sys.exit(3)
"""
    result = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=60
    )
    assert result.returncode == 0, result.stderr
    assert "document lock" in result.stdout


def test_an_error_in_the_timestamp_callable_reaches_the_writer():
    # The callable runs during the transaction cleanup, which can be a C++ destructor: an exception
    # unwinding through it would terminate the process instead of reaching Python.
    script = """
import sys

from ycpp import Doc, Text, UndoManager

doc = Doc()
text = Text()
doc["t"] = text


def timestamp():
    raise ValueError("no clock")


manager = UndoManager(scopes=[text], capture_timeout_millis=0, timestamp=timestamp)
try:
    text += "a"
except ValueError as error:
    print(error, str(text))
    sys.exit(0)
sys.exit(3)
"""
    result = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=60
    )
    assert result.returncode == 0, result.stderr
    assert "no clock a" in result.stdout

"""Reproducers for the undo-parity review: exact origins and metadata that survives a stack.

Two Python origins that hash the same but are not equal must be tracked apart, and a stack item's
``meta`` must come back out of a manager's stacks.
"""

from __future__ import annotations

from ycpp import Doc, StackItem, Text, UndoManager


class Colliding:
    """Equal objects are the same origin; a shared hash must not make them the same."""

    def __init__(self, name: str) -> None:
        self.name = name

    def __hash__(self) -> int:
        return 7

    def __eq__(self, other) -> bool:
        return isinstance(other, Colliding) and self.name == other.name


def make_text() -> tuple[Doc, Text, UndoManager]:
    doc = Doc()
    text = Text()
    doc["t"] = text
    manager = UndoManager(scopes=[text], capture_timeout_millis=0)
    return doc, text, manager


def test_origins_that_share_a_hash_are_tracked_apart():
    doc, text, manager = make_text()
    manager.include_origin(Colliding("a"))
    with doc.transaction(origin=Colliding("b")):
        text += "peer"
    assert not manager.can_undo()
    with doc.transaction(origin=Colliding("a")):
        text += "local"
    assert manager.can_undo()
    manager.undo()
    assert str(text) == "peer"


def test_equal_origins_are_one_origin():
    doc, text, manager = make_text()
    manager.include_origin(Colliding("a"))
    with doc.transaction(origin=Colliding("a")):
        text += "local"
    assert manager.can_undo()


def test_meta_survives_a_read_back_from_the_undo_stack():
    doc, text, manager = make_text()
    text += "hello"
    item = manager.undo_stack[0]
    item.meta = {"cursor": 5}
    assert manager.undo_stack[0].meta == {"cursor": 5}


def test_meta_survives_a_restored_stack():
    doc, text, manager = make_text()
    text += "Hello"
    with doc.transaction():
        text += ", World!"
    saved = manager.undo_stack[0]
    saved.meta = {"cursor": 5}
    manager.clear()

    restored = UndoManager(scopes=[text], undo_stack=[saved], capture_timeout_millis=0)
    assert restored.undo_stack[0].meta == {"cursor": 5}
    assert restored.undo()


def test_stack_item_constructor_keeps_meta():
    doc, text, manager = make_text()
    text += "x"
    item = manager.undo_stack[0]
    rebuilt = StackItem(doc, item.deletions, item.insertions, {"cursor": 1})
    assert rebuilt.meta == {"cursor": 1}

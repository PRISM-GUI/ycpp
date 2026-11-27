"""Regressions shrunk by the Hypothesis state machine in python/tests/fuzzing.

The oracle performs the same operations in Yjs, so these values are what Yjs 13.6.33 produces:
a split inside a surrogate pair is a Yjs behaviour too, not a ycpp bug. The attribute case is a real
divergence and is xfail(strict), so it fails loudly once the engine changes and disappears when the
engine matches Yjs.
"""

from __future__ import annotations

import pytest

import ycpp


def test_format_ending_inside_a_surrogate_pair_matches_yjs():
    """Yjs turns the emoji into two U+FFFD here as well; the update bytes are identical."""
    doc = ycpp.Doc(client_id=900)
    text = doc.get("text", type=ycpp.Text)
    text.insert(0, "\U0001f600")
    assert doc.get_update().hex() == "01018407000401047465787404f09f988000"

    text.format(0, 1, {})

    assert str(text) == "\ufffd\ufffd"
    assert len(text) == 2
    assert doc.get_update().hex() == "01018407000401047465787406efbfbdefbfbd00"


def test_insert_inside_a_surrogate_pair_matches_yjs():
    """Same split reached from insert(); yjs produces the same text and the same state."""
    doc = ycpp.Doc(client_id=900)
    text = doc.get("text", type=ycpp.Text)
    text.insert(0, "a\U0001f600b")
    text.insert(2, "x")

    assert str(text) == "a\ufffdx\ufffdb"
    assert len(text) == 5
    assert doc.get_update().hex() == (
        "0103840700040104746578740461efbfbd8484070104efbfbd62c4840701840702017800"
    )


def test_a_string_embed_is_stored_as_an_embed_like_yrs():
    """Yjs inserts a string embed as text; Yrs (and ycpp, which mirrors pycrdt) keeps an embed.

    The state is ycpp's; yjs writes 01018407000401047465787405656d62656400 (a text run) instead.
    """
    doc = ycpp.Doc(client_id=900)
    text = doc.get("text", type=ycpp.Text)
    text.insert_embed(0, "embed")

    assert str(text) == ""
    assert len(text) == 1
    assert doc.get_update().hex() == "0101840700050104746578740722656d6265642200"


@pytest.mark.xfail(
    strict=True,
    reason="an insert after a formatted run inherits its attributes in to_delta",
)
def test_an_unformatted_insert_after_a_formatted_one_has_no_attributes():
    """Two steps: insert "a" bold, then insert "a" plain. yjs reports the second run unformatted."""
    doc = ycpp.Doc(client_id=900)
    text = doc.get("text", type=ycpp.Text)
    text.insert(0, "a", {"bold": True})
    text.insert(1, "a", {})

    assert str(text) == "aa"
    assert text.diff() == [("a", {"bold": True}), ("a", None)]

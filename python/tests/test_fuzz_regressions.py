"""Regressions shrunk by the Hypothesis state machine in python/tests/fuzzing.

The oracle performs the same operations in Yjs, so these values are what Yjs 13.6.33 produces.
The attribute-inheritance and JavaScript key-order cases are fixed and asserted directly now; the
remaining xfail is the Yrs-update decode gap at the bottom.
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


def test_an_unformatted_insert_after_a_formatted_one_has_no_attributes():
    """Two steps: insert "a" bold, then insert "a" plain. yjs reports the second run unformatted."""
    doc = ycpp.Doc(client_id=900)
    text = doc.get("text", type=ycpp.Text)
    text.insert(0, "a", {"bold": True})
    text.insert(1, "a", {})

    assert str(text) == "aa"
    assert text.diff() == [("a", {"bold": True}), ("a", None)]


def test_state_of_a_plain_insert_after_a_formatted_run_matches_yjs():
    """Same root cause as the delta: yjs writes three structs, ycpp writes four."""
    doc = ycpp.Doc(client_id=8000)
    text = doc.get("text", type=ycpp.Text)
    text.insert(0, "a", {"bold": True})
    text.insert(1, "a", {})

    # yjs: 0104c03e000601047465787404626f6c64047472756584c03e00016186c03e0104626f6c6404
    #      6e756c6c84c03e02016100
    assert doc.get_update().hex().endswith("84c03e02016100")


def test_object_keys_are_written_in_javascript_order():
    doc = ycpp.Doc(client_id=8100)
    doc.get("root", type=ycpp.Map)["a"] = {"": None, "0": None}

    # yjs: 0101a43f00280104726f6f74016101760201307e007e00
    assert doc.get_update().hex() == "0101a43f00280104726f6f74016101760201307e007e00"


@pytest.mark.xfail(
    strict=True,
    reason="applying a Yrs update that carries a format struct drops the following text run",
)
def test_updates_written_by_yrs_reproduce_their_text():
    """A 32-byte update written by pycrdt/Yrs; Yjs and pycrdt both read "kghijbc".

    ycpp reads "kbc": the "ghij" run that follows the format struct is lost. Found by
    python/tests/test_random_vs_pycrdt.py on seed 13, then trimmed to this single update.
    """
    update = bytes.fromhex(
        "0201d20f00c4d10f00d10f01046768696a02d10f0004010174016b84d10f0002626300"
    )
    doc = ycpp.Doc(client_id=70000)
    doc.apply_update(update)

    assert str(doc.get("t", type=ycpp.Text)) == "kghijbc"


@pytest.mark.xfail(
    strict=True,
    reason="a state-vector delta sync drops the run inserted after a remote-applied one",
)
def test_a_delta_sync_carries_every_run():
    """Yjs and pycrdt end with "defa" everywhere; ycpp leaves "def" on the third document.

    insert "def" on doc 0, sync 0->1, insert "a" on doc 1, sync 1->2. The delta doc 1 sends for
    doc 2's empty state vector is missing the run that arrived from doc 0.
    """
    docs = [ycpp.Doc(client_id=2000 + index) for index in range(3)]
    texts = [doc.get("t", type=ycpp.Text) for doc in docs]
    texts[0].insert(3, "def")
    docs[1].apply_update(docs[0].get_update(docs[1].get_state()))
    texts[1].insert(11, "a")
    docs[2].apply_update(docs[1].get_update(docs[2].get_state()))

    assert [str(text) for text in texts] == ["def", "defa", "defa"]


@pytest.mark.xfail(
    strict=True,
    reason="an update applied out of order leaves structs in the store that encode_state_as_update "
    "does not emit, so a copy of the document loses them",
)
def test_a_document_re_emits_updates_it_received_out_of_order():
    """Two updates, no threads: the document keeps k9, its own encoding drops it. See
    .superpowers/finding3.md."""
    doc = ycpp.Doc(client_id=902)
    root = doc.get("root", type=ycpp.Map)
    doc.get("text", type=ycpp.Text)
    doc.apply_update(
        bytes.fromhex(
            "0103840700040104746578740161280104726f6f74036b3135017d8b08280104726f6f74026b39017da20c00"
        )
    )
    doc.apply_update(bytes.fromhex("0101860700a8840702017dad02018407010201"))

    copy = ycpp.Doc(client_id=999)
    copy.apply_update(doc.get_update())

    assert copy.get("root", type=ycpp.Map).to_py() == root.to_py()
    assert copy.get_state() == doc.get_state()

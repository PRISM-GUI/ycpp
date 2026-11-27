"""Text bindings: pycrdt parity where Yjs and Yrs agree, plus the known splits."""

from __future__ import annotations

import pytest

import ycpp

pycrdt = pytest.importorskip("pycrdt")

CLIENT = 41


def both():
    return ycpp, pycrdt


def text_of(module, client=CLIENT):
    doc = module.Doc(client_id=client)
    return doc, doc.get("t", type=module.Text)


def normalize(diff: list[tuple]) -> list[tuple]:
    """Merge neighbouring text chunks, which pycrdt and ycpp cut at different points."""
    runs: list[tuple] = []
    for value, attributes in diff:
        if runs and isinstance(value, str) and isinstance(runs[-1][0], str):
            merged, previous_attributes = runs[-1]
            runs[-1] = (
                merged + value,
                previous_attributes
                if previous_attributes == attributes
                else attributes,
            )
            continue
        runs.append((value, attributes))
    return runs


def scripted(module):
    """The same ASCII scenario in both libraries, run from a fresh document."""
    doc, text = text_of(module)
    events = []
    text.observe(lambda event: events.append(event.delta))
    text.insert(0, "hello world")
    text.insert(5, ",")
    text.format(0, 5, {"bold": True})
    text.insert_embed(7, {"n": 1})
    text.insert_embed(8, "inline")
    del text[2:4]
    text[1] = "E"
    text.format(1, 3, {"i": True})
    text.format(1, 3, {"i": None})
    text += "!"
    return doc, text, events


def test_text_matches_pycrdt():
    ours_doc, ours_text, ours_events = scripted(ycpp)
    theirs_doc, theirs_text, theirs_events = scripted(pycrdt)

    assert str(ours_text) == str(theirs_text)
    assert ours_text.to_py() == theirs_text.to_py()
    assert len(ours_text) == len(theirs_text)
    assert normalize(ours_text.diff()) == normalize(theirs_text.diff())
    # ycpp writes one extra struct for `format(1, 3, {"i": None})`, a no-op that
    # pycrdt drops, so the clock differs by one here.
    assert ours_doc.get_state()[0] == theirs_doc.get_state()[0] == 1
    # `text[1] = "E"` and `del text[2:4]` are two operations for ycpp (no
    # batching) but a single transaction for pycrdt, so only the delta of the
    # single-operation steps is compared here.
    assert ours_events[0] == theirs_events[0] == [{"insert": "hello world"}]
    assert ours_events[1] == theirs_events[1] == [{"retain": 5}, {"insert": ","}]
    assert ours_events[2] == theirs_events[2]


def test_text_sync_between_libraries():
    ours_doc, ours_text, _ = scripted(ycpp)
    theirs_doc, theirs_text, _ = scripted(pycrdt)

    mirror = pycrdt.Doc(client_id=7)
    mirror.apply_update(ours_doc.get_update())
    assert str(mirror.get("t", type=pycrdt.Text)) == str(theirs_text)

    ours_mirror = ycpp.Doc(client_id=8)
    ours_mirror.apply_update(theirs_doc.get_update())
    assert str(ours_mirror.get("t", type=ycpp.Text)) == str(ours_text)


def test_unicode_positions_follow_yjs_not_pycrdt():
    """pycrdt counts UTF-8 bytes for a non-ASCII insert; yjs and ycpp do not."""
    doc, text = text_of(ycpp)
    text.insert(0, "héllo wörld")
    text.insert(2, "\u03a9")
    assert str(text) == "hé\u03a9llo wörld"
    # Produced by node + yjs for a document with client id 41 and these two inserts.
    assert doc.get_state().hex() == "01290c"
    assert doc.get_update().hex() == (
        "01032900040101740368c3a98429010a6c6c6f2077c3b6726c64c42901290202cea900"
    )

    theirs_doc, theirs_text = text_of(pycrdt)
    theirs_text.insert(0, "héllo wörld")
    theirs_text.insert(2, "\u03a9")
    assert str(theirs_text) == "héllo wörld\u03a9"


def test_text_dict_protocol():
    doc, text = text_of(ycpp)
    text.insert(0, "abc")
    assert text[1] == "b"
    assert text[1:] == "bc"
    assert text[:2] == "ab"
    assert text[::2] == "ac"
    assert text[-1] == "c"
    assert "b" in str(text)
    assert list(iter(text)) == ["a", "b", "c"]

    text[1] = "X"
    assert str(text) == "aXc"
    text[3:4] = "YZ"
    assert str(text) == "aXcYZ"
    del text[1:3]
    assert str(text) == "aYZ"

    with pytest.raises(RuntimeError, match="length of 1"):
        text[1] = "too long"
    with pytest.raises(TypeError):
        text[1:3] = 7


def test_text_detached_and_prelim():
    text = ycpp.Text("hi")
    assert text.is_prelim and not text.is_integrated
    assert text.to_py() == "hi"
    assert text.prelim == "hi"
    assert text.type_name == "text"
    for call in (len, str, lambda t: t[0], lambda t: t.insert(0, "x")):
        with pytest.raises(RuntimeError, match="Not integrated in a document yet"):
            call(text)

    doc = ycpp.Doc(client_id=CLIENT)
    doc["t"] = text
    assert text.is_integrated and not text.is_prelim
    assert str(text) == "hi"
    assert text.doc is doc


def test_text_prelim_map_root():
    doc = ycpp.Doc({"t": ycpp.Text("abc")}, client_id=CLIENT)
    assert str(doc["t"]) == "abc"
    mirror = ycpp.Doc(client_id=7)
    mirror.apply_update(doc.get_update())
    assert str(mirror.get("t", type=ycpp.Text)) == "abc"


def test_text_events():
    doc, text = text_of(ycpp)
    events = []
    text.observe(lambda event: events.append(event))
    text.insert(0, "abcdef")
    text.insert(2, "XY")
    text.format(0, 4, {"b": True})
    del text[0:2]
    text.insert_embed(1, {"n": 1})

    assert [event.delta for event in events] == [
        [{"insert": "abcdef"}],
        [{"retain": 2}, {"insert": "XY"}],
        [{"retain": 4, "attributes": {"b": True}}],
        [{"delete": 2}],
        # Yjs's insertEmbed passes `attributes || {}`, so an embed never inherits the run's
        # attributes. pycrdt/Yrs inherits here; Yjs wins.
        [{"retain": 1}, {"insert": {"n": 1.0}}],
    ]
    assert all(event.target is text for event in events)
    assert all(event.path == [] for event in events)
    assert all(event.transaction is not None for event in events)


def test_text_no_op_format_reports_nothing():
    doc, text = text_of(ycpp)
    text.insert(0, "abc")
    events = []
    text.observe(lambda event: events.append(event.delta))
    text.format(0, 0, {"b": True})
    text.format(2, 2, None)
    assert events == []
    assert str(text) == "abc"


def test_text_format_reads_back():
    doc, text = text_of(ycpp)
    text.insert(0, "abcdef")
    text.format(1, 3, {"bold": True, "colour": "red"})
    assert text.diff() == [
        ("a", None),
        ("bc", {"bold": True, "colour": "red"}),
        ("def", None),
    ]
    text.cleanup_formatting()
    assert text.diff() == [
        ("a", None),
        ("bc", {"bold": True, "colour": "red"}),
        ("def", None),
    ]


def test_text_apply_delta():
    doc, text = text_of(ycpp)
    text.apply_delta([{"insert": "hi "}, {"insert": "there"}])
    assert str(text) == "hi there"
    text.apply_delta([{"retain": 3}, {"insert": "big "}])
    assert str(text) == "hi big there"
    text.apply_delta([{"retain": 3, "attributes": {"b": True}}])
    assert text.diff() == [("hi ", {"b": True}), ("big there", None)]


def test_text_observer_subscription():
    doc, text = text_of(ycpp)
    events = []
    subscription = text.observe(events.append)
    text.insert(0, "a")
    subscription.drop()
    text.insert(1, "b")
    assert [event.delta for event in events] == [[{"insert": "a"}]]


def test_text_two_argument_observer():
    doc, text = text_of(ycpp)
    seen = []
    text.observe(
        lambda event, transaction: seen.append((event.delta, transaction.origin))
    )
    with doc.transaction("or"):
        text.insert(0, "a")
    assert seen == [([{"insert": "a"}], "or")]


@pytest.mark.parametrize(
    "operations",
    [
        [("insert", 0, "hello")],
        [("insert", 0, "hello"), ("insert", 5, "!")],
        [("insert", 0, "hello"), ("insert", 2, "XY")],
        [("insert", 0, "hello"), ("__delitem__", slice(1, 3))],
        [("insert", 0, "hello"), ("format", 1, 3, {"b": True})],
        [("insert", 0, "hello"), ("insert_embed", 2, {"n": 1})],
        [("insert", 0, "hello world"), ("insert", 5, ",")],
    ],
)
def test_text_single_operations_are_byte_identical(operations):
    updates = []
    for module in both():
        doc, text = text_of(module, client=55)
        for name, *arguments in operations:
            getattr(text, name)(*arguments)
        updates.append(doc.get_update())
    assert updates[0] == updates[1]


def test_state_vector_client_order_is_descending_like_yjs():
    """yjs sorts client ids descending when writing state vectors and delete sets."""
    docs = [ycpp.Doc(client_id=client) for client in (1000, 1001, 1002)]
    for doc, client in zip(docs, (1000, 1001, 1002)):
        doc.get("root", type=ycpp.Map)[f"k{client}"] = client
    for doc in docs:
        for other in docs:
            if other is not doc:
                doc.apply_update(other.get_update())
    # Same bytes node + yjs writes for this scenario (Yrs, by contrast, sorts ascending).
    assert docs[0].get_state().hex() == "03ea0701e90701e80701"
    assert all(doc.get("root", type=ycpp.Map).to_py() for doc in docs)

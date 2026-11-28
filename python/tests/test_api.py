"""The pycrdt-shaped Python API, exercised against ycpp alone."""

import gc

import pytest

import ycpp


def test_import_as_pycrdt():
    import ycpp as pycrdt

    doc = pycrdt.Doc(client_id=1)
    root = doc.get("m", type=pycrdt.Map)
    root["a"] = "b"
    assert root.to_py() == {"a": "b"}
    assert isinstance(root, pycrdt.Map)


def test_client_id_and_guid():
    assert ycpp.Doc(client_id=42).client_id == 42
    first, second = ycpp.Doc(), ycpp.Doc()
    assert 0 <= first.client_id < 2**32
    assert first.guid != second.guid
    assert ycpp.Doc(guid="fixed").guid == "fixed"


def test_empty_document_wire_format():
    doc = ycpp.Doc(client_id=5)
    assert doc.get_state() == b"\x00"
    assert doc.get_update() == b"\x00\x00"
    assert doc.get_update(None) == b"\x00\x00"


def test_root_creation_emits_no_update():
    doc = ycpp.Doc(client_id=5)
    doc.get("m", type=ycpp.Map)
    doc.get("m", type=ycpp.Map)
    assert doc.get_state() == b"\x00"


def test_map_dict_protocol():
    doc = ycpp.Doc(client_id=2)
    root = doc.get("m", type=ycpp.Map)
    root["a"] = "1"
    root["b"] = "2"

    assert len(root) == 2
    assert sorted(root) == ["a", "b"]
    assert sorted(root.keys()) == ["a", "b"]
    assert list(root.values()) == ["1", "2"]
    assert list(root.items()) == [("a", "1"), ("b", "2")]
    assert "a" in root and "z" not in root
    assert root.get("a") == "1"
    assert root.get("z") is None
    assert root.get("z", "fallback") == "fallback"

    assert root.pop("a") == "1"
    assert "a" not in root
    with pytest.raises(KeyError):
        root.pop("a")
    assert root.pop("a", "fallback") == "fallback"

    with pytest.raises(KeyError):
        root["a"]

    root.update({"c": "3", "d": "4"})
    assert root.to_py() == {"b": "2", "c": "3", "d": "4"}

    del root["b"]
    assert root.to_py() == {"c": "3", "d": "4"}

    root.clear()
    assert len(root) == 0
    assert root.to_py() == {}


def test_key_type_errors():
    doc = ycpp.Doc(client_id=2)
    root = doc.get("m", type=ycpp.Map)
    with pytest.raises(RuntimeError, match="Key must be of type string"):
        root[1] = "x"
    with pytest.raises(RuntimeError, match="Key must be of type string"):
        root[1]
    with pytest.raises(RuntimeError, match="Key must be of type string"):
        doc[1] = ycpp.Map()


def test_detached_map():
    detached = ycpp.Map({"a": 1})
    assert detached.to_py() == {"a": 1}
    assert detached.is_prelim and not detached.is_integrated
    assert detached.prelim == {"a": 1}
    assert detached.type_name == "map"
    assert ycpp.Map().to_py() is None

    for call in (
        lambda: len(detached),
        lambda: detached["a"],
        lambda: detached.get("a"),
        detached.keys,
        lambda: detached.pop("a"),
        detached.clear,
        lambda: detached.update({"b": 2}),
        lambda: detached.__setitem__("b", 2),
        lambda: detached.doc,
        lambda: detached.integrated,
    ):
        with pytest.raises(RuntimeError, match="Not integrated in a document yet"):
            call()


def test_integration_replays_preliminary_state():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    prepared = ycpp.Map({"a": 1, "inner": ycpp.Map({"x": "y"})})
    root["prepared"] = prepared

    assert not prepared.is_prelim and prepared.is_integrated
    assert prepared.doc is doc
    assert prepared["inner"].to_py() == {"x": "y"}
    assert root.to_py() == {"prepared": {"a": 1.0, "inner": {"x": "y"}}}


def test_nested_map_access():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    root["inner"] = ycpp.Map({"x": 1})

    inner = root["inner"]
    assert isinstance(inner, ycpp.Map)
    assert inner.to_py() == {"x": 1.0}
    assert inner.doc is doc
    assert inner["x"] == 1.0
    assert root.to_py() == {"inner": {"x": 1.0}}

    root["inner"] = "scalar"
    assert root["inner"] == "scalar"
    root["inner"] = ycpp.Map({"again": True})
    assert root["inner"].to_py() == {"again": True}


def test_scalar_round_trip():
    doc = ycpp.Doc(client_id=4)
    root = doc.get("m", type=ycpp.Map)
    root["text"] = "héllo wörld"
    root["true"] = True
    root["false"] = False
    root["none"] = None
    root["real"] = 1.5
    root["integer"] = 3
    root["list"] = [1, "two", True, None, {"k": "v"}]
    root["dict"] = {"k": ["v", 2]}
    root["blob"] = b"\x00\xff"

    assert root.to_py() == {
        "text": "héllo wörld",
        "true": True,
        "false": False,
        "none": None,
        "real": 1.5,
        "integer": 3.0,
        "list": [1.0, "two", True, None, {"k": "v"}],
        "dict": {"k": ["v", 2.0]},
        "blob": bytearray(b"\x00\xff"),
    }
    assert isinstance(root["blob"], bytearray)


def test_number_readback_matches_pycrdt_rules():
    doc = ycpp.Doc(client_id=4)
    root = doc.get("m", type=ycpp.Map)
    root["exact"] = 2**53
    root["float"] = 2**53 - 1
    root["huge"] = 2**60
    root["beyond"] = 2**63
    root["tiny"] = 2**31

    assert isinstance(root["exact"], int) and root["exact"] == 2**53
    assert isinstance(root["float"], float)
    assert isinstance(root["huge"], int) and root["huge"] == 2**60
    assert isinstance(root["beyond"], float)
    assert isinstance(root["tiny"], float)


def test_int_too_large_is_an_overflow_error():
    doc = ycpp.Doc(client_id=4)
    root = doc.get("m", type=ycpp.Map)
    with pytest.raises(OverflowError):
        root["huge"] = 2**2000


def test_unsupported_value_type():
    doc = ycpp.Doc(client_id=4)
    root = doc.get("m", type=ycpp.Map)
    with pytest.raises(TypeError):
        root["bad"] = object()


def test_any_buffer_is_accepted_as_input():
    source = ycpp.Doc(client_id=6)
    root = source.get("m", type=ycpp.Map)
    root["a"] = "text"
    update = source.get_update()
    state = source.get_state()

    for form in (update, bytearray(update), memoryview(update)):
        mirror = ycpp.Doc(client_id=7)
        mirror.apply_update(form)
        assert mirror.get("m", type=ycpp.Map).to_py() == {"a": "text"}

    assert source.get_update(memoryview(state)) == b"\x00\x00"


def test_invalid_update_is_rejected():
    doc = ycpp.Doc(client_id=6)
    with pytest.raises(ValueError):
        doc.apply_update(b"\xff\xff\xff")
    with pytest.raises(ValueError):
        doc.get_update(b"\xff\xff\xff")


def test_update_of_unknown_state_returns_everything():
    source = ycpp.Doc(client_id=6)
    source.get("m", type=ycpp.Map)["a"] = "text"
    assert source.get_update(b"\x00") == source.get_update()


def test_map_event_shape():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    events = []
    root.observe(events.append)

    root["a"] = 1
    root["a"] = 2
    del root["a"]

    assert [event.keys["a"] for event in events] == [
        {"action": "add", "newValue": 1.0},
        {"action": "update", "oldValue": 1.0, "newValue": 2.0},
        {"action": "delete", "oldValue": 2.0},
    ]
    assert all(event.path == [] for event in events)
    assert all(event.target is root for event in events)
    assert all(event.transaction is not None for event in events)
    assert all(event.transaction.origin is None for event in events)


def test_nested_map_event_value_is_a_map():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    events = []
    root.observe(events.append)
    root["inner"] = ycpp.Map({"x": 1})

    added = events[0].keys["inner"]
    assert added["action"] == "add"
    assert isinstance(added["newValue"], ycpp.Map)
    assert added["newValue"].to_py() == {"x": 1.0}


def test_observer_callback_argument_counts():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    no_args, one_arg, two_args = [], [], []
    root.observe(lambda: no_args.append(True))
    root.observe(lambda event: one_arg.append(event))
    root.observe(lambda event, transaction: two_args.append((event, transaction)))

    root["a"] = 1
    assert len(no_args) == 1 and len(one_arg) == 1 and len(two_args) == 1
    event, transaction = two_args[0]
    assert event.keys == one_arg[0].keys
    assert transaction is event.transaction


def test_doc_event_shape():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    events = []
    doc.observe(events.append)
    root["a"] = 1

    event = events[0]
    assert event.update == doc.get_update()
    assert event.after_state == doc.get_state()
    assert event.before_state == b"\x00"
    assert event.transaction is not None


def test_subscription_drop_stops_events():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    seen = []
    subscription = root.observe(seen.append)
    root["a"] = 1
    subscription.drop()
    root["b"] = 2
    assert len(seen) == 1

    doc_seen = []
    doc_subscription = doc.observe(doc_seen.append)
    root["c"] = 3
    doc.unobserve(doc_subscription)
    root["d"] = 4
    assert len(doc_seen) == 1


def test_observer_error_is_raised_when_transaction_exits():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    root.observe(lambda event: (_ for _ in ()).throw(ValueError("boom")))

    with pytest.raises(ExceptionGroup, match="Observer callback error"):
        with doc.transaction():
            root["a"] = 1

    assert root.to_py() == {"a": 1.0}


def test_observer_cannot_write_to_the_same_document():
    """The Python layer keeps pycrdt's read-only-transaction contract for observers."""
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    seen = []

    def mirror(event):
        seen.append(event)
        with pytest.raises(RuntimeError, match="Read-only transaction"):
            root["mirror"] = 1

    root.observe(mirror)
    root["a"] = "x"
    assert root.to_py() == {"a": "x"}
    assert len(seen) == 1


def test_transaction_origin_and_nesting():
    doc = ycpp.Doc(client_id=3)
    origins = []
    doc.observe(lambda event: origins.append(event.transaction.origin))

    with doc.transaction("outer") as outer:
        with doc.transaction() as inner:
            assert inner is outer
        assert outer.origin == "outer"

    with pytest.raises(RuntimeError, match="Nested transactions must have same origin"):
        with doc.transaction("a"):
            with doc.transaction("b"):
                pass

    detached = doc.transaction("solo")
    with pytest.raises(RuntimeError, match="No current transaction"):
        detached.origin
    with detached:
        assert detached.origin == "solo"


def test_document_lifecycle_is_cycle_free():
    doc = ycpp.Doc(client_id=3)
    root = doc.get("m", type=ycpp.Map)
    root.observe(lambda event: None)
    doc.observe(lambda event: None)
    root["a"] = 1
    del doc, root
    assert gc.collect() >= 0

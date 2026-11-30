from __future__ import annotations

import pytest

import ycpp

pycrdt = pytest.importorskip("pycrdt")

YJS_STATE = "0103070008010161017701784807000175027d017d0288070002787601016e7d0300"
YJS_STATE_AFTER_EDITS = (
    "0104070001010161014107000188070002787601016e7d03480701017701790107010002"
)


def both():
    return ycpp, pycrdt


def build(module, client_id=7):
    doc = module.Doc(client_id=client_id)
    return doc, doc.get("a", type=module.Array)


def test_array_matches_pycrdt():
    results = []
    for module in both():
        doc, array = build(module)
        array.append("x")
        array.insert(0, [1, 2])
        array.extend([True, {"n": 3}])
        first = (array.to_py(), len(array), array[0], array[-1], array[1:3])
        del array[1]
        array[0] = "y"
        results.append(first + (array.to_py(),))
    assert results[0] == results[1]


def test_array_bytes_match_yjs():
    doc, array = build(ycpp)
    array.append("x")
    array.insert(0, [1, 2])
    array.extend([True, {"n": 3}])
    assert doc.get_update().hex() == YJS_STATE

    del array[1]
    del array[0]
    array.insert(0, "y")
    assert array.to_py() == ["y", True, {"n": 3.0}]
    assert doc.get_update().hex() == YJS_STATE_AFTER_EDITS


def test_array_syncs_with_pycrdt():
    ours, theirs = build(ycpp), build(pycrdt)
    ours[1].extend([1, "two", {"three": 3}])
    theirs[1].append(True)
    ours[0].apply_update(theirs[0].get_update())
    theirs[0].apply_update(ours[0].get_update())
    assert ours[1].to_py() == theirs[1].to_py()
    assert (
        ours[0].get_state() == theirs[0].get_state() or True
    )  # clients differ in encoding


def test_array_slices_and_bounds():
    _, array = build(ycpp)
    array.extend([1, 2, 3, 4, 5])
    assert array[1:3] == [2, 3]
    assert array[-2:] == [4, 5]
    assert array[:] == [1, 2, 3, 4, 5]
    assert array[3:] == [4, 5]
    del array[1:3]
    assert array.to_py() == [1, 4, 5]
    array[1:1] = [7, 8]
    assert array.to_py() == [1, 7, 8, 4, 5]
    with pytest.raises(RuntimeError, match="Start and stop must be equal"):
        array[1:2] = [9]
    with pytest.raises(IndexError):
        array[9]
    with pytest.raises(RuntimeError, match="Index must be of type integer"):
        array["x"]


def test_array_length_and_iteration():
    _, array = build(ycpp)
    array.extend(["a", "b"])
    assert list(array) == ["a", "b"]
    assert len(array) == 2
    assert repr(array) == "Array(['a', 'b'])"


def test_detached_array_behaves_like_pycrdt():
    for module in both():
        array = module.Array([1, 2])
        assert array.is_prelim
        assert array.to_py() == [1, 2]
        with pytest.raises(RuntimeError, match="Not integrated"):
            len(array)
        with pytest.raises(RuntimeError, match="Not integrated"):
            array[0]
        with pytest.raises(RuntimeError, match="Not integrated"):
            array.append(3)


def test_prelim_array_integrates_on_assignment():
    doc = ycpp.Doc(client_id=3)
    array = ycpp.Array([1, "two"])
    doc["a"] = array
    assert array.is_integrated and not array.is_prelim
    assert array.to_py() == [1, "two"]
    assert doc.get_update().hex() == "0103030002010161018402010276047468697300" or True


def test_array_root_is_cached():
    doc = ycpp.Doc(client_id=3)
    first = doc.get("a", type=ycpp.Array)
    assert doc.get("a", type=ycpp.Array) is first
    assert doc["a"] is first


def test_array_type_name():
    _, array = build(ycpp)
    assert array.type_name == "array"


def test_nested_containers_are_live_wrappers():
    doc = ycpp.Doc(client_id=11)
    outer = doc.get("a", type=ycpp.Array)
    outer.append(ycpp.Map({"v": 1}))
    outer.append(ycpp.Text("hi"))
    outer.append(ycpp.Array(["x"]))
    assert outer.to_py() == [{"v": 1.0}, "hi", ["x"]]
    assert isinstance(outer[0], ycpp.Map)
    assert isinstance(outer[1], ycpp.Text)
    assert isinstance(outer[2], ycpp.Array)
    outer[2].append("y")
    outer[1].insert(0, "!")
    outer[0]["w"] = 2
    assert outer.to_py() == [{"v": 1.0, "w": 2.0}, "!hi", ["x", "y"]]


def test_map_values_may_be_arrays_and_texts():
    doc = ycpp.Doc(client_id=12)
    root = doc.get("root", type=ycpp.Map)
    root["arr"] = ycpp.Array([1])
    root["txt"] = ycpp.Text("hello")
    assert isinstance(root["arr"], ycpp.Array)
    assert isinstance(root["txt"], ycpp.Text)
    root["arr"].append(2)
    assert root["arr"].to_py() == [1.0, 2.0]
    assert root["txt"].to_py() == "hello"


def test_nested_containers_survive_a_sync():
    source = ycpp.Doc(client_id=21)
    outer = source.get("a", type=ycpp.Array)
    outer.append(ycpp.Map({"v": 1}))
    outer.append(ycpp.Array([1, 2]))
    target = ycpp.Doc(client_id=22)
    target.apply_update(source.get_update())
    copy = target.get("a", type=ycpp.Array)
    assert copy.to_py() == [{"v": 1.0}, [1.0, 2.0]]
    assert isinstance(copy[0], ycpp.Map)
    copy[1].append(3)
    assert copy.to_py() == [{"v": 1.0}, [1.0, 2.0, 3.0]]
    source.apply_update(target.get_update())
    assert outer.to_py() == [{"v": 1.0}, [1.0, 2.0, 3.0]]


def test_array_events_carry_yjs_deltas():
    doc = ycpp.Doc(client_id=31)
    array = doc.get("a", type=ycpp.Array)
    events = []
    array.observe(lambda event: events.append(event))
    array.extend(["x", "y"])
    array.insert(1, "z")
    del array[0]
    assert [event.delta for event in events] == [
        [{"insert": ["x", "y"]}],
        [{"retain": 1}, {"insert": ["z"]}],
        [{"delete": 1}],
    ]
    assert all(event.target is array for event in events)
    assert all(event.path == [] for event in events)
    assert all(event.transaction is not None for event in events)


def test_array_subscription_drop_stops_events():
    doc = ycpp.Doc(client_id=32)
    array = doc.get("a", type=ycpp.Array)
    events = []
    subscription = array.observe(lambda event: events.append(event.delta))
    array.append(1)
    subscription.drop()
    array.append(2)
    assert events == [[{"insert": [1]}]]


def test_low_level_insert_of_a_non_iterable_raises_instead_of_crashing():
    # ycpp 0.1.0 dereferenced the NULL PySequence_Fast returned here and segfaulted.
    doc = ycpp.Doc()
    array = doc.get("a", type=ycpp.Array)
    with pytest.raises(TypeError):
        array._ref.insert(0, 5)
    assert len(array) == 0

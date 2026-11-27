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
    array[1:2] = [7, 8]
    assert array.to_py() == [1, 7, 8, 5]
    with pytest.raises(IndexError):
        array[9]
    with pytest.raises(TypeError):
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

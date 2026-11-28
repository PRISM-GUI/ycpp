"""The IdMap codec is yrs' binary IdMap format, byte-compatible with pycrdt 0.14.13.

Every expected byte string below was produced by pycrdt 0.14.13 (Yrs 0.28) from the same inserts.
"""

import pytest

from ycpp import ContentAttribute, IdMap


def build(spec):
    id_map = IdMap()
    for client, start, length, attributes in spec:
        id_map.insert(
            client,
            start,
            length,
            [ContentAttribute(name, value) for name, value in attributes],
        )
    return id_map


VALUE_FIXTURES = [
    (None, "0107010304010000016b7e"),
    (True, "0107010304010000016b78"),
    (False, "0107010304010000016b79"),
    (0, "0107010304010000016b7c00000000"),
    (42, "0107010304010000016b7c42280000"),
    (-7, "0107010304010000016b7cc0e00000"),
    (2**53, "0107010304010000016b7c5a000000"),
    (-(2**53), "0107010304010000016b7cda000000"),
    (2**53 + 1, "0107010304010000016b7a0020000000000001"),
    (2**60, "0107010304010000016b7c5d800000"),
    (-(2**60), "0107010304010000016b7cdd800000"),
    (3.14, "0107010304010000016b7b40091eb851eb851f"),
    (-0.0, "0107010304010000016b7c80000000"),
    ("alice", "0107010304010000016b7705616c696365"),
    ("", "0107010304010000016b7700"),
    ([1, 2, 3], "0107010304010000016b75037c3f8000007c400000007c40400000"),
    (["a", "b"], "0107010304010000016b7502770161770162"),
    ({"x": 1}, "0107010304010000016b760101787c3f800000"),
    ([{"deep": True}], "0107010304010000016b75017601046465657078"),
]


@pytest.mark.parametrize("value, expected", VALUE_FIXTURES)
def test_value_encoding_matches_yrs(value, expected):
    id_map = build([(7, 3, 4, [("k", value)])])
    assert id_map.encode().hex() == expected
    assert IdMap.decode(bytes.fromhex(expected)) == id_map


def test_empty_map_is_one_zero_byte():
    assert IdMap().encode() == b"\x00"
    assert IdMap.decode(b"\x00") == IdMap()


def test_clients_are_delta_encoded_in_ascending_order():
    # Inserted out of order; yrs sorts client ids and writes 1 then the delta 299 (ab02).
    id_map = build([(300, 0, 1, [("a", "b")]), (1, 5, 7, [("a", "b")])])
    expected = "02010105070100000161770162ab020100010100"
    assert id_map.encode().hex() == expected
    assert IdMap.decode(bytes.fromhex(expected)) == id_map


def test_adjacent_ranges_with_equal_attributes_merge():
    id_map = build([(1, 0, 3, [("a", "x")]), (1, 3, 2, [("a", "x")])])
    expected = "01010100050100000161770178"
    assert id_map.encode().hex() == expected
    assert IdMap.decode(bytes.fromhex(expected)) == id_map


def test_attribute_and_name_ids_are_interned_across_clients():
    id_map = build(
        [
            (5, 0, 2, [("author", "alice"), ("rev", 1)]),
            (7, 10, 3, [("author", "bob")]),
        ]
    )
    expected = (
        "020501000202000006617574686f727705616c6963650101037265767c3f800000"
        "02010a030102007703626f62"
    )
    assert id_map.encode().hex() == expected
    assert IdMap.decode(bytes.fromhex(expected)) == id_map


def test_utf8_names_and_values_round_trip():
    id_map = build([(1, 0, 2, [("naïve", "ü")])])
    expected = "0101010002010000066e61c3af76657702c3bc"
    assert id_map.encode().hex() == expected
    restored = IdMap.decode(bytes.fromhex(expected))
    assert restored == id_map
    attribute = restored.attributions(1, 0, 2)[0].attributes[0]
    assert (attribute.name, attribute.value) == ("naïve", "ü")


def test_decode_ignores_trailing_bytes_like_pycrdt():
    id_map = build([(1, 0, 1, [("a", "b")])])
    assert IdMap.decode(id_map.encode() + b"\x00") == id_map


@pytest.mark.parametrize(
    "data", [b"", b"\xff\xff\xff\xff\xff", b"\x01", b"\x01\x01\x01"]
)
def test_malformed_bytes_raise_value_error(data):
    with pytest.raises(ValueError):
        IdMap.decode(data)

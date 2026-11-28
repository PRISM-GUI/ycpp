"""Cross-library IdMap codec checks: ycpp and pycrdt must read each other's bytes.

Skipped when pycrdt is not installed. Dict values with more than one key are left out of the byte
comparison because Yrs stores them in a HashMap and their order varies between processes.
"""

import pytest

pycrdt = pytest.importorskip("pycrdt")

import ycpp

CASES = {
    "empty": [],
    "single": [(1, 2, 3, [("name", "alice")])],
    "adjacent": [(1, 0, 3, [("a", "x")]), (1, 3, 2, [("a", "x")])],
    "two_ranges": [(1, 2, 3, [("name", "alice")]), (1, 10, 4, [("name", "alice")])],
    "clients": [(300, 0, 1, [("a", "b")]), (1, 5, 7, [("a", "b")])],
    "interned": [
        (5, 0, 2, [("author", "alice"), ("rev", 1)]),
        (7, 10, 3, [("author", "bob")]),
    ],
    "values": [
        (
            1,
            0,
            3,
            [
                ("a", True),
                ("b", None),
                ("c", 3.14),
                ("d", 2**53),
                ("e", [True, None, "x"]),
                ("f", {"x": 1}),
                ("g", 2**53 + 1),
                ("h", -(2**60)),
            ],
        )
    ],
    "utf8": [(1, 0, 2, [("naïve", "ü")])],
}


def build(module, spec):
    id_map = module.IdMap()
    for client, start, length, attributes in spec:
        id_map.insert(
            client,
            start,
            length,
            [module.ContentAttribute(name, value) for name, value in attributes],
        )
    return id_map


def entries(id_map):
    return [
        (client, r.start, r.end, [(a.name, a.value) for a in r.attributes])
        for client, r in id_map.entries()
    ]


@pytest.mark.parametrize("spec", CASES.values(), ids=CASES.keys())
def test_encodings_are_identical(spec):
    assert build(ycpp, spec).encode() == build(pycrdt, spec).encode()


@pytest.mark.parametrize("spec", CASES.values(), ids=CASES.keys())
def test_each_library_decodes_the_other(spec):
    ours = build(ycpp, spec)
    theirs = build(pycrdt, spec)
    assert entries(ycpp.IdMap.decode(theirs.encode())) == entries(theirs)
    assert entries(pycrdt.IdMap.decode(ours.encode())) == entries(theirs)

from __future__ import annotations

import math

import pytest
from hypothesis import given
from hypothesis import strategies as st

import ycpp

from .session import canonical, normalise_value

SCALARS = st.one_of(
    st.none(),
    st.booleans(),
    st.integers(min_value=-(2**60), max_value=2**60),
    st.floats(allow_nan=False),
    st.text(),
    st.binary(),
    st.lists(st.integers(), max_size=4),
    st.dictionaries(st.text(max_size=4), st.integers(), max_size=4),
)


def round_trip(value):
    doc = ycpp.Doc(client_id=1)
    root = doc.get("root", type=ycpp.Map)
    root["k"] = value
    fresh = ycpp.Doc(client_id=2)
    fresh.apply_update(doc.get_update())
    return root.to_py()["k"], fresh.get("root", type=ycpp.Map).to_py()["k"]


@given(value=SCALARS)
def test_values_round_trip_through_an_update(value):
    original, copied = round_trip(value)
    assert normalise_value(copied) == normalise_value(original)


@given(value=SCALARS)
def test_a_document_reproduces_itself(value):
    doc = ycpp.Doc(client_id=1)
    doc.get("root", type=ycpp.Map)["k"] = value
    copy = ycpp.Doc(client_id=2)
    copy.apply_update(doc.get_update())
    assert copy.get_update() == doc.get_update()
    assert copy.get_state() == doc.get_state()


def test_negative_zero_survives():
    original, copied = round_trip(-0.0)
    assert math.copysign(1.0, original) == -1.0
    assert math.copysign(1.0, copied) == -1.0


def test_infinities_and_extremes():
    for value in (
        float("inf"),
        float("-inf"),
        1e308,
        -1e308,
        2**53,
        -(2**53),
        2**63 - 1,
    ):
        original, copied = round_trip(value)
        assert copied == original


def test_deep_nesting_inside_the_cap():
    depth = 30
    value = {"leaf": 1}
    for _ in range(depth):
        value = {"n": value}
    original, copied = round_trip(value)
    assert normalise_value(copied) == normalise_value(original)


def test_deep_nesting_past_the_cap_is_refused():
    value = {"leaf": 1}
    for _ in range(40):
        value = {"n": value}
    doc = ycpp.Doc(client_id=1)
    root = doc.get("root", type=ycpp.Map)
    with pytest.raises(ValueError):
        root["deep"] = value


def test_a_lone_surrogate_cannot_be_encoded():
    doc = ycpp.Doc(client_id=1)
    root = doc.get("root", type=ycpp.Map)
    with pytest.raises((UnicodeEncodeError, ValueError)):
        root["k"] = "\ud800"


@given(
    value=SCALARS,
    mutation=st.integers(min_value=0, max_value=255),
    position=st.integers(min_value=0, max_value=63),
)
def test_mutated_updates_never_crash(value, mutation, position):
    doc = ycpp.Doc(client_id=1)
    doc.get("root", type=ycpp.Map)["k"] = value
    update = bytearray(doc.get_update())
    if update:
        update[position % len(update)] ^= mutation
    other = ycpp.Doc(client_id=2)
    try:
        other.apply_update(update)
    except ValueError:
        return
    copy = ycpp.Doc(client_id=3)
    copy.apply_update(other.get_update())
    # NaN never equals itself, so compare a sorted encoding of the contents.
    assert canonical(normalise_value(copy.get("root", type=ycpp.Map).to_py())) == canonical(
        normalise_value(other.get("root", type=ycpp.Map).to_py())
    )


@given(data=st.binary(min_size=1, max_size=48))
def test_random_buffers_never_crash(data):
    doc = ycpp.Doc(client_id=1)
    try:
        doc.apply_update(data)
    except ValueError:
        return
    assert isinstance(doc.get_update(), bytes)

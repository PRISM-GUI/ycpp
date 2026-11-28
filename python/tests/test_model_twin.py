"""Reproducers for the last review of f7a0444: the pydantic twin.

Each test fails on the reviewed code and pins its fix. pydantic is optional: a wheel test without it
skips this file.
"""

from __future__ import annotations

import pytest

pytest.importorskip("pydantic")

from pydantic import BaseModel, ValidationError, model_validator  # noqa: E402

from ycpp import Array, Doc  # noqa: E402


# The pydantic twin


class Ordered(BaseModel):
    low: tuple[int, ...] = ()
    high: tuple[int, ...] = ()

    @model_validator(mode="after")
    def _low_above_high(self):
        if self.low and self.high and self.low[0] > self.high[0]:
            raise ValueError("low is greater than high")
        return self


def test_twin_keeps_the_accepted_state_after_a_rejection():
    source = Doc({"low": Array([1]), "high": Array([5])})
    local = Doc({"low": Array(), "high": Array()}, Model=Ordered)
    local.apply_update(source.get_update())

    source["high"][0] = 0  # 1 > 0: the update alone breaks the model
    with pytest.raises(ValidationError):
        local.apply_update(source.get_update())
    assert list(local["high"]) == [5]

    # Another peer, so the next update does not carry the rejected change: it only knows the low
    # value, which is 9 > 5 against the state the local document really holds.
    peer = Doc()
    peer.apply_update(local.get_update())
    peer.get("low", type=Array)[0] = 9
    with pytest.raises(ValidationError):
        local.apply_update(peer.get_update(local.get_state()))
    assert list(local["low"]) == [1]


def test_twin_follows_local_writes():
    local = Doc({"low": Array([1]), "high": Array([5])}, Model=Ordered)
    local["low"][0] = 9  # a local write nobody validated: 9 > 5

    peer = Doc()
    peer.apply_update(local.get_update())
    peer.get("high", type=Array)[0] = 8  # only invalid together with the local write
    with pytest.raises(ValidationError):
        local.apply_update(peer.get_update(local.get_state()))
    assert list(local["high"]) == [5]

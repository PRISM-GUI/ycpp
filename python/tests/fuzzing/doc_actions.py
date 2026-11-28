from __future__ import annotations

import random

from hypothesis import strategies as st

import ycpp

from .actions import ActionRegistry, doc_action
from .session import normalise_delta

registry = ActionRegistry()

KEYS = st.sampled_from(["a", "b", "c", "d", "e", "f"])
# Astral characters are welcome: the oracle performs the same operation in Yjs, so a split inside a
# surrogate pair is compared against what Yjs does rather than against an unreplayed document.
TEXTS = st.sampled_from(
    ["", "a", "ab", "😀", "a😀b", "𝔘𝔫𝔦", "naïve", "Ω", "\n", "the quick brown fox "]
)
ATTRIBUTES = st.sampled_from([{}, {"bold": True}, {"italic": True}, {"i": None}])

VALUES = st.recursive(
    st.one_of(
        st.none(),
        st.booleans(),
        st.integers(min_value=-(2**40), max_value=2**40),
        st.floats(allow_nan=False, allow_infinity=True),
        st.text(max_size=8),
        st.binary(max_size=8),
    ),
    lambda children: st.one_of(
        st.lists(children, max_size=3),
        st.dictionaries(st.text(max_size=4), children, max_size=3),
    ),
    max_leaves=4,
)

POSITION = st.integers(min_value=0, max_value=24)
SPAN = st.integers(min_value=0, max_value=4)


def has_integer_like_keys(value) -> bool:
    """Objects written by ycpp keep insertion order; JavaScript orders integer-like keys first."""
    if isinstance(value, dict):
        if any(key.isdigit() for key in value if isinstance(key, str)):
            return True
        return any(has_integer_like_keys(item) for item in value.values())
    if isinstance(value, list):
        return any(has_integer_like_keys(item) for item in value)
    return False


def _clamp(position: int, length: int) -> int:
    return min(position, length)


@registry.register
@doc_action(
    narrate="set map key",
    bundles={"peer": "peers"},
    strategies={"key": KEYS, "value": VALUES},
)
def map_set(self, peer: int, key: str, value) -> None:
    self.session.integer_like_dict_keys |= has_integer_like_keys(value)
    self.session.maps[peer][key] = value


@registry.register
@doc_action(
    narrate="set a nested map",
    bundles={"peer": "peers"},
    strategies={"key": KEYS, "value": VALUES},
)
def map_nested(self, peer: int, key: str, value) -> None:
    self.session.uses_nested_map = True
    self.session.integer_like_dict_keys |= has_integer_like_keys(value)
    self.session.maps[peer][key] = ycpp.Map({"n": value})


@registry.register
@doc_action(
    narrate="delete map key", bundles={"peer": "peers"}, strategies={"key": KEYS}
)
def map_delete(self, peer: int, key: str) -> None:
    try:
        del self.session.maps[peer][key]
    except KeyError:
        pass


@registry.register
@doc_action(
    narrate="write two keys in one transaction with an origin",
    bundles={"peer": "peers"},
    strategies={
        "key": KEYS,
        "value": VALUES,
        "origin": st.sampled_from(["unit", None]),
    },
)
def map_transaction(self, peer: int, key: str, value, origin) -> None:
    self.session.integer_like_dict_keys |= has_integer_like_keys(value)
    with self.session.docs[peer].transaction(origin):
        self.session.maps[peer][key] = value
        self.session.maps[peer]["after-" + key] = value


@registry.register
@doc_action(
    narrate="text insert",
    bundles={"peer": "peers"},
    strategies={"position": POSITION, "value": TEXTS, "attributes": ATTRIBUTES},
)
def text_insert(self, peer: int, position: int, value: str, attributes) -> None:
    if value == "":
        return
    self.session.text_insert(
        peer, _clamp(position, len(self.session.texts[peer])), value, attributes
    )


@registry.register
@doc_action(
    narrate="text delete",
    bundles={"peer": "peers"},
    strategies={"position": POSITION, "span": SPAN},
)
def text_delete(self, peer: int, position: int, span: int) -> None:
    text = self.session.texts[peer]
    if span == 0 or len(text) == 0:
        return
    start = _clamp(position, len(text) - 1)
    self.session.text_delete(peer, start, min(len(text) - start, span))


@registry.register
@doc_action(
    narrate="text format",
    bundles={"peer": "peers"},
    strategies={"position": POSITION, "span": SPAN, "attributes": ATTRIBUTES},
)
def text_format(self, peer: int, position: int, span: int, attributes) -> None:
    text = self.session.texts[peer]
    if span == 0 or len(text) == 0:
        return
    start = _clamp(position, len(text) - 1)
    self.session.text_format(peer, start, min(len(text), start + span), attributes)


@registry.register
@doc_action(
    narrate="array append",
    bundles={"peer": "peers"},
    strategies={
        "value": st.one_of(st.integers(-100, 100), st.text(max_size=4), st.booleans())
    },
)
def array_append(self, peer: int, value) -> None:
    self.session.array_insert(peer, len(self.session.arrays[peer]), [value])


@registry.register
@doc_action(
    narrate="array insert",
    bundles={"peer": "peers"},
    strategies={
        "position": POSITION,
        "values": st.lists(
            st.one_of(st.integers(-100, 100), st.text(max_size=4), st.booleans()),
            min_size=1,
            max_size=3,
        ),
    },
)
def array_insert(self, peer: int, position: int, values) -> None:
    self.session.array_insert(
        peer, min(position, len(self.session.arrays[peer])), values
    )


@registry.register
@doc_action(
    narrate="array delete",
    bundles={"peer": "peers"},
    strategies={"position": POSITION, "span": SPAN},
)
def array_delete(self, peer: int, position: int, span: int) -> None:
    array = self.session.arrays[peer]
    if span == 0 or len(array) == 0:
        return
    start = min(position, len(array) - 1)
    self.session.array_delete(peer, start, min(len(array) - start, span))


@registry.register
@doc_action(narrate="observe the map and write back", bundles={"peer": "peers"})
def map_observe_write_back(self, peer: int) -> None:
    root = self.session.maps[peer]

    def collect(event) -> None:
        # Neither pycrdt nor ycpp lets an observer write: the change is applied once the transaction
        # that produced it has returned, which is what the next action's flush does.
        if len(root) > 30:
            return
        for key, change in event.keys.items():
            if key.startswith("observed-") or not isinstance(key, str):
                continue
            if change.get("action") != "delete":
                self.session.pending_write_backs.append((peer, key, change["action"]))

    self.session.write_backs.append(root.observe(collect))

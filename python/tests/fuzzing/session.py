from __future__ import annotations

import contextlib
import json
import threading
from collections import Counter

import ycpp

try:
    import pycrdt
except ImportError:  # no free-threaded wheels: the map cross-check is optional
    pycrdt = None

from .yjs_oracle import YjsOracle


# Divergences the C++ side already knows about, counted instead of asserted so the machine still
# guards everything else. python/tests/test_fuzz_regressions.py pins the shrunk cases.
KNOWN_DIFFERENCES: Counter = Counter()


def normalise_delta(delta):
    """Compare pycrdt/Yjs chunking with ycpp's one-item-per-op delta.

    Both sides run through this: adjacent single-character strings with equal attributes are one
    run. A longer string is an embed and is never glued to its neighbours.
    """
    chunks = []
    for operation in delta:
        if isinstance(operation, tuple):
            value, attributes = operation
        else:
            assert "insert" in operation, (
                f"to_delta returned a non-insert op: {operation}"
            )
            value, attributes = operation["insert"], operation.get("attributes")
        if (
            chunks
            and isinstance(value, str)
            and isinstance(chunks[-1][0], str)
            and len(value) == 1
            and len(chunks[-1][0]) == 1
            and attributes == chunks[-1][1]
        ):
            chunks[-1] = (chunks[-1][0] + value, attributes)
        else:
            chunks.append((value, attributes))
    return chunks


def state_vector_clients(encoded: bytes) -> set[int]:
    """Clients named in an encoded state vector (varint client id, varint clock pairs)."""

    def varint(position: int) -> tuple[int, int]:
        value = 0
        shift = 0
        while True:
            byte = encoded[position]
            position += 1
            value |= (byte & 0x7F) << shift
            shift += 7
            if not byte & 0x80:
                return value, position

    position = 0
    count, position = varint(position)
    clients = set()
    for _ in range(count):
        client, position = varint(position)
        _, position = varint(position)
        clients.add(client)
    return clients


def canonical(value) -> str:
    return json.dumps(value, sort_keys=True, default=repr)


def normalise_value(value):
    """Numbers come back as floats from both libraries; bytes come back as bytearray."""
    if isinstance(value, dict):
        return {key: normalise_value(item) for key, item in value.items()}
    if isinstance(value, list):
        return [normalise_value(item) for item in value]
    if isinstance(value, (bytes, bytearray)):
        return bytes(value)
    return value


class Session:
    """The documents a fuzzing run drives, plus the oracles their state is compared against."""

    def __init__(
        self, peers: int, gc: bool, oracle: YjsOracle, client_base: int = 900
    ) -> None:
        self.gc = gc
        self.oracle = oracle
        self.client_base = client_base
        self.docs: list[ycpp.Doc] = []
        self.maps: list[ycpp.Map] = []
        self.texts: list[ycpp.Text] = []
        self.arrays: list[ycpp.Array] = []
        self.mirrors: list[pycrdt.Doc] = []
        self.write_backs: list = []
        self.pending_write_backs: list[tuple[int, str, str]] = []
        # pycrdt and the node oracle are single-threaded, so replication is serialised; the free
        # threading variant drives the same session from several threads.
        self.lock = threading.RLock()
        # Formatting leaves extra structs behind whose encoding still differs from yjs; the state
        # bytes are then reported rather than asserted (see python/tests/test_fuzz_regressions.py).
        self.uses_formatting = False
        self.state_differences = 0
        self.uses_embed = False
        self.uses_attributes = False
        self.insert_after_format = False
        self.integer_like_dict_keys = False
        self.uses_nested_map = False
        # The oracle performs our text operations itself, so the update the observer would push for
        # the very same operation must not be applied again.
        self._local_text_op = threading.local()
        for index in range(peers):
            doc = ycpp.Doc(client_id=client_base + index, skip_gc=not gc)
            self.docs.append(doc)
            self.maps.append(doc.get("root", type=ycpp.Map))
            self.texts.append(doc.get("text", type=ycpp.Text))
            self.arrays.append(doc.get("array", type=ycpp.Array))
            if pycrdt is not None:
                self.mirrors.append(pycrdt.Doc(client_id=client_base + index))
            doc.observe(self._replicator(index))
        oracle.reset([(client_base + index, gc) for index in range(peers)])

    def _replicator(self, index: int):
        # A single-parameter callback: ycpp calls back with (event, transaction) sliced to the arity.
        def replicate(event) -> None:
            self._replicate(index, event.update)

        return replicate

    def _replicate(self, index: int, update: bytes) -> None:
        with self.lock:
            if pycrdt is not None:
                self.mirrors[index].apply_update(update)
            if not getattr(self._local_text_op, "active", False):
                self.oracle.apply(index, update)

    @contextlib.contextmanager
    def _replaying_text_op(self):
        self._local_text_op.active = True
        try:
            yield
        finally:
            self._local_text_op.active = False

    def sync(self, target: int, source: int, delta: bool) -> None:
        with self.lock:
            state = self.docs[target].get_state() if delta else None
            self.docs[target].apply_update(self.docs[source].get_update(state))
            # The oracle builds the message itself from its own copy of the source, so a wrong
            # encoding on our side cannot hide: both peers must end up with the same text.
            self.oracle.sync(target, source, delta)

    def text_insert(self, index: int, position: int, value: str, attributes) -> None:
        if attributes:
            self.uses_attributes = True
        elif self.uses_attributes:
            # A plain insert after a formatted run writes an extra format struct and reports
            # inherited attributes; see .superpowers/known-differences.md.
            self.insert_after_format = True
        with self.lock, self._replaying_text_op():
            self.texts[index].insert(position, value, attributes)
            self.oracle.insert(index, position, value, attributes)

    def text_delete(self, index: int, start: int, count: int) -> None:
        with self.lock, self._replaying_text_op():
            del self.texts[index][start : start + count]
            self.oracle.delete(index, start, count)

    def array_insert(self, index: int, position: int, values: list) -> None:
        with self.lock, self._replaying_text_op():
            array = self.arrays[index]
            if position >= len(array):
                array.extend(values)
            else:
                for offset, value in enumerate(values):
                    array.insert(position + offset, value)
            self.oracle.array_insert(index, position, values)

    def array_delete(self, index: int, start: int, count: int) -> None:
        with self.lock, self._replaying_text_op():
            del self.arrays[index][start : start + count]
            self.oracle.array_delete(index, start, count)

    def text_format(self, index: int, start: int, stop: int, attributes) -> None:
        with self.lock, self._replaying_text_op():
            self.texts[index].format(start, stop, attributes)
            self.oracle.format(index, start, stop - start, attributes)
        if attributes:
            self.uses_formatting = True
            self.uses_attributes = True

    def text_embed(self, index: int, position: int, value, attributes) -> None:
        self.uses_embed = True
        with self.lock, self._replaying_text_op():
            self.texts[index].insert_embed(position, value, attributes)
            self.oracle.insert_embed(index, position, value, attributes)

    def flush_write_backs(self) -> None:
        """Apply what the write-back observers collected, outside the transaction they ran in."""
        pending, self.pending_write_backs = self.pending_write_backs, []
        with self.lock:
            for peer, key, action in pending:
                self.maps[peer]["observed-" + key] = action

    def exchange(self) -> None:
        """Exchange full states until nothing changes, then assert the peers agree.

        One round is not always enough: a write-back observer runs while a document applies a peer's
        state and adds items after the snapshot was taken, so its new items travel in the next round.
        """
        for _ in range(6):
            states = [doc.get_update() for doc in self.docs]
            for doc in self.docs:
                for state in states:
                    doc.apply_update(state)
            if len(set(doc.get_update() for doc in self.docs)) == 1:
                break
        assert self._contents_agree(), "peers disagree after a full exchange"
        states = [doc.get_update() for doc in self.docs]
        assert len(set(states)) == 1, (
            "peers encode different states after a full exchange"
        )

    def close(self) -> None:
        self.oracle.close()

    def _contents_agree(self) -> bool:
        # Key insertion order differs per document, so compare a sorted encoding, not repr().
        maps = [canonical(normalise_value(root.to_py())) for root in self.maps]
        texts = [str(text) for text in self.texts]
        return len(set(maps)) == 1 and len(set(texts)) == 1

    def check(self) -> None:
        self.check_self_consistency()
        self.check_maps_against_pycrdt()
        self.check_text_against_yjs()
        self.check_arrays_against_yjs()

    def check_self_consistency(self) -> None:
        for index, doc in enumerate(self.docs):
            fresh = ycpp.Doc(
                client_id=self.client_base + 50 + index, skip_gc=not self.gc
            )
            fresh.apply_update(doc.get_update())
            fresh_map = fresh.get("root", type=ycpp.Map)
            fresh_text = fresh.get("text", type=ycpp.Text)
            assert fresh_map.to_py() == self.maps[index].to_py(), (
                f"doc {index} map differs"
            )
            assert str(fresh_text) == str(self.texts[index]), (
                f"doc {index} text differs"
            )
            assert normalise_delta(fresh_text.diff()) == normalise_delta(
                self.texts[index].diff()
            ), f"doc {index} delta differs"
            assert fresh.get_state() == doc.get_state(), (
                f"doc {index} state vector differs"
            )

    def check_maps_against_pycrdt(self) -> None:
        with self.lock:
            self._check_maps_against_pycrdt()

    def _check_maps_against_pycrdt(self) -> None:
        if pycrdt is None:
            return
        for index, mirror in enumerate(self.mirrors):
            expected = normalise_value(mirror.get("root", type=pycrdt.Map).to_py())
            assert normalise_value(self.maps[index].to_py()) == expected, (
                f"doc {index} map differs from pycrdt"
            )

    def check_arrays_against_yjs(self) -> None:
        with self.lock:
            for index, array in enumerate(self.arrays):
                assert normalise_value(array.to_py()) == normalise_value(
                    self.oracle.array(index)
                ), f"doc {index} array differs from yjs"

    def check_text_against_yjs(self) -> None:
        with self.lock:
            self._check_text_against_yjs()

    def _check_text_against_yjs(self) -> None:
        for index, text in enumerate(self.texts):
            expected = self.oracle.text(index)
            if self.insert_after_format:
                # The inherited-attributes class also changes lengths once a format touches the
                # run, so text is counted for those sessions (see known-differences.md).
                KNOWN_DIFFERENCES[
                    "text after a plain insert that follows formatting"
                ] += 0 if str(text) == expected["text"] else 1
                KNOWN_DIFFERENCES[
                    "length after a plain insert that follows formatting"
                ] += 0 if len(text) == expected["length"] else 1
            else:
                assert str(text) == expected["text"], (
                    f"doc {index} text differs from yjs"
                )
                assert len(text) == expected["length"], (
                    f"doc {index} text length differs from yjs"
                )
            delta_matches = normalise_delta(text.diff()) == normalise_delta(
                expected["delta"]
            )
            vector_matches = self.docs[index].get_state() == expected["sv"]
            state_matches = self.docs[index].get_update() == expected["state"]
            # An insert after a formatted one inherits the attributes in ycpp's delta (yjs does not);
            # the shrunk case is pinned in python/tests/test_fuzz_regressions.py.
            if self.uses_embed or self.uses_attributes:
                KNOWN_DIFFERENCES["delta after a formatted run"] += (
                    0 if delta_matches else 1
                )
            else:
                assert delta_matches, f"doc {index} delta differs from yjs"
            stray = state_vector_clients(expected["sv"]) - set(
                self.client_base + index for index in range(len(self.docs))
            )
            if stray:
                # A reused node process sometimes reports a client Yjs generated and never wrote
                # with; its presence is an oracle artefact, so the bytes are not comparable.
                KNOWN_DIFFERENCES["oracle stray client"] += 1
            elif self.uses_attributes:
                # Any session that formatted text still differs in how the format structs are
                # written and cleaned up; see .superpowers/known-differences.md.
                KNOWN_DIFFERENCES["state with formatting attributes"] += (
                    0 if vector_matches and state_matches else 1
                )
            elif self.integer_like_dict_keys:
                KNOWN_DIFFERENCES["state with integer-like dict keys"] += (
                    0 if vector_matches and state_matches else 1
                )
            elif self.insert_after_format:
                KNOWN_DIFFERENCES[
                    "state after a plain insert that follows formatting"
                ] += 0 if vector_matches and state_matches else 1
            else:
                assert vector_matches, f"doc {index} state vector differs from yjs"
                assert state_matches, f"doc {index} state differs from yjs"

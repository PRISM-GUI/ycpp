"""Reduced reproducer for the re-entrant observer divergence.

Several threads replace keys with nested maps on four shared documents, and every
document has an observer that writes back into it. After a full exchange some
documents report a value that their own encoded history does not reproduce: a
fresh document fed the same update resolves the key differently.

The engine calls are recorded per document, so the race can be replayed and
shrunk single-threaded:

    python bench/observe_race.py --record /tmp/race.json      # race + log
    python bench/observe_race.py --replay /tmp/race.json      # new process
    python bench/observe_race.py --shrink /tmp/race.json -o /tmp/small.json
    python bench/observe_race.py --emit-cpp /tmp/small.json

    PYTHON_GIL=0 python3.15t-bench/observe_race.py            # free-threaded too
"""

from __future__ import annotations

import argparse
import json
import random
import sys
import threading

import ycpp
from ycpp import _ycpp

THREADS = 8
OPS = 1500
KEYS = 200
DOCS = 4
ROOT = "root"


class ReplayInvalid(Exception):
    """The log cannot be replayed as written; the candidate is not a valid shrink."""


def write_back(event) -> None:
    tracer.callback_depth += 1
    try:
        for key, change in event.keys.items():
            if change["action"] != "delete" and key.startswith("k"):
                event.target["observed-" + key] = change["action"]
    finally:
        tracer.callback_depth -= 1


class Tracer:
    def __init__(self) -> None:
        self.active = False
        self.entries: list[dict] = []
        self.docs: dict[int, int] = {}
        self.paths: dict[int, tuple[int, tuple[str, ...]]] = {}
        self.locks: dict[int, threading.RLock] = {}
        self.lock = threading.Lock()
        self.local = threading.local()

    @property
    def callback_depth(self) -> int:
        return getattr(self.local, "depth", 0)

    @callback_depth.setter
    def callback_depth(self, value: int) -> None:
        self.local.depth = value

    def doc_index(self, low_doc) -> int:
        return self.docs[id(low_doc)]

    def path_of(self, target) -> tuple[int, tuple[str, ...]]:
        return self.paths[id(target)]

    def lock_for(self, index: int) -> threading.RLock:
        if index not in self.locks:
            self.locks[index] = threading.RLock()
        return self.locks[index]

    def register_doc(self, index: int, low_doc) -> None:
        self.docs[id(low_doc)] = index

    def register_path(self, index: int, path: tuple[str, ...], ref) -> None:
        self.paths[id(ref)] = (index, path)

    def record(self, entry: dict) -> None:
        entry["observer"] = self.callback_depth > 0
        with self.lock:
            self.entries.append(entry)


tracer = Tracer()


def traced(original, op: str):
    def call(self, *args):
        if not tracer.active:
            return original(self, *args)
        if isinstance(self, _ycpp.Doc):
            index = tracer.doc_index(self)
            path: tuple[str, ...] = ()
        else:
            index, path = tracer.path_of(self)
        with tracer.lock_for(index):
            tracer.record(
                {"doc": index, "path": list(path), "op": op, "args": encode_args(args)}
            )
            return original(self, *args)

    return call


def traced_birth(original, op: str):
    """A call that creates a nested map reference, which is registered afterwards."""

    def call(self, key):
        if not tracer.active:
            return original(self, key)
        index, path = tracer.path_of(self)
        with tracer.lock_for(index):
            tracer.record(
                {
                    "doc": index,
                    "path": list(path),
                    "op": op,
                    "args": encode_args((key,)),
                }
            )
            ref = original(self, key)
            tracer.register_path(index, path + (key,), ref)
            return ref

    return call


def traced_root(original):
    def call(self, name):
        ref = original(self, name)
        if tracer.active:
            tracer.register_path(tracer.doc_index(self), (name,), ref)
        return ref

    return call


def encode_args(args):
    return [encode_value(value) for value in args]


def encode_value(value):
    if value is None:
        return {"t": "none"}
    if isinstance(value, bool):
        return {"t": "bool", "v": value}
    if isinstance(value, str):
        return {"t": "str", "v": value}
    if isinstance(value, (bytes, bytearray, memoryview)):
        return {"t": "bytes", "v": bytes(value).hex()}
    if isinstance(value, (int, float)):
        return {"t": "num", "v": float(value)}
    raise TypeError(f"cannot record {value!r}")


def decode_value(data):
    kind = data["t"]
    if kind == "none":
        return None
    if kind == "bytes":
        return bytes.fromhex(data["v"])
    return data["v"]


def install_tracing() -> None:
    _ycpp.Doc.get_map = traced_root(_ycpp.Doc.get_map)
    for op in ("state", "update", "apply_update"):
        setattr(_ycpp.Doc, op, traced(getattr(_ycpp.Doc, op), op))
    for op in ("set", "erase", "clear"):
        setattr(_ycpp.MapRef, op, traced(getattr(_ycpp.MapRef, op), op))
    for op in ("child", "make_child"):
        setattr(_ycpp.MapRef, op, traced_birth(getattr(_ycpp.MapRef, op), op))


def make_documents(client_ids):
    docs = [ycpp.Doc(client_id=client_id) for client_id in client_ids]
    for index, doc in enumerate(docs):
        tracer.register_doc(index, doc._doc)
    roots = [doc.get(ROOT, type=ycpp.Map) for doc in docs]
    for root in roots:
        root.observe(write_back)
    return docs, roots


def race(seed: int, threads: int, ops: int, keys: int, docs_count: int):
    client_ids = [11 + index for index in range(docs_count)]
    docs, roots = make_documents(client_ids)
    barrier = threading.Barrier(threads)

    def worker(index: int) -> None:
        rng = random.Random(seed * 100 + index)
        doc = docs[index % docs_count]
        root = roots[index % docs_count]
        others = [other for other in docs if other is not doc]
        barrier.wait()
        for step in range(ops):
            root[f"k{rng.randrange(keys)}"] = ycpp.Map({"v": step})
            if rng.random() < 0.5:
                other = rng.choice(others)
                doc.apply_update(other.get_update(doc.get_state()))

    workers = [
        threading.Thread(target=worker, args=(index,)) for index in range(threads)
    ]
    for worker_thread in workers:
        worker_thread.start()
    for worker_thread in workers:
        worker_thread.join()
    full_exchange(docs)
    return docs, roots


def full_exchange(docs) -> None:
    updates = [doc.get_update() for doc in docs]
    for doc in docs:
        for update in updates:
            doc.apply_update(update)


def self_inconsistent(docs, roots) -> list[int]:
    """Documents whose own encoded state does not reproduce their own contents."""
    broken = []
    for index, doc in enumerate(docs):
        mirror = ycpp.Doc(client_id=900_000 + index)
        mirror_root = mirror.get(ROOT, type=ycpp.Map)
        mirror.apply_update(doc.get_update())
        if mirror_root.to_py() != roots[index].to_py():
            broken.append(index)
    return broken


def union_contents(docs) -> dict:
    """What a fresh document sees after applying every document's full update."""
    mirror = ycpp.Doc(client_id=950_000)
    mirror_root = mirror.get(ROOT, type=ycpp.Map)
    for doc in docs:
        mirror.apply_update(doc.get_update())
    return mirror_root.to_py()


def value_conflicts(roots) -> list:
    """Keys held by every document with different values."""
    contents = [root.to_py() for root in roots]
    if not contents:
        return []
    shared = set(contents[0]).intersection(*(set(content) for content in contents[1:]))
    return sorted(
        key
        for key in shared
        if any(content[key] != contents[0][key] for content in contents[1:])
    )


def divergences(docs, roots) -> dict:
    union = union_contents(docs)
    return {
        "self_inconsistent": self_inconsistent(docs, roots),
        "union_mismatch": [
            index for index, root in enumerate(roots) if root.to_py() != union
        ],
        "value_conflicts": value_conflicts(roots),
    }


def any_divergence(problems) -> bool:
    return bool(
        problems.get("self_inconsistent")
        or problems.get("union_mismatch")
        or problems.get("value_conflicts")
    )


def report(roots, docs, problems) -> None:
    contents = [root.to_py() for root in roots]
    differing = [
        key
        for key in contents[0]
        if any(content.get(key) != contents[0][key] for content in contents[1:])
    ]
    print(f"self-inconsistent documents: {problems['self_inconsistent']}")
    print(
        f"documents disagreeing with the merged document: {problems['union_mismatch']}"
    )
    print(
        f"keys with different values across documents: {problems['value_conflicts'][:5]}"
    )
    print(
        f"{len(differing)} keys differ between documents, first {sorted(differing)[:5]}"
    )
    for key in sorted(differing)[:5]:
        print(f"  {key}: {[content.get(key) for content in contents]}")


def record(
    seed: int, threads: int, ops: int, keys: int, docs_count: int, path: str
) -> int:
    globals()["tracer"] = Tracer()
    install_tracing()
    tracer.active = True
    docs, roots = race(seed, threads, ops, keys, docs_count)
    tracer.active = False
    log = {
        "clients": [doc.client_id for doc in docs],
        "entries": tracer.entries,
        "final_contents": [root.to_py() for root in roots],
    }
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(log, handle)
    problems = divergences(docs, roots)
    report(roots, docs, problems)
    print(f"recorded {len(tracer.entries)} engine calls to {path}")
    return 0 if any_divergence(problems) else 1


def resolve(root_refs, references, doc: int, path: list[str]):
    if len(path) == 1 and path[0] == ROOT:
        return root_refs[doc]
    key = (doc, tuple(path))
    if key in references:
        return references[key]
    parent = resolve(root_refs, references, doc, path[:-1])
    ref = parent.child(path[-1])
    if not ref.connected():
        raise ReplayInvalid(f"doc {doc} path {path} is not a map")
    references[key] = ref
    return ref


def replay(log, entries=None):
    docs, roots = make_documents(log["clients"])
    root_refs = [root._ref for root in roots]
    references: dict = {}
    for entry in log["entries"] if entries is None else entries:
        if entry["observer"]:
            continue
        path = entry["path"]
        op = entry["op"]
        doc = docs[entry["doc"]]
        args = [decode_value(value) for value in entry["args"]]
        if not path:
            if op == "state":
                doc.get_state()
            elif op == "update":
                doc.get_update(*args)
            elif op == "apply_update":
                doc.apply_update(args[0])
            else:
                raise ReplayInvalid(f"unknown document operation {op}")
            continue
        ref = resolve(root_refs, references, entry["doc"], path)
        if op == "set":
            ref.set(args[0], args[1])
        elif op == "erase":
            ref.erase(args[0])
        elif op == "clear":
            ref.clear()
        elif op in ("child", "make_child"):
            references[(entry["doc"], tuple(path) + (args[0],))] = ref.make_child(
                args[0]
            )
        else:
            raise ReplayInvalid(f"unknown map operation {op}")
    return docs, roots


def replay_report(log) -> int:
    docs, roots = replay(log)
    contents = [root.to_py() for root in roots]
    if contents != log["final_contents"]:
        print("replay does not reproduce the recorded contents")
        for index, (actual, expected) in enumerate(
            zip(contents, log["final_contents"])
        ):
            if actual != expected:
                keys = [key for key in expected if actual.get(key) != expected[key]]
                print(
                    f"  doc {index}: {len(keys)} keys differ, first {sorted(keys)[:5]}"
                )
        return 2
    print("replay reproduces the recorded contents")
    problems = divergences(docs, roots)
    report(roots, docs, problems)
    return 0 if any_divergence(problems) else 1


def settled_problems(log, entries) -> dict:
    """Replay a log prefix, then synchronise every document and report disagreements."""
    docs, roots = replay(log, entries)
    full_exchange(docs)
    return divergences(docs, roots)


def _still_broken(predicate, log, entries) -> bool:
    try:
        problems = predicate(log, entries)
    except ReplayInvalid:
        return False
    except (KeyError, ValueError, RuntimeError):
        return False
    return any_divergence(problems)


def divergences_after_replay(log, entries) -> dict:
    """Replay a log prefix as recorded, without any extra synchronisation."""
    docs, roots = replay(log, entries)
    return divergences(docs, roots)


def conflicts_after_replay(log, entries) -> dict:
    """Only the sharp case: a key every document holds, with different values."""
    docs, roots = replay(log, entries)
    return {"value_conflicts": value_conflicts(roots)}


def shrink(log, path: str) -> None:
    entries = log["entries"]
    predicates = (
        ("right after the recorded calls", conflicts_after_replay),
        ("right after the recorded calls", divergences_after_replay),
    )
    predicate = next(
        (
            (name, test)
            for name, test in predicates
            if _still_broken(test, log, entries)
        ),
        None,
    )
    if predicate is None:
        print("the log does not reproduce a divergence, nothing to shrink")
        return
    name, predicate = predicate
    print(f"shrinking the divergence that shows {name}")

    def still_broken(candidate) -> bool:
        return _still_broken(predicate, log, candidate)

    size = 2
    while len(entries) >= 2:
        chunk_size = max(1, len(entries) // size)
        reduced = False
        for start in range(0, len(entries), chunk_size):
            candidate = entries[:start] + entries[start + chunk_size :]
            if candidate and still_broken(candidate):
                entries = candidate
                size = max(size - 1, 2)
                reduced = True
                break
        if not reduced:
            if size >= len(entries):
                break
            size = min(size * 2, len(entries))
    found = still_broken(entries)
    print(f"shrunk to {len(entries)} engine calls (still diverges: {found})")
    docs, roots = replay(log, entries)
    full_exchange(docs)
    report(roots, docs, divergences(docs, roots))
    small = dict(log, entries=entries)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(small, handle)
    print(f"written to {path}")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--threads", type=int, default=THREADS)
    parser.add_argument("--ops", type=int, default=OPS)
    parser.add_argument("--keys", type=int, default=KEYS)
    parser.add_argument("--docs", type=int, default=DOCS)
    parser.add_argument("--record", metavar="PATH")
    parser.add_argument("--replay", metavar="PATH")
    parser.add_argument("--shrink", metavar="PATH")
    parser.add_argument("--out", metavar="PATH")
    options = parser.parse_args(argv)
    if options.replay:
        with open(options.replay, encoding="utf-8") as handle:
            return replay_report(json.load(handle))
    if options.shrink:
        with open(options.shrink, encoding="utf-8") as handle:
            log = json.load(handle)
        shrink(log, options.out or options.shrink)
        return 0
    path = options.record or "/tmp/opencode/race.json"
    return record(
        options.seed, options.threads, options.ops, options.keys, options.docs, path
    )


if __name__ == "__main__":
    sys.exit(main())

"""Reduced reproducer for the re-entrant observer divergence.

Several threads replace keys with nested maps on four shared documents, and every
document has an observer that writes back into it. After a full exchange some
documents report a value that their own encoded history does not reproduce: a
fresh document fed every document's full update resolves the key differently, in
either application order.

    PYTHON_GIL=0 python3.15t python/bench/observe_race.py
    python python/bench/observe_race.py          # reproduces on the GIL build too
"""

from __future__ import annotations

import random
import sys
import threading

import ycpp

THREADS = 8
OPS = 1500
KEYS = 200
DOCS = 4


def write_back(event) -> None:
    for key, change in event.keys.items():
        if change["action"] != "delete" and key.startswith("k"):
            event.target["observed-" + key] = change["action"]


def run(seed: int):
    docs = [ycpp.Doc(client_id=11 + i) for i in range(DOCS)]
    roots = [doc.get("root", type=ycpp.Map) for doc in docs]
    for root in roots:
        root.observe(write_back)
    barrier = threading.Barrier(THREADS)

    def worker(index: int) -> None:
        rng = random.Random(seed * 100 + index)
        doc = docs[index % DOCS]
        root = roots[index % DOCS]
        others = [other for other in docs if other is not doc]
        barrier.wait()
        for i in range(OPS):
            root[f"k{rng.randrange(KEYS)}"] = ycpp.Map({"v": i})
            if rng.random() < 0.5:
                other = rng.choice(others)
                doc.apply_update(other.get_update(doc.get_state()))

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(THREADS)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()

    updates = [doc.get_update() for doc in docs]
    for doc in docs:
        for update in updates:
            doc.apply_update(update)
    contents = [root.to_py() for root in roots]
    diverged = [
        index for index, content in enumerate(contents) if content != contents[0]
    ]
    if not diverged:
        return None
    report(contents, diverged, docs)
    return diverged


def merge_in_a_fresh_document(docs, order):
    doc = ycpp.Doc(client_id=999)
    root = doc.get("root", type=ycpp.Map)
    updates = [doc.get_update() for doc in docs]
    for index in order:
        doc.apply_update(updates[index])
    return root.to_py()


def report(contents, diverged, docs) -> None:
    first = contents[0]
    other = contents[diverged[0]]
    keys = sorted(key for key in first if first[key] != other.get(key))
    print(f"documents {diverged} hold {len(keys)} different keys, first {keys[:5]}")
    for key in keys[:5]:
        print(f"  {key}: {[content.get(key) for content in contents]}")
    forward = merge_in_a_fresh_document(docs, range(len(docs)))
    backward = merge_in_a_fresh_document(docs, reversed(range(len(docs))))
    for key in keys[:5]:
        print(
            f"  fresh document: {forward.get(key)!r} (reversed order: "
            f"{backward.get(key)!r})"
        )


def main() -> int:
    for seed in range(12):
        if run(seed):
            print(f"diverged on seed {seed}")
            return 1
    print("converged on 12 seeds")
    return 0


if __name__ == "__main__":
    sys.exit(main())

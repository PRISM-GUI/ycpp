"""Free-threading torture: several threads hammering shared documents through ycpp.

Run it under a free-threaded interpreter with the GIL disabled:

    python -m python.bench.torture_ft --threads 16 --ops 10000
    PYTHON_GIL=0 python3.15t python/bench/torture_ft.py --threads 16 --ops 10000

Each thread owns one of a few shared documents and runs a random mix of writes,
reads, nested maps, deletes and syncs. Every document also has an observer that
writes back, so the callbacks are re-entrant. At the end every document applies
every other document's full update and all of them must agree.
"""

from __future__ import annotations

import argparse
import random
import threading
import traceback
import time

import ycpp

SCALARS = ("alpha", 1, 2.5, True, None, "a longer value")


def gil_state() -> str:
    is_enabled = getattr(__import__("sys"), "_is_gil_enabled", None)
    return "unknown" if is_enabled is None else ("on" if is_enabled() else "off")


def write_back(event) -> None:
    """An observer that writes into the document it is observing."""
    for key, change in event.keys.items():
        if change["action"] != "delete" and key.startswith("k"):
            event.target["observed-" + key] = change["action"]


def run_thread(doc, other_docs, seed, ops, keys) -> None:
    rng = random.Random(seed)
    root = doc.get("root", type=ycpp.Map)
    mine = []
    for i in range(ops):
        choice = rng.random()
        key = f"k{seed}-{i}" if keys is None else f"k{rng.randrange(keys)}"
        if choice < 0.55:
            root[key] = rng.choice(SCALARS)
            mine.append(key)
        elif choice < 0.65:
            root[f"n{seed}-{i}" if keys is None else f"n{rng.randrange(keys)}"] = (
                ycpp.Map({"v": i, "s": "nested"})
            )
        elif choice < 0.75 and mine:
            victim = mine.pop(rng.randrange(len(mine)))
            try:
                del root[victim]
            except KeyError:
                pass
        elif choice < 0.85 and mine:
            try:
                root.get(mine[rng.randrange(len(mine))])
            except KeyError:
                pass
        elif choice < 0.95:
            other = rng.choice(other_docs)
            doc.apply_update(other.get_update(doc.get_state()))
        else:
            len(root)
    doc.apply_update(other_docs[0].get_update(doc.get_state()))


def synchronise(docs) -> None:
    updates = [doc.get_update() for doc in docs]
    for doc in docs:
        for update in updates:
            doc.apply_update(update)


def report_differences(first: dict, other: dict) -> None:
    keys = sorted(key for key in first if first[key] != other.get(key))
    print(f"  {len(keys)} differing keys, first {keys[:10]}")
    for key in keys[:10]:
        print(f"    {key}: {first[key]!r} != {other.get(key)!r}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--threads", type=int, default=16)
    parser.add_argument("--ops", type=int, default=10_000)
    parser.add_argument("--docs", type=int, default=4)
    parser.add_argument(
        "--keys",
        type=int,
        default=None,
        help="draw keys from a fixed pool of this size instead of unique keys",
    )
    parser.add_argument(
        "--no-write-back",
        action="store_true",
        help="do not install the re-entrant map observer",
    )
    args = parser.parse_args()

    docs = [ycpp.Doc(client_id=100 + i) for i in range(args.docs)]
    roots = [doc.get("root", type=ycpp.Map) for doc in docs]
    if not args.no_write_back:
        for root in roots:
            root.observe(write_back)
    for doc in docs:
        doc.observe(lambda event: None)

    barrier = threading.Barrier(args.threads)
    errors = []

    def worker(index: int) -> None:
        doc = docs[index % args.docs]
        others = [other for other in docs if other is not doc]
        barrier.wait()
        try:
            run_thread(doc, others, index, args.ops, args.keys)
        except BaseException as error:  # noqa: BLE001 - report, do not hang
            errors.append(traceback.format_exc())

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(args.threads)]
    started = time.perf_counter()
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    elapsed = time.perf_counter() - started
    if errors:
        raise SystemExit("thread failure:\n" + errors[0])

    sync_started = time.perf_counter()
    synchronise(docs)
    sync_elapsed = time.perf_counter() - sync_started

    contents = [root.to_py() for root in roots]
    diverged = [i for i, content in enumerate(contents) if content != contents[0]]
    total_ops = args.threads * args.ops
    print(
        f"python {gil_state()} GIL, {args.threads} threads x {args.ops} ops "
        f"on {args.docs} docs"
    )
    print(
        f"wall time: {elapsed:.2f} s ({total_ops / elapsed / 1000:.0f}k ops/s), "
        f"final sync: {sync_elapsed:.2f} s"
    )
    print(f"final contents: {len(contents[0])} keys in every document")
    print(f"observer exceptions: {sum(len(doc._errors()) for doc in docs)}")
    if diverged:
        for index in diverged[:3]:
            report_differences(contents[0], contents[index])
        raise SystemExit(f"documents {diverged} did not converge")
    if total_ops and not contents[0]:
        raise SystemExit("documents ended empty")
    print("converged, no crash")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

"""Per-operation cost of small ycpp operations, next to pycrdt's.

Every operation owns its document, so a workload that grows a map cannot slow another operation's
numbers. Timed with process_time, best of --repeats, minus the loop's own cost (a bound method call
on a dummy object, measured on the same loop length).

    taskset -c 2 .superpowers/venv/bin/python python/bench/micro_ops.py --repeats 9
"""

from __future__ import annotations

import argparse
import gc
import json
import time

KEYS = [f"key{i:04d}" for i in range(512)]
MIDDLE = KEYS[len(KEYS) // 2]


def filled_map(module, keys=KEYS):
    doc = module.Doc(client_id=1)
    root = doc.get("root", type=module.Map)
    for index, key in enumerate(keys):
        root[key] = index
    return doc, root


def filled_text(module):
    doc = module.Doc(client_id=1)
    text = doc.get("t", type=module.Text)
    text.insert(0, "x" * 64)
    return doc, text


def filled_array(module, count=64):
    doc = module.Doc(client_id=1)
    array = doc.get("a", type=module.Array)
    for index in range(count):
        array.append(index)
    return doc, array


def small_updates(module, count=64):
    updates = []
    for index in range(count):
        doc = module.Doc(client_id=100 + index)
        root = doc.get("root", type=module.Map)
        root["k"] = index
        root["text"] = f"value-{index}"
        updates.append(doc.get_update())
    return updates


def counter():
    value = [0]

    def tick() -> int:
        value[0] += 1
        return value[0]

    return tick


def build_ops(module) -> dict:
    ops = {}

    def map_set_existing():
        _, root = filled_map(module)
        tick = counter()
        return lambda: root.__setitem__(MIDDLE, tick())

    def map_set_new():
        _, root = filled_map(module, KEYS[:64])
        tick = counter()
        return lambda: root.__setitem__(f"n{tick()}", 1)

    def map_get():
        _, root = filled_map(module)
        return lambda: root[MIDDLE]

    def map_contains():
        _, root = filled_map(module)
        return lambda: root.__contains__(MIDDLE)

    def map_get_missing():
        _, root = filled_map(module)
        return lambda: root.get("absent")

    def map_observe():
        doc, root = filled_map(module)
        root.observe(lambda event: None)
        tick = counter()
        return lambda: root.__setitem__(f"n{tick()}", 1)

    def doc_observe():
        doc, root = filled_map(module)
        doc.observe(lambda event: None)
        tick = counter()
        return lambda: root.__setitem__(f"n{tick()}", 1)

    def text_insert_end():
        _, text = filled_text(module)
        at = [len(text)]

        def insert() -> None:
            at[0] += 1
            text.insert(at[0] - 1, "x")

        return insert

    def text_str():
        _, text = filled_text(module)
        return lambda: str(text)

    def text_observe():
        doc, text = filled_text(module)
        text.observe(lambda event: None)
        at = [len(text)]

        def insert() -> None:
            at[0] += 1
            text.insert(at[0] - 1, "x")

        return insert

    def array_append():
        _, array = filled_array(module)
        tick = counter()
        return lambda: array.append(tick())

    def array_get():
        _, array = filled_array(module)
        return lambda: array[3]

    def get_update():
        doc, _ = filled_map(module, KEYS[:20])
        return lambda: doc.get_update()

    def apply_update():
        updates = small_updates(module)
        target = module.Doc(client_id=7)
        index = [0]

        def apply() -> None:
            index[0] += 1
            target.apply_update(updates[index[0] % len(updates)])

        return apply

    def doc_get_root():
        doc, _ = filled_map(module)
        return lambda: doc.get("root", type=module.Map)

    def doc_create():
        return lambda: module.Doc(client_id=9)

    factories = {
        "map_set_existing": map_set_existing,
        "map_set_new": map_set_new,
        "map_get": map_get,
        "map_contains": map_contains,
        "map_get_missing": map_get_missing,
        "map_observe_set": map_observe,
        "doc_observe_set": doc_observe,
        "text_insert_end": text_insert_end,
        "text_str": text_str,
        "text_observe_insert": text_observe,
        "array_append": array_append,
        "array_get": array_get,
        "get_update": get_update,
        "apply_update": apply_update,
        "doc_get_root": doc_get_root,
        "doc_create": doc_create,
    }
    for name, factory in factories.items():
        ops[name] = factory()

    return ops


def measure(op, n: int, repeats: int, overhead: float) -> float:
    best = float("inf")
    for _ in range(repeats):
        gc.collect()
        start = time.process_time()
        for _ in range(n):
            op()
        best = min(best, (time.process_time() - start) / n)
    return max(best - overhead, 0.0) * 1e9


class _Loop:
    __slots__ = ()

    def noop(self) -> None:
        return None


def loop_overhead(n: int, repeats: int) -> float:
    noop = _Loop().noop
    best = float("inf")
    for _ in range(repeats):
        start = time.process_time()
        for _ in range(n):
            noop()
        best = min(best, (time.process_time() - start) / n)
    return best


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--ops", type=int, default=4000, help="iterations per operation"
    )
    parser.add_argument("--repeats", type=int, default=7)
    parser.add_argument("--lib", choices=["ycpp", "pycrdt", "both"], default="both")
    parser.add_argument("--json", help="write the ns/op table here")
    args = parser.parse_args()

    modules = []
    if args.lib in ("ycpp", "both"):
        import ycpp

        modules.append(("ycpp", ycpp))
    if args.lib in ("pycrdt", "both"):
        import pycrdt

        modules.append(("pycrdt", pycrdt))

    gc.disable()
    overhead = loop_overhead(args.ops * 2, args.repeats)
    results = {}
    names = []
    for label, module in modules:
        ops = build_ops(module)
        names = list(ops)
        results[label] = {
            name: measure(op, args.ops, args.repeats, overhead)
            for name, op in ops.items()
        }

    rows = {}
    print("| operation | ycpp ns | pycrdt ns | ycpp/pycrdt |")
    print("| --- | ---: | ---: | ---: |")
    for name in names:
        ours = results.get("ycpp", {}).get(name)
        theirs = results.get("pycrdt", {}).get(name)
        ratio = (ours / theirs) if ours is not None and theirs else float("nan")
        rows[name] = {"ycpp": ours, "pycrdt": theirs, "ratio": ratio}
        cell = lambda value: "-" if value is None else f"{value:,.0f}"
        print(
            f"| {name} | {cell(ours)} | {cell(theirs)} | {ratio:.2f} |"
            if ours and theirs
            else f"| {name} | {cell(ours)} | {cell(theirs)} | - |"
        )
    if args.json:
        with open(args.json, "w", encoding="utf-8") as stream:
            json.dump(rows, stream, indent=2, sort_keys=True)
            stream.write("\n")
    print(
        f"\nloop overhead {overhead * 1e9:.1f} ns, {args.ops} iterations, best of {args.repeats}"
    )


if __name__ == "__main__":
    main()

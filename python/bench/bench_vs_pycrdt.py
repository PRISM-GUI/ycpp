"""The six map workloads of benchmarks/map_bench.cpp, through pycrdt and ycpp.

Each workload is replayed from scratch on every repeat, timed end to end (document
construction included, like the C++ driver), and reported as the median of five runs
plus the size of the update the workload produced.

    python python/bench/bench_vs_pycrdt.py [M1 ...] [--repeats 5]
"""

from __future__ import annotations

import argparse
import statistics
import time

import pycrdt
import ycpp

KEYS = 10_000
REPEATS = 5


def key_of(index: int) -> str:
    return f"key{index:05d}"


def value_of(index: int):
    match index % 4:
        case 0:
            return index
        case 1:
            return 0.5 + index
        case 2:
            return f"value-{index:010d}"
        case _:
            return index % 8 < 4


def root_of(doc, module):
    return doc.get("root", type=module.Map)


def run_distinct_keys(module):
    doc = module.Doc(client_id=1)
    root = root_of(doc, module)
    for index in range(KEYS):
        root[key_of(index)] = value_of(index)
    return doc.get_update()


def run_one_key(module):
    doc = module.Doc(client_id=1)
    root = root_of(doc, module)
    for index in range(KEYS):
        root["k"] = value_of(index)
    return doc.get_update()


def run_many_clients(module):
    updates = []
    for peer in range(100):
        source = module.Doc(client_id=100 + peer)
        root = root_of(source, module)
        for index in range(100):
            root[f"peer{peer}_{key_of(index)}"] = value_of(peer * 100 + index)
        updates.append(source.get_update())
    merged = module.Doc(client_id=1)
    for update in updates:
        merged.apply_update(update)
    return merged.get_update()


def run_sync_stream(module):
    source = module.Doc(client_id=2)
    target = module.Doc(client_id=1)
    source_root = root_of(source, module)
    seen = source.get_state()
    for index in range(KEYS):
        source_root[key_of(index)] = value_of(index)
        target.apply_update(source.get_update(seen))
        seen = source.get_state()
    return target.get_update()


def run_full_state(module):
    source = module.Doc(client_id=1)
    root = root_of(source, module)
    for index in range(KEYS):
        root[key_of(index)] = value_of(index)
    update = source.get_update()
    copy = module.Doc(client_id=2)
    copy.apply_update(update)
    return copy.get_update()


def run_state_diff(module):
    server = module.Doc(client_id=1)
    peer = module.Doc(client_id=2)
    server_root = root_of(server, module)
    peer_root = root_of(peer, module)
    for index in range(KEYS):
        server_root[key_of(index)] = value_of(index)
        peer_root[f"peer_{key_of(index)}"] = value_of(index + 1)
    diff = server.get_update(peer.get_state())
    peer.apply_update(diff)
    return diff


WORKLOADS = [
    ("M1", "10k distinct keys, one transaction each", run_distinct_keys),
    ("M2", "10k overwrites of one key (gc on)", run_one_key),
    ("M3", "100 clients x 100 sets, 100 updates merged", run_many_clients),
    ("M4", "10k single-set updates applied one by one", run_sync_stream),
    ("M5", "encode the M1 state, apply it into a fresh doc", run_full_state),
    ("M6", "state vector + diff from a peer, applied (sync step 2)", run_state_diff),
]

ENGINES = [("pycrdt", pycrdt), ("ycpp", ycpp)]


def measure(run, module, repeats: int) -> tuple[float, int]:
    durations = []
    produced = b""
    for _ in range(repeats):
        start = time.perf_counter()
        produced = run(module)
        durations.append(time.perf_counter() - start)
    return statistics.median(durations) * 1000.0, len(produced)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("only", nargs="*", help="workload names, all by default")
    parser.add_argument("--repeats", type=int, default=REPEATS)
    options = parser.parse_args()

    selected = [
        work for work in WORKLOADS if not options.only or work[0] in options.only
    ]
    results = {}
    for name, detail, run in selected:
        for engine, module in ENGINES:
            milliseconds, size = measure(run, module, options.repeats)
            results[name, engine] = (milliseconds, size)
            print(f"{name} {engine}: {milliseconds:.1f} ms, {size} bytes", flush=True)

    print()
    print(f"Median of {options.repeats} runs, full workload timed.\n")
    print("| workload | detail | engine | median ms | encoded bytes |")
    print("| --- | --- | --- | ---: | ---: |")
    for name, detail, _ in selected:
        for engine, _ in ENGINES:
            milliseconds, size = results[name, engine]
            print(f"| {name} | {detail} | {engine} | {milliseconds:.1f} | {size} |")

    print()
    print("| workload | pycrdt ms | ycpp ms | ycpp / pycrdt |")
    print("| --- | ---: | ---: | ---: |")
    for name, _, _ in selected:
        theirs = results[name, "pycrdt"][0]
        ours = results[name, "ycpp"][0]
        print(f"| {name} | {theirs:.1f} | {ours:.1f} | {ours / theirs:.2f}x |")


if __name__ == "__main__":
    main()

"""Concurrency: every Doc owns a mutex, so separate docs and one shared doc both survive threads.

The same file runs against the GIL build and the free-threaded build.
"""

import threading

import ycpp

THREADS = 8
OPS = 200


def run_threads(targets):
    threads = [threading.Thread(target=target) for target in targets]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()


def test_threads_on_separate_documents():
    results = {}
    updates_lock = threading.Lock()

    def work(worker):
        doc = ycpp.Doc(client_id=worker + 1)
        root = doc.get("m", type=ycpp.Map)
        for index in range(OPS):
            root[f"{worker}-{index}"] = f"value-{index}"
        for index in range(0, OPS, 2):
            del root[f"{worker}-{index}"]
        with updates_lock:
            results[worker] = (len(root), doc.get_update())

    run_threads([lambda worker=worker: work(worker) for worker in range(THREADS)])

    assert len(results) == THREADS
    assert all(length == OPS // 2 for length, _ in results.values())

    merged = ycpp.Doc(client_id=99)
    for _, update in results.values():
        merged.apply_update(update)
    assert len(merged.get("m", type=ycpp.Map)) == THREADS * (OPS // 2)


def test_threads_sharing_one_document():
    doc = ycpp.Doc(client_id=1)
    root = doc.get("m", type=ycpp.Map)
    start = threading.Barrier(THREADS)

    def work(worker):
        start.wait()
        for index in range(OPS):
            root[f"{worker}-{index}"] = f"value-{worker}-{index}"

    run_threads([lambda worker=worker: work(worker) for worker in range(THREADS)])

    expected = {
        f"{worker}-{index}": f"value-{worker}-{index}"
        for worker in range(THREADS)
        for index in range(OPS)
    }
    assert len(root) == THREADS * OPS
    assert root.to_py() == expected
    assert doc.get_state()[:1] == b"\x01"


def test_threads_sharing_one_document_with_observers():
    doc = ycpp.Doc(client_id=2)
    root = doc.get("m", type=ycpp.Map)
    doc_events = []
    map_events = []

    root.observe(lambda event: map_events.append(len(event.keys)))
    doc.observe(lambda event: doc_events.append(len(event.update)))
    start = threading.Barrier(THREADS)

    def work(worker):
        start.wait()
        for index in range(OPS):
            root[f"{worker}-{index}"] = index

    run_threads([lambda worker=worker: work(worker) for worker in range(THREADS)])

    assert len(map_events) == THREADS * OPS
    assert len(doc_events) == THREADS * OPS
    assert sum(map_events) == THREADS * OPS


def test_threads_applying_updates_to_one_document():
    shared = ycpp.Doc(client_id=3)
    shared.get("m", type=ycpp.Map)
    updates = []

    for worker in range(THREADS):
        source = ycpp.Doc(client_id=10 + worker)
        root = source.get("m", type=ycpp.Map)
        for index in range(OPS):
            root[f"{worker}-{index}"] = index
        updates.append(source.get_update())

    start = threading.Barrier(THREADS)

    def work(worker):
        start.wait()
        shared.apply_update(updates[worker])

    run_threads([lambda worker=worker: work(worker) for worker in range(THREADS)])

    assert len(shared.get("m", type=ycpp.Map)) == THREADS * OPS
    assert shared.get_state() != b""

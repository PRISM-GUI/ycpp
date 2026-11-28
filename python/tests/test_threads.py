"""Concurrency: every Doc owns a mutex, so separate docs and one shared doc both survive threads.

The same file runs against the GIL build and the free-threaded build.
"""

import threading
import time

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


def write_from_observer_errors(doc, action):
    """The ExceptionGroup a write from an observer raises when it leaves its transaction."""
    try:
        with doc.transaction():
            action()
    except ExceptionGroup as group:
        return group
    return None


def test_an_observer_cannot_apply_an_update():
    doc = ycpp.Doc(client_id=4)
    root = doc.get("m", type=ycpp.Map)
    other = ycpp.Doc(client_id=5)
    other.get("m", type=ycpp.Map)["k"] = 1
    update = other.get_update()
    calls = []

    def observer(event):
        calls.append(event)
        doc.apply_update(update)

    root.observe(observer)
    group = write_from_observer_errors(doc, lambda: root.__setitem__("a", 1))
    assert calls, "the observer was not called"
    assert group is not None, "apply_update from an observer did not raise"
    assert "Read-only transaction" in str(group.exceptions[0])


def test_a_callback_that_reads_the_state_stays_read_only():
    doc = ycpp.Doc(client_id=6)
    root = doc.get("m", type=ycpp.Map)

    def observer(event):
        doc.get_state()
        root["nested"] = 1

    root.observe(observer)
    group = write_from_observer_errors(doc, lambda: root.__setitem__("a", 1))
    assert group is not None, "a write after a nested get_state did not raise"
    assert "Read-only transaction" in str(group.exceptions[0])
    assert "nested" not in root.to_py()


def test_a_thread_in_a_callback_does_not_block_another_thread():
    doc = ycpp.Doc(client_id=7)
    root = doc.get("m", type=ycpp.Map)
    entered = threading.Event()
    release = threading.Event()

    def observer(event):
        entered.set()
        release.wait(10)

    root.observe(observer)
    errors = []

    def write_first():
        try:
            root["a"] = 1
        except BaseException as error:  # noqa: BLE001 - reported to the test thread
            errors.append(error)

    writer = threading.Thread(target=write_first)
    writer.start()
    assert entered.wait(10), "the observer never ran"
    root["b"] = 2
    release.set()
    writer.join(10)
    assert not writer.is_alive()
    assert errors == []
    assert root.to_py() == {"a": 1, "b": 2}


def test_observers_of_one_document_never_run_at_the_same_time():
    doc = ycpp.Doc(client_id=8)
    root = doc.get("m", type=ycpp.Map)
    inside = 0
    peak = 0
    counter = threading.Lock()

    def observer(event):
        nonlocal inside, peak
        with counter:
            inside += 1
            peak = max(peak, inside)
        time.sleep(0.002)
        with counter:
            inside -= 1

    root.observe(observer)
    start = threading.Barrier(THREADS)

    def work(worker):
        start.wait()
        for index in range(OPS // 20):
            root[f"{worker}-{index}"] = index

    run_threads([lambda worker=worker: work(worker) for worker in range(THREADS)])

    assert peak == 1, f"{peak} observers of one document ran at the same time"
    assert root.to_py() == {
        f"{worker}-{index}": index
        for worker in range(THREADS)
        for index in range(OPS // 20)
    }


def test_events_subscriptions_are_thread_safe():
    """events() and unsubscribe() mutate the subscriber set while a writer sends to it."""
    doc = ycpp.Doc(client_id=21)
    root = doc.get("m", type=ycpp.Map)
    start = threading.Barrier(THREADS)
    errors = []

    def writer():
        start.wait()
        try:
            for index in range(OPS):
                root[f"w{index}"] = index
        except BaseException as error:  # noqa: BLE001 - reported to the test thread
            errors.append(error)

    def subscriber():
        start.wait()
        try:
            for _ in range(OPS):
                stream = doc.events()
                stream.unsubscribe()
        except BaseException as error:  # noqa: BLE001 - reported to the test thread
            errors.append(error)

    run_threads([writer] + [subscriber] * (THREADS - 1))

    assert errors == []
    assert len(root) == OPS


def test_awareness_subscriptions_are_thread_safe():
    """observe() and unobserve() mutate the subscriber dict while a state change emits."""
    doc = ycpp.Doc(client_id=22)
    awareness = ycpp.Awareness(doc)
    start = threading.Barrier(THREADS)
    errors = []

    def emitter():
        start.wait()
        try:
            for index in range(OPS):
                awareness.set_local_state({"x": index})
        except BaseException as error:  # noqa: BLE001 - reported to the test thread
            errors.append(error)

    def subscriber():
        start.wait()
        try:
            for _ in range(OPS):
                subscription = awareness.observe(lambda topic, event: None)
                awareness.unobserve(subscription)
        except BaseException as error:  # noqa: BLE001 - reported to the test thread
            errors.append(error)

    run_threads([emitter] + [subscriber] * (THREADS - 1))

    assert errors == []
    assert awareness.get_local_state() == {"x": OPS - 1}

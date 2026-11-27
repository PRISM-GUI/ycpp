from __future__ import annotations

import random
from concurrent.futures import ThreadPoolExecutor

import pytest

from .session import Session
from .yjs_oracle import YjsOracle, unavailable_reason

THREADS = 8
OPS = 120


def drive(session: Session, index: int, seed: int) -> None:
    rng = random.Random(seed)
    for step in range(OPS):
        root = session.maps[index]
        text = session.texts[index]
        roll = rng.random()
        if roll < 0.5:
            root[f"k{rng.randrange(20)}"] = rng.randrange(1000)
        elif roll < 0.7:
            try:
                del root[f"k{rng.randrange(20)}"]
            except KeyError:
                pass
        elif roll < 0.9:
            position = min(rng.randrange(6), len(text))
            text.insert(position, rng.choice(["a", "😀", "bc"]))
        else:
            other = rng.randrange(len(session.docs))
            session.sync(index, other, rng.random() < 0.5)


@pytest.fixture(scope="module")
def oracle():
    reason = unavailable_reason()
    if reason is not None:
        pytest.skip(f"the Yjs oracle is unavailable: {reason}")
    with YjsOracle() as running:
        yield running


@pytest.mark.xfail(
    strict=True,
    reason="after concurrent map+text writes and syncs a document no longer reproduces itself "
    "from its own get_update() (3/3 attempts, with delta and with full syncs)",
)
def test_shared_documents_from_many_threads(oracle):
    """The free-threading variant: several threads on the same documents, checked after joining."""
    session = Session(3, gc=True, oracle=oracle)
    with ThreadPoolExecutor(max_workers=THREADS) as pool:
        futures = [
            pool.submit(drive, session, index % len(session.docs), seed)
            for index, seed in enumerate(range(THREADS))
        ]
        for future in futures:
            future.result()
    session.check()
    session.exchange()
    session.check()

from __future__ import annotations

import itertools
import os

import pytest
from hypothesis.stateful import run_state_machine_as_test

from . import doc_actions
from .session import KNOWN_DIFFERENCES, Session
from .yjs_oracle import YjsOracle

NIGHT = os.environ.get("HYPOTHESIS_PROFILE") == "night"


@pytest.fixture(scope="module")
def oracle():
    with YjsOracle() as running:
        yield running


GENERATIONS = itertools.count(1)


def build(gc: bool, peers: int, oracle: YjsOracle) -> type:
    return doc_actions.registry.build_state_machine(
        "YcppDocuments" if gc else "YcppDocumentsWithoutGc",
        max_examples=300 if NIGHT else 60,
        stateful_step_count=40 if NIGHT else 12,
        make_session=lambda: Session(peers, gc, oracle, 900 + 100 * next(GENERATIONS)),
        peers=peers,
    )


@pytest.mark.parametrize("gc", [True, False])
def test_random_document_sessions(oracle, gc):
    """Every rule checks the invariants: self-consistency, pycrdt map parity, Yjs text parity."""
    run_state_machine_as_test(build(gc, 3, oracle))
    if KNOWN_DIFFERENCES:
        print(f"known differences seen so far: {dict(KNOWN_DIFFERENCES)}")

from __future__ import annotations

import itertools
import os

import pytest
from hypothesis.stateful import run_state_machine_as_test

from . import doc_actions
from .session import KNOWN_DIFFERENCES, Session
from .yjs_oracle import YjsOracle, unavailable_reason

NIGHT = os.environ.get("HYPOTHESIS_PROFILE") == "night"
EXAMPLES = int(os.environ.get("YCpp_FUZZ_EXAMPLES", "300" if NIGHT else "60"))


GENERATIONS = itertools.count(1)


def build(gc: bool, peers: int) -> type:
    return doc_actions.registry.build_state_machine(
        "YcppDocuments" if gc else "YcppDocumentsWithoutGc",
        max_examples=EXAMPLES,
        stateful_step_count=40 if NIGHT else 12,
        make_session=lambda: Session(
            peers, gc, YjsOracle(), 900 + 100 * next(GENERATIONS)
        ),
        peers=peers,
    )


@pytest.mark.parametrize("gc", [True, False])
def test_random_document_sessions(gc):
    """Every rule checks the invariants: self-consistency, pycrdt map parity, Yjs text parity."""
    reason = unavailable_reason()
    if reason is not None:
        pytest.skip(f"the Yjs oracle is unavailable: {reason}")
    run_state_machine_as_test(build(gc, 3))
    if KNOWN_DIFFERENCES:
        print(f"known differences seen so far: {dict(KNOWN_DIFFERENCES)}")

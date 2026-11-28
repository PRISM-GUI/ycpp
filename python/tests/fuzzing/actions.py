from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Callable

from hypothesis import HealthCheck, settings
from hypothesis import strategies as st
from hypothesis.stateful import (
    RuleBasedStateMachine,
    initialize,
    invariant,
    precondition,
    rule,
)


@dataclass
class ActionMeta:
    """Everything the machine needs to know about one action, kept beside the action itself."""

    narrate: str
    strategies: dict[str, Any] = field(default_factory=dict)
    precondition: Callable | None = None
    bundles: dict[str, str] = field(default_factory=dict)
    consumes: tuple[str, ...] = ()
    target: str | None = None


def doc_action(
    *,
    narrate: str,
    strategies: dict[str, Any] | None = None,
    precondition: Callable | None = None,
    bundles: dict[str, str] | None = None,
    consumes: tuple[str, ...] = (),
    target: str | None = None,
):
    meta = ActionMeta(
        narrate=narrate,
        strategies=strategies or {},
        precondition=precondition,
        bundles=bundles or {},
        consumes=consumes,
        target=target,
    )

    def decorator(function):
        function._doc_meta = meta
        return function

    return decorator


class ActionRegistry:
    """Actions as data: register functions, build the `RuleBasedStateMachine` once, here."""

    def __init__(self) -> None:
        self.actions: list[Callable] = []

    def register(self, function):
        if not hasattr(function, "_doc_meta"):
            raise ValueError(f"{function.__name__} must be decorated with @doc_action")
        self.actions.append(function)
        return function

    def build_state_machine(
        self,
        name: str,
        *,
        max_examples: int,
        stateful_step_count: int,
        make_session: Callable,
        peers: int,
    ) -> type:
        class_dict: dict[str, Any] = {}
        peer_strategy = st.integers(min_value=0, max_value=peers - 1)

        @initialize()
        def _start(self):
            self.session = make_session()

        class_dict["_start"] = _start

        def teardown(self):
            # Each example gets its own node process: yjs keeps every client id it has seen in a
            # module-level registry, and a reused process can silently reassign one mid-run.
            self.session.close()

        class_dict["teardown"] = teardown

        @invariant()
        def _invariants(self):
            self.session.check()

        class_dict["_invariants"] = _invariants

        for action in self.actions:
            meta: ActionMeta = action._doc_meta
            rule_kwargs: dict[str, Any] = {}
            for parameter in meta.bundles:
                rule_kwargs[parameter] = peer_strategy
            rule_kwargs.update(meta.strategies)

            def make_rule(function):
                def rule_method(self, **kwargs):
                    self.session.flush_write_backs()
                    return function(self, **kwargs)

                return rule_method

            method = make_rule(action)
            method.__name__ = action.__name__
            method.__doc__ = meta.narrate
            method = rule(**rule_kwargs)(method)
            if meta.precondition is not None:
                method = precondition(lambda self: meta.precondition(self.session))(
                    method
                )
            class_dict[action.__name__] = method

        machine = type(name, (RuleBasedStateMachine,), class_dict)
        machine.TestCase.settings = settings(
            max_examples=max_examples,
            stateful_step_count=stateful_step_count,
            deadline=None,
            suppress_health_check=[HealthCheck.too_slow, HealthCheck.filter_too_much],
        )
        return machine

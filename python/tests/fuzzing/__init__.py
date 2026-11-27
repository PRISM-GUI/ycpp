"""Stateful fuzzing of the Python bindings, in the shape SciQLop uses in tests/fuzzing:
actions with their metadata in one module, a single place that builds the state machine.
"""

from .actions import ActionRegistry, doc_action

__all__ = ["ActionRegistry", "doc_action"]

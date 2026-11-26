from __future__ import annotations


class Transaction:
    """A transaction marker carrying an origin.

    ycpp commits every operation on its own, so this only records the origin that the observers
    fired by the operations inside the ``with`` block see. pycrdt batches the whole block into one
    update instead; see python/README.md.
    """

    def __init__(self, doc: "Doc", origin=None) -> None:
        self._doc = doc
        self._origin = origin
        self._leases = 0

    @property
    def origin(self):
        return self._origin

    def __enter__(self) -> "Transaction":
        self._leases += 1
        self._doc._stack().append(self)
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> bool:
        self._leases -= 1
        stack = self._doc._stack()
        if stack and stack[-1] is self:
            stack.pop()
        else:
            stack.remove(self)
        if self._leases == 0:
            self._doc._raise_observer_errors()
        return False

    def commit(self) -> None:
        pass

    def drop(self) -> None:
        pass

    def __repr__(self) -> str:
        return f"Transaction(origin={self._origin!r})"

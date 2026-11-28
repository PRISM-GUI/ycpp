from __future__ import annotations

from ._undo import hash_origin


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
        if self._leases == 0:
            self._doc._doc.set_local_origin(
                None if self._origin is None else hash_origin(self._origin)
            )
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
            self._doc._doc.set_local_origin(None)
            self._doc._raise_observer_errors()
        return False

    def commit(self) -> None:
        pass

    async def __aenter__(self) -> "Transaction":
        if self._leases == 0:
            from anyio import create_task_group  # only an async transaction needs anyio

            self._doc._task_group = await create_task_group().__aenter__()
        elif self._doc._task_group is None:
            raise RuntimeError("Already in a non-async transaction")
        return self.__enter__()

    async def __aexit__(self, exc_type, exc_value, traceback) -> bool:
        result = self.__exit__(exc_type, exc_value, traceback)
        if self._leases == 0 and self._doc._task_group is not None:
            task_group, self._doc._task_group = self._doc._task_group, None
            await task_group.__aexit__(exc_type, exc_value, traceback)
        return result

    def drop(self) -> None:
        pass

    def __repr__(self) -> str:
        return f"Transaction(origin={self._origin!r})"

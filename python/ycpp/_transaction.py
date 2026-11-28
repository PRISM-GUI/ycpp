from __future__ import annotations

from functools import partial

from anyio import create_task_group, to_thread


def hash_origin(origin) -> int:
    try:
        return hash(origin)
    except TypeError:
        raise TypeError("Origin must be hashable")


class Transaction:
    """A group of writes that becomes one native transaction: one update and one event batch.

    Nested blocks join the transaction the outermost one opened, so an observer sees the whole
    group through one event, as it does in pycrdt.
    """

    def __init__(self, doc: "Doc", origin=None, *, timeout=None) -> None:
        self._doc = doc
        self._origin = origin
        self._leases = 0
        self._open = False
        self._locked = False
        self._timeout = -1 if timeout is None else timeout
        if origin is not None:
            doc._origins[hash_origin(origin)] = origin

    @classmethod
    def _from_native(cls, doc: "Doc", origin) -> "Transaction":
        """The transaction an event carries: the Python origin the write named, already resolved."""
        transaction = cls.__new__(cls)
        transaction._doc = doc
        transaction._origin = origin
        transaction._leases = 1
        transaction._open = True
        transaction._locked = False
        transaction._timeout = -1
        return transaction

    @property
    def origin(self):
        if not self._open:
            raise RuntimeError("No current transaction")
        return self._origin

    def __enter__(self, _acquire_transaction: bool = True) -> "Transaction":
        # pycrdt increments before acquiring, so a failed acquire leaves the lease in place too.
        self._leases += 1
        if self._open:
            return self
        doc = self._doc
        if doc._allow_multithreading and _acquire_transaction:
            if not doc._txn_lock.acquire(timeout=self._timeout):
                raise TimeoutError("Could not acquire transaction")
            self._locked = True
        doc._begin_transaction(self._origin)
        self._open = True
        doc._txn = self
        doc._stack().append(self)
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> bool:
        self._leases -= 1
        if self._leases > 0:
            return False
        doc = self._doc
        try:
            self._commit()
            if self._origin is not None:
                doc._origins.pop(hash(self._origin), None)
        finally:
            self._close()
            if self._locked:
                self._locked = False
                doc._txn_lock.release()
            elif doc._allow_multithreading:
                # A NewTransaction acquired the lock before entering, so it is still ours to release.
                doc._txn_lock.release()
        doc._raise_observer_errors()
        return False

    def _commit(self) -> None:
        self._doc._end_transaction()

    def _close(self) -> None:
        doc = self._doc
        self._open = False
        doc._txn = None
        stack = doc._stack()
        if stack and stack[-1] is self:
            stack.pop()
        elif self in stack:
            stack.remove(self)
        doc._doc.set_local_origin(None)

    async def __aenter__(self, _acquire_transaction: bool = True) -> "Transaction":
        if self._leases == 0:
            self._doc._task_group = await create_task_group().__aenter__()
        elif self._doc._task_group is None:
            raise RuntimeError("Already in a non-async transaction")
        return self.__enter__(_acquire_transaction)

    async def __aexit__(self, exc_type, exc_value, traceback) -> bool:
        result = self.__exit__(exc_type, exc_value, traceback)
        if self._leases == 0:
            task_group, self._doc._task_group = self._doc._task_group, None
            await task_group.__aexit__(exc_type, exc_value, traceback)
        return result

    def drop(self) -> None:
        pass

    def __repr__(self) -> str:
        return f"Transaction(origin={self._origin!r})"


class NewTransaction(Transaction):
    """A transaction that waits for the open one instead of joining it; see Doc.new_transaction."""

    async def __aenter__(self) -> "Transaction":
        doc = self._doc
        if doc._allow_multithreading:
            if not await to_thread.run_sync(
                partial(doc._txn_lock.acquire, timeout=self._timeout),
                abandon_on_cancel=True,
            ):
                raise TimeoutError("Could not acquire transaction")
        else:
            await doc._txn_async_lock.acquire()
        return await super().__aenter__(_acquire_transaction=False)

    async def __aexit__(self, exc_type, exc_value, traceback) -> bool:
        result = await super().__aexit__(exc_type, exc_value, traceback)
        if not self._doc._allow_multithreading and self._leases == 0:
            self._doc._txn_async_lock.release()
        return result


class ReadTransaction(Transaction):
    """The read-only view of a transaction an observer callback runs in."""

    def __init__(self, doc: "Doc", origin=None) -> None:
        super().__init__(doc, origin)
        self._open = True

    def __enter__(self, _acquire_transaction: bool = True) -> "ReadTransaction":
        self._leases += 1
        self._doc._txn = self
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> bool:
        self._leases -= 1
        if self._leases == 0:
            self._open = False
            self._doc._txn = None
        return False

    def _commit(self) -> None:
        pass

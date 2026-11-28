from __future__ import annotations

import threading
import weakref

from anyio import create_task_group, to_thread


def hash_origin(origin) -> int:
    try:
        return hash(origin)
    except TypeError:
        raise TypeError("Origin must be hashable")


class _LockAcquisition:
    """Takes a lock in a worker thread, and hands it back if the awaiting task is abandoned.

    anyio's ``abandon_on_cancel`` discards the worker's result: the thread may still win the lock
    after the task was cancelled, and nothing would ever release it. Both sides agree on the outcome
    under ``_state``, so whichever arrives second releases.
    """

    def __init__(self, lock, timeout) -> None:
        self._lock = lock
        self._timeout = timeout
        self._state = threading.Lock()
        self._acquired = False
        self._abandoned = False

    def acquire(self) -> bool:
        acquired = self._lock.acquire(timeout=self._timeout)
        with self._state:
            if acquired and self._abandoned:
                self._lock.release()
                return False
            self._acquired = acquired
            return acquired

    def abandon(self) -> None:
        with self._state:
            self._abandoned = True
            if self._acquired:
                self._acquired = False
                self._lock.release()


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
        self._closing = False
        self._owner = None
        self._token = None
        self._locked = False
        self._async_locked = False
        self._opened_async = False
        self._task_group = None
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
        transaction._closing = False
        transaction._owner = None
        transaction._token = None
        transaction._locked = False
        transaction._async_locked = False
        transaction._opened_async = False
        transaction._task_group = None
        transaction._timeout = -1
        return transaction

    @property
    def origin(self):
        if not self._open and not self._closing:
            raise RuntimeError("No current transaction")
        return self._origin

    def __enter__(self, _acquire_transaction: bool = True) -> "Transaction":
        ident = threading.get_ident()
        if self._owner is not None and self._owner != ident:
            raise RuntimeError("Transaction opened on another thread")
        self._owner = ident
        # pycrdt increments before acquiring, so a failed acquire leaves the lease in place too.
        self._leases += 1
        if self._open:
            return self
        doc = self._doc
        if doc._allow_multithreading and _acquire_transaction:
            if not doc._txn_lock.acquire(timeout=self._timeout):
                raise TimeoutError("Could not acquire transaction")
            self._locked = True
        try:
            self._token = doc._begin_transaction(self._origin)
        except BaseException:
            self._open = False
            self._owner = None
            self._release_locks()
            raise
        self._open = True
        doc._stack().append(weakref.ref(self))
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> bool:
        # Only the thread that opened the block may close it: an unbalanced exit must not commit
        # another thread's transaction, nor release a lock it does not hold.
        if self._owner is None or self._owner != threading.get_ident():
            return False
        if self._leases == 0:
            return False
        self._leases -= 1
        if self._leases > 0 or self._closing or not self._open:
            return False
        self._closing = True
        doc = self._doc
        try:
            try:
                self._commit()
                if self._origin is not None:
                    doc._origins.pop(hash(self._origin), None)
            finally:
                self._open = False
                self._owner = None
                self._remove_from_stack()
                doc._doc.set_local_origin(None)
                self._release_locks()
        finally:
            self._closing = False
        doc._raise_observer_errors()
        return False

    def __del__(self):
        # A block left without its exit would otherwise keep the native transaction open for ever:
        # no event fires and the document looks frozen.
        token = getattr(self, "_token", None)
        if token is None:
            return
        self._token = None
        try:
            self._doc._end_transaction(token)
        except Exception:
            pass
        try:
            self._release_locks()
        except Exception:
            pass

    def _commit(self) -> None:
        token, self._token = self._token, None
        if token is not None:
            self._doc._end_transaction(token)

    def _remove_from_stack(self) -> None:
        stack = self._doc._stack()
        stack[:] = [ref for ref in stack if ref() not in (None, self)]

    def _release_locks(self) -> None:
        doc = self._doc
        if self._locked:
            self._locked = False
            doc._txn_lock.release()
        if self._async_locked:
            self._async_locked = False
            doc._txn_async_lock.release()

    async def __aenter__(self, _acquire_transaction: bool = True) -> "Transaction":
        doc = self._doc
        if self._leases == 0:
            if not doc._allow_multithreading and not self._open:
                # The async lock is taken before the task group: it is the lock that makes two
                # overlapping async transactions wait instead of both opening on the document.
                await doc._txn_async_lock.acquire()
                self._async_locked = True
            try:
                group = await create_task_group().__aenter__()
            except BaseException:
                await self._abandon_async()
                raise
            self._task_group = doc._task_group = group
            self._opened_async = True
        elif doc._task_group is None:
            raise RuntimeError("Already in a non-async transaction")
        try:
            return self.__enter__(_acquire_transaction)
        except BaseException:
            await self._abandon_async()
            raise

    async def __aexit__(self, exc_type, exc_value, traceback) -> bool:
        result = self.__exit__(exc_type, exc_value, traceback)
        if self._opened_async and self._leases == 0:
            self._opened_async = False
            return await self._exit_task_group(exc_type, exc_value, traceback)
        return result

    async def _exit_task_group(self, exc_type, exc_value, traceback) -> bool:
        # The group each transaction opened is its own: a transaction that waited on the async lock
        # may already have replaced doc._task_group by the time this one exits.
        group, self._task_group = self._task_group, None
        if self._doc._task_group is group:
            self._doc._task_group = None
        if group is None:
            return False
        return await group.__aexit__(exc_type, exc_value, traceback)

    async def _abandon_async(self) -> None:
        if self._async_locked:
            self._async_locked = False
            self._doc._txn_async_lock.release()
        self._opened_async = False
        await self._exit_task_group(None, None, None)

    def drop(self) -> None:
        pass

    def __repr__(self) -> str:
        return f"Transaction(origin={self._origin!r})"


class NewTransaction(Transaction):
    """A transaction that waits for the open one instead of joining it; see Doc.new_transaction."""

    async def __aenter__(self) -> "Transaction":
        doc = self._doc
        acquisition = None
        if doc._allow_multithreading:
            acquisition = _LockAcquisition(doc._txn_lock, self._timeout)
            try:
                acquired = await to_thread.run_sync(
                    acquisition.acquire, abandon_on_cancel=True
                )
            except BaseException:
                acquisition.abandon()
                raise
            if not acquired:
                raise TimeoutError("Could not acquire transaction")
            self._locked = True
        try:
            return await super().__aenter__(_acquire_transaction=False)
        except BaseException:
            try:
                self._commit()
            finally:
                self._release_locks()
            await self._abandon_async()
            raise

    async def __aexit__(self, exc_type, exc_value, traceback) -> bool:
        return await super().__aexit__(exc_type, exc_value, traceback)


class ReadTransaction(Transaction):
    """The read-only view of a transaction an observer callback runs in."""

    def __init__(self, doc: "Doc", origin=None) -> None:
        super().__init__(doc, origin)
        self._open = True

    def __enter__(self, _acquire_transaction: bool = True) -> "ReadTransaction":
        self._leases += 1
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> bool:
        self._leases -= 1
        if self._leases <= 0:
            self._leases = 0
            self._open = False
        return False

    def _commit(self) -> None:
        pass

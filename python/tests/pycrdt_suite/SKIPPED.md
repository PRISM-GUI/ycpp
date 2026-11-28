# Tests skipped as Rust-only

A skip needs a real reason: the test reaches PyO3 private internals (`doc._doc`, `.integrated`,
`create_transaction`, `._undo_manager`, `._sticky_index`, `._snapshot`) or asserts a Rust-specific
message/exception. Everything else in the suite runs; tests whose feature has not landed yet are
xfailed through `NOT_YET` in `conftest.py`, not skipped. Reason "borrowed view" = the test expects a
PyO3 `PyRef` that raises `RuntimeError("Observer callback has finished")` once the callback returns.

## test_event_lifetime.py (all borrowed-view lifetime, private `_doc`/`.integrated`)

- test_uncached_event_access_after_callback — `doc._doc.observe` / `.integrated`; event fields and `event.transaction` raise after the callback; Rust borrowed views.
- test_copied_fields_survive_but_borrowed_transaction_expires — `Transaction` is a PyO3 borrow with `len`/`origin`/`drop` after expiry (`target.integrated.len(txn)`).
- test_callback_exception_invalidates_views — a raising callback invalidates the Rust borrow scope.
- test_each_observer_has_its_own_scope — one Rust borrow scope per observer invocation, via `.integrated.observe`.
- test_nested_callback_preserves_outer_scope — nested emit keeps the outer Rust borrow alive.
- test_all_deep_events_expire_together — deep events share the single Rust borrow scope, via `.integrated.observe_deep`.

## test_thread_gc.py (private internals or Rust messages)

- test_destroy_on_another_thread — `make_object` reaches `doc._doc.create_transaction()`, `.integrated.observe`, `manager._undo_manager`, `._sticky_index` or `._snapshot` for every kind.
- test_access_remains_thread_affine — `make_object` (private internals) and asserts `PanicException` / "Object accessed from a different thread".
- test_owned_object_access_on_another_thread — `make_object` (private internals) for every owned kind.
- test_subscription_releases_callback_on_another_thread — `text.integrated.observe`, asserts "Rust subscription leaked its Python callback".
- test_uncommitted_transaction_is_committed_on_another_thread — `doc._doc.create_transaction()`, `text.integrated.insert`.
- test_undo_manager_releases_python_state_on_another_thread — asserts "Rust undo manager leaked its Python clock".
- test_owned_transaction_moves_between_threads — `doc._doc.create_transaction_with_origin`, `text.integrated.*`, asserts "Transaction is no longer valid".
- test_borrowed_views_reject_worker_access_during_callback — `text.integrated.observe`, asserts `PanicException` / "Object accessed from a different thread".

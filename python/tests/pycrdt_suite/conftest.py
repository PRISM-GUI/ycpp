import gc
import sys

import pytest

import ycpp

sys.modules["pycrdt"] = ycpp

# Vendored unchanged from pycrdt 0.14.13. pycrdt's own conftest.py (the `collect_gc` and `service_api`
# fixtures) is merged into this file, so no vendored conftest was renamed.

# Tests of Yrs (Rust) ownership semantics: they reach PyO3 private internals (a borrowed
# transaction, `.integrated`, `doc._doc`, `._undo_manager`, `._sticky_index`, `._snapshot`) or assert a
# Rust-specific message/exception. A test that only uses public API runs, and is xfailed through
# NOT_YET until its feature lands. One line each in SKIPPED.md.
RUST_ONLY = {
    "test_event_lifetime.py": {
        "test_uncached_event_access_after_callback",
        "test_copied_fields_survive_but_borrowed_transaction_expires",
        "test_callback_exception_invalidates_views",
        "test_each_observer_has_its_own_scope",
        "test_nested_callback_preserves_outer_scope",
        "test_all_deep_events_expire_together",
    },
    "test_thread_gc.py": {
        "test_destroy_on_another_thread",
        "test_access_remains_thread_affine",
        "test_owned_object_access_on_another_thread",
        "test_subscription_releases_callback_on_another_thread",
        "test_uncommitted_transaction_is_committed_on_another_thread",
        "test_undo_manager_releases_python_state_on_another_thread",
        "test_owned_transaction_moves_between_threads",
        "test_borrowed_views_reject_worker_access_during_callback",
    },
}

# Files whose tests used to be xfailed because their feature was not implemented yet. Empty: every
# suite file now runs for real, apart from the Rust-only tests skipped above.
NOT_YET = set()

# Individual tests waiting for a feature that belongs to another task. Empty: nothing is xfailed.
LATER = {}


def pytest_collection_modifyitems(config, items):
    xfail = pytest.mark.xfail(
        reason="feature not implemented yet in ycpp", strict=False
    )
    for item in items:
        skipped = RUST_ONLY.get(item.path.name, ())
        later = LATER.get(item.path.name, {})
        name = item.name.split("[")[0]
        if name in skipped:
            item.add_marker(
                pytest.mark.skip(reason="checks Rust-only Yrs ownership semantics")
            )
        elif name in later:
            item.add_marker(pytest.mark.xfail(reason=later[name], strict=False))
        elif item.path.name in NOT_YET:
            item.add_marker(xfail)


def finalize():
    gc.collect()
    # looks like PyPy needs a second one:
    gc.collect()


@pytest.fixture(scope="function", autouse=True)
def collect_gc(request):
    request.addfinalizer(finalize)


@pytest.fixture(params=("context_manager", "start_stop"))
def service_api(request):
    return request.param

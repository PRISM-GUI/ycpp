# C++ API requests from the Python bindings

The bindings currently work around these limitations on the Python side. Each
item would remove a workaround; the last two are correctness issues.

1. **Public transactions with an origin.** There is no way to begin/commit a
   transaction or attach an origin. Today every `set`/`erase`/`apply_update` is
   its own transaction, so `with doc.transaction():` in Python produces one
   update per operation and the origin only exists in Python (observers see it,
   peers do not). Desired: `Doc::begin_transaction(origin_id) ->
   TransactionGuard` (or a commit callback) so a block maps to one update and
   one event, carrying an origin.

2. **Root enumeration.** `Doc` has no way to list root type names. `Doc.keys()`
   in Python only tracks names created through the Python API, so a root first
   seen in a remote update stays invisible until it is accessed. Desired:
   `Doc::root_names()` (or a `for_each_root` visitor) over the roots store.

3. **Single-copy update encoding.**
   `Doc::encode_state_as_update()` and the state-vector encoding return
   `std::vector<byte>`, which the bindings copy again into `nb::bytes`. Desired:
   `Doc::encode_state_as_update(Encoder&, const StateVector& = {})` (and
   `StateVector::encode` is already fine), so the buffer can be wrapped
   directly.

4. **Direct nested-map probe.** Getting a nested `MapRef` requires
   `contains(key)` followed by `map(key)`, which relies on `map()` returning a
   disconnected ref for non-container values. A public
   `MapRef::child(std::string_view) -> std::optional<MapRef>` (connected only
   when the key already holds a map) would make the intent explicit and remove
   the "probe by side effect" pattern.

5. **Deterministic client ordering in encoded state.** Encoded state vectors and
   delete sets order their client entries by hash, while Yrs orders them
   ascending. Contents are identical and both sides decode each other's bytes,
   but `get_state()`/`get_update()` are not byte-comparable with Yrs for
   multi-client documents. Sorting the entries when encoding would make them
   identical.

6. **Atomic container write.** There is no `MapRef::set(key, AnyMap)`, so
   replacing a key with a nested map is an `erase` plus a `map(key)` creation:
   two transactions, two updates, and a window in which a concurrent reader sees
   the key missing. A `set_map(key)` would make the replacement atomic.

7. **Deterministic merge of re-entrant writes.** A write made from an observer
   while `apply_update` is running is applied locally but can be missing from
   the document's own encoded update: after a full exchange, a fresh document
   fed every document's update resolves the key one way, while the document that
   made the write still reports the other way. Reproducer:
   `python/bench/torture_ft.py --threads 16 --ops 2000 --keys 2000`.

8. **Working `TextRef` positions.** `TextRef` exists, but positional editing is
   unimplemented in `src/text.cpp`: `forward()`/`advance()` ignore their
   arguments, so `insert(i, ...)` lands at index 0 or at the end and never in
   between, `erase(0, n)` removes the whole text and `erase(i > 0, n)` removes
   nothing. The Python package will ship `Text` (and `Array`, which does not
   exist yet beyond `Doc::sequence_*`) once positions behave.

9. **Int-preserving deltas.** Text deltas decode `retain`/`delete` counts as
   floats through `Any`; pycrdt reports them as ints. A delta that kept counts
   as integers would avoid a converter on our side.

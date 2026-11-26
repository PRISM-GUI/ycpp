# C++ API requests from the Python bindings

The bindings currently work around these limitations on the Python side. Each
item would remove a workaround; none of them is required for correctness.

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

5. **Working `TextRef` positions.** `TextRef` now exists, but positional
   editing is unimplemented in `src/text.cpp`: `forward()`/`advance()` ignore
   their arguments, so `insert(i, ...)` lands at index 0 or at the end and never
   in between, `erase(0, n)` removes the whole text and `erase(i > 0, n)`
   removes nothing. The Python package will ship `Text` (and `Array`, which
   does not exist yet beyond `Doc::sequence_*`) once positions behave.

6. **Int-preserving deltas.** Text deltas decode `retain`/`delete` counts as
   floats through `Any`; pycrdt reports them as ints. A delta that kept counts
   as integers would avoid a converter on our side.

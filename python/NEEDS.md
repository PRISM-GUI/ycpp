# C++ API requests from the Python bindings

The bindings currently work around these limitations on the Python side. Each
open item would remove a workaround; the last two are correctness issues.

## Open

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

5. **Atomic container write.** There is no `MapRef::set(key, AnyMap)`, so
   replacing a key with a nested map is an `erase` plus a `map(key)` creation:
   two transactions, two updates, and a window in which a concurrent reader sees
   the key missing. A `set_map(key)` would make the replacement atomic.

6. **Int-preserving deltas.** Text deltas decode `retain`/`delete` counts as
   floats through `Any`, so both directions need a converter (`delta_item` in,
   `int_or_float` out) to look like pycrdt. Keeping counts as integers in the
   delta would remove it.

7. **Embeds of shared types.** `insert_embed` stores the value as an `Any`
   (`ContentEmbed`), so a `Text` or `Map` cannot be embedded in a text as a
   live, shared type the way pycrdt does with `Y.XmlElement`-style embeds. Only
   plain values (strings, dicts, numbers) work.

8. **Verified no-ops write structs.** `format(start, stop, {"i": None})` on a
   range that has no `i` attribute still emits a struct with a null attribute,
   while Yjs writes nothing. Content and `diff()` agree, but the encoded update
   carries one extra struct (see `test_text_matches_pycrdt`, which compares only
   the leading state-vector byte because of it).

9. **Xml and subdocument bindings.** `python/ycpp/_xml.py`, `_doc.py`,
   `_map.py` and `_array.py` are written against a binding that does not exist
   yet; every call they make is one item of this list:
   `LowDoc.guid()/set_guid()`, `LowDoc.observe_subdocs()`, `Doc._wrapped()`
   needs a `LowDoc` that owns a `std::shared_ptr<Doc>`, `LowDoc.observe_xml()`,
   `LowDoc.get_or_insert_xml_fragment(name)`, `LowXmlFragment` and
   `LowXmlElement` (`kind()`, `get()`, `len()`, `parent()`, `get_string()`,
   `insert_element()`, `insert_str()`, `remove_range()`, `tag()`, `attribute()`,
   `insert_attribute()`, `remove_attribute()`, `attributes()`), and a subdoc
   lookup kind from `LowMap.lookup(key)`/`LowArray.lookup(index)` plus
   `LowMap.set_doc(key, low_doc)` and `LowArray.insert_doc(index, low_doc)`.
   The `Doc` values a subdoc lookup returns have to be the same wrapper the
   parent hands out, which is what `Doc._wrapped` is for.

## Investigated and closed

### Encoded client ordering: ycpp matches Yjs, Yrs does not

State vectors and delete sets are written in **descending** client-id order by
ycpp (`StateVector::encode` and `DeleteSet::encode` write their
ascending-sorted entries in reverse), which is exactly what Yjs does
(`writeStateVector`/`writeDeleteSet` sort `b[0] - a[0]`). Yrs writes them
ascending.

Evidence with node 22 + yjs, clients 1000/1001/1002 each setting one key:

```
state vector  03ea0701e90701e80701
```

and for a unicode insert, client 41:

```
01032900040101740368c3a98429010a6c6c6f2077c3b6726c64c42901290202cea900
```

ycpp reproduces both buffers byte for byte. Pinned in
`python/tests/test_text.py::test_state_vector_client_order_is_descending_like_yjs`.
So there is nothing to change here: the byte difference against pycrdt is a Yrs
deviation from the reference implementation.

### Re-entrant observer writes: no divergence

The earlier suspicion (a write made from an observer during `apply_update` could
be missing from the document's own encoded update) does not reproduce under
careful measurement. What looked like corruption was two effects:

- one round of lag: an observer write is a normal local change, so it reaches
  peers on the next exchange, not during the current `apply_update`;
- `MapEvent` action labels are local-state dependent, so two peers legitimately
  report `"add"` and `"update"` for the same key.

Evidence: 600 random seeds check `doc.to_py() == fresh Doc fed
doc.get_update()` (0 inconsistencies); merge order independence holds over all
24 permutations of 4 documents' updates (1 distinct result); hostile observers
that write scalars, write nested maps and delete during `apply_update` converge
in one exchange round (plain write-back observers in two), and stay stable
afterwards. `tests/test_observe_race.cpp` encodes these properties on the C++
side. `python/bench/observe_race.py --record/--replay/--shrink` reproduces and
shrinks any future occurrence; a replayed log reproduces the recorded contents
exactly, so the recorder is faithful.

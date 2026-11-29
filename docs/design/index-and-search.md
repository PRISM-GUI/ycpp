# Indexes and search

This page is for people who make ycpp faster, or who wonder why a lookup costs what it costs.

A CRDT document asks four kinds of question, all the time:

| Question | Example | Answered by |
|---|---|---|
| Which struct holds this ID? | the origin of an incoming item | `StructStore::locate`: hash table + binary search |
| What does this map key hold? | `map.get("title")` | `KeyIndex` over a `KeyPool`: hash tables |
| Which item is at this position? | `text.insert(5000, "x")` | search markers |
| Have I seen this ID during this scan? | the YATA conflict scan | `IdSet`: a hash set |

The hash tables live in `include/ycpp/index.hpp` and `src/index.cpp`.
Search markers live in `src/sequence.cpp`.
Each section below says what the structure costs and when it goes stale.

## The probe table under everything

`IndexTable` (`include/ycpp/index.hpp:29`) is one small open-addressing hash table, reused for
keys, client ids and IDs.

- It stores 32-bit indices into a vector the caller owns. A slot holds `index + 1`; 0 means empty.
- Collisions go to the next slot (linear probing).
- It grows to keep the load at three quarters or less.
- Entries are never removed. A document never forgets a key or a client, so it does not need to.
- The caller passes a `matches(index)` function, so the table does not know what an entry is.

Hashing: strings use FNV-1a eight bytes at a time, then a final mix (`hash_text`,
`src/index.cpp:15`).
The mix matters: keys in a document often share long prefixes ("peer12_key0007"), and plain FNV
would leave their low bits too alike for a power-of-two table.
IDs use a multiply and the same mix (`hash_id`).

A table entry also stores a 32-bit tag of the hash (`hash_tag`).
A probe compares the tag first, so most wrong candidates cost two instructions, not a string compare.

## Finding a struct by ID

Every remote item names its neighbours by ID: its origin, its right origin, its parent.
Every delete names IDs too.
So "which struct holds (client, clock)?" is the hottest lookup in the library.

![locate: hint, then client table, then binary search](../diagrams/index-id-lookup.svg)

`StructStore::locate` (`src/store.cpp:178`) answers in up to three steps:

1. **The hint.** The store remembers the last struct it found.
   If the new ID is in that struct or the next one, the answer is immediate.
   Most lookups come from a walk, so they hit this.
2. **Client to block.** `find(client)` first checks the last block (a document usually writes as one
   client), then probes `client_table_`.
3. **Clock to struct.** A binary search over the block's start clocks finds the struct whose range
   holds the clock.

The answer is a `Slot`: an index in the struct arena.
Slots never move when the store grows, so an `Item*` and a slot stay valid across inserts.

The block list itself stays in arrival order, not sorted by client.
A hostile update can name clients in descending order.
Sorted insertion would then shift the whole vector for every block, which is quadratic.
Encoding sorts the blocks it writes on its own.

**Cost:** O(1) on a hint hit, O(log n) otherwise, where n is the number of structs of that client.

**Invalidation:** the hint is checked before use, so it can never be wrong, only useless.
The client table only grows.

## Finding a map key

A map type in Yjs holds `parent._map`: key to the last item written for it.
ycpp splits this in two:

- **`KeyPool`** (`include/ycpp/index.hpp:92`) holds one copy of every key string in the document.
  The characters live in a monotonic arena, so they never move.
  An item holds a `string_view` into the pool instead of its own `std::string`.
  That saves about 40 bytes per item, and a lot of allocations.
- **`KeyIndex`** (`include/ycpp/index.hpp:138`) is one container's map.
  Its entries are dense: key slot in the pool, tag, and the ID of the current item.
  A probe table over them makes `get` and `set` one hash and one probe.

The dense entries matter too.
Walking a map (JSON output, observers, garbage collection) is a plain loop over a vector.

**Cost:** one hash and one probe per lookup.
`KeyIndex::entry` hashes the key once and compares slots, so it never asks the pool to hash again
(`src/index.cpp:69`).

**Invalidation:** none. A key's entry is updated in place when a new item wins the key.
When a `Doc` is moved, its containers move with it, and `KeyIndex::rebind` points them at the new
pool.

## Finding a position: search markers

A text or array is a doubly linked list of items.
There is no random access: to reach index 5000, you walk from the head and add up item lengths.
On a long text edited in many places, that is thousands of hops per edit.

Yjs fixes this with search markers, and ycpp does the same (`ArraySearchMarker` in Yjs,
`SequenceMarker` in `include/ycpp/doc.hpp:367`).
A marker remembers "item X starts at index N".
A lookup starts from the nearest marker instead of the head.

![Looking up index 730 with and without a marker](../diagrams/index-marker-lookup.svg)

### The lookup

`Doc::find_marker` (`src/sequence.cpp:160`):

1. Pick the marker whose index is nearest to the wanted index.
2. Re-find its item. The marker stores the item's ID and the slot it was last seen at.
   If the slot still holds that ID, that is one load.
   Otherwise `locate` finds it again.
3. If a merge joined the item to its left neighbour, the ID now points inside a struct.
   Correct the index by that shift.
4. Walk right (or left) from there, adding visible lengths, until the wanted index is inside an item.
5. Update the marker: move it to where the walk ended, or create a new marker there.

A list keeps at most 80 markers (`max_search_markers`, `src/sequence.cpp:26`, Yjs's
`maxSearchMarker`).
When all 80 are used, the oldest one is overwritten.
"Oldest" is tracked by a document-wide counter, like Yjs's `globalSearchMarkerTimestamp`.

As in Yjs, the nearest marker is moved only when the walk ended close to where it was
(within 1/80th of the list).
Otherwise a new marker is made.
So markers spread over the places the user actually edits.

One difference: after the walk, Yjs also walks left over split halves of the same client.
ycpp skips that walk.
In a locally typed text every item is such a half, so the walk would drag every marker back to the
head of the run.
ycpp re-locates a marker by ID with its shift instead, so it needs no such normalisation
(see the comment at `src/sequence.cpp:223`).

### Keeping markers right

A marker stores an index, so every local insert or delete before it makes it wrong.
`Doc::update_marker_changes` (`src/sequence.cpp:242`) runs after each local change:

1. A marker at or after the change position moves by the inserted or deleted length.
2. A delete never moves a marker before the delete position.
3. On an insert, a marker resting on a deleted item first steps left to a visible item.
   If it cannot, it is dropped. It is also dropped if it lands on an item another marker already holds.

![An insert shifting the markers after it](../diagrams/index-marker-update.svg)

### When markers are thrown away

Markers are a cache.
Throwing them away is always safe; the next lookup just walks from the head and makes new ones.

All markers of a list are cleared when:

- a **remote** item is integrated into the list, or a remote change deletes from it
  (`src/integrate.cpp:498` and `:738`). A remote insert can land anywhere, and tracking it is not worth it.
  This is Yjs's `AbstractType._callObserver` behaviour.
- an undo or redo changed the document: then every list's markers go (`src/undo_manager.cpp:431`).

### Costs

- A lookup: at most 80 compares to pick a marker, one load or one `locate` to re-find it, then a walk
  to the target. The walk is short when edits are local, which is the common case.
- An update after each local change: one pass over the markers of that list.
- Memory: at most 80 markers per list, each a few dozen bytes.
- With formatting, a text lookup from a marker also walks left to the head to collect the attributes
  in force. See [text costs](text.md#costs-worth-knowing).

## The YATA scan: `IdSet`

When a remote item lands between concurrent items, the YATA algorithm scans them.
It needs two sets: the items before the origin, and the items in conflict
(see [integration](integration.md)).
In Yjs these are JavaScript `Set`s.

ycpp uses `IdSet` (`include/ycpp/index.hpp:169`): a vector of IDs plus a probe table.
A document can hold thousands of concurrent items at one position, so membership must be a probe,
not a walk.
The sets are local to one `Doc::integrate` call (`src/integrate.cpp:521`).

`IdSet::clear` keeps the table's size and zeroes it (`src/index.cpp:159`).
So a clear costs the largest size the set ever reached in that scan, not its current size.

## Benchmarks

The benchmarks measure ycpp against Yrs (the Rust port) on the same machine, and Yjs in Node.
They live in `benchmarks/` and build with `-Dbenchmarks=true`.

### Workloads

The text workloads follow the crdt-benchmarks suite, B1 and B2 (`benchmarks/text_bench.cpp:250`):

| Name | What it does |
|---|---|
| B1.1 | 10k characters appended one by one |
| B1.2 | 10k characters inserted at random positions |
| B1.3 | one 10k-character string inserted at once |
| B1.4 | random deletes until the text is empty |
| B2 | two clients, 5k random inserts each, synced both ways |
| T1 | 10k accented and CJK words appended one by one |
| T2 | 10k emoji appended one by one (surrogate pairs) |
| T3 | one 1 MB mixed paste |
| T4 | applying the update of a 1 MB paste |
| T5 | 10k CJK characters inserted at random positions |

The T workloads are ycpp's own. They exist because UTF-16 counting over UTF-8 storage is where ycpp
does work Yrs does not.

The map workloads (`benchmarks/map_bench.cpp:143`):

| Name | What it does |
|---|---|
| M1 | 10k distinct keys, one transaction each |
| M2 | 10k overwrites of one key, GC on |
| M3 | 100 clients x 100 sets, 100 updates merged |
| M4 | 10k single-set updates applied one by one |
| M5 | encode the M1 state, apply it to a fresh document |
| M6 | state vector and diff from a peer, applied (sync step 2) |

The design spec aims at crdt-benchmarks B1 to B4.
Only B1 and B2 are implemented so far.

### How they measure

- The edits of each workload are drawn before the clock starts, from a fixed xorshift seed.
  Every engine runs exactly the same edits.
- Each workload runs 5 times (overridable); the table shows the median.
- The clock covers the workload only. Encoding and reading the final text happen after it stops.
- On Linux, heap use is measured by wrapping `malloc`, `free` and friends with `-Wl,--wrap`, plus the
  global `operator new`/`delete` (`benchmarks/heap_tracker.cpp`).
  This sees Rust's allocations too, so both engines are measured the same way.
- With Yrs built in, each run ends with a cross-check: same final text or JSON, same bytes.

### Running them

```sh
meson setup build-bench --buildtype=release -Dbenchmarks=true
ninja -C build-bench
build-bench/benchmarks/text_bench          # all text workloads
build-bench/benchmarks/text_bench B1.2 1   # one workload, one repeat (for a profiler)
build-bench/benchmarks/map_bench
```

To add Yrs, configure with `-Dbench_yrs=enabled`.
That builds the `yffi` subproject and needs cargo.
`BENCH_NO_YRS=1` then measures ycpp alone.

To add Yjs, install the differential test dependencies once (`npm install` in
`tests/differential`), then run `node benchmarks/yjs_text.mjs`.
It replays the same edit sequences and prints rows in the same table format.
`benchmarks/yjs_m1.mjs` rebuilds M1 for a byte-level comparison: run
`BENCH_DUMP_HEX=1 build-bench/benchmarks/map_bench M1 1` and compare the hex.

The repository does not keep a table of results.
Numbers depend on the machine; run the benchmarks before and after a change and compare.

### The UTF-8 check

`benchmarks/utf8_check.cpp` is not a benchmark.
It compares the SIMD UTF-8 kernels with a plain copy of the WHATWG decoder.
It builds with `-Dutf8_check=true` (or with the benchmarks) and runs as the `utf8_check` test.
See [testing](testing.md#ci).

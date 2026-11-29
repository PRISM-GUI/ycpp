# Architecture

This page is for people who change ycpp. It says what shaped the library, where each piece
lives, and how an update and a local edit travel through the code.

The other design pages go deeper into one part each:

- [Data model](data-model.md): IDs, items, the struct store.
- [Integration](integration.md): how a new item finds its place (YATA).
- [Deletes and GC](deletes-and-gc.md): delete sets, tombstones, garbage collection, cleanup.
- [Encoding](encoding.md), [Text](text.md), [Index and search](index-and-search.md),
  [Testing](testing.md).

## What shaped it

ycpp replaces Yrs (the Rust port of Yjs) in PRISM. The original specs are in
[`docs/superpowers/specs/`](https://github.com/PRISM-GUI/ycpp/tree/main/docs/superpowers/specs). Their goals explain most of the code.

**Same result as Yjs, byte for byte.** A peer may be JS Yjs, Yrs, pycrdt or a y-websocket server.
ycpp must merge the same updates into the same document, and encode it to the same bytes. The
spec counts any difference as a failure, however rare. So the reference is Yjs 13, and the code
follows it function by function. Most source files start with a comment naming the Yjs file they
port. For example, `src/integrate.cpp` starts with `yjs/src/structs/Item.js`. Many comments name
the Yjs function a block mirrors.

**Yjs's algorithms, a faster memory layout.** The spec weighed three options: port Yjs, port Yrs,
or design something new. It chose Yjs's algorithms, because they can be checked line by line
against the reference. The memory layout copies Yrs instead:

- Items live in an arena and point at each other by 32-bit slot, not by pointer.
- Each client's structs sit in a sorted array.
- Adjacent items merge after each transaction.

**Embedded.** ycpp must run on a Cortex-M7 and on an ESP32. That brings rules:

- No exceptions cross the API: errors are `std::expected<T, Error>`.
- No RTTI, no threads inside the library, no iostreams.
- Every container takes a `std::pmr::memory_resource`. A board can pass a pool.
- Running out of memory aborts. There is no rollback path.
- Untrusted input must never crash. Update decoding is fuzzed.
- A map-only build stays under 100 KB of code. Array, Text, Xml, subdocuments, undo and v2 sit
  behind Meson feature options (`meson.options`). They reach the code as `YCPP_FEATURE_*` macros
  in the generated `config.hpp`.

**A build without a type still relays it.** If Text is compiled out, text items are still stored,
merged and passed on unchanged. The build is still a correct peer.

**Single-threaded.** A `Doc` is used from one thread. The caller picks which one.

## Module map

![The layers of ycpp, from encoding at the bottom to protocols on top](../diagrams/architecture-layers.svg)

Headers are in `include/ycpp/`, sources in `src/`. From the bottom up:

### Encoding

| File | What it does |
| --- | --- |
| `encoding.hpp`, `src/encoding.cpp` | lib0's `Encoder` and `Decoder`: varints, strings, byte buffers. Also the run-length encoders of the v2 format. |
| `any.hpp`, `src/any.cpp` | lib0's `Any` value (null, bool, number, string, binary, array, map), and its wire form. |
| `json.hpp`, `src/json_parse.cpp` | `JSON.parse`, for the content kinds Yjs writes as JSON text. |
| `utf8.hpp`, `src/utf8.cpp` | UTF-8 validation and UTF-16 counting. Yjs counts text positions in UTF-16 units. |
| `update.hpp`, `update_codec.hpp`, `src/update.cpp`, `src/update_v2.cpp`, `src/update_shared.hpp` | Structs to bytes and back, in the v1 and v2 formats. Also merging updates without a document. |

See [Encoding](encoding.md) for the byte layout.

### Store and items

| File | What it does |
| --- | --- |
| `id.hpp` | `ID {client, clock}`, and `Slot`, a struct's index in the arena. |
| `item.hpp` | `Item`, `Gc` and `Skip`, and `Struct`, the variant of the three. |
| `content.hpp`, `src/content.cpp` | The nine content kinds an item can carry. |
| `store.hpp`, `src/store.cpp` | `StructStore`: the arena, and one clock-ordered list of slots per client. |
| `delete_set.hpp`, `src/delete_set.cpp` | `DeleteSet`: deleted clock ranges per client. |
| `state_vector.hpp`, `src/state_vector.cpp` | `StateVector`: the next clock this document expects from each client. |
| `index.hpp`, `src/index.cpp` | Small hash tables: `KeyPool` (each key string stored once), `KeyIndex` (a map's key to its current item), `IdSet` (sets used by the conflict scan). |

See [Data model](data-model.md).

### Integration

`src/integrate.cpp` is the CRDT itself. Its functions are members of `Doc`:

- `Doc::integrate` (line 440) places a new item in its list. This is YATA.
- `Doc::split_at` (line 342) cuts an item in two at a clock.
- `Doc::delete_range` (line 753) marks a clock range deleted.
- `Doc::collect_garbage` (line 826) throws deleted content away.
- `Doc::merge_structs` (line 1027) fuses neighbours after a transaction.

See [Integration](integration.md) and [Deletes and GC](deletes-and-gc.md).

### Document

`doc.hpp` and `src/doc.cpp` hold the `Doc` class. It owns:

- the struct store;
- one `Container` per shared type. A container stands in for Yjs's `AbstractType`. It holds the
  first item of the list, the key index of a map, the visible length, and the search markers.
- the parked structs and delete ranges that wait for missing clocks;
- the open transactions, and the observers.

`src/sequence.cpp` is the list core shared by Array, Text and Xml: insert at an index, delete a
range, read by index. It keeps search markers so typing does not walk the list from the start each
time. See [Index and search](index-and-search.md).

`src/text_cleanup.cpp` removes redundant formatting after a remote change. It is built even
without the Text API, because a relay must re-encode the same bytes as Yjs.

### Shared types

`MapRef`, `ArrayRef`, `TextRef`, and the `Xml*Ref` handles. Each is a cheap handle: a pointer to
the document's lifetime block, plus the parent ID or root name of its container. Every write goes
through a `Doc` method. Sources: `src/map.cpp`, `src/array.cpp`, `src/text.cpp`, `src/xml.cpp`,
`src/subdoc.cpp`.

### Protocols and tools

These are built on top of a `Doc`, using its public API and a few friend hooks.

| File | What it does |
| --- | --- |
| `sync.hpp`, `src/sync.cpp` | y-protocols sync messages (step 1, step 2, update), as plain functions over bytes. |
| `awareness.hpp`, `src/awareness.cpp` | y-protocols awareness (presence). |
| `undo_manager.hpp`, `src/undo_manager.cpp` | Yjs's `UndoManager`. |
| `snapshot.hpp`, `src/snapshot.cpp` | Snapshots, and rebuilding a document as it was at one. |
| `relative_position.hpp`, `src/relative_position.cpp` | Sticky indexes that survive concurrent edits. |

## How `apply_update` flows

![The steps of apply_update, from decoding to the on_update event](../diagrams/architecture-apply-update.svg)

`Doc::apply_update` (`src/doc.cpp`) calls `apply_streamed<UpdateDecoderV1>`. The v2 entry point
calls the same template with the v2 decoder. Here is what happens, in order:

1. **Open a remote transaction.** `begin_local(false)` pushes a `TransactionState`. It records the
   state vector before the update, so cleanup can tell what changed. `applying_remote_` is set, so
   integration clears the search markers of every list it touches.
2. **Decode.** `stream_update_codec` (`src/update_shared.hpp`) reads the bytes twice. The first
   pass only checks them. A corrupt update fails here, and nothing has been applied. The second
   pass hands each struct to a callback, as soon as it is read. A full document never sits in a
   second store.
3. **Take each struct.** `Doc::take_struct` sorts each struct into one of three cases:
   - *known*: the store already has these clocks. It is dropped.
   - *integrated*: it is the next clock of its client, and its origins are here. It goes to
     `Doc::integrate`. If it starts inside clocks we already have, only its new tail is kept.
   - *pending*: its own client has a gap before it, or an origin or parent is missing. It is
     parked.
4. **Apply the delete set.** The update's delete ranges come after its structs. A range over
   clocks we have goes to `Doc::delete_range`. A range past our state for that client waits in
   `pending_deletes_`. The ranges are replayed in the order the clients appear on the wire, as
   Yjs does: the text cleanup depends on that order.
5. **Park and retry.** Parked structs join `pending_structs_`, merged with what was already
   parked. Then `Doc::apply_pending` retries them, but only if a clock one of them waits for has
   arrived. See [Integration](integration.md#missing-dependencies-pending-structs).
6. **Nothing changed?** Then `cancel_local()` drops the transaction. No event fires.
7. **Clean up.** `finish_local()` runs the cleanup of every queued transaction, oldest first.

The cleanup is split in two functions:

- `Doc::run_cleanup` calls the observers: map, text, array, xml, deep, subdocs. They see the
  document before anything is thrown away. Then, after a remote change to formatted text, it runs
  the formatting cleanup.
- `Doc::finish_cleanup` does the rest:
  1. The undo managers mark the items they still need as kept.
  2. Deleted content is garbage-collected, if `gc` is on.
  3. Adjacent structs are merged.
  4. The transaction's update is encoded, if anyone listens to `on_update`. Encoding after the
     cleanup gives Yjs's bytes: deleted content leaves collected, merged items leave as one struct.
  5. `on_update` handlers get those bytes.

An observer may write to the document. Its write opens a new transaction. That transaction waits
in the queue and is cleaned up after the current one, as Yjs's cleanup queue does.

## How a local edit flows

![A map.set call, through local_set and integrate, to on_update](../diagrams/architecture-local-edit.svg)

Take `map.set("k", 1)`:

1. `MapRef::set` (`src/map.cpp`) checks that the key is valid UTF-8 and that the value can be
   written. A bad key or value returns an error and touches nothing.
2. `Doc::local_set` (`src/doc.cpp`) checks there is room left in our client's clock space. Then
   `begin_local()` opens a transaction, or joins the one already open.
3. It builds an `Item`:
   - its id is our client and our next clock;
   - its origin is the last clock of the item the key held until now;
   - its parent is the map, and its `parent_sub` is the key;
   - its content holds the value.
4. `Doc::integrate` links the item at the end of the key's chain, and deletes the old value. See
   [Data model](data-model.md#a-map-key-is-a-chain).
5. `finish_local()` closes the transaction. If this was the outermost write, cleanup runs. Inside a
   `Doc::transact()` guard, cleanup waits until the guard commits.
6. Cleanup fires observers, collects garbage and merges, then encodes the update. Then `on_update`
   handlers receive the bytes. The application sends them to its peers.

Lists take the same road. `Doc::sequence_insert` (`src/sequence.cpp`) finds the item before the
index, splitting one if the index falls inside it. Then `Doc::insert_after` builds one item per run
of values. Each item's origin is its left neighbour's last clock. Its right origin is the item that
was on the right.

A local item and a remote item go through the same `Doc::integrate`. A local item already sits
where its origins say, so the conflict scan does not run.

## Where Yjs's concepts live

| Yjs | ycpp |
| --- | --- |
| `Doc` | `Doc` (`doc.hpp`) |
| `AbstractType` (`_start`, `_map`, `_length`, `_searchMarker`) | `Doc::Container` |
| `Item`, `GC`, `Skip` | `Item`, `Gc`, `Skip` (`item.hpp`) |
| `StructStore` | `StructStore` (`store.hpp`) |
| `Transaction` | `Doc::TransactionState`, opened by `begin_local` |
| `transact(fn)` | `Doc::transact()`, an RAII guard |
| `store.pendingStructs`, `pendingDs` | `Doc::pending_structs_`, `Doc::pending_deletes_` |
| `item.redone` | `Doc::redone_`, a table beside the store |
| `doc.on('update')` | `Doc::on_update` |

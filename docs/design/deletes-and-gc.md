# Deletes and garbage collection

This page covers what happens to content after it is deleted. It explains delete sets,
tombstones, garbage collection, and the cleanup that runs at the end of every transaction.

Read [Data model](data-model.md) first: this page uses items, clocks and the struct store.

## A delete does not remove anything

Deleting an item only sets its `deleted` flag. The item stays in its list, as a tombstone.

It has to stay. Other items may name it as their origin or right origin. A peer that has not seen
the delete yet may still insert next to it. Integration on every peer needs the tombstone to find
those items' places (see [Integration](integration.md)). So the item keeps its ID, its links and
its origins forever.

What *can* go is its content. Once nobody can read it, the text or values inside a tombstone are
dead weight. Garbage collection throws them away, keeping only the length.

Deletes also take no clocks. A delete is not an item. It is a claim: "these clocks of that client
are deleted". Such claims travel as a delete set.

## Delete sets

![A delete set: deleted clocks as ranges per client, and its v1 bytes](../diagrams/deletes-and-gc-ranges.svg)

A `DeleteSet` (`include/ycpp/delete_set.hpp`, `src/delete_set.cpp`) maps each client to the clock
ranges of its content that are deleted:

```cpp
struct DeleteRange {
  std::uint32_t clock = 0;  // first deleted clock
  std::uint32_t len = 0;    // how many clocks
};
```

The ranges of a client are kept **sorted and merged**. Two ranges that touch or overlap become one.
`DeleteSet::add` keeps that true after every call: a binary search, then one merge in place.

Here it is in use:

```cpp
#include <cassert>
#include "ycpp/delete_set.hpp"
#include "ycpp/encoding.hpp"

ycpp::DeleteSet set;
set.add(1, 2, 3);  // client 1, clocks 2 to 4
set.add(1, 8, 2);  // client 1, clocks 8 and 9
set.add(2, 0, 2);  // client 2, clocks 0 and 1
assert(set.ranges(1).size() == 2);

set.add(1, 5, 3);  // clocks 5 to 7 touch both ranges: all three merge
assert(set.ranges(1).size() == 1);
assert(set.ranges(1)[0] == (ycpp::DeleteRange{2, 8}));
assert(set.contains(ycpp::ID{1, 9}));
assert(!set.contains(ycpp::ID{1, 10}));

ycpp::Encoder encoder;
set.encode(encoder);  // the v1 wire form: Yjs's writeDeleteSet
```

### The bulk path

Adding ranges one by one costs a shift per range. Loading many ranges that way is quadratic. So
decoding uses a second path:

1. `append_client(client)` returns a client's range list, and ranges are pushed onto it as read.
   A client may appear several times.
2. `canonicalize()` runs once at the end. It sorts clients, joins repeated ones, then sorts and
   merges each client's ranges in one pass.

`Doc::deletes()` builds the document's own delete set the same way.

### Client order

`clients()` hands out clients sorted by id. `client_order()` keeps a second list: clients in the
order they were first added. Yjs keeps its delete set in a JS `Map`, which iterates in insertion
order. The rich-text cleanup is sensitive to that order. So when ycpp applies an update's delete
set, it walks `client_order()`, the order of the wire.

### On the wire

In the v1 format (`DeleteSet::encode` and `decode`):

1. the number of clients;
2. for each client, highest id first: the client id, the number of ranges, then each range as
   clock and length.

Every number is a varint. `decode` refuses a range whose end passes the 32-bit clock space. The
v2 format writes clocks as differences: see [Encoding](encoding.md).

### Where delete sets appear

| Delete set | What it holds |
| --- | --- |
| An update's | The ranges a peer deleted. It follows the update's structs. |
| `TransactionState::deletes` | What the current transaction deleted. It goes into the transaction's update, and drives garbage collection and merging in cleanup. |
| `Doc::deletes()` | Every deleted clock in the store, `Gc` included. Derived from the store and cached until a delete or a GC invalidates it. Used by `encode_state_as_update` and `snapshot()`. |
| `Doc::pending_deletes_` | Ranges past our state for their client, waiting for the structs they name. |

## Applying a delete

`Doc::delete_range(id, len)` (`src/integrate.cpp:753`) deletes `len` clocks of `id.client`,
starting at `id.clock`. Local erases and remote delete sets both end up here. It walks the
range struct by struct (`Doc::delete_span`):

1. A struct that is already deleted, or a `Gc`, is stepped over.
2. A live item that starts before the range is split at the range's start. One that ends after
   the range is split at its end. Only live items are split.
3. The item's `deleted` flag is set.
4. The range is recorded in the transaction's delete set. The item's ID goes into
   `TransactionState::deleted` too, which keeps the order of deletes for the text cleanup.
5. A countable list item takes its length off its container's length.
6. A map value takes one off the container's live key count.
7. The change is noted for observers. A remote delete also clears the list's search markers.
8. If the item holds a type, its children are queued for deletion too.

Step 8 uses a worklist, not recursion. A document can nest deeper than the stack.

An incoming update's delete set is applied after its structs (see
[Architecture](architecture.md#how-apply_update-flows)). A range over clocks we do not have yet is
cut at our state: the known part is deleted now, the rest waits in `pending_deletes_`.

## Garbage collection

![An item goes from alive to tombstone, then loses its content](../diagrams/deletes-and-gc-lifecycle.svg)

Garbage collection runs at the end of a transaction, in cleanup. It looks only at what that
transaction deleted (`Doc::collect_garbage`, `src/integrate.cpp:826`, over
`TransactionState::deletes`). For each deleted struct in those ranges, `Doc::gc_item`:

1. skips it unless it is a deleted item;
2. skips it if `keep` is set, because an undo manager may restore it;
3. if it holds a nested type, collects the whole subtree (`Doc::gc_children`);
4. replaces its content with `ContentDeleted{len}`.

The item itself stays. Its ID, origins, parent and links are still needed by integration. Only
the payload is gone.

The children of a collected type go further. Nobody can reach them any more: their list hung off
a type that is now just a length. So `gc_children` replaces each of them with a `Gc` struct: an ID
and a length, no links. It also clears the containers of the collected types. Kept children are
skipped, so whatever an undo manager may restore keeps its ancestors' data. The walk is a
worklist, like deletes.

After a GC, an incoming item may be anchored in content that is gone. Integration turns it into
a `Gc` at once (see [Integration](integration.md#how-docintegrate-works), step 2). Yjs does the
same.

The delete set does not change. A `Gc` struct counts as deleted, so `Doc::deletes()` still covers
the same clocks.

### Turning GC off

`Doc(client_id, /*gc=*/false)` keeps all deleted content. You need this for snapshots:

- `create_doc_from_snapshot` rebuilds a document as it was at a snapshot. It needs the content
  deleted since. It refuses a source document with gc on and returns `Error::unsupported`.
- `Doc::snapshot()` itself works either way. It is just the delete set and state vector.

Undo does not need gc off. The undo manager marks the items it may restore with `keep`, before
GC runs.

## Cleanup after a transaction

Every transaction ends with a cleanup (`Doc::run_cleanup` then `Doc::finish_cleanup`,
`src/doc.cpp`). It runs in Yjs's order:

1. **Observers** see the transaction. Content is still in place.
2. **Formatting cleanup**, after a remote change to text that has formatting.
3. **Undo managers** mark what they still need as `keep`.
4. **Garbage collection**, if gc is on.
5. **Merge** adjacent structs.
6. **The update** for `on_update` is encoded, if anyone listens, and handed to the handlers.

Steps 1 and 2 are in `run_cleanup`, steps 3 to 6 in `finish_cleanup`.

The update is encoded last, as Yjs does it, so the bytes match Yjs's. This order matters:
1. Text inserted and deleted in one transaction is collected in step 4.
2. So the update carries only its length, never the deleted characters.
3. Three letters typed in one transaction are merged in step 5, and go out as one struct.

`tests/test_update_after_cleanup.cpp` checks these bytes against real Yjs.

### Merging

Splits leave runs cut into pieces. Many small transactions leave a run of one-character items.
Merging fuses neighbours that could have been one item, as Yjs's `tryToMergeWithLefts` does.

![Cleanup merges neighbours that could have been one item](../diagrams/deletes-and-gc-cleanup-merge.svg)

Two neighbours in a client's list merge when `Doc::mergeable` (`src/integrate.cpp:923`) says so.
That is Yjs's `Item.mergeWith`:

- same client, and the right one starts where the left one ends;
- the left one's `right` link is the right one: they are neighbours in their list too;
- the right one's origin is the left one's last clock;
- same right origin;
- both deleted, or both alive;
- neither has a redo link from an undo manager;
- same content kind, and a kind that merges: string, any, json or deleted.

Two `Gc`s always merge. So do two `Skip`s.

`Doc::merge_into` appends the right content to the left, takes over the right item's `right` link,
and moves a map key that pointed at the right item. The `keep` flag sticks: a kept item stays kept.

### Which structs are tried

Trying every struct after every transaction would be slow. `Doc::merge_structs` tries three
places, in Yjs's order:

1. **The deleted ranges** (`merge_delete_ranges`). For each range, from the last struct it
   touches, backwards. Yjs's `tryMergeDeleteSet`.
2. **The clients whose state moved** (`merge_state_ranges`). From the end of each list back to the
   first struct the transaction added.
3. **The structs the transaction split** (`merge_touched`), recorded by `split_at`. A split adds
   no clock, so step 2 would miss it.

A run of N mergeable structs merges into its leftmost one. `Doc::merge_with_lefts` first finds
the whole run, then reserves room for all of it once, then merges. Merging one at a time would
reallocate the buffer at every step.

### What happens to merged slots

The right-hand struct's slot is freed:

- An item's slot goes back to the free list and is reused. `merge_into` already re-pointed the
  neighbours that named it.
- A `Gc`'s slot is left empty and not reused. A `Gc` has no links, but a hostile update could
  still point an item at it, and that item must not find a stranger there.

A transaction that changed nothing still merges what it split. `cancel_local` calls
`merge_structs` when its transaction touched any struct. A read can split items, for example to
take a snapshot, and the halves must not stay apart.

## Code map

| Function | File | Yjs |
| --- | --- | --- |
| `DeleteSet` | `src/delete_set.cpp` | `DeleteSet.js` |
| `Doc::deletes`, `write_delete_set` | `src/doc.cpp` | `createDeleteSetFromStructStore` |
| `Doc::delete_range`, `delete_span` | `src/integrate.cpp` | `Item.delete`, `readAndApplyDeleteSet` |
| `Doc::collect_garbage`, `gc_item`, `gc_children` | `src/integrate.cpp` | `tryGcDeleteSet`, `Item.gc`, `ContentType.gc` |
| `Doc::merge_structs` and helpers | `src/integrate.cpp` | `tryMergeDeleteSet`, `tryToMergeWithLefts` |
| `Doc::run_cleanup`, `finish_cleanup` | `src/doc.cpp` | `cleanupTransactions` |

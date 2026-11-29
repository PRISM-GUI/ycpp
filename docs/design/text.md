# Text internals

This page is for people who change the text type.
It explains how characters are stored, how a position becomes a byte offset, how formatting is
stored and cleaned up, how deltas are built, and how a text is read at a snapshot.

The text type is `TextRef` (`include/ycpp/text.hpp`).
It is Yjs's `Y.Text`: the method names map one to one (`insert`, `insert_embed`, `format`,
`erase` for `delete`, `apply_delta`, `to_delta`).
The code is in three files:

| File | What it holds |
|---|---|
| `src/text.cpp` | editing, reading, deltas, the snapshot walk |
| `src/text_cleanup.cpp` | the formatting cleanup after a transaction |
| `src/utf8.cpp`, `include/ycpp/utf8.hpp` | UTF-8 validation and UTF-16 counting |

A text is a list of items, the same list core arrays use (`src/sequence.cpp`).
See [data model](data-model.md) for items and [integration](integration.md) for how a new item finds
its place.
This page only covers what is special about text.

## UTF-8 storage, UTF-16 positions

Yjs runs in JavaScript.
JavaScript strings are UTF-16, so every Yjs position and length counts UTF-16 code units.
An emoji outside the Basic Multilingual Plane is two units (a surrogate pair).

ycpp must count the same way.
If it counted bytes or code points, a position sent by a Yjs peer would land somewhere else.

But storing UTF-16 in C++ would double the memory for ASCII text and force a conversion at every API
call.
So ycpp stores UTF-8 and counts UTF-16:

- A string item is a `ContentString`: the UTF-8 text plus its UTF-16 length
  (`include/ycpp/content.hpp:55`).
- The item's clock length is that UTF-16 length. So clock offsets inside a string item are
  UTF-16 offsets, as in Yjs.
- Every public position and length (`insert`, `erase`, `length()`) is in UTF-16 units.

![A string stored as UTF-8 and addressed in UTF-16, and what splitting an emoji does](../diagrams/text-utf16-bytes.svg)

### Counting units: `utf8::utf16_length`

`utf16_length` (`src/utf8.cpp:232`) validates a UTF-8 string and counts its UTF-16 units in one
pass.
It returns nothing for ill-formed bytes.
Validation follows the WHATWG decoder (what `TextDecoder` does), so ycpp refuses exactly what a
browser would replace.

Every path that brings text in counts it once:

- `TextRef::insert` counts the caller's string (and refuses invalid UTF-8 with `Error::malformed`).
- The update reader counts while it validates (see [encoding](encoding.md#strings)).

With `-Dsimd=sse4.2`, `avx2` or `native`, the bulk of the string is checked and counted with
xsimd, 16 or 32 bytes at a time (`vector_prefix`, `src/utf8.cpp:127`).
The vector loop stops a little early and the scalar code finishes the tail.
So the exact result never depends on where a multi-byte sequence crosses a block edge.
`benchmarks/utf8_check.cpp` compares the vector path with a plain copy of the WHATWG decoder.

### From a position to a byte offset

When an edit lands inside a string item, the item is split in two.
The split point is a clock offset, so a UTF-16 offset.
It must become a byte offset to cut the UTF-8 text.

That is `utf16_cut` (`src/integrate.cpp:62`):

1. Binary search on bytes: count the units in the left half of the window with `utf16_length`.
   If the target is past them, move right; otherwise move left.
   Each step halves the window, so the whole search reads each byte about twice.
2. When the window is 16 bytes or less, walk code points one by one (`scalar_cut`).

The result is the byte offset before the cut, the byte offset after it, and whether the cut falls
inside a surrogate pair.

### Splitting an emoji

A UTF-16 offset can fall between the two halves of a surrogate pair.
In JavaScript that is a real split: each half becomes a lone surrogate.
Yjs's `ContentString.splice` then replaces each lone half with U+FFFD.

UTF-8 cannot hold a lone surrogate at all.
So ycpp writes U+FFFD on both sides directly (`content_prefix` and `content_suffix`,
`src/integrate.cpp:162` and `:185`).
U+FFFD is one UTF-16 unit, like the half it replaces.
So both halves keep the length Yjs gives them, and the clocks stay in step.

The encoder does the same when it writes a struct from an offset (`utf16_tail`, used by
`ContentWriter` in `src/update_shared.hpp`).

## Formatting: format items

Rich text formatting is not stored on characters.
It is stored as items in the list, with `ContentFormat` content: a key and a value
(`include/ycpp/content.hpp:64`).

- A format item with a value starts that attribute.
- A format item with a `null` value ends it.
- A format item has clock length 1 but is not countable, so it takes no room in the text.

![The items of "abcdef" with "bc" in bold](../diagrams/text-format-items.svg)

Reading the text is a walk from left to right.
The walk keeps the attributes in force: a format item sets or erases its key.
Every visible string or embed carries the attributes in force at that point.

Why items, and not attributes on characters?
Because formatting must merge like everything else.
Two peers that bold overlapping ranges at the same time each insert their own markers.
YATA places those markers like any other items, so every peer ends with the same list.

`Container::has_formatting` remembers whether a list ever held a format item
(`include/ycpp/doc.hpp:399`).
A plain text skips all the attribute work below.

## Inserting with attributes

`TextRef::insert(index, text)` and `insert(index, text, attributes)` both end in
`TextRef::write` (`src/text.cpp:259`).
It follows Yjs's `insertText`:

1. Find the position (`TextRef::position`): the left and right items and the attributes in force there.
2. Decide the wanted attributes:
   - no map given: inherit the attributes in force (Yjs inherits too);
   - a map given: use it, and set every other attribute in force to `null`, so the new text
     does not inherit it.
3. Step over format items to the right that already say what we want (Yjs's
   `minimizeAttributeChanges`).
4. For each wanted attribute that differs from what is in force, insert a start marker
   (`TextRef::style`). Remember the old value in a `negated` map.
5. Insert the text itself.
6. Insert end markers that put back the old values (`TextRef::restore`).
   If the next items already restore a value, they are reused instead.

So inserting "X" in bold at index 1 of "abc" gives five items:

    a  [bold=true]  X  [bold=null]  bc

Inserting plain "Y" right after "X" inherits bold and needs no new marker.

`insert_embed` passes an empty map when the caller gives none, as `YText.insertEmbed` passes
`attributes || {}`. So an embed never inherits the run's formatting.

`format(index, length, attributes)` is `TextRef::rewrite` (`src/text.cpp:306`).
It inserts start markers like `style`, then walks over `length` units.
On the way it deletes format items for the keys being set and remembers their values.
Then `restore` writes the end markers.
`format` clamps the range to the text.
A `retain` in `apply_delta` that reaches past the end pads with newlines instead, as Quill expects.

## Formatting cleanup

Formatting leaves junk behind.
A marker can end up saying nothing: a bold run whose text was all deleted, or two peers who both
bolded the same word.
Yjs deletes such markers, and so must ycpp.
If it did not, its state bytes would differ from a Yjs peer's, and the differential tests would fail.
The cleanup is compiled in even without the text API (`-Dtext=disabled`), because a relay must
produce the same bytes too.

There are three passes.
All are in `src/text_cleanup.cpp`:

| Pass | When it runs | What it does |
|---|---|---|
| `TextRef::tidy` | after a local `erase` (from `TextRef::remove`) | cleans the gap where the text was removed |
| `TextRef::formatting_pass` | after a remote transaction that added a format item to this text | walks the whole text, calls `tidy` on each gap |
| `TextRef::contextless_pass` | after a remote transaction that deleted text (not a format item) in a formatted list | removes a repeated key in the gap next to the deletion |

A **gap** is a run of non-countable items (format items and deleted items) between two visible ones.
Inside a gap, `tidy` (`src/text_cleanup.cpp:88`) keeps only what matters:

1. Find the last format item per key in the gap. That one decides the value after the gap.
2. Delete every other format item for that key.
3. Also delete the last one if it only repeats the value in force before the gap.

![Cleanup deleting markers after a local erase and after concurrent bold](../diagrams/text-cleanup.svg)

### When the remote cleanup runs

The remote passes run in their own transaction, right after the observers, before garbage
collection.
This is the order of Yjs's `Transaction.js` (`Doc::cleanup_text_after_transaction`,
`src/text_cleanup.cpp:246`, called from `src/doc.cpp:1272`).

1. Integrating a remote item into a list with `has_formatting` sets
   `need_formatting_cleanup` on the transaction (`src/integrate.cpp:500`).
2. At the end of that transaction, ycpp scans the new structs.
   A text that received a new format item gets a full `formatting_pass`.
3. A deleted format item also asks for a full pass of its text.
   A deleted text item in a formatted text gets a `contextless_pass` from that item instead.
4. The deletions these passes make happen in a transaction of their own.

### A Yjs quirk ycpp keeps

The full pass calls the gap cleanup with `start` set to the last visible item.
The gap function stops at the first countable item, so it stops at once.
So in practice only the gap at the very head of the text is cleaned by the full pass.
Panel 2 of the diagram shows this: the redundant end marker after "a" stays.

This looks like a bug in Yjs.
ycpp copies it anyway: doing better would produce different bytes from Yjs.

The remote pass also walks the store by client, where Yjs walks the touched texts in insertion
order.
A transaction that formats two texts may clean them in the other order.
This is marked `simplify:` in the source.

## Deltas

A delta is a list of Quill operations: `{insert}`, `{retain}`, `{delete}`, each with optional
`attributes`.

**`to_delta()`** (`src/text.cpp:813`) is the content as a list of inserts.
It is the left-to-right walk described above, gluing adjacent strings with equal attributes.

**The observer delta** is what changed in one transaction (`TextRef::delta`, `src/text.cpp:1091`).
It is one walk over the list, comparing each item with the transaction's start state:

- an item created in this transaction (its clock is past the state before) is an insert;
- an item deleted in this transaction is a delete;
- any other visible item is a retain;
- a format item added or removed changes the attributes of the retain around it.

A trailing plain retain is dropped, as Yjs drops it.
`Doc::dispatch_text_changes` (`src/text.cpp:1289`) builds one delta per changed text and calls its
observers.

**`apply_delta`** (`src/text.cpp:644`) writes a Quill delta.
It checks the whole delta first (counts in range, values writable), so a bad delta writes nothing.
Then it walks with one position: `insert` calls `write`, `retain` calls `rewrite`, `delete` calls
`remove`.

## Embeds

An embed is one element of the text that is not a character:

- `ContentEmbed` holds an `Any`, for example `{"image": "a.png"}` (`insert_embed`).
- `ContentType` holds a shared type: a map, text or array inside the text (`insert_map`,
  `insert_text`, `insert_array`).

Both have length 1 and are countable.
In a delta, an embed is an `insert` whose value is not a string.
A shared type shows up as an empty map in `to_delta`. `runs()` gives its item id, so a caller can
open a handle to it.

One difference from Yjs: Yjs writes an embedded shared type with the formatting in force at that
position.
ycpp writes it unformatted, the way `ArrayRef` does (`TextRef::insert_type`, `src/text.cpp:518`).

## Reading at a snapshot

`to_delta(snapshot, prev_snapshot)` and `runs(snapshot, prev_snapshot)` show the text as it was at
`snapshot`.
With a `prev_snapshot`, they also mark what changed between the two: a removed run gets
`ychange: {type: "removed"}` and an added run gets `ychange: {type: "added"}`.
A caller can build its own marks with the `compute_ychange` callback, as in Yjs.
See [snapshots](../guide/snapshots.md) for the user side.

A snapshot is a state vector plus a delete set.
An item is visible at a snapshot when its clock is below the snapshot's clock for its client, and
the snapshot's delete set does not contain it (`is_visible`, `src/snapshot.cpp:228`).

That test is per item, but a snapshot boundary can fall in the middle of an item.
So the read has three steps (`TextRef::snapshot_runs`, `src/text.cpp:967`):

1. Open a transaction.
2. Split every struct that a snapshot boundary falls inside (`split_snapshot_affected_structs`,
   `src/text.cpp:1073`):
   - at each clock of the snapshot's state vector;
   - at both ends of each range of its delete set.
3. Walk the list. For each item, ask: visible at `snapshot`? visible at `prev_snapshot`?
   - visible at both: plain text;
   - visible at `prev_snapshot` only: removed;
   - visible at `snapshot` only: added.

When the transaction closes, its cleanup merges the split halves back.
So a read leaves the store as it found it, as in Yjs, which reads inside
`transact(doc, ..., 'cleanup')`.
This is why the snapshot forms of `to_delta` and `runs` are not `const`.

![The snapshot walk: split at the boundaries, walk, merge back](../diagrams/text-snapshot-split.svg)

A format item counts only if it is visible at `snapshot` itself.
A marker that only existed at `prev_snapshot` changes nothing the reader saw at `snapshot`.

A snapshot read needs the deleted content to still be there.
So, as in Yjs, read snapshots from a document created with `gc` off.
ycpp does not enforce this: with GC on, collected text simply cannot be shown.

## Costs worth knowing

- A position lookup starts from a search marker when one is near
  (see [index and search](index-and-search.md)).
- With formatting, a lookup from a marker also walks left to the head to collect the attributes in
  force (`attributes_before`, `src/text.cpp:180`).
  A text with thousands of format items pays that walk per lookup. It is marked `simplify:`; the
  upgrade path is a marker that carries its attributes.
- The observer delta and the full cleanup pass walk the whole list, as in Yjs.

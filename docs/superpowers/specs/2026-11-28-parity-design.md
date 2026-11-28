# ycpp parity with Yrs and pycrdt — design

Approved by the user on 2026-11-28 ("implement all the missing features to replace Yrs or pycrdt";
finish line: pycrdt's own test suite passes against ycpp).

## Intent

Anything built on Yrs (C++ via yffi) or pycrdt can switch to ycpp and lose nothing. Phases 4 and 5
of 2026-11-26-ycpp-design.md, plus what pycrdt adds on top.

## Finish line

- **pycrdt:** pycrdt's test suite at tag `0.14.13` (22 files, ~7k lines) runs against ycpp, with
  `pycrdt` aliased to `ycpp` in a conftest. Every failure is a missing feature or a bug. Tests that
  check Rust-only behaviour (a Rust panic message, Rust GC of a Python object) are listed in
  `python/tests/pycrdt_suite/SKIPPED.md` with the reason, one line each; the list is reviewed, not
  grown silently.
- **Yjs / Yrs:** each C++ feature is checked against Yjs 13 byte for byte, as Map/Array/Text are:
  Yjs's own tests (`tests/*.tests.js`) for the feature ported, plus node differential fixtures.

## Features, in order

1. **Update v2 encoding.** encode/apply/merge v2, convert v1<->v2 (yjs `UpdateEncoderV2`, `DSEncoderV2`).
2. **Deep observe and event paths.** observe_deep on Map/Array/Text, event `path`, `target`,
   `keys`/`delta` change info (yjs `YEvent`).
3. **Sticky indexes.** Relative positions: create from index, encode/decode, resolve to absolute,
   assoc before/after (yjs `RelativePosition.js`).
4. **Xml types.** XmlFragment, XmlElement (attributes, children), XmlText (formatting), XmlHook,
   toString as Yjs (yjs `YXml*.js`).
5. **Subdocuments.** Doc stored in Map/Array, guid, load/autoLoad/shouldLoad, subdocs event
   (added/removed/loaded) (yjs `ContentDoc`, `Doc.js`).
6. **Snapshots.** snapshot(), encode/decode, equalSnapshots, createDocFromSnapshot, `skip_gc`
   (yjs `Snapshot.js`).
7. **Undo manager.** Tracked origins, capture timeout, scope of several types, stack items with
   meta, stack-item-added/popped events, delete filter (yjs `UndoManager.js`).
8. **Sync and awareness helpers.** y-protocols sync (step1/step2/update) and awareness
   (encode/apply, timeouts, disconnect message) as plain functions over bytes; no transport.
9. **Python parity.** Each step lands its Python side. Plus what is Python-only in pycrdt:
   ArrayEvent/XmlEvent/SubdocsEvent, get_state/get_update/merge_updates, async event streams,
   TypedDoc/TypedMap/TypedArray, NewTransaction/ReadTransaction, Channel/Provider (pure Python),
   IdSet/IdMap/AttrRange/ContentAttribute.

## Non-goals

- Yrs's experimental weak links and array move (not in Yjs 13).
- Network transports in C++ (unchanged from the base design). pycrdt's Provider is pure Python and
  comes along with the Python package.

## Constraints

Unchanged from the base design: byte parity with Yjs 13, no allocation per read, no hidden global
state, untrusted input never crashes (fuzzed), GCC 14+ / Clang 18+ libc++ / ARM and RISC-V cross,
clang -Werror clean, map-only build stays under 100 KB (new features behind feature flags like
`YCPP_FEATURE_TEXT`), Python free-threading safe.

## Approaches

- **Order:** small foundations first (v2, deep observe, sticky indexes), then the types (Xml,
  subdocs), then what depends on bookkeeping (snapshots before undo), then protocol helpers. Chosen.
- Python first, C++ behind it: rejected, the C++ API would be shaped by pycrdt's quirks.
- Running pycrdt's suite only at the end: rejected, it is the progress meter from step 0.

## Left to the builder

C++ API naming (follow the existing `MapRef`/`TextRef` style), feature-flag granularity, where
each Yjs test file is ported.

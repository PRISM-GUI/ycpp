# ycpp: a Yjs-compatible CRDT library in modern C++

Status: draft, 2026-11-26. Name `ycpp` is a placeholder (my call, easy to change).

## Why

PRISM syncs models through Yrs, the Rust port of Yjs, over its C FFI (yffi). That works, but the
Rust side costs more than it gives:

1. Every target needs its own Rust toolchain: `esp` from espup for the ESP32, nightly plus a source
   patch for the browser build.
2. The browser build needs a private copy of the crate, so the native `Cargo.lock` stays intact.
3. Yrs allocates on its own heap, which PRISM cannot steer. That works against the embedded goal
   of no malloc per frame.
4. Its flash size on a Cortex-M7 is unknown, and the STM32F746 has 1 MB of flash in total.
5. PRISM uses one root map of scalars, a tiny part of Yrs.

The user wants a pure C++ library instead. It must be Yjs-compatible, support every Yjs type, be
fast, use modern C++ (23 or later) and run on microcontrollers.

## Goals

- **Wire compatibility with Yjs.** It must exchange updates with any Yjs peer: JS Yjs, Yrs, pycrdt
  and y-websocket servers. That covers update encoding v1 and v2, state vectors, delete sets and
  the y-protocols sync and awareness messages.
- **Every shared type:**
  - Map
  - Array
  - Text with formatting attributes and embeds
  - XmlFragment, XmlElement and XmlText
  - subdocuments
- **Yjs semantics.** It must give the same merge result as Yjs for the same updates.
  - Updates that arrive out of order wait until the updates they depend on arrive.
  - Deleted content is garbage-collected, and GC can be switched off.
  - Snapshots, transactions with an origin, events with deltas, and the undo manager are included.
- **Fast.** It should be at least as fast as Yjs on the standard benchmark set (crdt-benchmarks
  B1 to B4), and close to Yrs.
- **Embedded.** It must build for Cortex-M7 and the ESP32 (RISC-V).
  - No exceptions, no RTTI and no threads inside the library.
  - No iostreams.
  - The caller supplies the memory allocator.
- **Standalone.** It is its own repo in the PRISM-GUI org, and does not depend on PRISM. It builds
  with Meson and PRISM pulls it in as a wrap.

## Non-goals

- Network transports: WebSocket, UART and the rest belong to the user of the library. PRISM keeps
  its `SyncSession`, `Hub` and `Link` on top.
- Persistence back-ends, such as y-leveldb or y-indexeddb. Users get encode and apply instead.
- Bindings to other languages.

## Anti-goals

These would make it a failure even if it works:

- Merge results that differ from Yjs, however rarely. Compatibility is measured, not assumed.
- An API that makes a heap allocation per read, or a hidden global state.
- Building only with one compiler. It must support GCC 14+, Clang 18+ with libc++, and the ARM
  and RISC-V GCC cross compilers.

## Approaches

1. **Yjs semantics and structure, with a data-oriented memory layout (chosen).** Yjs is the
   reference, and its internals are documented (`INTERNALS.md`). Each algorithm follows Yjs closely
   so it can be checked against it, including integration (YATA conflict ordering), delete sets,
   pending structs and GC. Memory is laid out for speed, as Yrs does: items live in arrays per
   client, refer to each other by 32-bit index instead of pointer, and adjacent string items merge.
2. **Port Yrs.** It is faster from the start, but it is a derivative, and harder to check line by
   line against the reference.
3. **A fresh design.** It would be the most idiomatic, but subtle merge bugs hide in the edge cases
   a fresh design would reinvent.

The user chose a standalone repo, and asked for something fast, modern and embedded-friendly. That
leads to approach 1. Both Yjs and Yrs are MIT-licensed, and the repo keeps their notice.

## Design decisions

- **Reference: Yjs 13 (stable 13.6.x), pinned in the differential tests.** Yjs 14 is still a
  release candidate under a new package name (`@y/y`), and Yrs, pycrdt and y-websocket all follow
  13. Moving to 14 is a later, separate decision. (My call.)
- **Out of memory aborts.** An allocation failure ends the program, as elsewhere in PRISM. No
  two-pass integration and no rollback. Standard pmr containers are enough. (Decided by the user.)
- **Flash budget: a map-only build stays under 100 KB of code on Cortex-M7 (`-Os`).** Array,
  Text, Xml, subdocuments, the undo manager and the v2 encoding each sit behind a Meson feature
  option, and are compiled out when off. Content dispatch is per feature, not one variant holding
  every type. CI reports the map-only size and fails above the budget. (Decided by the user.)
- **A build without a type still stores it.** When a type is compiled out, its items are kept as
  opaque content and relayed as they came, so the build is still a correct peer.
- **Phase 1 stores every type it receives.** A JS or pycrdt peer may send Array, Text or Xml
  content before ycpp has an API for it. The struct store keeps those items, merges them and
  passes them on unchanged. It just offers no typed access to them yet. (My call.)
- **C++23.** It uses `std::expected` for errors, `std::span`, `std::string_view`, concepts and
  `std::flat_map` where available. No exceptions cross the API, so code built with
  `-fno-exceptions` works.
- **Memory.** Every container takes a `std::pmr::memory_resource`, defaulting to
  `new_delete_resource()`. A board passes a pool or arena. Reads never allocate.
- **Strings.** Storage is UTF-8, but positions and lengths are counted in UTF-16 code units,
  because Yjs does that on the wire. Each string item caches its UTF-16 length.
- **Values.** lib0's `Any` (null, undefined, bool, number, bigint, string, binary, array, map) is a
  `std::variant`-based value type.
- **Indexed access.** Arrays and Text keep a few search markers, as Yjs does, so a typed position
  does not walk the list from the start each time.
- **API.**
  - `Doc`
  - `Transaction`, opened explicitly or implicitly per call
  - `MapRef`, `ArrayRef`, `TextRef` and the `Xml*Ref` types, cheap handles into the document
  - observers that receive events with Yjs-shaped deltas
  - `encode_state_as_update`, `apply_update`, `encode_state_vector` and `diff_update`
  - update merging without a document (`merge_updates`), which Yjs offers too
- **Single-threaded.** A `Doc` is used from one thread. The caller decides which one.

## Testing

- **Differential tests against real Yjs.** A Node script, with yjs pinned in `package.json`, runs
  random multi-peer edit sessions. The C++ library runs the same operations. Then the encoded
  updates, state vectors and JSON views must match byte for byte. Seeds are recorded so failures
  can be replayed.
- **A committed corpus.** The updates Yjs generates are committed as fixtures, so CI without Node
  still checks decoding and merging.
- **Ported unit tests.** Yjs's own test suite (`tests/*.tests.js`) is ported case by case.
- **Fuzzing.** Update decoding must never crash on corrupt or hostile input, so it gets a
  libFuzzer target.
- **Benchmarks.** crdt-benchmarks B1 to B4, with numbers from Yjs and Yrs for comparison.
- **Size check.** A Cortex-M7 cross build in CI reports the library's flash size.

## Phases

Each phase ships and is checked against Yjs.

1. lib0 encoding, Any, the struct store, Item, integration, delete sets, pending updates, GC, v1
   encode and apply, Map, transactions and events. **PRISM then drops Yrs.**
2. Array, with search markers.
3. Text, with formatting and embeds, and its delta events.
4. Xml types, subdocuments, the v2 encoding, snapshots and the undo manager.
5. The sync and awareness protocol helpers, which PRISM's `SyncSession` moves onto.

## UTF-8 speed (phase 3, Text)

Decided with the user on 2026-11-26: memory layout and fewer allocations come first, on every
target. For UTF-8 validation and UTF-16 counting:

1. An ASCII fast path that tests 8 bytes at a time in a `uint64_t` against `0x8080808080808080`. It
   needs no ISA or dependency and works on Cortex-M too. Most keys and text are ASCII.
2. Only if text benchmarks still show validation as hot: xsimd with a fixed ISA chosen at build
   time, no per-call dynamic dispatch. Inputs are mostly short, so a per-call dispatch would cost
   more than it saves.
   - A Meson option `simd` (`none` / `sse4.2` / `avx2` / `native`).
   - Python wheels: SSE4.2 (x86-64-v2) as the baseline, since pip cannot pick a wheel by CPU
     level. An AVX2 path would need a check of the CPU, once per process.

## Left to the builder

- Internal file layout, and the names of internal helpers.
- The exact pmr wiring, as long as a board can run with no global `new`.
- Which differential-test scenarios come first, inside each phase.

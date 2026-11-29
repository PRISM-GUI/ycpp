# ycpp

ycpp is a [Yjs](https://github.com/yjs/yjs)-compatible CRDT library in C++23, for desktops and
microcontrollers.

A CRDT lets several people edit the same document at once, each on their own copy. The copies
exchange small updates and always end up identical, with no server deciding who wins. ycpp reads and
writes the same updates as Yjs 13, so it talks to Yjs in a browser, Yrs, pycrdt and y-websocket
servers.

![Two replicas exchange updates and converge](diagrams/getting-started-converge.svg)

## Where to start

- **You want to use ycpp:** read [Getting started](guide/getting-started.md), then
  [Shared types](guide/shared-types.md) and [Syncing documents](guide/sync.md).
- **You know Yjs:** the names map one to one: `Y.Doc` is `ycpp::Doc`, `Y.Map` is `MapRef`, and so on.
  [Getting started](guide/getting-started.md) has the table.
- **You target a microcontroller:** read [ycpp on small targets](guide/embedded.md).
- **You use Python:** read [The Python binding](guide/python.md).
- **You want to change ycpp:** start with [Architecture](design/architecture.md), then
  [Data model](design/data-model.md) and [Integration](design/integration.md).

## Design points

- C++23. No exceptions, no RTTI, no threads, no iostreams. Errors are `std::expected`.
- Memory comes from a `std::pmr::memory_resource` you choose, so a board can use a pool.
- Every update is untrusted input. Malformed bytes come back as an error, never as a half-applied
  document.
- Compatibility is tested, not assumed. Sessions recorded with real Yjs are replayed through ycpp, and
  the encoded documents must match byte for byte.

```{toctree}
:caption: User guide
:maxdepth: 1

guide/getting-started
guide/shared-types
guide/events
guide/undo
guide/sync
guide/snapshots
guide/embedded
guide/python
```

```{toctree}
:caption: Design
:maxdepth: 1

design/architecture
design/data-model
design/integration
design/deletes-and-gc
design/encoding
design/text
design/index-and-search
design/testing
```

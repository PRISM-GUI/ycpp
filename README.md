# ycpp

A [Yjs](https://github.com/yjs/yjs)-compatible CRDT library in C++23, for desktops and
microcontrollers.

ycpp reads and writes Yjs 13 updates. It talks to any Yjs peer: Yjs in a browser, Yrs, pycrdt, or a
y-websocket server. Compatibility is tested, not assumed. Random multi-peer sessions recorded with real
Yjs are replayed through ycpp, and the encoded documents must match byte for byte.

**Status: phase 1.** The core and the Map type are done. Updates carrying Array, Text or Xml content are
stored and relayed unchanged, but have no typed API yet. See the
[design](docs/superpowers/specs/2026-11-26-ycpp-design.md) for the phases.

## Design points

- C++23. No exceptions, no RTTI, no threads, no iostreams. Errors are `std::expected`.
- Memory comes from a `std::pmr::memory_resource` you choose, so a board can use a pool.
- Every update is treated as untrusted input. Nesting depth is capped (Meson option `max_any_depth`,
  default 32). Decoding work grows in proportion to the input, never quadratically. A fuzzer runs on
  `apply_update`.
- Text positions are counted in UTF-16 code units, as Yjs counts them. Strings are stored as UTF-8.

## Use

```cpp
#include <ycpp/doc.hpp>
#include <ycpp/map.hpp>

ycpp::Doc doc;
auto settings = doc.map("settings");
settings.set("gain", ycpp::Any{0.5});

// A plain function and a context pointer: no std::function, so no allocation.
auto sub = doc.on_update([](void* peer, std::span<const ycpp::byte> update) {
    /* send `update` to the peer */
}, &my_peer);
// ...and on the other side:
// other.apply_update(update);
```

## Build

```sh
meson setup builddir
ninja -C builddir
meson test -C builddir
```

`-Dfuzz=true` builds the libFuzzer target with clang. `scripts/size_check.sh` cross-compiles a
map-only build for Cortex-M7 and reports its flash size.

The differential tests replay fixtures committed under `tests/fixtures`. To regenerate them, run
`npm ci` in `tests/differential`, then run its `gen_*.mjs` scripts with Node.

## License

MIT. ycpp ports algorithms from Yjs and Yrs, which are both MIT-licensed; see `LICENSE`.

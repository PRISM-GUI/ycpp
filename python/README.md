# ycpp Python bindings

`ycpp` is a small, pycrdt-compatible Python package backed by the ycpp document
engine. It mirrors the parts of the [pycrdt](https://github.com/y-crdt/pycrdt)
API that ycpp implements today, so `import ycpp as pycrdt` works for code that
uses `Doc`, `Map` and `Text`.

```python
import ycpp as pycrdt

doc = pycrdt.Doc(client_id=1)
root = doc.get("root", type=pycrdt.Map)
root["title"] = "hello"
root["nested"] = pycrdt.Map({"a": 1})

print(root.to_py())          # {'title': 'hello', 'nested': {'a': 1.0}}
print(doc.get_state().hex())  # state vector
print(doc.get_update().hex()) # full update, applicable to a pycrdt.Doc

root.observe(lambda event: print(event.keys))
```

## Install

```sh
pip install ycpp            # binary wheel for your interpreter and platform
pip install "ycpp[test]"    # adds pytest and hypothesis for the test suite
pip install "ycpp[test,parity]"  # also adds pycrdt, for the cross-library tests
```

Wheels cover CPython 3.11 to 3.15 and the free-threaded 3.14t/3.15t builds, on
Linux (`manylinux_2_28`, x86_64 and aarch64), macOS (x86_64 and arm64) and
Windows (amd64). Only that one manylinux tag is produced on purpose: building
against an older glibc means the wheel cannot reference a newer C++ runtime.

Windows wheels are **untested**: ycpp has never been compiled with MSVC here. The
workflow passes `-Dcpp_std=c++latest` (MSVC's name for C++23, `/std:c++latest`)
through meson-python's setup args, and the wheel is built and imported by the CI
job, but until that job has run green once treat Windows as experimental.
`pip install .` from a checkout builds from source with the same meson-python
configuration; the wheels are built by cibuildwheel, see
`[tool.cibuildwheel]` in `pyproject.toml`.

## Build and install from source

The bindings are built by meson-python through a meson feature option, disabled
by default:

```sh
uv venv .venv
uv pip install meson-python nanobind pytest pycrdt
uv pip install .
```

`pip install .` and `uv build` work the same way. For a manual in-tree build:

```sh
meson setup builddir-py -Dpython=enabled
meson compile -C builddir-py
meson install -C builddir-py
```

Build requirements beyond the repo's own: the WrapDB `nanobind` wrap and the
`robin-map` wrap (nanobind's meson build looks for `tsl-robin-map`). Both are
committed as `subprojects/*.wrap`.

## API

| Object | Surface |
| --- | --- |
| `Doc` | `client_id`, `guid`, `get_state()`, `get_update(state=None)`, `apply_update(buf)`, `transaction(origin=None)` context manager, `observe(cb)`, `unobserve(sub)`, `__getitem__`, `__setitem__`, `get(key, *, type=Map)`, `keys()`, `values()`, `items()`, `__iter__`, `__contains__` |
| `Map` | dict-like: `[]`, `get`, `pop`, `del`, `len`, `in`, `keys`, `values`, `items`, `clear`, `update`, `to_py()`, `observe(cb)`, `unobserve(sub)`, nested maps, `doc`, `integrated`, `prelim`, `is_prelim`, `is_integrated`, `type_name` |
| `Text` | `insert`, `insert_embed`, `__delitem__`/`__setitem__` (index and slice), `__iadd__`, `format(start, stop, attrs)`, `diff()`, `to_py()`, `str()`, `len()`, `cleanup_formatting`, `apply_delta`, `observe(cb)`, `unobserve(sub)`, `type_name == "text"` |
| `MapEvent` | `target`, `keys` (`{key: {"action", "oldValue", "newValue"}}`), `path` (`[]`), `transaction` |
| `TextEvent` | `target`, `delta` (Yjs delta list), `path` (`[]`), `transaction` |
| `TransactionEvent` | `update`, `before_state`, `after_state`, `transaction` |
| `Subscription` | `drop()` |

Callbacks may take zero, one (`event`) or two (`event, transaction`) arguments,
like pycrdt. Exceptions raised by observers are collected and re-raised as an
`ExceptionGroup` when the outermost transaction exits.

## Wire compatibility

Updates are plain Yjs v1 updates. For strings, booleans, nulls, nested maps,
overwrites and deletes, the bytes are **identical** to what pycrdt/Yrs produces
for the same operations, in both directions.

Where the encodings differ, the two implementations still read each other's
updates:

- Numbers: ycpp writes lib0 varints, Yrs writes float32/float64. Values read
  back with the same Python type (`1` → `1.0`).
- Binary values: ycpp writes `ContentBinary`, Yrs writes `ContentAny` binary.
  Both read back as `bytearray`.
- Multi-client state vectors and delete sets are written in **descending** client
  order, which is what Yjs writes. Yrs (and therefore pycrdt) writes them
  ascending. The decoded mapping is the same, and the bytes match Yjs exactly.
- A transaction's `before_state` is `00` for the first ycpp transaction, while
  Yrs reports the local client at clock 0.

`python/tests/test_random_vs_pycrdt.py` checks map scenarios over 1000 random
seeds and text scenarios over 400: byte-identical updates for 400 map seeds of
byte-representable values and 200 text seeds, and content agreement plus
identical decoded state vectors for the rest, including numbers, lists, binary
and formatted text. Where raw map bytes differ, the test re-encodes both through
Yrs (`canonicalised()`) and requires the canonical forms to match, which proves
the difference is only entry ordering.

## Differences from pycrdt

- **Transactions batch, as pycrdt's do.** A `with doc.transaction():` block is one
  update and one event, nested blocks join the outer one, and its `origin` reaches
  the observers.
- Text positions follow Yjs, so a non-ASCII `insert` lands where Yjs puts it:
  `Text.insert(2, "Ω")` on `"héllo wörld"` gives `"héΩllo wörld"`, and the
  update bytes match node+yjs. pycrdt/Yrs counts UTF-8 bytes there and appends
  (`"héllo wörldΩ"`), so it disagrees with its own reference implementation.
- A range that ends **inside** a surrogate pair is split the way Yjs splits it:
  `text.insert(0, "😀"); text.format(0, 1, {})` leaves two U+FFFD and
  `01018407000401047465787406efbfbdefbfbd00`, exactly Yjs's bytes (and
  pycrdt/Yrs's too). Splits are defined per UTF-16 unit, not per code point.
- A **string** `insert_embed` is stored as an embed, as pycrdt/Yrs does
  (`str(text) == ""`, length 1, state
  `0101840700050104746578740722656d6265642200`). Yjs instead inserts it as
  text (`"embed"`, length 5, state `01018407000401047465787405656d62656400`),
  so treat string embeds as a pycrdt-compatible choice, not a Yjs one.
- Attribute inheritance follows Yjs: `Text.insert(i, "x")` (no attributes)
  inherits the formatting in force at the index, while passing a dict - even
  `{}` - replaces it. `insert_embed` never inherits, because
  `YText.insertEmbed` passes `attributes || {}`. pycrdt/Yrs inherits on the
  embed path, so a formatted `insert_embed` reports different deltas there;
  Yjs wins here.
- Two engine gaps are pinned as `xfail(strict=True)` in
  `python/tests/test_fuzz_regressions.py`: an update written by Yrs that
  carries a format struct loses the text run that follows it, and a
  state-vector delta sync drops the run inserted after a remote-applied one.
  Both are ycpp-only (Yjs and pycrdt read the same input correctly).
- Concurrent inserts at the same index interleave in a different order than Yrs
  (`"inline,k,inline"` vs `"inline,inline,k"` for the same set of inserts). Both
  are valid; the resulting strings differ.
- `Text.apply_delta` and `cleanup_formatting` exist here; pycrdt 0.14 only
  exposes `diff()`. `insert_embed` accepts live shared types (`Map`, `Text`,
  `Array`) and `diff()` reports them back as handles, as pycrdt does.
- `MapEvent.keys` values for deletes of nested maps have no `oldValue`, because
  ycpp does not surface the old value of container entries.
- A detached `Map.to_py()` returns a copy of its preliminary dict (pycrdt
  returns the dict itself).
- Integers that do not fit a double raise `OverflowError` (pycrdt panics).

## Documented limits

These are known and intentionally left as pycrdt behaves, rather than fixed:

- `Doc.events()` buffers without bound by default (`max_buffer_size=float("inf")`), as pycrdt
  does: a consumer that never drains keeps every event. With a finite buffer and a consumer
  slower than the writer, `send_nowait` raises `WouldBlock` inside the document's event callback,
  and that exception propagates out of the write that produced the event. Drain concurrently,
  or keep the unbounded default.
- The C++ JSON decoder refuses nesting deeper than `max_any_depth` (32 levels by default,
  `-Dmax_any_depth=` at configure time). A state or attribute value nested deeper is refused as
  `Error::malformed`. Python's `json` has no such cap, so a Python peer can build a value that a
  C++ peer refuses.
- Attribute values travel as JS numbers: an integer is exact up to `2**53 - 1`, and a double
  beyond that loses its low bits. `ContentAttribute` keeps integers at and above `2**53` as
  ints and writes the ones a double cannot represent exactly as BigInt (`2**53 + 1` survives),
  matching pycrdt. A peer reading them through a plain JS number still sees only double
  precision.

## Vendored pycrdt test suite

`python/tests/pycrdt_suite` is pycrdt 0.14.13's own test suite, unchanged, with
`conftest.py` aliasing `sys.modules["pycrdt"]` to `ycpp`. It runs on its own:

```
pytest python/tests/pycrdt_suite -q
```

294 tests pass and 99 parametrized cases are skipped, all of them the Rust-only
tests in `python/tests/pycrdt_suite/SKIPPED.md`: they reach PyO3 private
internals (`doc._doc`, `.integrated`, `create_transaction`) or assert a
Rust/PyO3-specific message, so they cannot pass against any non-Rust
implementation. Nothing is xfailed.

The suite is a normal, blocking CI step. It found and fixed the last differences
with pycrdt's public behaviour, so treat a failure there as a real regression.

## Thread safety

Free-threaded builds give each document its own `nb::ft_mutex`, and wheels exist
for 3.14t and 3.15t, so `PYTHON_GIL=0` needs no compilation. Every call into
a document releases the GIL first and takes that mutex second, so a thread never
waits for a document while holding the GIL; document calls encode their events
into a queue, and the Python callbacks run after the lock is dropped. That is
what makes re-entrant callbacks (an observer writing to the same document)
deadlock-free. Two documents never block each other.

GIL builds skip both the mutex and the release: with the GIL held, only one
thread can be inside a document anyway, so the GIL *is* the lock. That took the
`Map.__setitem__` wrapper from ~1.0 µs to ~0.94 µs per operation and removed a
`std::mutex` acquire/release pair from every call.

`python/bench/torture_ft.py` is the stress test: 16 threads × 10k random
operations over 4 shared documents, each with an observer that writes back into
the document it is observing.

```
PYTHON_GIL=0 python3.15t python/bench/torture_ft.py --threads 16 --ops 10000
python off GIL, 16 threads x 10000 ops on 4 docs
wall time: 149.90 s (1k ops/s), final sync: 2.64 s
final contents: 176672 keys in every document
observer exceptions: 0
converged, no crash
```

Same run with keys drawn from a shared pool (`--keys 2000 --no-write-back`,
i.e. many threads writing the same keys): 38.5 s, 4k ops/s, converged. The
1k ops/s of the observer run is the observer's own work (it doubles the number
of writes) plus contention, not a binding bottleneck.

### Re-entrant observer writes: measured, no divergence

An observer that writes back into the document while `apply_update` runs looks
like it could corrupt state: with a shared key pool, documents disagree on the
`observed-*` keys for a round (`'add'` vs `'update'`). It is not corruption.

`python/bench/observe_race.py` records every engine call per document (set,
erase, map creation, apply_update with the exact bytes) in execution order,
replays the log single-threaded in a fresh process (reproducing the recorded
contents exactly), and shrinks it with ddmin:

```sh
python python/bench/observe_race.py --record /tmp/race.json
python python/bench/observe_race.py --replay /tmp/race.json
python python/bench/observe_race.py --shrink /tmp/race.json --out /tmp/small.json
```

What the measurements show: every document always reproduces itself from its own
`get_update()` (600 seeds, 0 inconsistencies); merging the documents' updates is
order-independent (all 24 permutations of 4 documents give one result); hostile
observers that write scalars, write nested maps and delete during `apply_update`
converge after one exchange round and stay stable; plain write-back observers
take two rounds. The `'add'`/`'update'` difference is just the event label,
which depends on each peer's local prior state, and one exchange round of lag,
because an observer write is an ordinary local change that reaches peers on the
next sync.

`tests/test_observe_race.cpp` (C++) asserts these properties on the engine
directly. pycrdt cannot do this at all: writing from an observer during
`apply_update` raises `RuntimeError: Read-only transaction cannot be used to
modify document structure`.

## Copies

- `apply_update()` accepts any buffer (`bytes`, `bytearray`, `memoryview`,
  ...) and reads it in place; the update is decoded during the call, so the
  buffer is never kept.
- `get_update()` / `get_state()` copy exactly once at the Python boundary
  (`nb::bytes` around the encoder buffer).

## Tests

```sh
python -m pytest python/tests
```

`test_parity.py` runs the same scenarios against pycrdt and ycpp and compares
`to_py()`, update bytes and state vectors. It is skipped when pycrdt is not
installed. `test_text.py` covers the `Text` API, its events and its wire bytes
against pycrdt and against pinned node+yjs output. `test_random_vs_pycrdt.py`
does the same over 1400 seeded random multi-document scenarios (no hypothesis
needed). `test_threads.py` hammers separate and shared documents from several
threads; run it under both a normal and a free-threaded interpreter, for
example:

```sh
uv venv .venv-ft --python python3.15t
uv pip install --python .venv-ft/bin/python meson-python nanobind pytest pycrdt .
.venv-ft/bin/python -m pytest python/tests
```

The suite passes on CPython 3.14.7 (GIL) and 3.15.0rc2 (`Py_GIL_DISABLED=1`,
`PYTHON_GIL=0`). `pycrdt` is optional: without it the cross-library tests skip and
the fuzzing state machine drops its pycrdt map cross-check (the Yjs oracle keeps
checking text), which is what the wheel tests do on interpreters where pycrdt
has no wheel.

## Benchmarks

```sh
python python/bench/bench_vs_pycrdt.py --repeats 5
```

The six map workloads of `benchmarks/map_bench.cpp`, run through both Python
libraries, median of 5 runs, release build, 10k keys:

| workload | pycrdt ms | ycpp ms | ycpp / pycrdt | bytes py / yc |
| --- | ---: | ---: | ---: | ---: |
| M1 10k distinct keys | 22.5 | 12.3 | 0.55x | 242506 / 237942 |
| M2 10k overwrites of one key | 20.2 | 11.5 | 0.57x | 27 / 27 |
| M3 100 clients × 100 sets, merged | 28.3 | 19.5 | 0.69x | 311874 / 307310 |
| M4 10k single-set updates applied | 116.7 | 30.1 | 0.26x | 242506 / 237942 |
| M5 encode state, apply to fresh doc | 26.5 | 17.9 | 0.68x | 242506 / 237942 |
| M6 state vector + diff sync | 49.8 | 32.1 | 0.64x | 242506 / 237942 |

Byte counts differ because ycpp encodes numbers as varints where Yrs uses
float32/float64, and because of the state-vector/delete-set client ordering.

Single-operation cost (`process_time`, best of 15): `m[key] = value` is 0.94 µs
through `ycpp` against 2.04 µs through pycrdt; the raw `_ycpp` scalar-only set
is 0.73 µs, so the Python wrapper adds 0.21 µs.

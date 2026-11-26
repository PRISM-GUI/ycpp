# ycpp Python bindings

`ycpp` is a small, pycrdt-compatible Python package backed by the ycpp document
engine. It mirrors the parts of the [pycrdt](https://github.com/y-crdt/pycrdt)
API that ycpp implements today, so `import ycpp as pycrdt` works for code that
uses `Doc` and `Map`.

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

## Build and install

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
| `MapEvent` | `target`, `keys` (`{key: {"action", "oldValue", "newValue"}}`), `path` (`[]`), `transaction` |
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
- Multi-client state vectors: ycpp orders entries by hash, Yrs by client id.
  The decoded mapping is the same.
- Multi-client delete sets: same story — ycpp orders the client entries by
  hash, Yrs ascending. Single-client delete sets are byte-identical.
- A transaction's `before_state` is `00` for the first ycpp transaction, while
  Yrs reports the local client at clock 0.

`python/tests/test_random_vs_pycrdt.py` checks this over 1000 random scenarios:
byte-identical updates for 400 seeds of byte-representable values, and content
agreement plus identical decoded state vectors for 600 seeds including numbers,
lists and binary. Where raw bytes differ, the test re-encodes both through Yrs
(`canonicalised()`) and requires the canonical forms to match, which proves the
difference is only entry ordering.

## Differences from pycrdt

- **No batching.** ycpp has no public transaction begin/commit, so every
  operation is its own transaction: one update and one event per write. A
  `with doc.transaction():` block therefore emits several updates, and its
  `origin` is only visible to observers, not encoded in the update.
- **No `Text`, `Array` or XML types yet.** ycpp only exposes `Doc` and `Map` at
  the moment. A `TextRef` exists in the C++ tree but its positional editing is
  not implemented yet (`insert` only lands at index 0, `erase(0, n)` drops the
  whole text and `erase(i > 0, n)` drops nothing), so binding it would corrupt
  data. See `NEEDS.md`.
- `MapEvent.keys` values for deletes of nested maps have no `oldValue`, because
  ycpp does not surface the old value of container entries.
- `Doc.keys()` lists roots created through the Python API. A root that first
  appears in a remote update shows up once it is accessed.
- A detached `Map.to_py()` returns a copy of its preliminary dict (pycrdt
  returns the dict itself).
- Integers that do not fit a double raise `OverflowError` (pycrdt panics).

Unlike pycrdt, `doc["root"]` after applying a remote update returns a `Map`
handle instead of `None`.

## Thread safety

Free-threaded builds give each document its own `nb::ft_mutex`. Every call into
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

### Known engine issue: re-entrant observer writes under concurrency

With the write-back observer *and* a shared key pool, convergence fails
intermittently on the keys the observer itself writes
(`python/bench/torture_ft.py --threads 16 --ops 2000 --keys 2000` → 4 runs out
of 4). Only `observed-*` keys differ, and always as `'add'` vs `'update'`.

The reduced reproducer (8 threads, 4 docs, 1500 ops, shared keys, one observer
that writes `obs-<key>`) shows the shape: every document reports the same key
set, but some documents keep a value that their own encoded history does not
reproduce. Feed all documents' full updates into a fresh document and it
resolves to one value deterministically, in either application order; the
diverged documents still report the other one. So a write made from an observer
during `apply_update` can be locally visible but missing from the document's
own encoded state. It reproduces on the GIL build too, so it is not a
free-threading issue.

It needs concurrent writers on the same key plus a nested-map replacement
(`root[key] = Map(...)` is an erase and a create, two transactions) racing with
the observer write; scalar-only workloads, or the same workload without the
observer, converge over 12 seeds. `NEEDS.md` asks for an atomic container write
and for deterministic merge of re-entrant writes.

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
installed. `test_random_vs_pycrdt.py` does the same over 1000 seeded random
multi-document scenarios (no hypothesis needed). `test_threads.py` hammers
separate and shared documents from several threads; run it under both a normal
and a free-threaded interpreter, for example:

```sh
uv venv .venv-ft --python python3.15t
uv pip install --python .venv-ft/bin/python meson-python nanobind pytest pycrdt .
.venv-ft/bin/python -m pytest python/tests
```

The suite passes on CPython 3.14.7 (GIL) and 3.15.0rc2 (`Py_GIL_DISABLED=1`,
`PYTHON_GIL=0`): 1114 tests.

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

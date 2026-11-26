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
- A transaction's `before_state` is `00` for the first ycpp transaction, while
  Yrs reports the local client at clock 0.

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

Each document owns a mutex. One `Doc` may be shared by several threads; all
calls into the document take that mutex with the GIL released. Observer
callbacks run outside the lock, so calling back into the same document from a
callback is safe. Two different documents never block each other.

The extension builds against free-threaded CPython too: the build follows the
interpreter's `Py_GIL_DISABLED` and uses `nb::ft_mutex` there.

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
installed. `test_threads.py` hammers separate and shared documents from several
threads; run it under both a normal and a free-threaded interpreter, for
example:

```sh
uv venv .venv-ft --python python3.15t
uv pip install --python .venv-ft/bin/python meson-python nanobind pytest pycrdt .
.venv-ft/bin/python -m pytest python/tests
```

The suite passes on CPython 3.14.7 (GIL) and 3.15.0rc2 (`Py_GIL_DISABLED=1`),
through both in-tree builds and `pip install .` wheels.

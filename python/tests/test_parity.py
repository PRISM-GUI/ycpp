"""The same scripted scenarios, run against pycrdt and ycpp, and compared.

pycrdt is the reference: it encodes Yjs updates through Yrs. ycpp reproduces them byte for byte,
except for the two encoding choices listed in ENCODING_DIFFERENCES below.
"""

import pytest

pycrdt = pytest.importorskip("pycrdt")

import ycpp

CLIENT = 7

ENCODING_DIFFERENCES = """
Two encodings differ, both interoperable because the receiving side understands both forms:

- an integral number is written as a lib0 varint by ycpp, as a float32 by Yrs;
- bytes are written as ContentBinary by ycpp, as a ContentAny binary by Yrs.
"""


def strings(root, module):
    root["name"] = "ycpp"
    root["empty"] = ""
    root["yes"] = True
    root["no"] = False
    root["nothing"] = None


def numbers(root, module):
    root["one"] = 1
    root["pi"] = 3.5
    root["big"] = 2**53


def nested(root, module):
    root["inner"] = module.Map({"x": "y", "deep": module.Map({"k": 0.5})})


def mutate(root, module):
    root["a"] = "one"
    root["a"] = "two"
    root["a"] = "three"
    del root["a"]


def lists(root, module):
    root["list"] = [1, "two", True, None, {"k": "v"}]


def binary(root, module):
    root["blob"] = b"\x00\x01\x02"
    root["empty_blob"] = b""


def noop(root, module):
    pass


IDENTICAL_BYTES = ["empty", "strings", "nested", "mutate"]
INTEROP_ONLY = ["numbers", "lists", "binary"]
SCENARIOS = {
    "empty": noop,
    **{name: globals()[name] for name in IDENTICAL_BYTES[1:] + INTEROP_ONLY},
}


def read_var_uint(raw, index):
    result = 0
    shift = 0
    while True:
        byte = raw[index]
        index += 1
        result |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return result, index


def state_map(raw):
    """Decode a state vector into {client_id: clock}, ignoring entry order.

    ycpp encodes the entries of a multi-client state vector in hash order, Yrs sorts them by client
    id, so only the decoded content is comparable once a document has two clients.
    """
    count, index = read_var_uint(raw, 0)
    entries = {}
    for _ in range(count):
        client, index = read_var_uint(raw, index)
        clock, index = read_var_uint(raw, index)
        entries[client] = clock
    return entries


def without_first_before(log):
    """Drop the first transaction's before_state.

    Yrs reports the local client at clock 0 before its first transaction, while the Ycpp state
    vector is still empty at that point. Everywhere else the two agree.
    """
    seen = False
    normalized = []
    for kind, *rest in log:
        if kind == "doc" and not seen:
            seen = True
            normalized.append((kind, rest[0], None, rest[2]))
        else:
            normalized.append((kind, *rest))
    return normalized


def build(module, steps, client_id=CLIENT):
    doc = module.Doc(client_id=client_id)
    root = doc.get("m", type=module.Map)
    steps(root, module)
    return doc, root


def to_py(module, doc, root_name="m"):
    return doc.get(root_name, type=module.Map).to_py()


def normalize(keys):
    def value(item):
        if isinstance(item, (pycrdt.Map, ycpp.Map)):
            return item.to_py()
        return item

    return {
        key: {name: value(item) for name, item in change.items() if name != "action"}
        | {"action": change["action"]}
        for key, change in keys.items()
    }


def event_log(module, steps):
    doc = module.Doc(client_id=CLIENT)
    root = doc.get("m", type=module.Map)
    log = []
    doc.observe(
        lambda event: log.append(
            (
                "doc",
                event.update.hex(),
                event.before_state.hex(),
                event.after_state.hex(),
            )
        )
    )
    root.observe(lambda event: log.append(("map", normalize(event.keys), event.path)))
    steps(root, module)
    return log


@pytest.mark.parametrize("name", SCENARIOS)
def test_to_py_matches(name):
    reference, reference_root = build(pycrdt, SCENARIOS[name])
    ours, our_root = build(ycpp, SCENARIOS[name])
    assert our_root.to_py() == reference_root.to_py()


@pytest.mark.parametrize("name", SCENARIOS)
def test_state_vector_matches(name):
    reference, _ = build(pycrdt, SCENARIOS[name])
    ours, _ = build(ycpp, SCENARIOS[name])
    assert ours.get_state() == reference.get_state()


@pytest.mark.parametrize("name", IDENTICAL_BYTES)
def test_update_bytes_match(name):
    reference, _ = build(pycrdt, SCENARIOS[name])
    ours, _ = build(ycpp, SCENARIOS[name])
    assert ours.get_update() == reference.get_update()


@pytest.mark.parametrize("name", INTEROP_ONLY)
def test_update_bytes_are_interoperable_but_differ(name):
    reference, reference_root = build(pycrdt, SCENARIOS[name])
    ours, our_root = build(ycpp, SCENARIOS[name])

    pycrdt_mirror = build(pycrdt, lambda root, module: None)[0]
    pycrdt_mirror.apply_update(ours.get_update())
    assert to_py(pycrdt, pycrdt_mirror) == reference_root.to_py()

    ycpp_mirror = build(ycpp, lambda root, module: None)[0]
    ycpp_mirror.apply_update(reference.get_update())
    assert to_py(ycpp, ycpp_mirror) == our_root.to_py()


@pytest.mark.parametrize("name", SCENARIOS)
def test_cross_application(name):
    reference, reference_root = build(pycrdt, SCENARIOS[name], client_id=11)
    ours, our_root = build(ycpp, SCENARIOS[name], client_id=11)

    assert ours.get_update() != b""  # a doc with history always has an update to give
    pycrdt_mirror = build(pycrdt, lambda root, module: None, client_id=12)[0]
    pycrdt_mirror.apply_update(ours.get_update())
    assert to_py(pycrdt, pycrdt_mirror) == reference_root.to_py()
    assert pycrdt_mirror.get_state() == reference.get_state()

    ycpp_mirror = build(ycpp, lambda root, module: None, client_id=12)[0]
    ycpp_mirror.apply_update(reference.get_update())
    assert to_py(ycpp, ycpp_mirror) == our_root.to_py()
    assert ycpp_mirror.get_state() == ours.get_state()


def test_delta_sync_between_implementations():
    ours, our_root = build(ycpp, lambda root, module: None, client_id=21)
    reference, reference_root = build(pycrdt, lambda root, module: None, client_id=22)
    reference_root["from_pycrdt"] = "hello"

    our_root["from_ycpp"] = "world"
    reference.apply_update(ours.get_update())
    ours.apply_update(reference.get_update())

    assert to_py(pycrdt, reference) == {"from_ycpp": "world", "from_pycrdt": "hello"}
    assert to_py(ycpp, ours) == {"from_ycpp": "world", "from_pycrdt": "hello"}
    assert state_map(ours.get_state()) == state_map(reference.get_state())


def test_delta_update_with_state_vector():
    reference, reference_root = build(pycrdt, lambda root, module: None)
    reference_root["a"] = "1"
    state = reference.get_state()
    reference_root["b"] = "2"

    ours, our_root = build(ycpp, lambda root, module: None)
    our_root["z"] = "9"
    ours.apply_update(reference.get_update(state))

    assert our_root.to_py() == {"z": "9", "b": "2"}


@pytest.mark.parametrize("name", ["strings", "mutate"])
def test_events_match(name):
    reference = event_log(pycrdt, SCENARIOS[name])
    ours = event_log(ycpp, SCENARIOS[name])
    assert without_first_before(ours) == without_first_before(reference)


def test_map_event_precedes_doc_event():
    doc = ycpp.Doc(client_id=CLIENT)
    root = doc.get("m", type=ycpp.Map)
    order = []
    root.observe(lambda event: order.append("map"))
    doc.observe(lambda event: order.append("doc"))
    root["a"] = 1
    assert order == ["map", "doc"]


def test_transaction_origin_reaches_observers():
    doc = ycpp.Doc(client_id=CLIENT)
    root = doc.get("m", type=ycpp.Map)
    origins = []
    doc.observe(lambda event: origins.append(event.transaction.origin))
    with doc.transaction("me"):
        root["a"] = 1
        root["b"] = 2
    # A transaction is one change: the document reports it once, with its origin.
    assert origins == ["me"]

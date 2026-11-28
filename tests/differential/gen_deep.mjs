// Generates tests/fixtures/deep_events.json: scripted sessions with nested maps, arrays and texts,
// recording for every observer call its events (target kind, path, keys or delta) and the order the
// calls happened in. Replayed by tests/test_deep_observe.cpp. The script is fixed so a reader can
// follow an event back to the operation that caused it.
// Usage: node gen_deep.mjs [--out ../fixtures/deep_events.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

let out = new URL('../fixtures/deep_events.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  if (process.argv[index] === '--out') {
    out = new URL(process.argv[index + 1], `file://${process.cwd()}/`)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

// ycpp renders a map's keys sorted, so the finals are sorted the same way before being compared.
const sortKeys = value => {
  if (Array.isArray(value)) return value.map(sortKeys)
  if (value !== null && typeof value === 'object') {
    return Object.fromEntries(Object.keys(value).sort().map(key => [key, sortKeys(value[key])]))
  }
  return value
}

// A nested shared type shows up in a delta as a live Yjs type; this build reports it as the empty
// value a handle would be created from, so the expected delta says the same.
const plain = value => (value instanceof Y.AbstractType ? {} : value)
const deltaOf = delta =>
  delta.map(op => {
    if (op.insert === undefined) return op
    const insert = typeof op.insert === 'string' ? op.insert : op.insert.map(plain)
    return op.attributes === undefined ? { insert } : { insert, attributes: op.attributes }
  })
// YEvent.keys is a Map; the fixture keeps it as an object with the same insertion order.
const keysOf = event =>
  Object.fromEntries(
    [...event.keys].map(([key, change]) => [key, { action: change.action, oldValue: plain(change.oldValue) }])
  )

const kindOf = type => {
  if (type instanceof Y.Map) return 'map'
  if (type instanceof Y.Array) return 'array'
  return 'text'
}

const eventOf = event => {
  const out = { target: kindOf(event.target), path: event.path }
  if (out.target === 'map') out.keys = keysOf(event)
  else out.delta = deltaOf(event.delta)
  return out
}

// A target names a root type by string, a nested type in a map by {root, key}, or one element of a
// root array by {root, index}.
const typeOf = (doc, kind, target) => {
  if (typeof target === 'string') {
    if (kind === 'map') return doc.getMap(target)
    if (kind === 'array') return doc.getArray(target)
    return doc.getText(target)
  }
  const holder = target.key === undefined ? doc.getArray(target.root) : doc.getMap(target.root)
  const name = target.key === undefined ? target.index : target.key
  if (kind === 'map') return holder.get(name)
  if (kind === 'array') return holder.get(name)
  return holder.get(name)
}

const nestedType = kind => ({ map: new Y.Map(), array: new Y.Array(), text: new Y.Text() })[kind]

const runScenario = (scenario, scenarioIndex) => {
  const clients = Array.from({ length: scenario.peers }, (_, peer) => 8000 + scenarioIndex * 10 + peer)
  const docs = clients.map(clientID => {
    const doc = new Y.Doc({ gc: scenario.gc })
    doc.clientID = clientID
    return doc
  })
  const timeline = Array.from({ length: scenario.peers }, () => [])
  const originOf = transaction =>
    transaction.origin === null || transaction.origin === undefined ? null : String(transaction.origin)
  const observe = op => {
    const type = typeOf(docs[op.peer], op.kind, op.target)
    if (op.deep) {
      type.observeDeep((events, transaction) => {
        timeline[op.peer].push({ observer: op.label, origin: originOf(transaction), events: events.map(eventOf) })
      })
    } else {
      type.observe((event, transaction) => {
        timeline[op.peer].push({ observer: op.label, origin: originOf(transaction), events: [eventOf(event)] })
      })
    }
  }
  const run = op => {
    const doc = docs[op.peer]
    switch (op.do) {
      case 'observe':
        observe(op)
        break
      case 'map_set':
        typeOf(doc, 'map', op.target).set(op.key, op.value)
        break
      case 'map_delete':
        typeOf(doc, 'map', op.target).delete(op.key)
        break
      case 'map_create':
        typeOf(doc, 'map', op.target).set(op.key, nestedType(op.kind))
        break
      case 'array_insert':
        typeOf(doc, 'array', op.target).insert(op.index, op.values)
        break
      case 'array_insert_map': {
        const nested = new Y.Map()
        typeOf(doc, 'array', op.target).insert(op.index, [nested])
        for (const [key, value] of op.writes) nested.set(key, value)
        break
      }
      case 'array_insert_text': {
        const nested = new Y.Text()
        typeOf(doc, 'array', op.target).insert(op.index, [nested])
        nested.insert(0, op.text)
        break
      }
      case 'text_insert':
        typeOf(doc, 'text', op.target).insert(op.index, op.text)
        break
      case 'group':
        doc.transact(() => op.ops.forEach(run), op.origin)
        break
      case 'sync':
        Y.applyUpdate(docs[op.to], Y.encodeStateAsUpdate(docs[op.from]))
        break
      default:
        throw new Error(`unknown op ${op.do}`)
    }
  }
  for (const op of scenario.ops) run(op)
  const finals = docs.map(doc => ({
    map: JSON.stringify(sortKeys(doc.getMap('root').toJSON())),
    array: JSON.stringify(doc.getArray('a').toJSON()),
    text: JSON.stringify(doc.getText('t').toJSON()),
    state: hex(Y.encodeStateAsUpdate(doc))
  }))
  return { name: scenario.name, gc: scenario.gc, clients, ops: scenario.ops, timeline, finals }
}

const scenarios = [
  {
    // The root map event comes with the key that created the child; the child event has path ['inner'].
    name: 'a nested map and its parent',
    gc: false,
    peers: 1,
    ops: [
      { do: 'observe', peer: 0, label: 'p0-root-deep', deep: true, kind: 'map', target: 'root' },
      { do: 'observe', peer: 0, label: 'p0-root-shallow', deep: false, kind: 'map', target: 'root' },
      { do: 'map_create', peer: 0, target: 'root', key: 'inner', kind: 'map' },
      { do: 'observe', peer: 0, label: 'p0-inner-deep', deep: true, kind: 'map', target: { root: 'root', key: 'inner' } },
      { do: 'map_set', peer: 0, target: { root: 'root', key: 'inner' }, key: 'k', value: 1 },
      { do: 'map_set', peer: 0, target: { root: 'root', key: 'inner' }, key: 'k', value: 2 },
      { do: 'map_delete', peer: 0, target: { root: 'root', key: 'inner' }, key: 'k' }
    ]
  },
  {
    // A nested array reached through an array index reports the index, a map key reports the key.
    name: 'arrays nested in arrays and in maps',
    gc: false,
    peers: 1,
    ops: [
      { do: 'observe', peer: 0, label: 'p0-a-deep', deep: true, kind: 'array', target: 'a' },
      { do: 'observe', peer: 0, label: 'p0-a-shallow', deep: false, kind: 'array', target: 'a' },
      { do: 'array_insert', peer: 0, target: 'a', index: 0, values: ['head'] },
      { do: 'array_insert_map', peer: 0, target: 'a', index: 1, writes: [['x', 1]] },
      { do: 'map_set', peer: 0, target: { root: 'a', index: 1 }, key: 'later', value: 2 },
      { do: 'map_create', peer: 0, target: 'root', key: 'arr', kind: 'array' },
      { do: 'observe', peer: 0, label: 'p0-arr-deep', deep: true, kind: 'array', target: { root: 'root', key: 'arr' } },
      { do: 'array_insert', peer: 0, target: { root: 'root', key: 'arr' }, index: 0, values: [1, 2] },
      { do: 'array_insert', peer: 0, target: { root: 'root', key: 'arr' }, index: 1, values: ['mid'] },
      { do: 'array_insert_text', peer: 0, target: 'a', index: 2, text: 'hi' }
    ]
  },
  {
    // A text delta is the YText delta; a deep observer on the map sees the same delta at path ['txt'].
    name: 'text nested in a map',
    gc: false,
    peers: 1,
    ops: [
      { do: 'observe', peer: 0, label: 'p0-root-deep', deep: true, kind: 'map', target: 'root' },
      { do: 'map_create', peer: 0, target: 'root', key: 'txt', kind: 'text' },
      { do: 'observe', peer: 0, label: 'p0-txt-deep', deep: true, kind: 'text', target: { root: 'root', key: 'txt' } },
      { do: 'observe', peer: 0, label: 'p0-txt-shallow', deep: false, kind: 'text', target: { root: 'root', key: 'txt' } },
      { do: 'text_insert', peer: 0, target: { root: 'root', key: 'txt' }, index: 0, text: 'hey' },
      { do: 'text_insert', peer: 0, target: { root: 'root', key: 'txt' }, index: 0, text: 'o' }
    ]
  },
  {
    // One transaction changes four types: shallow observers run first, then the deep ones, and the
    // ancestor's events are sorted by path length. The origin reaches the observers unchanged.
    name: 'one transaction, shallow before deep, shorter paths first',
    gc: true,
    peers: 1,
    ops: [
      { do: 'map_create', peer: 0, target: 'root', key: 'inner', kind: 'map' },
      { do: 'map_create', peer: 0, target: 'root', key: 'arr', kind: 'array' },
      { do: 'array_insert_map', peer: 0, target: 'a', index: 0, writes: [['seed', 0]] },
      { do: 'observe', peer: 0, label: 'p0-root-deep', deep: true, kind: 'map', target: 'root' },
      { do: 'observe', peer: 0, label: 'p0-a-deep', deep: true, kind: 'array', target: 'a' },
      { do: 'observe', peer: 0, label: 'p0-root-shallow', deep: false, kind: 'map', target: 'root' },
      { do: 'observe', peer: 0, label: 'p0-a-shallow', deep: false, kind: 'array', target: 'a' },
      {
        do: 'group',
        peer: 0,
        origin: 'batch',
        ops: [
          { do: 'map_set', peer: 0, target: 'root', key: 'top', value: true },
          { do: 'map_set', peer: 0, target: { root: 'root', key: 'inner' }, key: 'deep', value: 1 },
          { do: 'array_insert', peer: 0, target: { root: 'root', key: 'arr' }, index: 0, values: ['x'] },
          { do: 'array_insert', peer: 0, target: 'a', index: 1, values: ['tail'] },
          { do: 'map_set', peer: 0, target: { root: 'a', index: 0 }, key: 'nested', value: 1 }
        ]
      }
    ]
  },
  {
    // A type added and deleted in the same transaction is not reported; a remote peer applying the
    // same update sees the same events, and a write on the remote peer reaches its own observers.
    name: 'a deleted target is filtered, local and remote',
    gc: false,
    peers: 2,
    ops: [
      {
        do: 'group',
        peer: 0,
        ops: [
          { do: 'observe', peer: 0, label: 'p0-root-deep', deep: true, kind: 'map', target: 'root' },
          { do: 'map_create', peer: 0, target: 'root', key: 'tmp', kind: 'map' },
          { do: 'observe', peer: 0, label: 'p0-tmp-deep', deep: true, kind: 'map', target: { root: 'root', key: 'tmp' } },
          { do: 'map_set', peer: 0, target: { root: 'root', key: 'tmp' }, key: 'gone', value: 1 },
          { do: 'map_set', peer: 0, target: 'root', key: 'kept', value: 2 },
          { do: 'map_delete', peer: 0, target: 'root', key: 'tmp' }
        ]
      },
      { do: 'observe', peer: 1, label: 'p1-root-deep', deep: true, kind: 'map', target: 'root' },
      { do: 'sync', from: 0, to: 1 },
      { do: 'map_set', peer: 1, target: 'root', key: 'from-peer-1', value: 3 }
    ]
  },
  {
    // addChangedTypeToTransaction reports a type only when its item predates the transaction: the
    // child created and written in one group is reported through its parent alone, and observers
    // registered on it while it is being created stay silent.
    name: 'a type created in its own transaction is not reported',
    gc: false,
    peers: 1,
    ops: [
      { do: 'observe', peer: 0, label: 'p0-root-deep', deep: true, kind: 'map', target: 'root' },
      { do: 'observe', peer: 0, label: 'p0-root-shallow', deep: false, kind: 'map', target: 'root' },
      {
        do: 'group',
        peer: 0,
        ops: [
          { do: 'map_create', peer: 0, target: 'root', key: 'inner', kind: 'map' },
          { do: 'observe', peer: 0, label: 'p0-inner-deep', deep: true, kind: 'map', target: { root: 'root', key: 'inner' } },
          { do: 'observe', peer: 0, label: 'p0-inner-shallow', deep: false, kind: 'map', target: { root: 'root', key: 'inner' } },
          { do: 'map_set', peer: 0, target: { root: 'root', key: 'inner' }, key: 'a', value: 1 }
        ]
      }
    ]
  },
  {
    // A type touched and then deleted by the same transaction keeps its registration but its
    // shallow observer is not called: Transaction.js skips a type whose item is deleted.
    name: 'a type deleted in its own transaction is not reported',
    gc: false,
    peers: 1,
    ops: [
      { do: 'map_create', peer: 0, target: 'root', key: 'child', kind: 'map' },
      { do: 'observe', peer: 0, label: 'p0-child-shallow', deep: false, kind: 'map', target: { root: 'root', key: 'child' } },
      { do: 'observe', peer: 0, label: 'p0-root-deep', deep: true, kind: 'map', target: 'root' },
      { do: 'observe', peer: 0, label: 'p0-root-shallow', deep: false, kind: 'map', target: 'root' },
      {
        do: 'group',
        peer: 0,
        ops: [
          { do: 'map_set', peer: 0, target: { root: 'root', key: 'child' }, key: 'k', value: 1 },
          { do: 'map_delete', peer: 0, target: 'root', key: 'child' }
        ]
      }
    ]
  },
  {
    // Shallow observers are called in transaction.changed order, the order the types were first
    // touched, not in the order they were registered: 'first' is registered second and called first.
    name: 'shallow observers run in first-touch order',
    gc: false,
    peers: 1,
    ops: [
      { do: 'observe', peer: 0, label: 'p0-second', deep: false, kind: 'map', target: 'second' },
      { do: 'observe', peer: 0, label: 'p0-first', deep: false, kind: 'map', target: 'first' },
      {
        do: 'group',
        peer: 0,
        ops: [
          { do: 'map_set', peer: 0, target: 'first', key: 'a', value: 1 },
          { do: 'map_set', peer: 0, target: 'second', key: 'b', value: 2 }
        ]
      }
    ]
  }
]

const version = JSON.parse(fs.readFileSync(new URL('./node_modules/yjs/package.json', import.meta.url))).version
const payload = { yjs: version, scenarios: scenarios.map(runScenario) }
fs.writeFileSync(out, `${JSON.stringify(payload, null, 1)}\n`)
console.log(`${out.pathname}: ${payload.scenarios.length} scenarios`)

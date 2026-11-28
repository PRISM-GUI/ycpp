// Generates tests/fixtures/snapshot.json: for scripted documents, the Yjs v1 and v2 encoding of a
// snapshot taken at fixed points, its state vector and delete set, and the snapshotContainsUpdate
// answers for the document's own updates. tests/test_snapshot.cpp replays the script and compares.
// Usage: node gen_snapshot.mjs [--out ../fixtures/snapshot.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

let out = new URL('../fixtures/snapshot.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  if (process.argv[index] === '--out') {
    out = new URL(process.argv[index + 1], `file://${process.cwd()}/`)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

const apply = (doc, op) => {
  switch (op.op) {
    case 'text.insert':
      doc.getText(op.root).insert(op.index, op.text)
      break
    case 'text.delete':
      doc.getText(op.root).delete(op.index, op.len)
      break
    case 'text.format':
      doc.getText(op.root).format(op.index, op.len, op.attributes)
      break
    case 'array.insert':
      doc.getArray(op.root).insert(op.index, op.values)
      break
    case 'array.delete':
      doc.getArray(op.root).delete(op.index, op.len)
      break
    case 'map.set':
      doc.getMap(op.root).set(op.key, op.value)
      break
    case 'map.delete':
      doc.getMap(op.root).delete(op.key)
      break
    case 'snapshot':
    case 'update':
      break
    default:
      throw new Error(`unknown op ${op.op}`)
  }
}

const describe = snapshot => ({
  v1: hex(Y.encodeSnapshot(snapshot)),
  v2: hex(Y.encodeSnapshotV2(snapshot)),
  sv: [...snapshot.sv.entries()],
  ds: [...snapshot.ds.clients.entries()].map(([client, ranges]) => [client, ranges.map(range => [range.clock, range.len])])
})

const fromHex = text => new Uint8Array(Buffer.from(text, 'hex'))

const runScenario = scenario => {
  const doc = new Y.Doc({ gc: scenario.gc })
  doc.clientID = scenario.client
  const snapshots = {}
  const live = {}
  const updates = {}
  for (const op of scenario.ops) {
    if (op.op === 'snapshot') {
      live[op.label] = Y.snapshot(doc)
      snapshots[op.label] = describe(live[op.label])
    } else if (op.op === 'update') {
      updates[op.label] = { v1: hex(Y.encodeStateAsUpdate(doc)), v2: hex(Y.encodeStateAsUpdateV2(doc)) }
    } else {
      apply(doc, op)
    }
  }
  const contains = scenario.contains.map(([snapLabel, updateLabel]) => [
    snapLabel, updateLabel,
    Y.snapshotContainsUpdate(live[snapLabel], fromHex(updates[updateLabel].v1))
  ])
  return { name: scenario.name, client: scenario.client, gc: scenario.gc, ops: scenario.ops, snapshots, updates, contains }
}

const scenarios = [
  {
    name: 'text with a delete, snapshots before and after',
    client: 6100,
    gc: false,
    ops: [
      { op: 'text.insert', root: 't', index: 0, text: 'hello world' },
      { op: 'snapshot', label: 'filled' },
      { op: 'update', label: 'filled' },
      { op: 'text.delete', root: 't', index: 5, len: 6 },
      { op: 'snapshot', label: 'trimmed' },
      { op: 'update', label: 'trimmed' },
      { op: 'text.insert', root: 't', index: 5, text: ' again' }
    ],
    contains: [
      ['filled', 'filled'],
      ['trimmed', 'filled'],
      ['filled', 'trimmed'],
      ['trimmed', 'trimmed']
    ]
  },
  {
    name: 'two clients, deletions on both',
    client: 6200,
    gc: false,
    ops: [
      { op: 'text.insert', root: 't', index: 0, text: 'abcdef' },
      { op: 'snapshot', label: 'one' },
      { op: 'array.insert', root: 'a', index: 0, values: [1, 2, 3] },
      { op: 'map.set', root: 'm', key: 'k', value: 'v' },
      { op: 'snapshot', label: 'two' },
      { op: 'text.delete', root: 't', index: 1, len: 2 },
      { op: 'array.delete', root: 'a', index: 1, len: 1 },
      { op: 'map.delete', root: 'm', key: 'k' },
      { op: 'update', label: 'three' },
      { op: 'snapshot', label: 'three' }
    ],
    contains: [
      ['one', 'three'],
      ['two', 'three'],
      ['three', 'three']
    ]
  },
  {
    name: 'formatted text: the formats are items too',
    client: 6300,
    gc: false,
    ops: [
      { op: 'text.insert', root: 't', index: 0, text: 'bold' },
      { op: 'text.format', root: 't', index: 0, len: 4, attributes: { bold: true } },
      { op: 'snapshot', label: 'bold' },
      { op: 'update', label: 'bold' },
      { op: 'text.delete', root: 't', index: 0, len: 4 },
      { op: 'snapshot', label: 'empty' }
    ],
    contains: [
      ['bold', 'bold'],
      ['empty', 'bold']
    ]
  }
]

const version = JSON.parse(fs.readFileSync(new URL('./node_modules/yjs/package.json', import.meta.url))).version
const payload = { yjs: version, scenarios: scenarios.map(runScenario) }
fs.writeFileSync(out, `${JSON.stringify(payload, null, 1)}\n`)
console.log(`${out.pathname}: ${payload.scenarios.length} scenarios`)

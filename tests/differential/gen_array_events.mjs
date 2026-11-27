// Generates tests/fixtures/array_events.json: scripted array sessions driven by Yjs, with the
// YArrayEvent delta of every transaction, replayed by tests/test_array.cpp. The script is fixed (no
// randomness) so a reader can follow an event back to the operation that caused it.
// Usage: node gen_array_events.mjs [--out ../fixtures/array_events.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

let out = new URL('../fixtures/array_events.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  if (process.argv[index] === '--out') {
    out = new URL(process.argv[index + 1], `file://${process.cwd()}/`)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

// A nested shared type shows up in a delta as a live Yjs type; this build reports it as the empty
// value a handle would be created from, so the expected delta says the same.
const plain = value => (value instanceof Y.AbstractType ? {} : value)
const deltaOf = delta => delta.map(op => (op.insert === undefined ? op : { insert: op.insert.map(plain) }))

const runScenario = (scenario, scenarioIndex) => {
  // Fixed client ids: the replay must produce the same bytes, and a doc's id is part of its state.
  const clients = Array.from({ length: scenario.peers }, (_, peer) => 4000 + scenarioIndex * 10 + peer)
  const docs = clients.map(clientID => {
    const doc = new Y.Doc({ gc: scenario.gc })
    doc.clientID = clientID
    return doc
  })
  const events = Array.from({ length: scenario.peers }, () => [])
  const record = (peer, event) => events[peer].push(deltaOf(event.delta))
  const arrayOf = (peer, target) => {
    if (target === 'a') return docs[peer].getArray('a')
    const box = docs[peer].getMap(target.root)
    return box.get(target.key)
  }
  for (const op of scenario.ops) {
    const doc = docs[op.peer]
    switch (op.do) {
      case 'insert':
        arrayOf(op.peer, op.target).insert(op.index, op.values)
        break
      case 'erase':
        arrayOf(op.peer, op.target).delete(op.index, op.len)
        break
      case 'insert_map': {
        const nested = new Y.Map()
        doc.getArray('a').insert(op.index, [nested])
        for (const [key, value] of op.writes) nested.set(key, value)
        break
      }
      case 'insert_text': {
        const nested = new Y.Text()
        doc.getArray('a').insert(op.index, [nested])
        nested.insert(0, op.text)
        break
      }
      case 'insert_array': {
        const nested = new Y.Array()
        doc.getArray('a').insert(op.index, [nested])
        nested.insert(0, op.values)
        break
      }
      case 'observe':
        arrayOf(op.peer, op.target).observe(event => record(op.peer, event))
        break
      case 'map_array':
        doc.getMap(op.root).set(op.key, new Y.Array())
        doc.getMap(op.root).get(op.key).insert(0, op.values)
        break
      case 'map_text':
        doc.getMap(op.root).set(op.key, new Y.Text())
        doc.getMap(op.root).get(op.key).insert(0, op.text)
        break
      case 'sync':
        Y.applyUpdate(docs[op.to], Y.encodeStateAsUpdate(docs[op.from]))
        break
      default:
        throw new Error(`unknown op ${op.do}`)
    }
  }
  const finals = docs.map(doc => ({
    array: JSON.stringify(doc.getArray('a').toJSON()),
    map: JSON.stringify(doc.getMap('root').toJSON()),
    state: hex(Y.encodeStateAsUpdate(doc))
  }))
  return { name: scenario.name, gc: scenario.gc, clients, ops: scenario.ops, events, finals }
}

const scenarios = [
  {
    name: 'local inserts, an erase and a remote apply',
    gc: false,
    peers: 2,
    ops: [
      { do: 'observe', peer: 0, target: 'a' },
      { do: 'observe', peer: 1, target: 'a' },
      { do: 'insert', peer: 0, target: 'a', index: 0, values: [1, 'x', true] },
      { do: 'insert', peer: 0, target: 'a', index: 3, values: [null] },
      { do: 'erase', peer: 0, target: 'a', index: 1, len: 1 },
      { do: 'insert', peer: 0, target: 'a', index: 1, values: ['y'] },
      { do: 'sync', from: 0, to: 1 },
      { do: 'insert', peer: 1, target: 'a', index: 0, values: [false] },
      { do: 'sync', from: 1, to: 0 }
    ]
  },
  {
    name: 'typed elements inserted at an index',
    gc: false,
    peers: 2,
    ops: [
      { do: 'observe', peer: 0, target: 'a' },
      { do: 'observe', peer: 1, target: 'a' },
      { do: 'insert_map', peer: 0, index: 0, writes: [['k', 1]] },
      { do: 'insert_text', peer: 0, index: 1, text: 'hi' },
      { do: 'insert_array', peer: 0, index: 2, values: [1, 2] },
      { do: 'insert', peer: 0, target: 'a', index: 3, values: ['tail'] },
      { do: 'sync', from: 0, to: 1 }
    ]
  },
  {
    // Markers recorded on the right half of a split item, then shifted by a nested insert in the
    // middle: every later insert has to land where Yjs puts it.
    name: 'search markers survive a nested insert in front of them',
    gc: false,
    peers: 2,
    ops: [
      { do: 'observe', peer: 0, target: 'a' },
      { do: 'insert', peer: 0, target: 'a', index: 0, values: Array.from({ length: 30 }, (_, i) => i) },
      { do: 'sync', from: 0, to: 1 },
      { do: 'insert', peer: 1, target: 'a', index: 15, values: ['mid'] },
      { do: 'sync', from: 1, to: 0 },
      { do: 'insert', peer: 0, target: 'a', index: 20, values: ['a'] },
      { do: 'insert', peer: 0, target: 'a', index: 25, values: ['b'] },
      { do: 'insert', peer: 0, target: 'a', index: 28, values: ['c'] },
      { do: 'insert_map', peer: 0, index: 8, writes: [['k', 1]] },
      { do: 'insert', peer: 0, target: 'a', index: 26, values: ['d'] },
      { do: 'insert', peer: 0, target: 'a', index: 29, values: ['e'] },
      { do: 'sync', from: 0, to: 1 }
    ]
  },
  {
    name: 'map child array and text written on both peers',
    gc: true,
    peers: 2,
    ops: [
      { do: 'map_array', peer: 0, root: 'root', key: 'arr', values: [1, 2] },
      { do: 'map_text', peer: 0, root: 'root', key: 'txt', text: 'hey' },
      { do: 'sync', from: 0, to: 1 },
      { do: 'observe', peer: 0, target: { root: 'root', key: 'arr' } },
      { do: 'observe', peer: 1, target: { root: 'root', key: 'arr' } },
      { do: 'insert', peer: 1, target: { root: 'root', key: 'arr' }, index: 1, values: [9] },
      { do: 'sync', from: 1, to: 0 },
      { do: 'erase', peer: 0, target: { root: 'root', key: 'arr' }, index: 0, len: 1 },
      { do: 'sync', from: 0, to: 1 }
    ]
  }
]

const version = JSON.parse(fs.readFileSync(new URL('./node_modules/yjs/package.json', import.meta.url))).version
const payload = { yjs: version, scenarios: scenarios.map((scenario, index) => runScenario(scenario, index)) }
fs.writeFileSync(out, `${JSON.stringify(payload, null, 1)}\n`)
console.log(`${out.pathname}: ${payload.scenarios.length} scenarios`)

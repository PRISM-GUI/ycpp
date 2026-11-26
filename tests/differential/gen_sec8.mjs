// Fixtures for .superpowers/task-sec-fixes-8.md: a delete range that starts inside a collected
// struct, and a long run of single key transactions that Yjs collapses during cleanup.
import * as fs from 'node:fs'
import * as encoding from 'lib0/encoding'
import * as Y from 'yjs'

const hex = bytes => Buffer.from(bytes).toString('hex')

const doc = (id, gc = true) => {
  const document = new Y.Doc()
  document.clientID = id
  document.gc = gc
  return document
}

const stateOf = document => ({
  state: hex(Y.encodeStateAsUpdate(document)),
  state_vector: hex(Y.encodeStateVector(document)),
  json: hex(Buffer.from(JSON.stringify(document.getMap('root').toJSON())))
})

// client 5 owns a collected struct covering clocks 0..1 and two live items at clocks 2 and 3.
// The delete range starts at clock 1, inside the collected struct.
const collectedThenLive = () => {
  const encoder = encoding.createEncoder()
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarUint(encoder, 3)
  encoding.writeVarUint(encoder, 5)
  encoding.writeVarUint(encoder, 0)
  encoding.writeUint8(encoder, 0)
  encoding.writeVarUint(encoder, 2)
  for (const [key, value] of [['a', 1], ['b', 2]]) {
    encoding.writeUint8(encoder, 0x28)
    encoding.writeVarUint(encoder, 1)
    encoding.writeVarString(encoder, 'root')
    encoding.writeVarString(encoder, key)
    encoding.writeVarUint(encoder, 1)
    encoding.writeAny(encoder, value)
  }
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarUint(encoder, 5)
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarUint(encoder, 3)
  return encoding.toUint8Array(encoder)
}

const gcSpanDelete = () => {
  const update = collectedThenLive()
  const target = doc(9)
  Y.applyUpdate(target, update)
  return {
    name: 'gc_span_delete',
    update: hex(update),
    ...stateOf(target)
  }
}

const manySets = () => {
  const target = doc(161)
  const map = target.getMap('root')
  for (let value = 0; value < 20000; value++) {
    map.set('k', value)
  }
  return {
    name: 'many_sets',
    update: '',
    ...stateOf(target)
  }
}

const cases = [gcSpanDelete(), manySets()]
const lines = cases.map(item => JSON.stringify(item)).join('\n')
fs.writeFileSync(
  new URL('../fixtures/sec8.json', import.meta.url),
  `{\n  "yjs": "13.6.33",\n  "cases": [\n${lines}\n  ]\n}\n`
)
console.log(`wrote ${cases.length} cases`)

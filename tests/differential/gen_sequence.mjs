// Generates tests/fixtures/sequence.json: what Yjs's Y.Array does for the list core tests/test_sequence.cpp
// replays (random insert/delete, a long append run for the search markers, get/slice samples).
import * as fs from 'node:fs'
import * as Y from 'yjs'

const doc = (id, gc = true) => {
  const document = new Y.Doc()
  document.clientID = id
  document.gc = gc
  return document
}

const hex = bytes => Buffer.from(bytes).toString('hex')
const jsonHex = value => hex(Buffer.from(JSON.stringify(value), 'utf8'))

// A deterministic stream so the fixture is reproducible from the seed alone.
const mulberry32 = seed => () => {
  seed = (seed + 0x6d2b79f5) | 0
  let t = seed
  t = Math.imul(t ^ (t >>> 15), t | 1)
  t ^= t + Math.imul(t ^ (t >>> 7), t | 61)
  return ((t ^ (t >>> 14)) >>> 0) / 4294967296
}

const pool = [
  1,
  2.5,
  -7,
  'text',
  'a longer string value',
  '',
  true,
  false,
  null,
  [1, 'two', false],
  { a: 1, b: [true, null] },
]

const pick = (random, items) => items[Math.floor(random() * items.length)]

const stateOf = (document, array) => ({
  json: jsonHex(array.toJSON()),
  state: hex(Y.encodeStateAsUpdate(document)),
  state_vector: hex(Y.encodeStateVector(document)),
})

const randomOps = () => {
  const random = mulberry32(7)
  const document = doc(100)
  const array = document.getArray('root')
  const ops = []
  for (let step = 0; step < 200; step++) {
    if (array.length > 0 && random() < 0.4) {
      const index = Math.floor(random() * array.length)
      const length = 1 + Math.floor(random() * Math.min(3, array.length - index))
      array.delete(index, length)
      ops.push({ kind: 'delete', index, length, len: array.length, json: jsonHex(array.toJSON()) })
    } else {
      const index = Math.floor(random() * (array.length + 1))
      const count = 1 + Math.floor(random() * 3)
      const values = []
      for (let i = 0; i < count; i++) {
        values.push(pick(random, pool))
      }
      array.insert(index, values)
      ops.push({ kind: 'insert', index, values, len: array.length, json: jsonHex(array.toJSON()) })
    }
  }
  const gets = []
  for (const index of [0, 1, Math.floor(array.length / 2), array.length - 1]) {
    gets.push({ index, value: jsonHex(array.get(index)) })
  }
  const slices = []
  for (const [start, end] of [[0, 3], [2, 7], [-4, -1], [5, 100], [-100, 2], [3, 3]]) {
    slices.push({ start, end, json: jsonHex(array.slice(start, end)) })
  }
  return { name: 'random_ops', ops, gets, slices, ...stateOf(document, array) }
}

const appendRun = () => {
  const document = doc(101)
  const array = document.getArray('root')
  const index = []
  for (let value = 0; value < 2000; value++) {
    array.push([value])
    index.push(value)
  }
  const slices = []
  for (const [start, end] of [[0, 5], [10, 12], [-3, -1], [1990, 2000]]) {
    slices.push({ start, end, json: jsonHex(array.slice(start, end)) })
  }
  return {
    name: 'append_run',
    ops: [],
    index,
    gets: [{ index: 0, value: jsonHex(array.get(0)) }, { index: 1999, value: jsonHex(array.get(1999)) }],
    slices,
    ...stateOf(document, array),
  }
}

const binaryValues = () => {
  const document = doc(102)
  const array = document.getArray('root')
  array.insert(0, [1, new Uint8Array([1, 2, 255]), 'after'])
  array.insert(1, [new Uint8Array([])])
  return {
    name: 'binary_values',
    ops: [],
    gets: [0, 1, 2, 3].map(index => ({ index, value: jsonHex(array.get(index)) })),
    slices: [{ start: 0, end: 4, json: jsonHex(array.slice(0, 4)) }],
    ...stateOf(document, array),
  }
}

const cases = [randomOps(), appendRun(), binaryValues()]
const lines = cases.map(entry => JSON.stringify(entry))
fs.writeFileSync(
  new URL('../fixtures/sequence.json', import.meta.url),
  `{\n  "yjs": "13.6.33",\n  "cases": [\n${lines.join(',\n')}\n  ]\n}\n`,
)

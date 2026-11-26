// Runs peers through yjs and records, per scenario, the updates to deliver plus the converged
// document's state, state vector and root map JSON. Updates and JSON are hex so the C++ side can
// read them without an escaping-aware parser, and map keys are sorted so JSON compares exactly.
// Run from anywhere: node tests/differential/gen_integrate.mjs
import { writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

import * as Y from 'yjs'

const here = dirname(fileURLToPath(import.meta.url))
const fixturePath = join(here, '..', 'fixtures', 'integrate.json')

const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('')
const text = value => hex(new TextEncoder().encode(value))

const doc = (id, gc = true) => {
  const document = new Y.Doc()
  document.clientID = id
  document.gc = gc
  return document
}

const sortedKeys = value => {
  if (Array.isArray(value)) {
    return value.map(sortedKeys)
  }
  if (value === null || typeof value !== 'object') {
    return value
  }
  return Object.fromEntries(
    Object.entries(value)
      .sort(([left], [right]) => (left < right ? -1 : 1))
      .map(([key, item]) => [key, sortedKeys(item)])
  )
}

const scenario = (name, updates, converged) => ({
  name,
  gc: converged.gc,
  updates: updates.map(hex).join(','),
  state: hex(Y.encodeStateAsUpdate(converged)),
  state_vector: hex(Y.encodeStateVector(converged)),
  json: text(JSON.stringify(sortedKeys(converged.getMap('root').toJSON())))
})

const concurrentSet = () => {
  const one = doc(21)
  const two = doc(22)
  one.getMap('root').set('k', 'from-21')
  two.getMap('root').set('k', 'from-22')
  const first = Y.encodeStateAsUpdate(one)
  const second = Y.encodeStateAsUpdate(two)
  const converged = doc(23)
  Y.applyUpdate(converged, first)
  Y.applyUpdate(converged, second)
  return scenario('concurrent_set', [first, second], converged)
}

const outOfOrder = () => {
  const one = doc(31)
  const two = doc(32)
  const three = doc(33)
  one.getMap('root').set('a', 1)
  two.getMap('root').set('b', true)
  three.getMap('root').set('c', 'three')
  const first = Y.encodeStateAsUpdate(one)
  const second = Y.encodeStateAsUpdate(two)
  const third = Y.encodeStateAsUpdate(three)
  const converged = doc(34)
  for (const update of [third, first, second]) {
    Y.applyUpdate(converged, update)
  }
  return scenario('out_of_order', [third, first, second], converged)
}

const duplicateDelivery = () => {
  const one = doc(35)
  one.getMap('root').set('a', 1)
  const first = Y.encodeStateAsUpdate(one)
  one.getMap('root').set('b', 2)
  const second = Y.encodeStateAsUpdate(one)
  const converged = doc(36)
  Y.applyUpdate(converged, first)
  Y.applyUpdate(converged, first)
  Y.applyUpdate(converged, second)
  Y.applyUpdate(converged, second)
  return scenario('duplicate', [first, second], converged)
}

const deletion = (name, gc) => {
  const one = doc(41, gc)
  const map = one.getMap('root')
  map.set('a', 1)
  map.set('b', 'two')
  const nested = new Y.Map()
  map.set('nested', nested)
  nested.set('inner', 'value')
  const first = Y.encodeStateAsUpdate(one)
  const two = doc(42, gc)
  Y.applyUpdate(two, first)
  two.getMap('root').delete('a')
  two.getMap('root').delete('nested')
  const second = Y.encodeStateAsUpdate(two)
  const converged = doc(43, gc)
  Y.applyUpdate(converged, first)
  Y.applyUpdate(converged, second)
  return scenario(name, [first, second], converged)
}

const emojiDelete = () => {
  const one = doc(51)
  one.getText('text').insert(0, 'a😀b')
  const first = Y.encodeStateAsUpdate(one)
  const two = doc(52)
  Y.applyUpdate(two, first)
  two.getText('text').delete(1, 2)
  const second = Y.encodeStateAsUpdate(two)
  const converged = doc(53)
  Y.applyUpdate(converged, first)
  Y.applyUpdate(converged, second)
  return scenario('emoji_delete', [first, second], converged)
}

const pending = () => {
  const one = doc(61)
  const text = one.getText('text')
  text.insert(0, 'abc')
  const first = Y.encodeStateAsUpdate(one)
  const stateAfterFirst = Y.encodeStateVector(one)
  text.insert(3, 'def')
  // Contains only the second item, whose origin is the first one: it cannot apply on its own.
  const second = Y.encodeStateAsUpdate(one, stateAfterFirst)
  const converged = doc(62)
  Y.applyUpdate(converged, second)
  Y.applyUpdate(converged, first)
  return scenario('pending', [second, first], converged)
}

const scenarios = [
  concurrentSet(),
  outOfOrder(),
  duplicateDelivery(),
  deletion('deletes_gc_on', true),
  deletion('deletes_gc_off', false),
  emojiDelete(),
  pending()
]

writeFileSync(
  fixturePath,
  `{\n  "yjs": "13.6.33",\n  "scenarios": [\n${scenarios.map(entry => JSON.stringify(entry)).join(',\n')}\n  ]\n}\n`
)
for (const entry of scenarios) {
  console.log(`${entry.name}: ${entry.updates.split(',').length} updates, state ${entry.state.length / 2} bytes`)
}

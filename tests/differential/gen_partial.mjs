// Records what Yjs sends a peer whose state vector points inside a struct: the whole document, the
// peer's state vector and the update it earns. Slice points are picked so that a String, an Any, a
// deleted run and a merged GC struct all get cut. Run from anywhere:
// node tests/differential/gen_partial.mjs
import { writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

import * as Y from 'yjs'
import * as encoding from 'lib0/encoding'

const here = dirname(fileURLToPath(import.meta.url))
const fixturePath = join(here, '..', 'fixtures', 'partial.json')

const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('')

const doc = id => {
  const document = new Y.Doc()
  document.clientID = id
  return document
}

// The state vector wire format: varuint count, then client/clock varuints.
const stateVector = entries => {
  const encoder = encoding.createEncoder()
  encoding.writeVarUint(encoder, entries.length)
  for (const [client, clock] of entries) {
    encoding.writeVarUint(encoder, client)
    encoding.writeVarUint(encoder, clock)
  }
  return encoding.toUint8Array(encoder)
}

const midOfGc = document => {
  for (const [client, structs] of document.store.clients) {
    for (const struct of structs) {
      if (struct.constructor.name === 'GC' && struct.length > 1) {
        return [client, struct.id.clock + 1]
      }
    }
  }
  throw new Error('expected a merged GC struct')
}

const partial = (name, document, entries) => ({
  name,
  base: hex(Y.encodeStateAsUpdate(document)),
  state: hex(stateVector(entries)),
  expected: hex(Y.encodeStateAsUpdate(document, stateVector(entries)))
})

const textSlice = () => {
  const document = doc(71)
  document.getText('text').insert(0, 'hello')
  return partial('text_slice', document, [[71, 2]])
}

const anySlice = () => {
  const document = doc(72)
  document.getArray('root').insert(0, [1, 'two', true, null])
  return partial('any_slice', document, [[72, 2]])
}

const deletedSlice = () => {
  const document = doc(73)
  document.getText('text').insert(0, 'hello')
  document.getText('text').delete(1, 3)
  return partial('deleted_slice', document, [[73, 2]])
}

const gcSlice = () => {
  const document = doc(74)
  const map = document.getMap('root')
  const nested = new Y.Map()
  map.set('nested', nested)
  nested.set('x', 1)
  nested.set('y', 2)
  nested.set('z', 3)
  // Deleting the key deletes the nested map's children, which gc turns into adjacent GC structs.
  map.delete('nested')
  return partial('gc_slice', document, [midOfGc(document)])
}

const cases = [textSlice(), anySlice(), deletedSlice(), gcSlice()]

writeFileSync(
  fixturePath,
  `{\n  "yjs": "13.6.33",\n  "cases": [\n${cases.map(entry => JSON.stringify(entry)).join(',\n')}\n  ]\n}\n`
)
for (const entry of cases) {
  console.log(`${entry.name}: base ${entry.base.length / 2} bytes, update ${entry.expected.length / 2} bytes`)
}

// Generates tests/fixtures/review3.json: the scenarios the review-3 findings describe, replayed by
// yjs itself so the expected bytes are the reference implementation's.
import * as fs from 'node:fs'
import * as encoding from 'lib0/encoding'
import * as Y from 'yjs'

const doc = (id, gc = true) => {
  const document = new Y.Doc()
  document.clientID = id
  document.gc = gc
  return document
}

const hex = bytes => Buffer.from(bytes).toString('hex')
const textHex = text => hex(Buffer.from(text, 'utf8'))

const stateOf = document => ({
  state: hex(Y.encodeStateAsUpdate(document)),
  state_vector: hex(Y.encodeStateVector(document))
})

// Finding 1: B inserts inside the surrogate pair A wrote at clocks 1-2.
const surrogateSplit = () => {
  const a = doc(101)
  a.getText('t').insert(0, 'a😀b')
  const first = Y.encodeStateAsUpdate(a)
  const b = doc(102)
  Y.applyUpdate(b, first)
  b.getText('t').insert(2, 'x')
  const second = Y.encodeStateAsUpdate(b)
  const converged = doc(103)
  Y.applyUpdate(converged, first)
  Y.applyUpdate(converged, second)
  return {
    name: 'surrogate_split',
    updates: `${hex(first)},${hex(second)}`,
    text: textHex(converged.getText('t').toString()),
    ...stateOf(converged)
  }
}

// Finding 2: B GCs a nested text by deleting the map that holds it, so its clocks become GC
// structs; C, which never saw the delete, then inserts into that text. The items C adds have their
// origin inside B's GC range.
const gcNeighbour = () => {
  const a = doc(111)
  const map = a.getMap('root')
  const nested = new Y.Map()
  map.set('m', nested)
  const text = new Y.Text()
  nested.set('t', text)
  text.insert(0, 'abc')
  const first = Y.encodeStateAsUpdate(a)
  const b = doc(112)
  Y.applyUpdate(b, first)
  // The delete has to travel as an update too, or no peer could ever replay this store.
  const emitted = []
  b.on('update', update => { emitted.push(hex(update)) })
  b.getMap('root').delete('m')
  const c = doc(113)
  Y.applyUpdate(c, first)
  c.getMap('root').get('m').get('t').insert(1, 'x')
  c.getMap('root').get('m').get('t').insert(1, 'y')
  const second = Y.encodeStateAsUpdate(c, Y.encodeStateVector(b))
  Y.applyUpdate(b, second)
  return {
    name: 'gc_neighbour',
    updates: `${hex(first)},${emitted.join(',')},${hex(second)}`,
    ...stateOf(b)
  }
}

// Finding 3: the update a receiver emits carries only what that transaction added.
const applySuperset = () => {
  const a = doc(121)
  const map = a.getMap('root')
  map.set('a', 1)
  const first = Y.encodeStateAsUpdate(a)
  map.set('b', 2)
  const superset = Y.encodeStateAsUpdate(a)
  const b = doc(122)
  Y.applyUpdate(b, first)
  const emitted = []
  b.on('update', update => { emitted.push(hex(update)) })
  Y.applyUpdate(b, superset)
  return {
    name: 'apply_superset',
    updates: `${hex(first)},${hex(superset)}`,
    emitted: emitted.join(','),
    ...stateOf(b)
  }
}

// Finding 3, the discriminating shape: the store already holds a delete range from an earlier
// transaction, so an emitted update that copies the store's delete set differs from yjs's.
const emittedDeleteSet = () => {
  const a = doc(123)
  const map = a.getMap('root')
  map.set('x', 1)
  map.set('a', 1)
  map.delete('x')
  const first = Y.encodeStateAsUpdate(a)
  const b = doc(124)
  Y.applyUpdate(b, first)
  const emitted = []
  b.on('update', update => { emitted.push(hex(update)) })
  a.transact(() => {
    map.delete('a')
    map.set('c', 3)
  })
  const second = Y.encodeStateAsUpdate(a, Y.encodeStateVector(b))
  Y.applyUpdate(b, second)
  return {
    name: 'emitted_delete',
    updates: `${hex(first)},${hex(second)}`,
    emitted: emitted.join(','),
    ...stateOf(b)
  }
}

// Finding 4: an update whose struct is ContentDeleted but whose delete set is empty.
const deletedContent = () => {
  const encoder = new encoding.Encoder()
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarUint(encoder, 131)
  encoding.writeVarUint(encoder, 0)
  encoding.writeUint8(encoder, 0x21)
  encoding.writeVarUint(encoder, 1)
  encoding.writeVarString(encoder, 'root')
  encoding.writeVarString(encoder, 'k')
  encoding.writeVarUint(encoder, 2)
  encoding.writeVarUint(encoder, 0)
  const update = encoding.toUint8Array(encoder)
  const target = doc(132)
  Y.applyUpdate(target, update)
  return {
    name: 'deleted_content',
    updates: hex(update),
    has: String(target.getMap('root').has('k')),
    json: textHex(JSON.stringify(target.getMap('root').toJSON())),
    ...stateOf(target)
  }
}

// Finding 5: two peers insert at the same origin over a multi-clock struct, so case 2 has to
// resolve the visited struct that *contains* the origin clock.
const yataCase2 = () => {
  const a = doc(141)
  a.getText('t').insert(0, 'abc')
  const base = Y.encodeStateAsUpdate(a)
  const b = doc(142)
  Y.applyUpdate(b, base)
  b.getText('t').insert(1, 'XY')
  const c = doc(143)
  Y.applyUpdate(c, base)
  c.getText('t').insert(1, 'z')
  const fromB = Y.encodeStateAsUpdate(b, Y.encodeStateVector(a))
  const fromC = Y.encodeStateAsUpdate(c, Y.encodeStateVector(a))
  const converged = doc(144)
  Y.applyUpdate(converged, base)
  Y.applyUpdate(converged, fromB)
  Y.applyUpdate(converged, fromC)
  return {
    name: 'yata_case2',
    updates: `${hex(base)},${hex(fromB)},${hex(fromC)}`,
    text: textHex(converged.getText('t').toString()),
    ...stateOf(converged)
  }
}

const cases = [surrogateSplit(), gcNeighbour(), applySuperset(), emittedDeleteSet(), deletedContent(), yataCase2()]

const lines = cases.map(value => JSON.stringify(value))
const body = `{\n  "yjs": "13.6.33",\n  "cases": [\n${lines.join('\n')}\n  ]\n}\n`
fs.writeFileSync(new URL('../fixtures/review3.json', import.meta.url), body)

// Writes tests/fixtures/v2/manifest.json: Yjs 13.6 update v2 bytes next to the v1 bytes of the same
// document, so tests/test_update_v2.cpp can compare encoding, conversion and merging byte for byte.
// Run from anywhere: node tests/differential/gen_v2.mjs
import { mkdirSync, writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

import * as Y from 'yjs'
import * as encoding from 'lib0/encoding'

const here = dirname(fileURLToPath(import.meta.url))
const directory = join(here, '..', 'fixtures', 'v2')
mkdirSync(directory, { recursive: true })

const doc = (clientId, options = {}) => {
  const document = new Y.Doc(options)
  document.clientID = clientId
  return document
}

const hex = bytes => Buffer.from(bytes).toString('hex')
const stateVector = document => hex(Y.encodeStateVector(document))

const mapDocument = () => {
  const document = doc(1)
  const map = document.getMap('root')
  map.set('string', 'hello')
  map.set('number', 42)
  map.set('negative', -7)
  map.set('real', 0.5)
  map.set('flag', true)
  map.set('nothing', null)
  map.set('nested', new Y.Map())
  map.get('nested').set('inner', 'value')
  const array = new Y.Array()
  map.set('list', array)
  array.push(['a', 1])
  map.set('temporary', 'gone')
  map.delete('temporary')
  return document
}

const arrayDocument = () => {
  const document = doc(2)
  const array = document.getArray('root')
  array.push(['text', 1, -2, 0.25, true, null])
  array.insert(1, [{ nested: 'object' }, [1, 2]])
  array.delete(0, 2)
  array.push(['tail'])
  array.delete(0, 1)
  return document
}

const textDocument = () => {
  const document = doc(3)
  const text = document.getText('root')
  text.insert(0, 'hello world')
  text.format(0, 5, { bold: true })
  text.insert(5, ' plain', { italic: true })
  text.insertEmbed(0, { type: 'image', src: 'cat.png' })
  text.insert(text.length, ' 🙂')
  text.format(0, 2, { bold: null })
  text.delete(2, 3)
  return document
}

const deletedDocument = () => {
  const document = doc(4, { gc: false })
  const map = document.getMap('root')
  map.set('kept', 1)
  map.set('dropped', 2)
  map.delete('dropped')
  return document
}

const multiClientDocument = () => {
  const first = doc(5)
  const second = doc(6)
  first.getMap('root').set('one', 1)
  Y.applyUpdate(second, Y.encodeStateAsUpdate(first))
  second.getMap('root').set('two', 2)
  second.getArray('list').push([3, 4])
  Y.applyUpdate(first, Y.encodeStateAsUpdate(second))
  return first
}

const pendingDocuments = () => {
  const document = doc(7)
  const map = document.getMap('root')
  map.set('key', 'first')
  const first = Y.encodeStateAsUpdate(document)
  const before = Y.encodeStateVector(document)
  map.set('key', 'second')
  return {
    firstV1: first,
    secondV1: Y.encodeStateAsUpdate(document, before),
    secondV2: Y.encodeStateAsUpdateV2(document, before),
    fullV1: Y.encodeStateAsUpdate(document)
  }
}

const cases = [mapDocument, arrayDocument, textDocument, deletedDocument, multiClientDocument].map(
  (build, index) => {
    const document = build()
    const v2 = Y.encodeStateAsUpdateV2(document)
    return {
      name: build.name,
      gc: document.gc,
      v1: hex(Y.encodeStateAsUpdate(document)),
      v2: hex(v2),
      state: stateVector(document),
      sv: hex(Y.encodeStateVectorFromUpdateV2(v2))
    }
  }
)

const partialDocument = () => {
  const document = doc(8)
  const map = document.getMap('root')
  map.set('first', 'one')
  const state = Y.encodeStateVector(document)
  map.set('second', 'two')
  map.set('third', 3)
  return {
    name: 'partial',
    base: hex(Y.encodeStateAsUpdate(document)),
    state: hex(state),
    expected: hex(Y.encodeStateAsUpdateV2(document, state))
  }
}

const pending = () => {
  const { firstV1, secondV1, secondV2, fullV1 } = pendingDocuments()
  const merged = Y.mergeUpdatesV2([secondV2, Y.convertUpdateFormatV1ToV2(firstV1)])
  return {
    case: {
      name: 'pending',
      first: hex(firstV1),
      second: hex(secondV2),
      second_v1: hex(secondV1),
      full: hex(fullV1)
    },
    merged: { name: 'pending', sources: [hex(secondV2), hex(Y.convertUpdateFormatV1ToV2(firstV1))], v2: hex(merged) }
  }
}

const mergedClients = () => {
  const first = mapDocument()
  const second = arrayDocument()
  const sources = [hex(Y.encodeStateAsUpdateV2(first)), hex(Y.encodeStateAsUpdateV2(second))]
  return { name: 'two clients', sources, v2: hex(Y.mergeUpdatesV2(sources.map(value => Buffer.from(value, 'hex')))) }
}

const manifest = {
  cases,
  partial: [partialDocument()],
  pending: [pending().case],
  merged: [pending().merged, mergedClients()]
}

writeFileSync(join(directory, 'manifest.json'), JSON.stringify(manifest, null, 2) + '\n')
console.log(`wrote ${cases.length} cases to ${join(directory, 'manifest.json')}`)

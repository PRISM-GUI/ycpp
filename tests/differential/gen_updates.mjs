// Writes tests/fixtures/updates/*.bin and manifest.json: Yjs 13.6 v1 updates covering every content
// kind, GC and Skip structs, several clients.
// Run from anywhere: node tests/differential/gen_updates.mjs
//
// Content JSON and Content Deleted are not reachable from the current Yjs API: nothing constructs
// them, readContentJSON/readContentDeleted only exist to read updates written by older versions.
import { mkdirSync, writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

import * as Y from 'yjs'
import * as encoding from 'lib0/encoding'

const here = dirname(fileURLToPath(import.meta.url))
const directory = join(here, '..', 'fixtures', 'updates')
mkdirSync(directory, { recursive: true })

const contentNames = new Map([
  [1, 'deleted'],
  [2, 'json'],
  [3, 'binary'],
  [4, 'string'],
  [5, 'embed'],
  [6, 'format'],
  [7, 'type'],
  [8, 'any'],
  [9, 'doc']
])

const doc = clientId => {
  const document = new Y.Doc()
  document.clientID = clientId
  return document
}

const describe = (name, bytes) => {
  const { structs, ds } = Y.decodeUpdate(bytes)
  const contents = new Set()
  const clients = new Set()
  let gc = 0
  let skip = 0
  for (const struct of structs) {
    clients.add(struct.id.client)
    if (struct instanceof Y.GC) {
      gc++
      contents.add('gc')
    } else if (struct instanceof Y.Skip) {
      skip++
      contents.add('skip')
    } else {
      contents.add(contentNames.get(struct.content.getRef()))
    }
  }
  let deletes = 0
  for (const items of ds.clients.values()) {
    deletes += items.length
  }
  return {
    name,
    file: `${name}.bin`,
    bytes: bytes.length,
    clients: clients.size,
    structs: structs.length,
    contents: [...contents].sort().join(','),
    gc,
    skip,
    deletes
  }
}

const anyValues = () => {
  const document = doc(1)
  const map = document.getMap('root')
  map.set('number', 42)
  map.set('negative', -7)
  map.set('real', 0.5)
  map.set('big', 1099511627783n)
  map.set('flag', false)
  map.set('null', null)
  map.set('text', 'plain')
  return Y.encodeStateAsUpdate(document)
}

const binaryValue = () => {
  const document = doc(2)
  document.getMap('root').set('blob', new Uint8Array([0, 1, 2, 255]))
  return Y.encodeStateAsUpdate(document)
}

const embeddedTypes = () => {
  const document = doc(3)
  const map = document.getMap('root')
  map.set('map', new Y.Map())
  map.set('array', new Y.Array())
  map.set('text', new Y.Text())
  return Y.encodeStateAsUpdate(document)
}

const xmlElements = () => {
  const document = doc(4)
  const fragment = document.getXmlFragment('xml')
  const paragraph = new Y.XmlElement('p')
  paragraph.setAttribute('class', 'lead')
  fragment.insert(0, [paragraph, new Y.XmlText('tail')])
  return Y.encodeStateAsUpdate(document)
}

const formattedText = () => {
  const document = doc(5)
  const text = document.getText('text')
  text.insert(0, 'a😀b')
  text.format(0, 1, { bold: true })
  text.insertEmbed(1, { image: 'x.png' })
  return Y.encodeStateAsUpdate(document)
}

const deletedContent = () => {
  const document = doc(6)
  document.gc = false
  const map = document.getMap('root')
  map.set('gone', 'value')
  map.delete('gone')
  return Y.encodeStateAsUpdate(document)
}

const garbageCollected = () => {
  const document = doc(7)
  const map = document.getMap('root')
  const nested = new Y.Map()
  map.set('nested', nested)
  nested.set('inner', 'value')
  nested.set('more', 2)
  map.set('kept', 'value')
  map.delete('nested')
  return Y.encodeStateAsUpdate(document)
}

const subdocument = () => {
  const document = doc(8)
  document.getMap('root').set('sub', new Y.Doc())
  const nested = document.getMap('root').get('sub')
  nested.getMap('inner').set('key', 'value')
  return Y.encodeStateAsUpdate(document)
}

const skippedGap = () => {
  const document = doc(9)
  const text = document.getText('text')
  text.insert(0, 'aa')
  const head = Y.encodeStateAsUpdate(document)
  text.insert(2, 'ccc')
  const stateBeforeTail = Y.encodeStateVector(document)
  text.insert(5, 'bb')
  const tail = Y.encodeStateAsUpdate(document, stateBeforeTail)
  return Y.mergeUpdates([head, tail])
}

const severalClients = () => {
  const one = doc(11)
  const two = doc(12)
  const three = doc(13)
  one.getMap('root').set('a', 1)
  two.getMap('root').set('b', 2)
  three.getMap('root').set('c', 3)
  const merged = doc(14)
  Y.applyUpdate(merged, Y.encodeStateAsUpdate(one))
  Y.applyUpdate(merged, Y.encodeStateAsUpdate(two))
  Y.applyUpdate(merged, Y.encodeStateAsUpdate(three))
  merged.getMap('root').set('d', 4)
  return Y.encodeStateAsUpdate(merged)
}

const rightOriginInsert = () => {
  const document = doc(15)
  const text = document.getText('text')
  text.insert(0, 'ab')
  text.insert(1, 'X')
  return Y.encodeStateAsUpdate(document)
}

const partialClientBlock = () => {
  const document = doc(16)
  document.getMap('root').set('a', 1)
  const older = Y.encodeStateVector(document)
  document.getMap('root').set('b', 2)
  return Y.encodeStateAsUpdate(document, older)
}

const jsonContent = () => {
  // No Yjs 13 path writes ContentJSON any more, so this follows ContentJSON.write by hand: a len,
  // then one JSON string per value.
  const encoder = encoding.createEncoder()
  encoding.writeVarUint(encoder, 1)  // one client block
  encoding.writeVarUint(encoder, 1)  // one struct
  encoding.writeVarUint(encoder, 1)  // client 1
  encoding.writeVarUint(encoder, 0)  // clock 0
  encoding.writeUint8(encoder, 2)  // ContentJSON, no origin or right origin
  encoding.writeVarUint(encoder, 1)  // parent is a root key
  encoding.writeVarString(encoder, 'k')
  encoding.writeVarUint(encoder, 1)  // one value
  encoding.writeVarString(encoder, '{"a":1}')
  encoding.writeVarUint(encoder, 0)  // empty delete set
  return encoding.toUint8Array(encoder)
}

const fixtures = [
  ['any', anyValues()],
  ['binary', binaryValue()],
  ['types', embeddedTypes()],
  ['xml', xmlElements()],
  ['text', formattedText()],
  ['deleted', deletedContent()],
  ['gc', garbageCollected()],
  ['doc', subdocument()],
  ['skip', skippedGap()],
  ['clients', severalClients()],
  ['right_origin', rightOriginInsert()],
  ['partial', partialClientBlock()],
  ['json', jsonContent()]
]

const updates = fixtures.map(([name, bytes]) => {
  writeFileSync(join(directory, `${name}.bin`), bytes)
  return describe(name, bytes)
})

const manifest = {
  yjs: '13.6.33',
  skipped: "none: ContentJSON is hand-built because Yjs 13 no longer writes it",
  updates
}

writeFileSync(join(directory, 'manifest.json'), `${JSON.stringify(manifest, null, 2)}\n`)
for (const update of updates) {
  console.log(`${update.name}: ${update.bytes} bytes, clients ${update.clients}, structs ${update.structs}, contents ${update.contents}`)
}

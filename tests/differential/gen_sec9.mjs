// tests/differential/gen_sec9.mjs
// An update that names the same client twice: Yjs's readClientsStructRefs keys its refs by client,
// so the last block replaces the first and the first block's structs are never applied.
import * as fs from 'node:fs'
import * as encoding from 'lib0/encoding'
import * as Y from 'yjs'

const hex = bytes => Buffer.from(bytes).toString('hex')

const setItem = (encoder, client, clock, key, value) => {
  encoding.writeVarUint(encoder, 1) // one struct
  encoding.writeVarUint(encoder, client)
  encoding.writeVarUint(encoder, clock)
  encoding.writeUint8(encoder, 0x28) // ContentAny + parentSub, no origins
  encoding.writeVarUint(encoder, 1) // parent is a root type
  encoding.writeVarString(encoder, 'root')
  encoding.writeVarString(encoder, key)
  encoding.writeVarUint(encoder, 1) // one value
  encoding.writeAny(encoder, value)
}

const duplicated = encoding.createEncoder()
encoding.writeVarUint(duplicated, 2) // two client blocks
setItem(duplicated, 7, 0, 'a', 1)
setItem(duplicated, 7, 0, 'b', 2)
encoding.writeVarUint(duplicated, 0) // empty delete set
const bytes = encoding.toUint8Array(duplicated)

const doc = new Y.Doc()
doc.clientID = 1
Y.applyUpdate(doc, bytes)

const record = document => ({
  state: hex(Y.encodeStateAsUpdate(document)),
  state_vector: hex(Y.encodeStateVector(document)),
  json: hex(Buffer.from(JSON.stringify(document.getMap('root').toJSON()), 'utf8')),
})

const cases = [
  { name: 'duplicated_client_block', update: hex(bytes), ...record(doc) },
]

const lines = cases.map(c => JSON.stringify(c))
fs.writeFileSync(new URL('../fixtures/sec9.json', import.meta.url), `{
  "yjs": "${Y.Doc ? JSON.parse(fs.readFileSync(new URL('../../tests/differential/node_modules/yjs/package.json', import.meta.url))).version : ''}",
  "cases": [
${lines.join('\n')}
  ]
}
`)
// A copy of the applied doc's root JSON, for the report.
console.log(doc.getMap('root').toJSON())

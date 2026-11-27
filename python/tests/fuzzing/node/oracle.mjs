// Persistent Yjs oracle for the Hypothesis state machine: JSON lines in, JSON lines out.
// It performs the SAME OPERATIONS as the ycpp peer it mirrors (same clientID), not just the updates
// ycpp produced: a text item split inside a surrogate pair only happens when the operation runs
// locally, so replaying updates would miss it. tests/fuzzing/yjs_oracle.py keeps one of these alive
// per test run, because node startup dominates the cost of a single round trip.
import * as readline from 'node:readline'
import * as Y from '../../../../tests/differential/node_modules/yjs/dist/yjs.mjs'

const hex = bytes => Buffer.from(bytes).toString('hex')
const fromHex = text => Buffer.from(text, 'hex')
const emit = value => process.stdout.write(`@${JSON.stringify(value)}\n`)

let docs = []

const root = request => (request.root === undefined ? 'text' : request.root)

const attributes = request => (request.attrs === null || request.attrs === undefined ? {} : request.attrs)

const handlers = {
  reset: request => {
    for (const doc of docs) {
      doc.destroy()
    }
    docs = request.docs.map(([client, gc]) => {
      const doc = new Y.Doc()
      // new Y.Doc() registers a random client in the store; keep it out of the state vector.
      const temporary = doc.clientID
      doc.clientID = client
      doc.store.clients.delete(temporary)
      doc.gc = gc
      return doc
    })
    return { ok: true }
  },
  apply: request => {
    Y.applyUpdate(docs[request.doc], fromHex(request.update))
    return { ok: true }
  },
  insert: request => {
    docs[request.doc].getText(root(request)).insert(request.index, request.value, attributes(request))
    return { ok: true }
  },
  delete: request => {
    docs[request.doc].getText(root(request)).delete(request.index, request.length)
    return { ok: true }
  },
  format: request => {
    docs[request.doc].getText(root(request)).format(request.index, request.length, attributes(request))
    return { ok: true }
  },
  insert_embed: request => {
    docs[request.doc].getText(root(request)).insertEmbed(request.index, request.value, attributes(request))
    return { ok: true }
  },
  sync: request => {
    const target = docs[request.doc]
    const source = docs[request.from]
    Y.applyUpdate(target, Y.encodeStateAsUpdate(source, request.delta ? Y.encodeStateVector(target) : undefined))
    return { ok: true }
  },
  array_insert: request => {
    docs[request.doc].getArray('array').insert(request.index, request.values)
    return { ok: true }
  },
  array_delete: request => {
    docs[request.doc].getArray('array').delete(request.index, request.length)
    return { ok: true }
  },
  array: request => ({
    json: JSON.stringify(docs[request.doc].getArray('array').toArray()),
  }),
  text: request => {
    const doc = docs[request.doc]
    const text = doc.getText(root(request))
    return {
      text: hex(Buffer.from(text.toString(), 'utf8')),
      delta: JSON.stringify(text.toDelta()),
      length: text.length,
      state: hex(Y.encodeStateAsUpdate(doc)),
      sv: hex(Y.encodeStateVector(doc)),
    }
  },
  map: request => ({ json: JSON.stringify(docs[request.doc].getMap('root').toJSON()) }),
  state: request => ({
    state: hex(Y.encodeStateAsUpdate(docs[request.doc])),
    sv: hex(Y.encodeStateVector(docs[request.doc])),
  }),
}

readline.createInterface({ input: process.stdin }).on('line', line => {
  if (line.trim() === '') {
    return
  }
  const request = JSON.parse(line)
  const handler = handlers[request.cmd]
  emit(handler === undefined ? { error: `unknown command ${request.cmd}` } : handler(request))
})

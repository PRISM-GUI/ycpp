// Generates tests/fixtures/protocol.json: the sync and awareness wire bytes for fixed documents and
// awareness states, produced by the reference implementation (y-protocols 1.0.7 over yjs 13.6.33).
// The awareness timestamps are not on the wire, so the bytes are deterministic.
// Usage: node gen_protocol.mjs [--out ../fixtures/protocol.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'
import * as awarenessProtocol from 'y-protocols/awareness'
import * as syncProtocol from 'y-protocols/sync'
import * as encoding from 'lib0/encoding'

let out = new URL('../fixtures/protocol.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  if (process.argv[index] === '--out') {
    out = new URL(process.argv[index + 1], `file://${process.cwd()}/`)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

// y-protocols' writers append to an encoder, and y-websocket prefixes the outer message type itself.
// Both layers are recorded: the payload a sync/awareness reader sees, and the whole frame.
const withEncoder = write => {
  const encoder = encoding.createEncoder()
  write(encoder)
  return encoding.toUint8Array(encoder)
}

const frame = (messageType, payload) => hex([messageType, ...payload])

const syncStep1 = document => withEncoder(encoder => syncProtocol.writeSyncStep1(encoder, document))
const syncStep2 = (document, stateVector) =>
  withEncoder(encoder => syncProtocol.writeSyncStep2(encoder, document, stateVector))
const syncUpdate = update => withEncoder(encoder => syncProtocol.writeUpdate(encoder, update))

const newDoc = clientId => {
  const document = new Y.Doc()
  document.clientID = clientId
  return document
}

const describeDoc = (document, extra = {}) => {
  const update = Y.encodeStateAsUpdate(document)
  const step1 = syncStep1(document)
  return {
    client: document.clientID,
    state_vector: hex(Y.encodeStateVector(document)),
    step1: hex(step1),
    sync_frame: frame(0, step1),
    step2: hex(syncStep2(document)),
    update: hex(syncUpdate(update)),
    update_frame: frame(0, syncUpdate(update)),
    ...extra
  }
}

const partialMapDoc = () => {
  const document = newDoc(1001)
  document.getMap('root').set('a', 1)
  return document
}

const fullMapDoc = () => {
  const document = partialMapDoc()
  document.getMap('root').set('b', 'two')
  document.getMap('root').set('c', { three: [3, true, null] })
  return document
}

const textDoc = () => {
  const document = newDoc(1002)
  const text = document.getText('text')
  text.insert(0, 'hello')
  text.format(0, 2, { bold: true })
  document.getArray('array').insert(0, [1, 'two', { three: 3 }])
  return document
}

const partial = partialMapDoc()
const full = fullMapDoc()
const text = textDoc()

// A peer that already holds the first phase of the map document only gets the rest.
const step2SincePartial = () => {
  const seen = new Y.Doc()
  seen.clientID = 1003
  Y.applyUpdate(seen, Y.encodeStateAsUpdate(partial))
  const stateVector = Y.encodeStateVector(seen)
  return {
    state_vector: hex(stateVector),
    step2: hex(syncStep2(full, stateVector))
  }
}

const awarenessFixtures = () => {
  const document = newDoc(5)
  const awareness = new awarenessProtocol.Awareness(document)
  awareness.setLocalState({ user: { name: 'alice', color: '#ff0000' } })
  awareness.states.set(6, { user: { name: 'bob', color: '#00ff00' }, cursor: { anchor: 1, head: 2 } })
  awareness.meta.set(6, { clock: 3, lastUpdated: 0 })
  awareness.states.set(7, { user: { name: 'carol', color: '#0000ff' } })
  awareness.meta.set(7, { clock: 9, lastUpdated: 0 })
  // No state, a clock: the encoder writes a null state, which is how a removal travels.
  awareness.meta.set(8, { clock: 4, lastUpdated: 0 })

  const states = [5, 6, 7, 8].map(clientId => ({
    client: clientId,
    clock: awareness.meta.get(clientId).clock,
    state: awareness.states.get(clientId) ?? null
  }))
  const payload = clients => awarenessProtocol.encodeAwarenessUpdate(awareness, clients)
  const encodedAll = withEncoder(encoder =>
    encoding.writeVarUint8Array(encoder, payload([5, 6, 7]))
  )
  const encodedMulti = withEncoder(encoder => encoding.writeVarUint8Array(encoder, payload([6, 7])))
  const encodedRemoval = withEncoder(encoder =>
    encoding.writeVarUint8Array(encoder, payload([8]))
  )
  const result = {
    local_client: 5,
    states,
    encoded_all: hex(encodedAll),
    encoded_all_frame: frame(1, encodedAll),
    encoded_multi: hex(encodedMulti),
    encoded_removal: hex(encodedRemoval),
    encoded_removal_frame: frame(1, encodedRemoval)
  }
  // The Awareness interval keeps node alive, so it is cleared once the bytes are captured.
  awareness.destroy()
  return result
}

const fixture = {
  map: describeDoc(full, { partial_state_vector: hex(Y.encodeStateVector(partial)) }),
  text: describeDoc(text),
  step2_since_partial: step2SincePartial(),
  awareness: awarenessFixtures()
}

fs.writeFileSync(out, `${JSON.stringify(fixture, null, 2)}\n`)

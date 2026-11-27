// Generates tests/fixtures/pending_big_client.json: the random multi-peer sessions of
// gen_pending_sessions.mjs, with client ids 1, 2^32 + 1 and 2^32 + 2. Yjs allows clients up to 2^53;
// a sort key that packs the client into 32 bits folds the last two onto clients 1 and 2, which
// interleaves the pending runs it is supposed to order.
//   node gen_pending_big_client.mjs [--sessions 4] [--ops 60] [--seed-from 1]
//   [--out ../fixtures/pending_big_client.json]
import * as fs from 'node:fs'
import * as Y from '../differential/node_modules/yjs/dist/yjs.mjs'

const options = { sessions: 4, ops: 60, 'seed-from': 1 }
let out = new URL('../fixtures/pending_big_client.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  const key = process.argv[index].replace(/^--/, '')
  const value = process.argv[index + 1]
  if (key === 'out') {
    out = new URL(value, `file://${process.cwd()}/`)
  } else {
    options[key] = Number(value)
  }
}

const clients = [1, 2 ** 32 + 1, 2 ** 32 + 2]
const hex = bytes => Buffer.from(bytes).toString('hex')
const mulberry32 = seed => () => {
  seed |= 0
  seed = (seed + 0x6d2b79f5) | 0
  let t = Math.imul(seed ^ (seed >>> 15), 1 | seed)
  t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t
  return ((t ^ (t >>> 14)) >>> 0) / 4294967296
}
const words = ['hello ', 'world', 'a😀b', 'naïve ', 'Z', 'the quick brown fox ']

const edit = seed => {
  const random = mulberry32(seed)
  const pick = values => values[Math.floor(random() * values.length)]
  const docs = []
  const updates = []
  for (const client of clients) {
    const doc = new Y.Doc()
    doc.clientID = client
    doc.gc = false
    doc.on('update', update => updates.push(hex(update)))
    docs.push(doc)
  }
  for (let step = 0; step < options.ops; step += 1) {
    const index = Math.floor(random() * clients.length)
    const doc = docs[index]
    const text = doc.getText('text')
    const map = doc.getMap('root')
    const roll = random()
    if (roll < 0.45) {
      text.insert(Math.floor(random() * (text.length + 1)), pick(words))
    } else if (roll < 0.65) {
      if (text.length > 0) {
        text.delete(Math.floor(random() * text.length), 1 + Math.floor(random() * 3))
      }
    } else if (roll < 0.85) {
      map.set(`k${Math.floor(random() * 3)}`, Math.floor(random() * 100))
    } else {
      const other = Math.floor(random() * clients.length)
      if (other !== index) {
        Y.applyUpdate(docs[other], Y.encodeStateAsUpdate(doc, Y.encodeStateVector(docs[other])))
      }
    }
  }
  return { docs, updates }
}

const runSession = seed => {
  const { docs, updates } = edit(seed)
  for (const doc of docs) { doc.destroy() }
  const random = mulberry32(seed * 7919 + 13)
  const deliveries = updates.map(update => update)
  for (let index = deliveries.length - 1; index > 0; index -= 1) {
    const other = Math.floor(random() * (index + 1))
    ;[deliveries[index], deliveries[other]] = [deliveries[other], deliveries[index]]
  }
  const targets = deliveries.map(() => Math.floor(random() * clients.length))
  const replay = clients.map(client => {
    const doc = new Y.Doc()
    doc.clientID = client
    doc.gc = false
    return doc
  })
  const sequence = []
  for (let index = 0; index < deliveries.length; index += 1) {
    Y.applyUpdate(replay[targets[index]], Buffer.from(deliveries[index], 'hex'))
    sequence.push([targets[index], deliveries[index]])
  }
  const finals = replay.map(doc => hex(Y.encodeStateAsUpdate(doc)))
  for (const doc of replay) { doc.destroy() }
  return { seed, sequence, finals }
}

const sessions = []
for (let index = 0; index < options.sessions; index += 1) {
  sessions.push(runSession(options['seed-from'] + index))
}
fs.writeFileSync(
  out,
  `{\n  "yjs": "13.6.33",\n  "clients": [${clients.join(', ')}],\n  "sessions": [\n${sessions
    .map(session => JSON.stringify(session))
    .join(',\n')}\n  ]\n}\n`
)
console.error(
  `pending big client: ${sessions.length} sessions, ${sessions.reduce((sum, s) => sum + s.sequence.length, 0)} deliveries`
)

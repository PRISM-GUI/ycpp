// Generates tests/fixtures/pending.json: random multi-peer Yjs sessions whose updates are then
// delivered in a random order, to random peers, with random duplicates. The expected value is the
// state each peer encodes after applying exactly that sequence in Yjs.
//   node gen_pending_sessions.mjs [--sessions 6] [--peers 3] [--ops 30] [--seed-from 1]
//   [--out ../fixtures/pending.json]
import * as fs from 'node:fs'
import * as Y from '../differential/node_modules/yjs/dist/yjs.mjs'

const options = { sessions: 6, peers: 3, ops: 30, 'seed-from': 1 }
let out = new URL('../fixtures/pending.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  const key = process.argv[index].replace(/^--/, '')
  const value = process.argv[index + 1]
  if (key === 'out') {
    out = new URL(value, `file://${process.cwd()}/`)
  } else {
    options[key] = Number(value)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')
const mulberry32 = seed => () => {
  seed |= 0
  seed = (seed + 0x6d2b79f5) | 0
  let t = Math.imul(seed ^ (seed >>> 15), 1 | seed)
  t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t
  return ((t ^ (t >>> 14)) >>> 0) / 4294967296
}
const words = ['hello ', 'world', 'a😀b', 'naïve ', 'Z', 'the quick brown fox ']
const attributes = [{}, { bold: true }, { italic: true }, { bold: null }]

// One random editing session: peers write maps and text, and sometimes sync.
const edit = (seed, peers, ops) => {
  const random = mulberry32(seed)
  const pick = values => values[Math.floor(random() * values.length)]
  const docs = []
  const updates = []
  for (let index = 0; index < peers; index += 1) {
    const doc = new Y.Doc()
    doc.clientID = 700 + index
    doc.gc = seed % 2 === 0
    doc.on('update', update => updates.push(hex(update)))
    docs.push(doc)
  }
  for (let step = 0; step < ops; step += 1) {
    const index = Math.floor(random() * peers)
    const doc = docs[index]
    const text = doc.getText('text')
    const map = doc.getMap('root')
    const roll = random()
    if (roll < 0.3) {
      text.insert(Math.floor(random() * (text.length + 1)), pick(words), pick(attributes))
    } else if (roll < 0.45) {
      if (text.length > 0) {
        text.delete(Math.floor(random() * text.length), 1 + Math.floor(random() * 3))
      }
    } else if (roll < 0.6) {
      if (text.length > 0) {
        const start = Math.floor(random() * text.length)
        text.format(start, 1 + Math.floor(random() * Math.min(4, text.length - start)), pick(attributes))
      }
    } else if (roll < 0.8) {
      map.set(`k${Math.floor(random() * 5)}`, Math.floor(random() * 100))
    } else if (roll < 0.9) {
      map.delete(`k${Math.floor(random() * 5)}`)
    } else {
      const other = Math.floor(random() * peers)
      if (other !== index) {
        Y.applyUpdate(docs[other], Y.encodeStateAsUpdate(doc, Y.encodeStateVector(docs[other])))
      }
    }
  }
  return { docs, updates }
}

const runSession = seed => {
  const { docs, updates } = edit(seed, options.peers, options.ops)
  const random = mulberry32(seed * 7919 + 13)
  // Deliver every recorded update once, in a shuffled order, to a random peer; then repeat a few.
  const deliveries = updates.map(update => update)
  for (let index = deliveries.length - 1; index > 0; index -= 1) {
    const other = Math.floor(random() * (index + 1))
    ;[deliveries[index], deliveries[other]] = [deliveries[other], deliveries[index]]
  }
  const duplicates = Math.floor(deliveries.length / 6)
  for (let index = 0; index < duplicates; index += 1) {
    deliveries.push(deliveries[Math.floor(random() * deliveries.length)])
  }
  const targets = deliveries.map(() => Math.floor(random() * options.peers))

  const replay = []
  for (let index = 0; index < options.peers; index += 1) {
    const doc = new Y.Doc()
    doc.clientID = 700 + index
    doc.gc = seed % 2 === 0
    replay.push(doc)
  }
  const sequence = []
  for (let index = 0; index < deliveries.length; index += 1) {
    Y.applyUpdate(replay[targets[index]], Buffer.from(deliveries[index], 'hex'))
    sequence.push([targets[index], deliveries[index]])
  }
  const finals = replay.map(doc => hex(Y.encodeStateAsUpdate(doc)))
  const gc = seed % 2 === 0
  for (const doc of docs) { doc.destroy() }
  for (const doc of replay) { doc.destroy() }
  return { seed, gc, peers: options.peers, sequence, finals }
}

const sessions = []
for (let index = 0; index < options.sessions; index += 1) {
  sessions.push(runSession(options['seed-from'] + index))
}
fs.writeFileSync(out, `{\n  "yjs": "13.6.33",\n  "sessions": [\n${sessions.map(s => JSON.stringify(s)).join(',\n')}\n  ]\n}\n`)
console.error(`pending sessions: ${sessions.length}, ${sessions.reduce((sum, s) => sum + s.sequence.length, 0)} deliveries`)

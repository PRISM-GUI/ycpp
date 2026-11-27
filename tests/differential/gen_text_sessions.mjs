// Generates tests/fixtures/text_sessions.json: random rich-text sessions driven by Yjs and replayed
// by tests/test_differential.cpp. Usage: node gen_text_sessions.mjs [--seeds 50] [--peers 3]
//   [--ops 300] [--seed-from N] [--only 12,34] [--out ../fixtures/text_sessions.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

const options = { seeds: 50, peers: 3, ops: 300 }
let only = null
let out = new URL('../fixtures/text_sessions.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  const key = process.argv[index].replace(/^--/, '')
  const argument = process.argv[index + 1]
  if (key === 'out') {
    out = new URL(argument, `file://${process.cwd()}/`)
  } else if (key === 'only') {
    only = argument.split(',').map(value => Number(value))
  } else if (key === 'seed-from') {
    options['seed-from'] = Number(argument)
  } else if (key in options) {
    options[key] = Number(argument)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')
const jsonHex = value => hex(Buffer.from(JSON.stringify(value), 'utf8'))

const mulberry32 = seed => () => {
  seed |= 0
  seed = (seed + 0x6d2b79f5) | 0
  let t = Math.imul(seed ^ (seed >>> 15), 1 | seed)
  t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t
  return ((t ^ (t >>> 14)) >>> 0) / 4294967296
}

const firstSeed = options['seed-from'] ?? 0
const seedList = only ?? Array.from({ length: options.seeds }, (_, index) => firstSeed + index + 1)

const words = ['hello ', 'world', 'x', 'a😀b', 'naïve ', 'Z', '\n', 'the quick brown fox ']
const attributes = [
  {},
  { bold: true },
  { italic: true },
  { color: 'red' },
  { bold: true, color: 'blue' },
  { bold: null },
  { italic: null }
]
const embeds = [{ image: 'a.png' }, { video: 'b.mp4', width: 320 }, { formula: 'x^2' }]

// The peers a replay of the recorded updates ends up with. Yjs keeps state that never travels in an
// update (an item split inside a surrogate pair, for one), so a session's own peers can hold text a
// replay cannot reach; `finals` therefore records this, and not the session's docs.
const replay = (updates, gc, peers) => {
  const docs = []
  for (let index = 0; index < peers; index += 1) {
    const doc = new Y.Doc()
    doc.clientID = 900 + index
    doc.gc = gc
    // A peer that receives updates already has the text type; without this call the root stays a
    // plain AbstractType and yjs never runs the formatting cleanup, which no client would miss.
    doc.getText('root')
    docs.push(doc)
  }
  for (const [index, update] of updates) {
    Y.applyUpdate(docs[index], Buffer.from(update, 'hex'))
  }
  for (const doc of docs) {
    for (const peer of docs) {
      Y.applyUpdate(peer, Y.encodeStateAsUpdate(doc, Y.encodeStateVector(peer)))
    }
  }
  return docs
}

// The order tests/test_differential.cpp feeds the recorded updates to one document in.
const shuffledOrder = (seed, length) => {
  const order = Array.from({ length }, (_, index) => index)
  const mask = (1n << 64n) - 1n
  let state = (BigInt(seed) * 6364136223846793005n + 1442695040888963407n) & mask
  for (let index = length; index > 1; index -= 1) {
    state = (state * 6364136223846793005n + 1442695040888963407n) & mask
    const other = Number((state >> 33n) % BigInt(index))
    ;[order[index - 1], order[other]] = [order[other], order[index - 1]]
  }
  return order
}

const runSession = (seed, peers, ops) => {
  const random = mulberry32(seed)
  const pick = values => values[Math.floor(random() * values.length)]
  const docs = []
  const updates = []
  // The convergence exchange at the end is not part of the session: replaying it would only add
  // bulk, and its result is what `finals` check.
  let recording = true
  for (let index = 0; index < peers; index += 1) {
    const doc = new Y.Doc()
    doc.clientID = 900 + index
    doc.gc = seed % 2 === 0
    doc.on('update', update => { if (recording) { updates.push([index, hex(update)]) } })
    docs.push(doc)
  }
  for (let step = 0; step < ops; step += 1) {
    const index = Math.floor(random() * docs.length)
    const doc = docs[index]
    const text = doc.getText('root')
    const roll = random()
    const length = text.length
    if (roll < 0.35) {
      const position = Math.floor(random() * (length + 1))
      text.insert(position, pick(words), pick(attributes))
    } else if (roll < 0.5) {
      const position = Math.floor(random() * (length + 1))
      text.insertEmbed(position, pick(embeds), pick(attributes))
    } else if (roll < 0.78) {
      if (length > 0) {
        const position = Math.floor(random() * length)
        text.delete(position, 1 + Math.floor(random() * Math.min(4, length - position)))
      }
    } else if (roll < 0.92) {
      if (length > 0) {
        const start = Math.floor(random() * length)
        text.format(start, 1 + Math.floor(random() * Math.min(6, length - start)), pick(attributes))
      }
    } else if (roll >= 0.96) {
      const other = Math.floor(random() * docs.length)
      if (other !== index) {
        Y.applyUpdate(docs[other], Y.encodeStateAsUpdate(doc, Y.encodeStateVector(docs[other])))
      }
    }
  }
  recording = false
  const replayed = replay(updates, docs[0].gc, peers)
  const text = replayed[0].getText('root')
  // Everything below describes what a replay of the update log holds, not what the session's own peers
  // hold: yjs keeps per-peer state that the log never carries (an item split inside a surrogate pair,
  // for one), which no replay in any implementation can reach.
  const finals = replayed.map(doc => ({
    text: hex(Buffer.from(doc.getText('root').toString(), 'utf8')),
    delta: jsonHex(doc.getText('root').toDelta())
  }))
  // Item boundaries are local, so converged peers do not always encode the same bytes: a peer whose
  // own edits split an item differently keeps that split in its encoding. The exceptions are recorded.
  const states = replayed.map(doc => hex(Y.encodeStateAsUpdate(doc)))
  const peer_states = Object.fromEntries(
    states.map((value, index) => [index, value]).filter(([, value]) => value !== states[0])
  )
  // A single document fed the same updates in a shuffled order, which is what the differential test
  // replays: yjs's answer to an out-of-order delivery is recorded so it can be asserted.
  const shuffle = shuffledOrder(seed, updates.length)
  const shuffledDoc = new Y.Doc()
  shuffledDoc.clientID = 999
  shuffledDoc.gc = docs[0].gc
  shuffledDoc.getText('root')
  for (const index of shuffle) {
    Y.applyUpdate(shuffledDoc, Buffer.from(updates[index][1], 'hex'))
  }
  const shuffledText = shuffledDoc.getText('root')
  const shuffled = {
    text: hex(Buffer.from(shuffledText.toString(), 'utf8')),
    delta: jsonHex(shuffledText.toDelta()),
    state: hex(Y.encodeStateAsUpdate(shuffledDoc))
  }
  return {
    seed,
    gc: docs[0].gc,
    ops,
    updates,
    finals,
    peer_states,
    shuffle,
    shuffled,
    state: states[0],
    state_vector: hex(Y.encodeStateVector(replayed[0])),
    kind: 'text',
    text: hex(Buffer.from(text.toString(), 'utf8')),
    delta: jsonHex(text.toDelta())
  }
}

const sessions = seedList.map(seed => runSession(seed, options.peers, options.ops))
const body = sessions.map(session => JSON.stringify(session)).join(',\n')
fs.writeFileSync(out, `{\n  "yjs": "13.6.33",\n  "sessions": [\n${body}\n  ]\n}\n`)
console.error(`text sessions: ${sessions.length}`)

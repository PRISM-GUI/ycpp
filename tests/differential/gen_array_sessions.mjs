// Generates tests/fixtures/array_sessions.json: random array sessions driven by Yjs and replayed by
// tests/test_array.cpp. Usage: node gen_array_sessions.mjs [--seeds 50] [--peers 3] [--ops 40]
//   [--seed-from N] [--out ../fixtures/array_sessions.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

const options = { seeds: 50, peers: 3, ops: 40 }
let out = new URL('../fixtures/array_sessions.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  const key = process.argv[index].replace(/^--/, '')
  const value = process.argv[index + 1]
  if (key === 'out') {
    out = new URL(value, `file://${process.cwd()}/`)
  } else if (key === 'seed-from') {
    options['seed-from'] = Number(value)
  } else if (key in options) {
    options[key] = Number(value)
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

const values = [1, 'x', true, null, 3.5, { n: 1 }, [1, 2], 'naïve', '😀']

const runSession = (seed, peers, ops) => {
  const random = mulberry32(seed)
  const pick = list => list[Math.floor(random() * list.length)]
  const docs = []
  const updates = []
  let recording = true
  for (let index = 0; index < peers; index += 1) {
    const doc = new Y.Doc()
    doc.clientID = 700 + index
    doc.gc = seed % 2 === 0
    doc.on('update', update => { if (recording) { updates.push([index, hex(update)]) } })
    docs.push(doc)
  }
  for (let step = 0; step < ops; step += 1) {
    const index = Math.floor(random() * docs.length)
    const doc = docs[index]
    const array = doc.getArray('a')
    const roll = random()
    const length = array.length
    if (roll < 0.35) {
      array.push([pick(values)])
    } else if (roll < 0.55) {
      array.insert(Math.floor(random() * (length + 1)), [pick(values)])
    } else if (roll < 0.75) {
      if (length > 0) {
        const position = Math.floor(random() * length)
        array.delete(position, 1 + Math.floor(random() * Math.min(3, length - position)))
      }
    } else if (roll < 0.85) {
      // concurrent inserts at the same index: two peers write slot zero back to back
      array.insert(0, [pick(values)])
      const other = docs[(index + 1) % docs.length]
      Y.applyUpdate(other, Y.encodeStateAsUpdate(doc, Y.encodeStateVector(other)))
      other.getArray('a').insert(0, [pick(values)])
    } else if (roll >= 0.94) {
      const other = Math.floor(random() * docs.length)
      if (other !== index) {
        Y.applyUpdate(docs[other], Y.encodeStateAsUpdate(doc, Y.encodeStateVector(docs[other])))
      }
    }
  }
  recording = false
  for (const doc of docs) {
    for (const peer of docs) {
      Y.applyUpdate(peer, Y.encodeStateAsUpdate(doc, Y.encodeStateVector(peer)))
    }
  }
  return {
    seed,
    gc: docs[0].gc,
    peers,
    updates,
    finals: docs.map(doc => jsonHex(doc.getArray('a').toJSON())),
    state: hex(Y.encodeStateAsUpdate(docs[0])),
    state_vector: hex(Y.encodeStateVector(docs[0])),
  }
}

const firstSeed = options['seed-from'] ?? 0
const seeds = Array.from({ length: options.seeds }, (_, index) => firstSeed + index + 1)
const sessions = seeds.map(seed => runSession(seed, options.peers, options.ops))
fs.writeFileSync(out, `{\n  "yjs": "13.6.33",\n  "sessions": [\n${sessions.map(s => JSON.stringify(s)).join(',\n')}\n  ]\n}\n`)
console.error(`array sessions: ${sessions.length}`)

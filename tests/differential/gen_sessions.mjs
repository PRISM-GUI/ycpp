// Generates tests/fixtures/sessions.json: random map sessions driven by Yjs, replayed by
// tests/test_differential.cpp. Usage: node gen_sessions.mjs [--seeds 50] [--peers 3] [--ops 200]
//   [--seed-from N]  skip to seed N+1 (with --seeds K: the K seeds from N+1 on)
//   [--only 81,311]  exactly these seeds, in this order
//   [--out ../fixtures/sessions.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

const options = { seeds: 50, peers: 3, ops: 200 }
let only = null
let out = new URL('../fixtures/sessions.json', import.meta.url)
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

const sortKeys = value => {
  if (Array.isArray(value)) {
    return value.map(sortKeys)
  }
  if (value !== null && typeof value === 'object') {
    const out = {}
    for (const key of Object.keys(value).sort()) {
      out[key] = sortKeys(value[key])
    }
    return out
  }
  return value
}

// mulberry32: a seeded generator keeps a session reproducible from its seed alone.
const random = seed => {
  let state = seed >>> 0
  return () => {
    state = (state + 0x6d2b79f5) >>> 0
    let value = state
    value = Math.imul(value ^ (value >>> 15), value | 1)
    value ^= value + Math.imul(value ^ (value >>> 7), value | 61)
    return ((value ^ (value >>> 14)) >>> 0) / 4294967296
  }
}

const pick = (next, values) => values[Math.floor(next() * values.length)]
const integer = (next, limit) => Math.floor(next() * limit)

const keys = ['a', 'b', 'c', 'd', 'e', 'f', 'g']
const strings = ['', 'hello', 'héllo', '😀', 'a😀b', 'with "quotes"', 'tab\there']

const scalar = next => {
  switch (integer(next, 7)) {
    case 0: return null
    case 1: return next() < 0.5
    case 2: return integer(next, 2000) - 1000
    case 3: return Math.round(next() * 2000 - 1000) / 8
    case 4: return pick(next, strings)
    case 5: return Array.from({ length: integer(next, 4) }, () => integer(next, 10) - 5)
    default: return { n: integer(next, 100), s: pick(next, strings) }
  }
}

const value = next => {
  switch (integer(next, 12)) {
    case 0: return new Uint8Array([integer(next, 256), integer(next, 256), 255])
    case 1: return { nested: { deep: [1, true, null] } }
    default: return scalar(next)
  }
}

// A map written through a Y.Map value lands as a nested type; the ops below sometimes write into
// one, sometimes replace it outright.
const nestedMap = (document, parent, next) => {
  const child = new Y.Map()
  parent.set(pick(next, keys), child)
  const depth = 1 + integer(next, 3)
  let target = child
  for (let step = 0; step < depth; ++step) {
    target.set(pick(next, keys), scalar(next))
  }
  return child
}

const session = seed => {
  const next = random(seed)
  const gc = next() < 0.5
  const peers = Array.from({ length: options.peers }, (_, index) => {
    const document = new Y.Doc()
    document.clientID = 100 + seed * 10 + index
    document.gc = gc
    document.on('update', update => updates.push(update))
    return document
  })
  const updates = []
  const maps = peers.map(document => document.getMap('root'))

  for (let op = 0; op < options.ops; ++op) {
    const peer = integer(next, peers.length)
    const map = maps[peer]
    const key = pick(next, keys)
    switch (integer(next, 10)) {
      case 0: case 1: case 2: case 3:
        map.set(key, value(next))
        break
      case 4: case 5:
        map.delete(key)
        break
      case 6: case 7:
        nestedMap(peers[peer], map, next)
        break
      default: {
        // Random sync: hand one peer everything another one has.
        const source = integer(next, peers.length)
        Y.applyUpdate(peers[peer], Y.encodeStateAsUpdate(peers[source]))
        break
      }
    }
  }

  // A final full exchange leaves every peer holding the union, so each peer's state is the
  // converged one and the replay has a single answer to match.
  for (let round = 0; round < peers.length; ++round) {
    for (let peer = 0; peer < peers.length; ++peer) {
      for (let source = 0; source < peers.length; ++source) {
        Y.applyUpdate(peers[peer], Y.encodeStateAsUpdate(peers[source]))
      }
    }
  }

  return {
    seed,
    gc,
    ops: options.ops,
    updates: updates.map(hex),
    finals: peers.map(document => ({
      state: hex(Y.encodeStateAsUpdate(document)),
      state_vector: hex(Y.encodeStateVector(document)),
      json: hex(Buffer.from(JSON.stringify(sortKeys(document.getMap('root').toJSON())), 'utf8'))
    }))
  }
}

const seeds = only ?? Array.from({ length: options.seeds }, (_, index) => options['seed-from'] + index + 1)
const sessions = seeds.map(seed => session(seed))
const body = `{\n  "yjs": "13.6.33",\n  "sessions": [\n${sessions.map(s => JSON.stringify(s)).join(',\n')}\n  ]\n}\n`
fs.writeFileSync(out, body)

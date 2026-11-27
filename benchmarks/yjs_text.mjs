// The text workloads of text_bench.cpp rebuilt in Yjs: same client ids, same precomputed edit
// sequence (the same xorshift and the same seeds), one transaction per edit. Prints the same
// markdown rows as text_bench.cpp plus the encoded size, so the three engines' tables line up.
import * as Y from '../tests/differential/node_modules/yjs/dist/yjs.mjs'

const characters = 10000
const repeats = 5

class Rng {
  constructor(seed) {
    this.state = BigInt(seed === 0 ? 0x9e3779b97f4a7c15n : seed)
  }

  below(bound) {
    this.state ^= (this.state << 13n) & 0xffffffffffffffffn
    this.state ^= this.state >> 7n
    this.state ^= (this.state << 17n) & 0xffffffffffffffffn
    return Number(this.state % BigInt(bound))
  }
}

const letter = i => String.fromCharCode(97 + (i % 26))
const one = c => ({ length: 1, char: c })

const appends = () => {
  const edits = []
  for (let i = 0; i < characters; ++i) edits.push({ index: i, ...one(letter(i)) })
  return edits
}

const randomInserts = seed => {
  const rng = new Rng(seed)
  const edits = []
  for (let i = 0; i < characters; ++i) edits.push({ index: rng.below(i + 1), ...one(letter(i)) })
  return edits
}

const randomDeletes = seed => {
  const rng = new Rng(seed)
  const edits = []
  let length = characters
  while (length > 0) {
    const index = rng.below(length)
    const size = Math.min(1 + rng.below(8), length - index)
    edits.push({ index, length: size })
    length -= size
  }
  return edits
}

const median = samples => samples.slice().sort((a, b) => a - b)[Math.floor(samples.length / 2)]

const measure = run => {
  const samples = []
  let doc, peer
  for (let repeat = 0; repeat < repeats; ++repeat) {
    const started = process.hrtime.bigint()
    ;({ doc, peer } = run())
    samples.push(Number(process.hrtime.bigint() - started) / 1e6)
  }
  return {
    ms: median(samples),
    bytes: Y.encodeStateAsUpdate(doc).length,
    chars: doc.getText('root').length,
    text: doc.getText('root').toString(),
    peerText: peer ? peer.getText('root').toString() : '',
  }
}

const workloads = {
  'B1.1 10k chars appended one by one': () => {
    const doc = new Y.Doc()
    doc.clientID = 1
    const text = doc.getText('root')
    for (const edit of appends()) text.insert(edit.index, edit.char)
    return { doc }
  },
  'B1.2 10k chars inserted at random positions': () => {
    const doc = new Y.Doc()
    doc.clientID = 1
    const text = doc.getText('root')
    for (const edit of randomInserts(7)) text.insert(edit.index, edit.char)
    return { doc }
  },
  'B1.3 one 10k-char string inserted at once': () => {
    const doc = new Y.Doc()
    doc.clientID = 1
    let block = ''
    for (let i = 0; i < characters; ++i) block += letter(i)
    doc.getText('root').insert(0, block)
    return { doc }
  },
  'B1.4 random deletes until empty': () => {
    const doc = new Y.Doc()
    doc.clientID = 1
    let block = ''
    for (let i = 0; i < characters; ++i) block += letter(i)
    const text = doc.getText('root')
    text.insert(0, block)
    for (const edit of randomDeletes(11)) text.delete(edit.index, edit.length)
    return { doc }
  },
  'B2 two clients x 5k random inserts, synced both ways': () => {
    const doc = new Y.Doc()
    doc.clientID = 1
    const peer = new Y.Doc()
    peer.clientID = 2
    const first = randomInserts(13)
    const second = randomInserts(17)
    const each = characters / 2
    for (let i = 0; i < each; ++i) {
      doc.getText('root').insert(first[i].index, first[i].char)
      peer.getText('root').insert(second[i].index, second[i].char)
    }
    Y.applyUpdate(doc, Y.encodeStateAsUpdate(peer))
    Y.applyUpdate(peer, Y.encodeStateAsUpdate(doc))
    return { doc, peer }
  },
}

const rows = Object.entries(workloads).map(([name, run]) => [name, measure(run)])

console.log('| workload | engine | median ms | encoded bytes | heap peak bytes | chars |')
console.log('| --- | --- | --- | --- | --- | --- |')
for (const [name, result] of rows) {
  // Yjs runs in a managed heap, so a peak comparable to the C++ engines' malloc accounting does
  // not exist here: the column is left empty for this engine.
  console.log(
    `| ${name} | yjs | ${result.ms.toFixed(3)} | ${result.bytes} | - | ${result.chars} |`,
  )
}
for (const [name, result] of rows) {
  process.stderr.write(`${name}: length ${result.chars}, peers agree ${result.text === result.peerText}\n`)
}

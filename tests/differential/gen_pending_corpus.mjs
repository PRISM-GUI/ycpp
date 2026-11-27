// Generates libFuzzer seeds in tests/fuzz_corpus/ for the pending-struct, pending-delete and Skip
// paths of the update decoder. Each seed is a raw update, which is what the fuzzer feeds to
// apply_update. Regenerate with: node gen_pending_corpus.mjs
import * as fs from 'node:fs'
import * as Y from '../differential/node_modules/yjs/dist/yjs.mjs'

const out = new URL('../fuzz_corpus/', import.meta.url)
fs.mkdirSync(out, { recursive: true })

const varuint = value => {
  const bytes = []
  while (value > 0x7f) {
    bytes.push((value & 0x7f) | 0x80)
    value = Math.floor(value / 128)
  }
  bytes.push(value)
  return bytes
}

const update = doc => Y.encodeStateAsUpdate(doc)
const write = (name, bytes) => {
  fs.writeFileSync(new URL(name, out), Buffer.from(bytes))
  console.error(`${name}: ${bytes.length} bytes`)
}

// 1. A plain text update, the baseline the other seeds are derived from.
const base = new Y.Doc()
base.clientID = 700
base.getText('text').insert(0, 'hello ')
base.getText('text').format(0, 5, { bold: true })
const baseline = update(base)
write('seed-baseline', baseline)

// 2. A second client's update: its structs point at a client the receiver has never seen.
const dependent = new Y.Doc()
dependent.clientID = 701
Y.applyUpdate(dependent, baseline)
dependent.getText('text').insert(3, 'a😀b')
write('seed-missing-client', update(dependent))

// 3. A delete set for a client that is not in the document at all: no structs, one range.
write('seed-unseen-delete-set', [0x00, 0x01, ...varuint(702), 0x01, ...varuint(0), ...varuint(2)])

// 4. A struct whose clock jumps: the decoder has to insert a Skip for the missing clocks.
let index = 0
const readVaruint = bytes => {
  let value = 0
  let shift = 0
  for (;;) {
    const byte = bytes[index++]
    value += (byte & 0x7f) * 2 ** shift
    if ((byte & 0x80) === 0) {
      return value
    }
    shift += 7
  }
}
const single = new Y.Doc()
single.clientID = 704
single.getText('text').insert(0, 'x')
const singleUpdate = update(single)
readVaruint(singleUpdate) // number of clients
const client = readVaruint(singleUpdate)
readVaruint(singleUpdate) // clock
const structCount = readVaruint(singleUpdate)
const struct = singleUpdate.subarray(index)
const gap = [...varuint(1), ...varuint(client), ...varuint(9), ...varuint(structCount), ...struct]
write('seed-clock-gap', gap)

// 5. A map update whose value references a nested item of the other client.
const maps = new Y.Doc()
maps.clientID = 705
maps.getMap('root').set('a', 1)
Y.applyUpdate(maps, baseline)
maps.getText('text').insert(0, 'tail')
write('seed-map-and-text', update(maps))

// 6. An empty update (no structs, no delete set): apply twice must stay a no-op.
write('seed-empty', [0x00, 0x00])

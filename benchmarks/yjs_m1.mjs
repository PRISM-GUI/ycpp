// The M1 workload of map_bench.cpp rebuilt in Yjs, for the byte-level cross-check: same client id,
// same keys, same values, one transaction per set.
import * as Y from '../tests/differential/node_modules/yjs/dist/yjs.mjs'

const keys = 10000

const keyOf = i => `key${String(i).padStart(5, '0')}`

// The same four value kinds, in the same rotation, as value_of in map_bench.cpp.
const valueOf = i => {
  switch (i % 4) {
    case 0: return i
    case 1: return 0.5 + i
    case 2: return `value-${String(i).padStart(10, '0')}`
    default: return i % 8 < 4
  }
}

const doc = new Y.Doc()
doc.clientID = 1
const map = doc.getMap('root')
for (let i = 0; i < keys; ++i) {
  map.set(keyOf(i), valueOf(i))
}

process.stdout.write(Buffer.from(Y.encodeStateAsUpdate(doc)).toString('hex') + '\n')

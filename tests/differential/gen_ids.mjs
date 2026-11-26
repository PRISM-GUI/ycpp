// Encodes state vectors and delete sets with Yjs 13.6, so the C++ port can be checked byte for byte.
// Run from anywhere: node tests/differential/gen_ids.mjs
//
// Yjs does not export writeDeleteSet or addToDeleteSet. Merging comes from the exported
// mergeDeleteSets, and the bytes come from encodeSnapshot, which writes the delete set with
// writeDeleteSet behind a state vector that is empty here (one 0x00 byte, stripped below).
import { writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

import * as Y from 'yjs'

const here = dirname(fileURLToPath(import.meta.url))
const fixturePath = join(here, '..', 'fixtures', 'ids.json')

const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('')

const stateVectorHex = entries => hex(Y.encodeStateVector(new Map(entries)))

const deleteSetOf = adds => {
  const ds = Y.createDeleteSet()
  for (const [client, clock, len] of adds) {
    const items = ds.clients.get(client)
    if (items === undefined) {
      ds.clients.set(client, [{ clock, len }])
    } else {
      items.push({ clock, len })
    }
  }
  return Y.mergeDeleteSets([ds])
}

const mergedDeleteSets = sets => Y.mergeDeleteSets(sets)

// encodeSnapshot writes the delete set first, then the state vector. The state vector is empty
// here, so it adds a single trailing 0x00 byte, dropped below.
const deleteSetHex = ds => {
  const bytes = Y.encodeSnapshot(Y.createSnapshot(ds, new Map()))
  return hex(bytes.subarray(0, bytes.length - 1))
}

const stateVectorCases = [
  ['empty', []],
  ['single', [[1, 0]]],
  ['unsorted_insertion', [[5, 2], [1, 7], [3, 0]]],
  ['large_values', [[1234567890123, 4294967295], [1, 128]]]
]

const deleteSetCases = [
  ['empty', deleteSetOf([])],
  ['single', deleteSetOf([[1, 0, 5]])],
  ['adjacent', deleteSetOf([[1, 0, 5], [1, 5, 3]])],
  ['overlap', deleteSetOf([[1, 2, 4], [1, 0, 3]])],
  ['disjoint', deleteSetOf([[1, 10, 2], [1, 0, 3]])],
  ['same_clock', deleteSetOf([[1, 4, 2], [1, 4, 5]])],
  ['contained', deleteSetOf([[1, 0, 10], [1, 3, 2]])],
  ['two_clients', deleteSetOf([[7, 10, 2], [3, 0, 1]])],
  ['merged_sets', mergedDeleteSets([deleteSetOf([[1, 0, 2], [2, 5, 1]]), deleteSetOf([[1, 2, 3]])])],
  ['high_clocks', deleteSetOf([[1, 4294967290, 5]])]
]

const fixture = {
  yjs: '13.6.33',
  state_vectors: stateVectorCases.map(([name, entries]) => ({ name, hex: stateVectorHex(entries) })),
  delete_sets: deleteSetCases.map(([name, ds]) => ({ name, hex: deleteSetHex(ds) }))
}

writeFileSync(fixturePath, `${JSON.stringify(fixture, null, 2)}\n`)
console.log(`wrote ${fixture.state_vectors.length} state vectors and ${fixture.delete_sets.length} delete sets`)

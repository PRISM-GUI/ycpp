// Fixtures for YText.toDelta with snapshots: the edits replayed through ycpp, with what Yjs makes of
// them at each snapshot and between two snapshots. The first three cases are Yjs's own tests
// (testSnapshot and testSnapshotDeleteAfter in tests/y-text.tests.js, testSnapshots in
// tests/y-doc.tests.js); the formatting case is ours, so the ychange marks are checked on formatted
// runs and against computeYChange's item ids.
import * as fs from 'node:fs'
import * as Y from 'yjs'

const hex = bytes => Buffer.from(bytes).toString('hex')
const jsonHex = value => hex(Buffer.from(JSON.stringify(value), 'utf8'))

// The default Yjs asks a caller for: an object carrying the type and, here, the item's client.
const userChange = (type, id) => ({ type, user: id.client })

const runCase = (name, build) => {
  const doc = new Y.Doc()
  doc.clientID = 1
  doc.gc = false
  const text = doc.getText('root')
  const marks = []
  const steps = []
  build({
    apply: (ops, mark) => {
      text.applyDelta(ops)
      steps.push(mark === undefined ? { ops } : { ops, mark })
      if (mark !== undefined) marks.push([mark, Y.snapshot(doc)])
    }
  })
  const captures = []
  marks.forEach(([snapshot, value], at) => {
    captures.push({ snapshot, delta: jsonHex(text.toDelta(value)) })
    for (const [prev, earlier] of marks.slice(0, at)) {
      captures.push({
        snapshot,
        prev,
        delta: jsonHex(text.toDelta(value, earlier)),
        delta_with_user: jsonHex(text.toDelta(value, earlier, userChange))
      })
    }
  })
  return { name, gc: false, steps, text: text.toString(), captures }
}

const cases = []

// y-text.tests.js testSnapshot.
cases.push(runCase('snapshot', ({ apply }) => {
  apply([{ insert: 'abcd' }], 's1')
  apply([{ retain: 1 }, { insert: 'x' }, { delete: 1 }], 's2')
  apply([{ retain: 2 }, { delete: 1 }, { insert: 'x' }, { delete: 1 }])
}))

// y-text.tests.js testSnapshotDeleteAfter: a later insert is invisible at the snapshot and dropped.
cases.push(runCase('snapshot_delete_after', ({ apply }) => {
  apply([{ insert: 'abcd' }], 's1')
  apply([{ retain: 4 }, { insert: 'e' }])
}))

// y-doc.tests.js testSnapshots: only an insert after the snapshot, so one added run.
cases.push(runCase('snapshot_insert_after', ({ apply }) => {
  apply([{ insert: 'hello' }], 's1')
  apply([{ retain: 5 }, { insert: ' world' }], 's2')
}))

// Ours: formatting before the snapshot, then a delete and a formatted insert after it, so one run is
// removed and one added and both keep the formatting in force.
cases.push(runCase('snapshot_formatting', ({ apply }) => {
  apply([{ insert: 'abcd' }])
  apply([{ retain: 4, attributes: { bold: true } }], 's1')
  apply([{ retain: 1 }, { delete: 1 }])
  apply([{ retain: 2 }, { insert: 'X', attributes: { italic: true } }], 's2')
}))

// Ours: two adjacent items of one client, both removed at the snapshot, so only computeYChange's
// user keeps the mark of the first one in force and the two end up in one operation.
cases.push(runCase('snapshot_adjacent_removed', ({ apply }) => {
  apply([{ insert: 'ac' }], 's1')
  apply([{ retain: 1 }, { insert: 'b' }])
  apply([{ delete: 2 }], 's2')
}))

const lines = cases.map(value => JSON.stringify(value))
const body = '{\n  "yjs": "13.6.33",\n  "cases": [\n' + lines.join(',\n') + '\n  ]\n}\n'
fs.writeFileSync(new URL('./../fixtures/text_snapshot.json', import.meta.url), body)
console.log('text snapshot fixtures:', cases.length, 'cases')

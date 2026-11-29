// Records the bytes of the 'update' event Yjs 13.6.33 emits for each local transaction, in the cases
// where the order of the cleanup matters: Yjs garbage-collects and merges the new structs before it
// writes the update, so deleted content leaves as a GC struct, kept content leaves whole, the items
// one transaction added leave as one merged struct, and a struct a later transaction extends leaves
// sliced from where the peer stands.
import * as fs from 'node:fs'
import * as Y from 'yjs'

const hex = bytes => Buffer.from(bytes).toString('hex')

const runCase = (name, { gc }, transactions) => {
  const doc = new Y.Doc()
  doc.clientID = 1
  doc.gc = gc
  const updates = []
  doc.on('update', bytes => updates.push(hex(bytes)))
  for (const build of transactions) {
    Y.transact(doc, () =>
      build({ doc, text: doc.getText('text'), map: doc.getMap('map'), array: doc.getArray('array') }))
  }
  return {
    name,
    gc,
    transactions: transactions.length,
    updates,
    state: hex(Y.encodeStateAsUpdate(doc)),
    text: doc.getText('text').toString(),
    json: JSON.stringify({ map: doc.getMap('map').toJSON(), array: doc.getArray('array').toJSON() })
  }
}

const cases = []

// A pasted secret deleted before the transaction ends: with gc on the update carries a GC struct,
// never the six characters.
cases.push(runCase('deleted_in_same_transaction', { gc: true }, [
  ({ text }) => {
    text.insert(0, 'secret')
    text.delete(0, 6)
  }
]))

// The same with gc off: the deleted content stays a deleted ContentString, so it does go out.
cases.push(runCase('deleted_content_kept', { gc: false }, [
  ({ text }) => {
    text.insert(0, 'secret')
    text.delete(0, 6)
  }
]))

// Three inserts in one transaction: cleanup merges the adjacent items into one struct.
cases.push(runCase('adjacent_inserts', { gc: true }, [
  ({ text }) => {
    text.insert(0, 'a')
    text.insert(1, 'b')
    text.insert(2, 'c')
  }
]))

// A key set twice in one transaction: the first value leaves as deleted content, the second stays.
cases.push(runCase('map_key_set_twice', { gc: true }, [
  ({ map }) => {
    map.set('key', 'first')
    map.set('key', 'second')
  }
]))

// A push and a delete in one transaction: the middle element leaves as a GC struct, the other two
// stay as their own structs around it.
cases.push(runCase('array_push_then_delete', { gc: true }, [
  ({ array }) => {
    array.push(['a', 'b', 'c'])
    array.delete(1, 1)
  }
]))

// Two transactions: the second one's insert merges into the first one's struct during cleanup, so
// its update carries that struct sliced from where the peer stands, "cd" and not "abcd".
cases.push(runCase('append_after_merge', { gc: true }, [
  ({ text }) => {
    text.insert(0, 'ab')
  },
  ({ text }) => {
    text.insert(2, 'cd')
  }
]))

const lines = cases.map(value => JSON.stringify(value))
const body = '{\n  "yjs": "13.6.33",\n  "cases": [\n' + lines.join(',\n') + '\n  ]\n}\n'
fs.writeFileSync(new URL('./../fixtures/update_after_cleanup.json', import.meta.url), body)
console.log('update after cleanup fixtures:', cases.length, 'cases')
for (const value of cases) {
  console.log(`  ${value.name}: ${value.updates.length} update(s), ${value.updates.map(u => u.length / 2).join('+')} bytes`)
}

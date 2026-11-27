// Fixtures for the text type: the same steps replayed through ycpp, with what Yjs makes of them.
import * as fs from 'node:fs'
import * as Y from 'yjs'

const hex = bytes => Buffer.from(bytes).toString('hex')
const jsonHex = value => hex(Buffer.from(JSON.stringify(value), 'utf8'))

const makeDoc = (id, gc = true) => {
  const doc = new Y.Doc()
  doc.clientID = id
  doc.gc = gc
  return doc
}

// A doc a test replays into: same id as the C++ one, so the encoding can be compared byte for byte.
const newReplay = (gc = true) => {
  const doc = makeDoc(1, gc)
  return { doc, text: doc.getText('root') }
}

const snapshot = (text, step) => ({
  ...step,
  text: text.toString(),
  length: text.length,
  delta: jsonHex(text.toDelta())
})

const runCase = (name, build, gc = true) => {
  const { doc, text } = newReplay(gc)
  const events = []
  text.observe(event => events.push(jsonHex(event.delta)))
  const steps = []
  const take = step => steps.push(snapshot(text, step))
  build({
    doc,
    text,
    insert: (index, value, attributes) => {
      text.insert(index, value, attributes)
      take({ kind: 'insert', index, value, attributes })
    },
    insertEmbed: (index, value, attributes) => {
      text.insertEmbed(index, value, attributes)
      take({ kind: 'insert_embed', index, value, attributes })
    },
    erase: (index, length) => {
      text.delete(index, length)
      take({ kind: 'erase', index, count: length })
    },
    format: (index, length, attributes) => {
      text.format(index, length, attributes)
      take({ kind: 'format', index, count: length, attributes })
    },
    applyDelta: (delta, sanitize = true) => {
      text.applyDelta(delta, { sanitize })
      take({ kind: 'apply_delta', ops: delta, sanitize })
    },
    apply: update => {
      Y.applyUpdate(doc, new Uint8Array(Buffer.from(update, 'hex')))
      take({ kind: 'update', hex: update })
    }
  })
  return {
    name,
    gc,
    steps,
    text: text.toString(),
    length: text.length,
    delta: jsonHex(text.toDelta()),
    state: hex(Y.encodeStateAsUpdate(doc)),
    state_vector: hex(Y.encodeStateVector(doc)),
    events
  }
}

// A peer whose updates a case can replay; every update it produces is recorded in order.
const producer = (id, gc, actions) => {
  const doc = makeDoc(id, gc)
  const text = doc.getText('root')
  const updates = []
  doc.on('update', update => updates.push(hex(update)))
  actions(text, doc)
  return { doc, text, updates }
}

const cases = []

cases.push(runCase('local_typing', t => {
  t.insert(0, 'hello')
  t.insert(5, ' world')
  t.insert(0, 'x ')
  t.erase(2, 3)
  t.insert(5, '!', { bold: true })
  t.format(0, 4, { italic: true })
  t.insertEmbed(0, { image: 'a.png' })
}))

cases.push(runCase('format_edits', t => {
  t.insert(0, 'abcdef')
  t.format(1, 3, { bold: true })
  t.format(2, 2, { bold: null })
  t.format(0, 6, { color: 'red' })
  t.insert(3, 'X', { color: 'blue' })
}))

cases.push(runCase('format_run', t => {
  // insertAttributes writes only what the run does not already say (YText.js insertAttributes).
  t.insert(0, 'ab')
  t.format(0, 1, { bold: true })
  t.insert(1, 'X')
  t.format(0, 2, { bold: true })
  t.insert(2, 'Y', { italic: true })
}))

cases.push(runCase('sanitize_newline', t => {
  // applyDelta with sanitize off hides exactly one trailing newline, not the whole insert.
  t.applyDelta([{ insert: 'ab\n' }], false)
  t.applyDelta([{ insert: 'c\n\n' }], false)
  t.insert(0, 'z')
}))

cases.push(runCase('restore_skip', t => {
  // A negated attribute must survive the skip loop of insertNegatedAttributes.
  t.insert(0, 'ab')
  t.format(0, 1, { bold: true })
  t.format(1, 1, { bold: true })
  t.insert(1, 'X', { bold: false, italic: true })
  t.insert(2, 'W', { bold: null, italic: true })
}))

cases.push(runCase('apply_delta', t => {
  t.applyDelta([{ insert: 'Hello ' }, { insert: 'world', attributes: { bold: true } }, { insert: '!' }])
  t.applyDelta([{ retain: 6 }, { delete: 5 }, { insert: 'there', attributes: { italic: true } }])
}))

cases.push(runCase('emoji', t => {
  t.insert(0, 'a😀b')
  t.insert(2, 'x')
  t.format(1, 2, { bold: true })
  t.erase(1, 2)
}))

// A cut inside the surrogate pair: ContentString.splice replaces both halves with U+FFFD.
cases.push(runCase('emoji_split', t => {
  t.insert(0, 'a😀b')
  t.format(1, 1, { bold: true })
  t.erase(2, 1)
  t.insert(1, 'y')
}))

// Two peers editing in turn: the replay doc applies their updates in the order they happened.
cases.push(runCase('remote_sync', t => {
  const a = producer(204, true, text => {
    text.insert(0, 'abc')
    text.format(0, 2, { bold: true })
  })
  for (const update of a.updates) {
    t.apply(update)
  }
  const b = producer(205, true, text => {
    text.insert(1, 'Z')
    text.format(1, 1, { italic: true })
  })
  Y.applyUpdate(b.doc, Y.encodeStateAsUpdate(a.doc))
  b.text.insert(3, 'Y')
  for (const update of b.updates) {
    t.apply(update)
  }
}))

// Two peers inserting at the same place: Yjs's integration order decides the result.
cases.push(runCase('concurrent', t => {
  const a = producer(206, true, text => {
    text.insert(0, 'A', { bold: true })
  })
  const b = producer(207, true, text => {
    text.insert(0, 'B')
  })
  for (const update of a.updates) {
    t.apply(update)
  }
  for (const update of b.updates) {
    t.apply(update)
  }
}))

const lines = cases.map(value => JSON.stringify(value))
const body = '{\n  "yjs": "13.6.33",\n  "cases": [\n' + lines.join(',\n') + '\n  ]\n}\n'
fs.writeFileSync(new URL('./../fixtures/text.json', import.meta.url), body)
console.log('text fixtures:', cases.length, 'cases')

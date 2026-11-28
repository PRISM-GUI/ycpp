// Generates tests/fixtures/subdoc.json: scripted subdocument sessions (Yjs ContentDoc and the
// subdocs event), replayed by tests/test_subdoc.cpp.
//
//   node gen_subdoc.mjs [--out ../fixtures/subdoc.json]
import * as Y from 'yjs'
import * as fs from 'node:fs'

const args = process.argv.slice(2)
let out = new URL('../fixtures/subdoc.json', import.meta.url)
for (let index = 0; index < args.length; ++index) {
  if (args[index] === '--out') {
    out = new URL(args[index + 1], `file://${process.cwd()}/`)
    ++index
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')
const guidsOf = doc => [...doc.getSubdocGuids()]

const makeDoc = (guid, options = {}) => new Y.Doc({ guid, ...options })

const describeDoc = doc => ({
  guid: doc.guid,
  shouldLoad: doc.shouldLoad,
  autoLoad: doc.autoLoad,
})

// One parent document, a map of subdocuments and an array of them, with every transaction's
// subdocs event recorded.
const newParent = client => {
  const doc = new Y.Doc()
  doc.clientID = client
  const subdocs = doc.getMap('mysubdocs')
  const array = doc.getArray('myarray')
  const steps = []
  let event = null
  doc.on('subdocs', subdocsEvent => {
    event = {
      added: subdocsEvent.added === undefined ? [] : [...subdocsEvent.added].map(d => d.guid),
      removed: subdocsEvent.removed === undefined ? [] : [...subdocsEvent.removed].map(d => d.guid),
      loaded: subdocsEvent.loaded === undefined ? [] : [...subdocsEvent.loaded].map(d => d.guid),
    }
  })
  const record = (op, extra = {}) => {
    steps.push({
      op,
      event,
      guids: guidsOf(doc),
      v1: hex(Y.encodeStateAsUpdate(doc)),
      v2: hex(Y.encodeStateAsUpdateV2(doc)),
      ...extra,
    })
    event = null
  }
  return { doc, subdocs, array, steps, record }
}

const run = (parent, op) => {
  const { doc, subdocs, array } = parent
  switch (op.op) {
    case 'map_set': {
      const sub = makeDoc(op.guid, op.autoLoad === true ? { autoLoad: true } : {})
      if (op.shouldLoad === false) {
        sub.shouldLoad = false
      }
      if (op.load === true) {
        sub.load()
      }
      subdocs.set(op.key, sub)
      return parent.record(op, { target: describeDoc(sub) })
    }
    case 'array_insert': {
      const sub = makeDoc(op.guid, op.autoLoad === true ? { autoLoad: true } : {})
      if (op.shouldLoad === false) {
        sub.shouldLoad = false
      }
      if (op.load === true) {
        sub.load()
      }
      array.insert(op.index, [sub])
      return parent.record(op, { target: describeDoc(sub) })
    }
    case 'map_load':
      subdocs.get(op.key).load()
      return parent.record(op)
    case 'map_destroy':
      subdocs.get(op.key).destroy()
      return parent.record(op)
    case 'map_delete':
      subdocs.delete(op.key)
      return parent.record(op)
    case 'array_load':
      array.get(op.index).load()
      return parent.record(op)
    case 'array_destroy':
      array.get(op.index).destroy()
      return parent.record(op)
    case 'map_read':
      return parent.record(op, { target: describeDoc(subdocs.get(op.key)) })
    case 'array_read':
      return parent.record(op, { target: describeDoc(array.get(op.index)) })
    case 'map_set_value':
      doc.getMap(op.root).set(op.key, op.value)
      return parent.record(op)
    default:
      throw new Error(`unknown op ${op.op}`)
  }
}

const local = (name, client, ops) => {
  const parent = newParent(client)
  for (const op of ops) {
    run(parent, op)
  }
  return { name, client, steps: parent.steps }
}

// A parent whose subdocuments a second document learns about from the parent's state.
const remote = (name, client, remoteClient, ops) => {
  const parent = newParent(client)
  for (const op of ops) {
    run(parent, op)
  }
  const mirror = new Y.Doc()
  mirror.clientID = remoteClient
  const events = []
  mirror.on('subdocs', subdocsEvent => {
    events.push({
      added: subdocsEvent.added === undefined ? [] : [...subdocsEvent.added].map(d => d.guid),
      removed: subdocsEvent.removed === undefined ? [] : [...subdocsEvent.removed].map(d => d.guid),
      loaded: subdocsEvent.loaded === undefined ? [] : [...subdocsEvent.loaded].map(d => d.guid),
    })
  })
  Y.applyUpdate(mirror, Y.encodeStateAsUpdate(parent.doc))
  const subdocs = mirror.getMap('mysubdocs')
  const array = mirror.getArray('myarray')
  const read = target => (target.root === 'map' ? subdocs.get(target.key) : array.get(target.index))
  const after = [
    { op: 'apply', event: events[0], guids: guidsOf(mirror) },
    {
      op: 'subdocs',
      subdocs: [...subdocs.values()].map(describeDoc),
      array: array.toArray().map(describeDoc),
      guids: guidsOf(mirror),
    },
  ]
  for (const action of [
    { op: 'load', where: { root: 'map', key: 'a' } },
    { op: 'load', where: { root: 'array', index: 0 } },
    { op: 'delete', where: { root: 'map', key: 'a' } },
  ]) {
    events.length = 0
    if (action.op === 'load') {
      read(action.where).load()
    } else {
      subdocs.delete(action.where.key)
    }
    after.push({
      op: action.op,
      where: action.where,
      event: events[0],
      subdocs: [...subdocs.values()].map(describeDoc),
      array: array.toArray().map(describeDoc),
      guids: guidsOf(mirror),
      v1: hex(Y.encodeStateAsUpdate(mirror)),
      v2: hex(Y.encodeStateAsUpdateV2(mirror)),
    })
  }
  return { name, client, remoteClient, source: parent.steps, remote: after }
}

const scenarios = [
  local('map-set-load-destroy', 9201, [
    { op: 'map_set', key: 'a', guid: 'a', load: true },
    { op: 'map_load', key: 'a' },
    { op: 'map_destroy', key: 'a' },
    { op: 'map_set', key: 'b', guid: 'a', shouldLoad: false },
    { op: 'map_load', key: 'b' },
    { op: 'map_set', key: 'c', guid: 'c', load: true },
    { op: 'map_delete', key: 'a' },
  ]),
  local('array-load-edge-cases', 9202, [
    { op: 'array_insert', index: 0, guid: 'one' },
    { op: 'array_read', index: 0 },
    { op: 'array_destroy', index: 0 },
    { op: 'array_read', index: 0 },
    { op: 'array_load', index: 0 },
  ]),
  local('array-autoload', 9203, [
    { op: 'array_insert', index: 0, guid: 'auto', autoLoad: true },
    { op: 'array_read', index: 0 },
  ]),
  remote('remote-apply-load-delete', 9204, 9205, [
    { op: 'map_set', key: 'a', guid: 'a', load: true },
    { op: 'map_set', key: 'b', guid: 'a', shouldLoad: false },
    { op: 'map_set', key: 'c', guid: 'c', load: true },
    { op: 'array_insert', index: 0, guid: 'one' },
  ]),
]

const payload = { yjs: Y.Doc.version, scenarios }
fs.writeFileSync(out, JSON.stringify(payload, null, 1) + '\n')
console.log(`wrote ${out.pathname}: ${scenarios.length} scenarios`)

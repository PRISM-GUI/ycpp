// Generates tests/fixtures/undo.json: scripted documents whose edits are undone and redone, with the
// full v1 and v2 update bytes captured after each step. The undo manager writes its restored structs
// under the document's own client id, so with a fixed client id and capture timeout the bytes are
// reproducible; tests/test_undo.cpp replays the script and compares.
// Usage: node gen_undo.mjs [--out ../fixtures/undo.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

let out = new URL('../fixtures/undo.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  if (process.argv[index] === '--out') {
    out = new URL(process.argv[index + 1], `file://${process.cwd()}/`)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

const runScenario = scenario => {
  const doc = new Y.Doc({ gc: scenario.gc })
  doc.clientID = scenario.client
  const scope = () => {
    const target = scenario.scope
    if (target.kind === 'text') return doc.getText(target.root)
    if (target.kind === 'array') return doc.getArray(target.root)
    return doc.getMap(target.root)
  }
  const manager = new Y.UndoManager(scope(), {
    captureTimeout: scenario.captureTimeout,
    trackedOrigins: new Set([null]),
    ignoreRemoteMapChanges: scenario.ignoreRemoteMapChanges === true
  })
  const captures = {}
  // Stack events, collected between two `events` ops: [kind, type], Yjs's own event payloads.
  const events = []
  manager.on('stack-item-added', event => events.push(['added', event.type]))
  manager.on('stack-item-updated', event => events.push(['updated', event.type]))
  manager.on('stack-item-popped', event => events.push(['popped', event.type]))
  let peer = null
  // The edits a `transact` op runs inside one transaction, so a test can pin Yjs's batching.
  const applyEdit = inner => {
    switch (inner.op) {
      case 'text.insert':
        scope().insert(inner.index, inner.text)
        break
      case 'text.delete':
        scope().delete(inner.index, inner.len)
        break
      case 'text.format':
        scope().format(inner.index, inner.len, inner.attributes)
        break
      case 'array.insert':
        scope().insert(inner.index, inner.values)
        break
      case 'array.delete':
        scope().delete(inner.index, inner.len)
        break
      case 'map.set':
        scope().set(inner.key, inner.value)
        break
      case 'map.delete':
        scope().delete(inner.key)
        break
      default:
        throw new Error(`unknown edit ${inner.op}`)
    }
  }
  const ops = []
  for (const step of scenario.ops) {
    // Every op is recorded as it ran, with what Yjs answered: a return value, the stack sizes, the
    // events, or the scoped type's content.
    const op = { ...step }
    switch (step.op) {
      case 'transact':
        op.ops = step.ops || []
        Y.transact(doc, () => op.ops.forEach(applyEdit))
        break
      case 'text.insert':
      case 'text.delete':
      case 'text.format':
      case 'array.insert':
      case 'array.delete':
      case 'map.set':
      case 'map.delete':
        applyEdit(step)
        break
      case 'undo':
        op.value = manager.undo() !== null
        break
      case 'redo':
        op.value = manager.redo() !== null
        break
      case 'stacks':
        op.undo = manager.undoStack.length
        op.redo = manager.redoStack.length
        break
      case 'events':
        op.value = events.slice()
        events.length = 0
        break
      case 'content':
        op.value = typeof scope().toString === 'function'
          ? scope().toString()
          : JSON.stringify(scope().toJSON())
        break
      case 'peer.open':
        peer = new Y.Doc({ gc: scenario.gc })
        peer.clientID = scenario.client + 1
        Y.applyUpdate(peer, Y.encodeStateAsUpdate(doc))
        break
      case 'peer.text.insert':
        Y.transact(peer, () => peer.getText(scenario.scope.root).insert(step.index, step.text), 'remote')
        break
      case 'peer.text.delete':
        Y.transact(peer, () => peer.getText(scenario.scope.root).delete(step.index, step.len), 'remote')
        break
      case 'peer.sync':
        Y.applyUpdate(doc, Y.encodeStateAsUpdate(peer, Y.encodeStateVector(doc)), 'remote')
        break
      case 'stop_capturing':
        manager.stopCapturing()
        break
      case 'capture':
        captures[step.label] = {
          v1: hex(Y.encodeStateAsUpdate(doc)),
          v2: hex(Y.encodeStateAsUpdateV2(doc))
        }
        break
      default:
        throw new Error(`unknown op ${step.op}`)
    }
    ops.push(op)
  }
  return {
    name: scenario.name,
    client: scenario.client,
    gc: scenario.gc,
    scope: scenario.scope,
    captureTimeout: scenario.captureTimeout,
    ignoreRemoteMapChanges: scenario.ignoreRemoteMapChanges === true,
    ops,
    captures
  }
}

const scenarios = [
  {
    name: 'text: one insert, undo, redo',
    client: 6400,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 0,
    ops: [
      { op: 'text.insert', index: 0, text: 'hello' },
      { op: 'capture', label: 'inserted' },
      { op: 'undo' },
      { op: 'capture', label: 'undone' },
      { op: 'redo' },
      { op: 'capture', label: 'redone' }
    ]
  },
  {
    name: 'text: an edit that was deleted comes back at its old place',
    client: 6410,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 0,
    ops: [
      { op: 'text.insert', index: 0, text: 'abc' },
      { op: 'text.insert', index: 3, text: 'def' },
      { op: 'text.delete', index: 3, len: 3 },
      { op: 'capture', label: 'edited' },
      { op: 'undo' },
      { op: 'capture', label: 'undeleted' },
      { op: 'undo' },
      { op: 'capture', label: 'uninserted' }
    ]
  },
  {
    name: 'map: set then undo overwrites the restored value',
    client: 6420,
    gc: true,
    scope: { kind: 'map', root: 'm' },
    captureTimeout: 0,
    ops: [
      { op: 'map.set', key: 'k', value: 1 },
      { op: 'map.set', key: 'k', value: 2 },
      { op: 'capture', label: 'set' },
      { op: 'undo' },
      { op: 'capture', label: 'undone' },
      { op: 'redo' },
      { op: 'capture', label: 'redone' }
    ]
  },
  {
    name: 'array: delete then undo restores the order',
    client: 6430,
    gc: true,
    scope: { kind: 'array', root: 'a' },
    captureTimeout: 0,
    ops: [
      { op: 'array.insert', index: 0, values: [1, 2, 3, 4] },
      { op: 'array.delete', index: 1, len: 2 },
      { op: 'capture', label: 'deleted' },
      { op: 'undo' },
      { op: 'capture', label: 'undone' }
    ]
  },
  {
    name: 'text: formatting is undone too',
    client: 6440,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 0,
    ops: [
      { op: 'text.insert', index: 0, text: 'bold' },
      { op: 'text.format', index: 0, len: 4, attributes: { bold: true } },
      { op: 'capture', label: 'formatted' },
      { op: 'undo' },
      { op: 'capture', label: 'unformatted' }
    ]
  },
  {
    // Yjs: the step is popped and discarded, so undo answers false and neither stack keeps it.
    name: 'text: an insert its own transaction deleted cannot be undone',
    client: 6450,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 0,
    ops: [
      { op: 'transact', ops: [
        { op: 'text.insert', index: 0, text: 'abc' },
        { op: 'text.delete', index: 0, len: 3 }
      ] },
      { op: 'stacks' },
      { op: 'undo' },
      { op: 'stacks' },
      { op: 'content' }
    ]
  },
  {
    // Yjs: a deletion inside the capture window merges into the previous item, so undo removes the
    // insert and the delete together.
    name: 'text: a delete is folded into the previous item',
    client: 6460,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 10000,
    ops: [
      { op: 'text.insert', index: 0, text: 'abc' },
      { op: 'text.insert', index: 3, text: 'def' },
      { op: 'stacks' },
      { op: 'text.delete', index: 0, len: 1 },
      { op: 'stacks' },
      { op: 'undo' },
      { op: 'stacks' },
      { op: 'content' }
    ]
  },
  {
    // Yjs: a peer edit is not tracked, so it does not end the capture window; the two local inserts
    // share one item and one undo removes both.
    name: 'text: a peer edit does not end the capture window',
    client: 6470,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 10000,
    ops: [
      { op: 'text.insert', index: 0, text: 'abc' },
      { op: 'peer.open' },
      { op: 'peer.text.insert', index: 3, text: 'def' },
      { op: 'peer.sync' },
      { op: 'content' },
      { op: 'text.insert', index: 6, text: 'ghi' },
      { op: 'stacks' },
      { op: 'undo' },
      { op: 'content' },
      { op: 'undo' },
      { op: 'content' }
    ]
  },
  {
    // Yjs emits a stack-item-added for the inverse the undo itself records, and the popped event
    // names the stack it came from.
    name: 'text: the stack events an undo and a redo emit',
    client: 6480,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 0,
    ops: [
      { op: 'text.insert', index: 0, text: 'abc' },
      { op: 'events' },
      { op: 'undo' },
      { op: 'events' },
      { op: 'stacks' },
      { op: 'redo' },
      { op: 'events' }
    ]
  },
  {
    // Yjs marks a struct restored by an undo as kept and keeps the mark when two deleted structs
    // merge (Item.mergeWith ORs it), so a peer deleting the same range cannot garbage-collect the
    // content and a later undo still restores it.
    name: 'text: a kept struct survives a merge with a deleted one and a peer delete',
    client: 6490,
    gc: true,
    scope: { kind: 'text', root: 't' },
    captureTimeout: 0,
    ops: [
      { op: 'text.insert', index: 0, text: 'ab' },
      { op: 'text.insert', index: 2, text: 'x' },
      { op: 'undo' },
      { op: 'text.delete', index: 0, len: 2 },
      { op: 'capture', label: 'deleted' },
      { op: 'peer.open' },
      { op: 'peer.text.delete', index: 0, len: 3 },
      { op: 'peer.sync' },
      { op: 'transact' },
      { op: 'content' },
      { op: 'capture', label: 'peer_deleted' },
      { op: 'undo' },
      { op: 'content' },
      { op: 'capture', label: 'undone' }
    ]
  }
]

const version = JSON.parse(fs.readFileSync(new URL('./node_modules/yjs/package.json', import.meta.url))).version
const payload = { yjs: version, scenarios: scenarios.map(runScenario) }
fs.writeFileSync(out, `${JSON.stringify(payload, null, 1)}\n`)
console.log(`${out.pathname}: ${payload.scenarios.length} scenarios, ${payload.scenarios.reduce((n, s) => n + Object.keys(s.captures).length, 0)} captures`)

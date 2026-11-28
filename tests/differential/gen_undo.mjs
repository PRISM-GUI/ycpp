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
  for (const op of scenario.ops) {
    switch (op.op) {
      case 'text.insert':
        scope().insert(op.index, op.text)
        break
      case 'text.delete':
        scope().delete(op.index, op.len)
        break
      case 'text.format':
        scope().format(op.index, op.len, op.attributes)
        break
      case 'array.insert':
        scope().insert(op.index, op.values)
        break
      case 'array.delete':
        scope().delete(op.index, op.len)
        break
      case 'map.set':
        scope().set(op.key, op.value)
        break
      case 'map.delete':
        scope().delete(op.key)
        break
      case 'undo':
        manager.undo()
        break
      case 'redo':
        manager.redo()
        break
      case 'stop_capturing':
        manager.stopCapturing()
        break
      case 'capture':
        captures[op.label] = {
          v1: hex(Y.encodeStateAsUpdate(doc)),
          v2: hex(Y.encodeStateAsUpdateV2(doc))
        }
        break
      default:
        throw new Error(`unknown op ${op.op}`)
    }
  }
  return {
    name: scenario.name,
    client: scenario.client,
    gc: scenario.gc,
    scope: scenario.scope,
    captureTimeout: scenario.captureTimeout,
    ignoreRemoteMapChanges: scenario.ignoreRemoteMapChanges === true,
    ops: scenario.ops,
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
  }
]

const version = JSON.parse(fs.readFileSync(new URL('./node_modules/yjs/package.json', import.meta.url))).version
const payload = { yjs: version, scenarios: scenarios.map(runScenario) }
fs.writeFileSync(out, `${JSON.stringify(payload, null, 1)}\n`)
console.log(`${out.pathname}: ${payload.scenarios.length} scenarios, ${payload.scenarios.reduce((n, s) => n + Object.keys(s.captures).length, 0)} captures`)

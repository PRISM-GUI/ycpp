// Generates tests/fixtures/relative_positions.json: for a set of scripted documents, the Yjs binary
// encoding and JSON form of a relative position at every index/association pair, replayed by
// tests/test_relative_position.cpp. The script is fixed so a reader can follow a position back to
// the operations that built the document.
// Usage: node gen_relative_positions.mjs [--out ../fixtures/relative_positions.json]
import * as fs from 'node:fs'
import * as Y from 'yjs'

let out = new URL('../fixtures/relative_positions.json', import.meta.url)
for (let index = 2; index < process.argv.length; index += 2) {
  if (process.argv[index] === '--out') {
    out = new URL(process.argv[index + 1], `file://${process.cwd()}/`)
  } else {
    throw new Error(`unknown option ${process.argv[index]}`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

const typeOf = (doc, kind, target) => {
  if (typeof target === 'string') return kind === 'text' ? doc.getText(target) : doc.getArray(target)
  const map = doc.getMap(target.root)
  let nested = map.get(target.key)
  if (nested === undefined) {
    nested = kind === 'text' ? new Y.Text() : new Y.Array()
    map.set(target.key, nested)
  }
  return nested
}

const runScenario = (scenario, scenarioIndex) => {
  const doc = new Y.Doc({ gc: scenario.gc })
  doc.clientID = 6000 + scenarioIndex * 10
  for (const op of scenario.ops) {
    const type = typeOf(doc, op.kind, op.target)
    type.insert(op.index, op.values === undefined ? op.text : op.values)
  }
  const positions = scenario.positions.map(position => {
    const type = typeOf(doc, position.kind, position.target)
    const relative = Y.createRelativePositionFromTypeIndex(type, position.index, position.assoc)
    return {
      kind: position.kind,
      target: position.target,
      index: position.index,
      assoc: position.assoc,
      bytes: hex(Y.encodeRelativePosition(relative)),
      json: Y.relativePositionToJSON(relative)
    }
  })
  return { name: scenario.name, gc: scenario.gc, client: doc.clientID, ops: scenario.ops, positions }
}

const all = (kind, target, length) =>
  Array.from({ length: length + 1 }, (_, index) => index).flatMap(index =>
    [-1, 0, 1].map(assoc => ({ kind, target, index, assoc }))
  )

const scenarios = [
  {
    name: 'root text, every position and association',
    gc: false,
    ops: [{ do: 'insert', kind: 'text', target: 't', index: 0, text: 'abc' }],
    positions: all('text', 't', 3)
  },
  {
    // Repeated front inserts split the first item: an index then names the right half of a split.
    name: 'text built by repeated inserts at the front',
    gc: false,
    ops: [
      { do: 'insert', kind: 'text', target: 't', index: 0, text: '1' },
      { do: 'insert', kind: 'text', target: 't', index: 0, text: 'abc' },
      { do: 'insert', kind: 'text', target: 't', index: 0, text: 'z' },
      { do: 'insert', kind: 'text', target: 't', index: 0, text: 'y' },
      { do: 'insert', kind: 'text', target: 't', index: 0, text: 'x' }
    ],
    positions: all('text', 't', 8)
  },
  {
    name: 'nested text in a map: the scope is a type item',
    gc: false,
    ops: [{ do: 'insert', kind: 'text', target: { root: 'root', key: 'txt' }, index: 0, text: 'abcde' }],
    positions: [
      { kind: 'text', target: { root: 'root', key: 'txt' }, index: 0, assoc: -1 },
      { kind: 'text', target: { root: 'root', key: 'txt' }, index: 2, assoc: 0 },
      { kind: 'text', target: { root: 'root', key: 'txt' }, index: 2, assoc: -1 },
      { kind: 'text', target: { root: 'root', key: 'txt' }, index: 5, assoc: 1 }
    ]
  },
  {
    name: 'empty text: the scope is the root name',
    gc: false,
    ops: [],
    positions: [-1, 0, 1].map(assoc => ({ kind: 'text', target: 't', index: 0, assoc }))
  },
  {
    name: 'root array',
    gc: false,
    ops: [{ do: 'insert', kind: 'array', target: 'a', index: 0, values: [1, 'x', true] }],
    positions: all('array', 'a', 3)
  },
  {
    name: 'nested array in a map',
    gc: false,
    ops: [{ do: 'insert', kind: 'array', target: { root: 'root', key: 'arr' }, index: 0, values: [1, 2] }],
    positions: [
      { kind: 'array', target: { root: 'root', key: 'arr' }, index: 0, assoc: 0 },
      { kind: 'array', target: { root: 'root', key: 'arr' }, index: 1, assoc: -1 },
      { kind: 'array', target: { root: 'root', key: 'arr' }, index: 2, assoc: 1 }
    ]
  }
]

const version = JSON.parse(fs.readFileSync(new URL('./node_modules/yjs/package.json', import.meta.url))).version
const payload = { yjs: version, scenarios: scenarios.map(runScenario) }
fs.writeFileSync(out, `${JSON.stringify(payload, null, 1)}\n`)
console.log(`${out.pathname}: ${payload.scenarios.length} scenarios, ${payload.scenarios.reduce((n, s) => n + s.positions.length, 0)} positions`)

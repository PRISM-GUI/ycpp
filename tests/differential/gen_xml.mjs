// Generates tests/fixtures/xml.json: scripted Xml sessions with the state Yjs renders (toString),
// the v1 and v2 bytes of the document after every step, and the shallow and deep events Yjs fires.
//
// Usage: node gen_xml.mjs [--out ../fixtures/xml.json]
import * as Y from 'yjs'
import { writeFileSync } from 'node:fs'

let out = new URL('../fixtures/xml.json', import.meta.url)
const args = process.argv.slice(2)
for (let i = 0; i < args.length; i++) {
  if (args[i] === '--out') {
    out = new URL(args[++i], `file://${process.cwd()}/`)
  }
}

const hex = bytes => Buffer.from(bytes).toString('hex')

const describe = v => v instanceof Y.XmlElement
  ? { kind: 'element', name: v.nodeName, str: v.toString() }
  : v instanceof Y.XmlText
    ? { kind: 'text', name: '', str: v.toString() }
    : v

// ycpp reports an inserted type as an empty value: an Any cannot hold a live handle, the same
// convention tests/differential/gen_deep.mjs uses for its inserts. ycpp always reports a list
// delta insert as an array, so the fixture keeps the array too.
const plain = v => v instanceof Y.AbstractType ? {} : v

const inserted = v => (Array.isArray(v) ? v.map(plain) : plain(v))

const deltaOf = delta => delta.map(op => {
  const out = {}
  if ('insert' in op) out.insert = inserted(op.insert)
  if ('retain' in op) out.retain = op.retain
  if ('delete' in op) out.delete = op.delete
  if (op.attributes) out.attributes = op.attributes
  return out
})

const kinds = type => type instanceof Y.XmlText ? 'text' : type instanceof Y.XmlElement ? 'element' : 'fragment'

// The child a target names, addressed from the root fragment: {index} or {index, child}.
const node = (root, target) => {
  let current = root
  for (const step of target.path) {
    current = current.get(step)
  }
  return current
}

const eventOf = (node, event) => ({
  target: kinds(node),
  name: node.nodeName ?? '',
  childList: event.childListChanged ?? false,
  attributes: event.attributesChanged === undefined ? [] : [...event.attributesChanged].sort(),
  keys: [...event.changes.keys.entries()]
    .map(([key, change]) => [key, change.action, change.oldValue === undefined ? null : change.oldValue])
    .sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0)),
  delta: deltaOf(event.delta)
})

const deepEventOf = events => events.map(event => ({
  kind: kinds(event.target),
  name: event.target.nodeName ?? '',
  path: event.path,
  keys: [...event.changes.keys].map(([key, change]) =>
    [key, change.action, change.oldValue === undefined ? null : change.oldValue]),
  delta: deltaOf(event.delta)
}))

// One scenario: a single document, a root fragment, and one observed op per step.
const scenario = (name, client, ops) => {
  const doc = new Y.Doc()
  doc.clientID = client
  const root = doc.getXmlFragment('frag')
  let shallow = []
  let deep = []
  const observed = new Set()
  const watch = node => {
    if (observed.has(node)) {
      return
    }
    observed.add(node)
    node.observe(event => { shallow.push(eventOf(node, event)) })
  }
  // Every node the fragment holds reports its own attribute and child changes, as YXmlElement and
  // YXmlText do for their own observers.
  const watchAll = () => {
    watch(root)
    const walk = parent => {
      for (const child of parent.toArray()) {
        watch(child)
        if (child instanceof Y.XmlElement) {
          walk(child)
        }
      }
    }
    walk(root)
  }
  root.observeDeep(events => { deep.push(deepEventOf(events)) })
  const steps = ops.map(op => {
    shallow = []
    deep = []
    watchAll()
    run(doc, root, op)
    watchAll()
    return {
      op,
      str: root.toString(),
      length: root.length,
      children: root.toArray().map(describe),
      v1: hex(Y.encodeStateAsUpdate(doc)),
      v2: hex(Y.encodeStateAsUpdateV2(doc)),
      events: shallow,
      deep: deep
    }
  })
  return { name, client, steps }
}

const run = (doc, root, op) => {
  const target = op.target === undefined ? root : node(root, op.target)
  switch (op.op) {
    case 'insert_element':
      root.insert(op.index, [new Y.XmlElement(op.name)])
      return
    case 'insert_text':
      root.insert(op.index, [new Y.XmlText(op.text ?? '')])
      return
    case 'insert_element_after':
      root.insertAfter(root.get(op.ref), [new Y.XmlElement(op.name)])
      return
    case 'insert_text_after':
      root.insertAfter(root.get(op.ref), [new Y.XmlText(op.text ?? '')])
      return
    case 'text_insert':
      target.insert(op.at, op.text)
      return
    case 'text_format':
      target.format(op.start, op.length, op.attributes)
      return
    case 'set_attribute':
      target.setAttribute(op.key, op.value)
      return
    case 'remove_attribute':
      target.removeAttribute(op.key)
      return
    case 'delete':
      root.delete(op.index, op.length ?? 1)
      return
    case 'element_insert_text':
      target.insert(op.index, [new Y.XmlText(op.text ?? '')])
      return
    default:
      throw new Error(`unknown op ${op.op}`)
  }
}

const scenarios = [
  scenario('elements-and-attributes', 9001, [
    { op: 'insert_element', index: 0, name: 'p' },
    { op: 'insert_text', index: 1 },
    { op: 'text_insert', target: { path: [1] }, at: 0, text: 'Hello' },
    { op: 'set_attribute', target: { path: [0] }, key: 'class', value: 'bold' },
    { op: 'set_attribute', target: { path: [0] }, key: 'id', value: 'first' },
    { op: 'remove_attribute', target: { path: [0] }, key: 'id' },
    { op: 'insert_element_after', ref: 0, name: 'br' },
    { op: 'element_insert_text', target: { path: [1] }, index: 0 },
    { op: 'delete', index: 2 }
  ]),
  scenario('nested-formatting', 9002, [
    { op: 'insert_element', index: 0, name: 'div' },
    { op: 'element_insert_text', target: { path: [0] }, index: 0 },
    { op: 'text_insert', target: { path: [0, 0] }, at: 0, text: 'A' },
    { op: 'element_insert_text', target: { path: [0] }, index: 1 },
    { op: 'text_insert', target: { path: [0, 1] }, at: 0, text: 'B' },
    { op: 'element_insert_text', target: { path: [0] }, index: 2 },
    { op: 'text_insert', target: { path: [0, 2] }, at: 0, text: 'C' },
    { op: 'text_format', target: { path: [0, 0] }, start: 0, length: 1,
      attributes: { em: { strong: true } } },
    { op: 'text_format', target: { path: [0, 1] }, start: 0, length: 1,
      attributes: { em: { strong: false }, strong: true } },
    { op: 'text_format', target: { path: [0, 2] }, start: 0, length: 1,
      attributes: { em: { href: 'x' } } }
  ]),
  scenario('insert-after-unknown', 9003, [
    { op: 'insert_text', index: 0, text: 'one' },
    { op: 'insert_text_after', ref: 0, text: 'two' },
    { op: 'insert_text', index: 2, text: 'three' },
    { op: 'delete', index: 0 }
  ])
]

const payload = { yjs: Y.Doc.version ?? '13.6.33', scenarios }
writeFileSync(out, JSON.stringify(payload, null, 1) + '\n')
console.log(`wrote ${out.pathname} (${scenarios.length} scenarios)`)

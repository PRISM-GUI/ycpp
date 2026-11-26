// Generates tests/fixtures/map.json: what Yjs's YMap does for the operations tests/test_map.cpp
// replays by hand (local sets, nested maps, concurrent sets, observers).
import * as fs from 'node:fs'
import * as Y from 'yjs'

const doc = (id, gc = true) => {
  const document = new Y.Doc()
  document.clientID = id
  document.gc = gc
  return document
}

const hex = bytes => Buffer.from(bytes).toString('hex')

// Our to_json sorts keys, so compare against a key-sorted rendering of Y.Map.toJSON().
const sortKeys = value => {
  if (Array.isArray(value)) {
    return value.map(sortKeys)
  }
  if (value !== null && typeof value === 'object') {
    const out = {}
    for (const key of Object.keys(value).sort()) {
      out[key] = sortKeys(value[key])
    }
    return out
  }
  return value
}

const jsonOf = map => hex(Buffer.from(JSON.stringify(sortKeys(map.toJSON())), 'utf8'))

const stateOf = document => ({
  json: jsonOf(document.getMap('root')),
  state: hex(Y.encodeStateAsUpdate(document)),
  state_vector: hex(Y.encodeStateVector(document)),
})

// YMapEvent.keys as `key:action[:oldValue]` entries, transactions joined by slashes: an add has no
// old value, and easier to read back from C++ than nested JSON arrays.
const recordEvents = map => {
  const events = []
  map.observe(event => {
    events.push([...event.keys].map(([key, change]) =>
      change.oldValue === undefined
        ? `${key}:${change.action}`
        : `${key}:${change.action}:${JSON.stringify(change.oldValue)}`).join(','))
  })
  // Read after the operations: the transactions are only recorded as they happen.
  return () => events.join('/')
}

const localOps = () => {
  const document = doc(81)
  const map = document.getMap('root')
  const events = recordEvents(map)
  map.set('a', 1)
  map.set('b', 'two')
  map.set('a', 3)
  map.delete('b')
  return { name: 'local_ops', ...stateOf(document), events: events() }
}

const nestedMap = () => {
  const document = doc(82)
  const map = document.getMap('root')
  const events = recordEvents(map)
  map.set('outer', new Y.Map())
  map.get('outer').set('inner', 'value')
  map.set('n', 5)
  return { name: 'nested_map', ...stateOf(document), events: events() }
}

const concurrentSet = () => {
  const left = doc(83)
  const right = doc(84)
  left.getMap('root').set('k', 'from-83')
  right.getMap('root').set('k', 'from-84')
  const updates = [Y.encodeStateAsUpdate(left), Y.encodeStateAsUpdate(right)]
  const converged = doc(85)
  Y.applyUpdate(converged, updates[0])
  Y.applyUpdate(converged, updates[1])
  return { name: 'concurrent_set', ...stateOf(converged), updates: updates.map(hex).join(',') }
}

const remoteEvents = () => {
  const source = doc(86)
  const target = doc(87)
  const events = recordEvents(target.getMap('root'))
  const sourceMap = source.getMap('root')
  sourceMap.set('a', 1)
  sourceMap.set('b', 'two')
  Y.applyUpdate(target, Y.encodeStateAsUpdate(source))
  sourceMap.set('a', 2)
  Y.applyUpdate(target, Y.encodeStateAsUpdate(source))
  sourceMap.delete('b')
  Y.applyUpdate(target, Y.encodeStateAsUpdate(source))
  return { name: 'remote_events', ...stateOf(target), events: events() }
}

const gcOffDelete = () => {
  const document = doc(88, false)
  const map = document.getMap('root')
  map.set('a', 1)
  map.set('b', 2)
  map.delete('a')
  return { name: 'gc_off_delete', gc: false, ...stateOf(document) }
}

const binaryValue = () => {
  const document = doc(89)
  document.getMap('root').set('bytes', new Uint8Array([1, 2, 255]))
  return { name: 'binary_value', ...stateOf(document) }
}

const nestedReplace = () => {
  const document = doc(91)
  const map = document.getMap('root')
  const events = recordEvents(map)
  map.set('m', new Y.Map())
  map.get('m').set('inner', 1)
  map.set('m', 'flat')
  return { name: 'nested_replace', ...stateOf(document), events: events() }
}

const nestedDelete = () => {
  const document = doc(92)
  const map = document.getMap('root')
  const events = recordEvents(map)
  map.set('m', new Y.Map())
  map.get('m').set('inner', 1)
  map.delete('m')
  return { name: 'nested_delete', ...stateOf(document), events: events() }
}

const deepSmall = () => {
  const document = doc(93)
  const map = document.getMap('root')
  const events = recordEvents(map)
  const outer = new Y.Map()
  map.set('m', outer)
  const middle = new Y.Map()
  outer.set('m', middle)
  middle.set('m', 1)
  return { name: 'deep_small', ...stateOf(document), events: events() }
}

const cases = [localOps(), nestedMap(), concurrentSet(), remoteEvents(), gcOffDelete(), binaryValue(),
  nestedReplace(), nestedDelete(), deepSmall()]

const lines = cases.map(value => JSON.stringify(value))
const body = `{\n  "yjs": "13.6.33",\n  "cases": [\n${lines.join('\n')}\n  ]\n}\n`
fs.writeFileSync(new URL('../fixtures/map.json', import.meta.url), body)

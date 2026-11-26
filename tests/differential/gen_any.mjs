// Generates tests/fixtures/any.json: lib0 writeAny byte vectors for the Any tests.
// Run from tests/differential: node gen_any.mjs
import { mkdirSync, writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import * as encoding from 'lib0/encoding'

const cases = [
  ['undefined', undefined],
  ['null', null],
  ['bool_false', false],
  ['bool_true', true],
  ['int_zero', 0],
  ['int_negative', -1234],
  ['int_max31', 2147483647],
  ['int_min31', -2147483647],
  ['int_over31', 2147483648],
  ['int_negative_zero', -0],
  ['real_half', 0.5],
  ['real_pi', 3.141592653589793],
  ['real_infinity', Infinity],
  ['big_int', 1099511627783n],
  ['string_empty', ''],
  ['string_ascii', 'hello'],
  ['string_accent', 'héllo'],
  ['string_emoji', '😀'],
  ['string_mixed', 'a😀b'],
  ['binary_empty', new Uint8Array([])],
  ['binary_small', new Uint8Array([0, 1, 2, 255])],
  ['array_empty', []],
  ['array_mixed', [1, 'two', true, null, undefined]],
  ['map_empty', {}],
  ['map_simple', { a: 1, b: [true, null] }],
]

const toHex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('')

const vectors = cases.map(([name, value]) => {
  const encoder = encoding.createEncoder()
  encoding.writeAny(encoder, value)
  return { name, hex: toHex(encoding.toUint8Array(encoder)) }
})

const target = join(dirname(fileURLToPath(import.meta.url)), '..', 'fixtures', 'any.json')
mkdirSync(dirname(target), { recursive: true })
writeFileSync(target, JSON.stringify({ lib0: '0.2.120', vectors }, null, 2) + '\n')
console.log(`wrote ${vectors.length} vectors to ${target}`)

// Expected JSON text for to_json, taken from JSON.stringify so the C++ side can be checked byte for
// byte. Numbers are keyed by their IEEE-754 bit pattern, strings by their UTF-8 bytes; expected
// values are UTF-8 bytes too, so nothing here depends on C++ string escaping.
// Run from anywhere: node tests/differential/gen_json.mjs
import { writeFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'

const here = dirname(fileURLToPath(import.meta.url))
const fixturePath = join(here, '..', 'fixtures', 'json.json')

const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('')
const utf8 = text => hex(new TextEncoder().encode(text))
const json = value => utf8(JSON.stringify(value))
const bits = value => {
  const view = new DataView(new ArrayBuffer(8))
  view.setFloat64(0, value)
  return view.getBigUint64(0).toString(16).padStart(16, '0')
}

const numbers = [
  ['zero', 0],
  ['negative_zero', -0],
  ['integer', 42],
  ['hundred', 100],
  ['half', 0.5],
  ['one_and_a_half', 1.5],
  ['negative_one_and_a_half', -1.5],
  ['third', 1 / 3],
  ['one_e_minus_6', 1e-6],
  ['one_e_minus_5', 1e-5],
  ['one_e_minus_7', 1e-7],
  ['half_e_minus_7', 1.5e-7],
  ['negative_one_e_minus_7', -1e-7],
  ['one_e_20', 1e20],
  ['one_e_21', 1e21],
  ['huge_integer', 123456789012345680000],
  ['two_to_53', 2 ** 53],
  ['max_double', 1.7976931348623157e308],
  ['min_subnormal', 5e-324],
  ['nan', NaN],
  ['infinity', Infinity],
  ['negative_infinity', -Infinity]
].map(([name, value]) => ({ name, bits: bits(value), expected: json(value) }))

const strings = [
  ['plain', 'hello'],
  ['accent', 'héllo'],
  ['emoji', 'a😀b'],
  ['quotes', 'a"b\\c'],
  ['escapes', '\b\f\n\r\t'],
  ['controls', '\u0000\u001f'],
  ['del', '\u007f']
].map(([name, text]) => ({ name, input: utf8(text), expected: json(text) }))

// Ill-formed bytes: the expected text is what TextDecoder produces, i.e. U+FFFD for each maximal
// subpart, so the C++ side cannot get away with copying invalid bytes into the JSON.
const malformed = [
  ['invalid_lead_before_quote', 'c022'],
  ['overlong_null', 'c080'],
  ['truncated_four_byte', 'f09f98'],
  ['stray_continuation', '618062'],
  ['encoded_surrogate', 'eda080'],
  ['above_unicode_max', 'f5808080'],
  ['overlong_three_byte', 'e08080'],
  ['two_invalid_leads', 'fffe']
].map(([name, input]) => {
  const bytes = Uint8Array.from(input.match(/../g).map(pair => parseInt(pair, 16)))
  return { name, input, expected: json(new TextDecoder().decode(bytes)) }
})

const containers = [
  ['array_undefined', 'array_undefined', [undefined]],
  ['object_undefined', 'object_undefined', { a: undefined }],
  ['object_mixed', 'object_mixed', { a: undefined, b: true }]
].map(([name, value, contents]) => ({ name, value, expected: json(contents) }))

writeFileSync(
  fixturePath,
  `${JSON.stringify(
    { lib0: '0.2.120', numbers, strings: [...strings, ...malformed], containers },
    null,
    2
  )}\n`
)
console.log(
  `wrote ${numbers.length} numbers, ${strings.length + malformed.length} strings, ${containers.length} containers`
)

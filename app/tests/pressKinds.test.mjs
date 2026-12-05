import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import {
  bindingLabel,
  bindingsMatchRuntimeActivation,
  bindingsShareInput,
  defaultConfig,
  holdPressKindWarnings,
  normalizeConfig,
  preserveBindingSound,
  savedBindingConflictWarnings,
  withPressKind,
} from '../src/lib/model.ts'
import { validateConfig } from '../src/lib/validation.ts'

const schema = JSON.parse(readFileSync(new URL('../../config/vectorxr.schema.json', import.meta.url), 'utf8'))
const stick = '{11111111-0000-0000-0000-000000000001}'
const throttle = '{22222222-0000-0000-0000-000000000002}'
const shift = { deviceGuid: throttle, inputPath: 'button-7' }
const device = (inputPath, extra = {}) => ({ type: 'device', deviceGuid: stick, inputPath, ...extra })

const normalized = (config) => normalizeConfig(JSON.parse(JSON.stringify(config)))

test('a config without press kinds gains none', () => {
  const config = defaultConfig()
  config.modules.turbo.toggleBindings = [device('button-2')]
  const result = normalized(config)
  assert.ok(!('pressKind' in result.modules.turbo.toggleBindings[0]))
  assert.ok(!('longPressMs' in result.core) && !('doublePressMs' in result.core))
  assert.deepEqual(validateConfig(result), [])
})

test('press kinds and durations survive normalization; unknown ones read as normal', () => {
  const config = defaultConfig()
  config.core.longPressMs = 650
  config.core.doublePressMs = 5
  config.modules.turbo.toggleBindings = [
    device('button-2', { pressKind: 'long' }),
    { type: 'keyboard', chord: ['F8'], pressKind: 'double' },
    device('button-3', { pressKind: 'normal' }),
    device('button-4', { pressKind: 'triple' }),
  ]
  const result = normalized(config)
  const kinds = result.modules.turbo.toggleBindings.map((binding) => binding.pressKind)
  assert.deepEqual(kinds, ['long', 'double', undefined, undefined])
  assert.equal(result.core.longPressMs, 650)
  assert.equal(result.core.doublePressMs, 100, 'clamped to the layer bounds')
  assert.deepEqual(validateConfig(result), [])
})

test('validation refuses an unknown press kind and an out-of-range duration', () => {
  const config = defaultConfig()
  config.modules.turbo.toggleBindings = [device('button-2', { pressKind: 'triple' })]
  const kind = validateConfig(config)
  assert.equal(kind.length, 1)
  assert.match(kind[0], /modules\.turbo\.toggleBindings\[0\]\.pressKind/)

  config.modules.turbo.toggleBindings = []
  config.core.longPressMs = 100
  assert.match(validateConfig(config).join('\n'), /core\.longPressMs/)
})

test('B, B long and B double are three bindings, not a conflict', () => {
  const config = defaultConfig()
  const plain = device('button-2')
  const long = device('button-2', { pressKind: 'long' })
  const double = device('button-2', { pressKind: 'double' })
  config.modules.turbo.toggleBindings = [plain]
  config.modules.framegen.toggleBindings = [long]
  config.modules.mirror.bindings = [double]
  assert.deepEqual(savedBindingConflictWarnings(config, [plain, long, double]), [])
  assert.ok(!bindingsShareInput(plain, long))
  assert.ok(!bindingsShareInput(long, double))
  assert.ok(bindingsShareInput(long, device('button-2', { pressKind: 'long' })))
  // Nor for the profile arbitration, which mirrors the layer's.
  assert.ok(!bindingsMatchRuntimeActivation(plain, long))
  assert.ok(bindingsMatchRuntimeActivation(double, device('button-2', { pressKind: 'double' })))

  config.modules.mirror.bindings = [device('button-2', { pressKind: 'long' })]
  assert.equal(savedBindingConflictWarnings(config, [long]).length, 1, 'two B long bindings do conflict')
})

test('labels name the press kind after the input', () => {
  const plain = bindingLabel(device('button-2'))
  assert.equal(bindingLabel(device('button-2', { pressKind: 'long' })), `${plain} (long press)`)
  assert.equal(bindingLabel(device('button-2', { pressKind: 'double' })), `${plain} (double press)`)
})

test('setting a press kind and replacing the input keep the binding tidy', () => {
  const binding = device('button-2')
  const long = withPressKind(binding, 'long')
  assert.equal(long.pressKind, 'long')
  assert.ok(!('pressKind' in withPressKind(long, undefined)))
  // A new capture keeps the press kind.
  assert.equal(preserveBindingSound(long, device('button-3')).pressKind, 'long')
})

test('a Hold activation sharing its input with a long or double binding is warned about', () => {
  const config = defaultConfig()
  const hold = device('button-2')
  const long = device('button-2', { pressKind: 'long' })
  config.modules.pivotxr.activationBindings = [{ behavior: 'hold', binding: hold }]
  config.modules.turbo.toggleBindings = [long]

  const fromHold = savedBindingConflictWarnings(config, [hold])
  assert.equal(fromHold.length, 1)
  assert.match(fromHold[0].title, /can no longer be held/)
  assert.equal(holdPressKindWarnings(config, [long]).length, 1, 'shown where the long binding is edited too')

  // A toggle activation, a Hold on another input, or on Shift + B: no warning.
  config.modules.pivotxr.activationBindings = [{ behavior: 'toggle', binding: hold }]
  assert.deepEqual(holdPressKindWarnings(config, [hold, long]), [])
  config.modules.pivotxr.activationBindings = [{ behavior: 'hold', binding: device('button-3') }]
  assert.deepEqual(holdPressKindWarnings(config, [long]), [])
  config.core.modifiers = [shift]
  const shiftedHold = device('button-2', { modifiers: [shift] })
  config.modules.pivotxr.activationBindings = [{ behavior: 'hold', binding: shiftedHold }]
  assert.deepEqual(holdPressKindWarnings(config, [shiftedHold, long]), [])

  // A Hold that is itself a long press works: it stays down until released.
  const longHold = device('button-2', { pressKind: 'long' })
  config.modules.pivotxr.activationBindings = [{ behavior: 'hold', binding: longHold }]
  assert.deepEqual(holdPressKindWarnings(config, [longHold]), [])
})

test('the schema describes press kinds and durations', () => {
  assert.deepEqual(schema.$defs.pressKind.enum, ['normal', 'long', 'double'])
  for (const variant of schema.$defs.inputBinding.oneOf.slice(1)) {
    assert.equal(variant.properties.pressKind.$ref, '#/$defs/pressKind')
  }
  assert.equal(schema.$defs.core.properties.longPressMs.minimum, 200)
  assert.equal(schema.$defs.core.properties.doublePressMs.maximum, 1000)
})

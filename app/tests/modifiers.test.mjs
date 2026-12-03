import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import {
  bindingLabel,
  bindingsMatchRuntimeActivation,
  bindingsShareInput,
  defaultConfig,
  isDeclaredModifier,
  modifierLabel,
  normalizeConfig,
  preserveBindingSound,
  removeDeclaredModifier,
  savedBindingConflictWarnings,
  withBindingModifier,
} from '../src/lib/model.ts'
import { validateConfig } from '../src/lib/validation.ts'

const schema = JSON.parse(readFileSync(new URL('../../config/vectorxr.schema.json', import.meta.url), 'utf8'))
const stick = '{11111111-0000-0000-0000-000000000001}'
const throttle = '{22222222-0000-0000-0000-000000000002}'
const shift = { deviceGuid: throttle, inputPath: 'button-7', deviceName: 'Throttle', inputLabel: 'Button 7' }
const device = (guid, inputPath, modifiers) => ({ type: 'device', deviceGuid: guid, inputPath, ...(modifiers ? { modifiers } : {}) })

test('a config without modifiers gains none', () => {
  const config = defaultConfig()
  config.modules.turbo.toggleBindings = [device(stick, 'button-2')]
  const normalized = normalizeConfig(JSON.parse(JSON.stringify(config)))
  assert.ok(!('modifiers' in normalized.core))
  assert.ok(!('modifiers' in normalized.modules.turbo.toggleBindings[0]))
  assert.ok(!('modifiers' in normalized.core.osd.toggleBindings[0]))
  assert.deepEqual(validateConfig(normalized), [])
})

test('declared and required modifiers survive normalization; a repeated one counts once', () => {
  const config = defaultConfig()
  config.core.modifiers = [shift, { ...shift, deviceGuid: throttle.toUpperCase() }, { deviceGuid: '', inputPath: 'button-1' }]
  config.modules.turbo.toggleBindings = [device(stick, 'button-2', [shift])]
  const normalized = normalizeConfig(JSON.parse(JSON.stringify(config)))
  assert.deepEqual(normalized.core.modifiers, [shift])
  assert.deepEqual(normalized.modules.turbo.toggleBindings[0].modifiers, [shift])
  assert.deepEqual(validateConfig(normalized), [])
})

test('a binding on a declared modifier and an undeclared required modifier are refused', () => {
  const config = defaultConfig()
  config.core.modifiers = [shift]
  config.modules.turbo.toggleBindings = [device(throttle, 'button-7')]
  const onModifier = validateConfig(config)
  assert.equal(onModifier.length, 1)
  assert.match(onModifier[0], /modules\.turbo\.toggleBindings\[0\]/)

  config.modules.turbo.toggleBindings = [device(stick, 'button-2', [{ deviceGuid: stick, inputPath: 'button-9' }])]
  const undeclared = validateConfig(config)
  assert.equal(undeclared.length, 1)
  assert.match(undeclared[0], /modules\.turbo\.toggleBindings\[0\]\.modifiers/)

  config.modules.turbo.toggleBindings = []
  config.core.modifiers = [shift, { ...shift }]
  assert.equal(validateConfig(config).length, 1, 'a modifier declared twice')
})

test('B and Shift+B are two inputs, not a conflict', () => {
  const config = defaultConfig()
  config.core.modifiers = [shift]
  const plain = device(stick, 'button-2')
  const shifted = device(stick, 'button-2', [shift])
  config.modules.turbo.toggleBindings = [plain]
  config.modules.framegen.toggleBindings = [shifted]
  assert.deepEqual(savedBindingConflictWarnings(config, [plain]), [])
  assert.ok(!bindingsShareInput(plain, shifted))
  // Nor for the profile arbitration, which mirrors the layer's.
  assert.ok(!bindingsMatchRuntimeActivation(plain, shifted))
  assert.ok(bindingsMatchRuntimeActivation(shifted, device(stick, 'button-2', [{ ...shift, deviceGuid: throttle.toLowerCase() }])))

  config.modules.framegen.toggleBindings = [device(stick, 'button-2')]
  assert.equal(savedBindingConflictWarnings(config, [plain]).length, 1)
})

test('labels name the modifiers first', () => {
  assert.equal(bindingLabel(device(stick, 'button-2', [shift])), `${modifierLabel(shift)} + ${bindingLabel(device(stick, 'button-2'))}`)
})

test('requiring and dropping a modifier, and replacing the input, keep the list tidy', () => {
  const binding = device(stick, 'button-2')
  const required = withBindingModifier(binding, shift, true)
  assert.deepEqual(required.modifiers, [shift])
  assert.ok(!('modifiers' in withBindingModifier(required, shift, false)))
  // A new capture keeps the modifiers the binding required.
  assert.deepEqual(preserveBindingSound(required, device(stick, 'button-3')).modifiers, [shift])
  assert.ok(isDeclaredModifier(device(throttle.toLowerCase(), 'button-7'), [shift]))
})

test('undeclaring a modifier drops it from every binding', () => {
  const config = defaultConfig()
  config.core.modifiers = [shift]
  config.modules.turbo.toggleBindings = [device(stick, 'button-2', [shift])]
  config.core.osd.toggleBindings = [{ type: 'keyboard', chord: ['F8'], modifiers: [shift] }]
  removeDeclaredModifier(config, shift)
  assert.ok(!('modifiers' in config.core))
  assert.ok(!('modifiers' in config.modules.turbo.toggleBindings[0]))
  assert.ok(!('modifiers' in config.core.osd.toggleBindings[0]))
  assert.deepEqual(validateConfig(config), [])
})

test('the schema describes modifiers', () => {
  assert.equal(schema.$defs.core.properties.modifiers.$ref, '#/$defs/inputModifiers')
  assert.deepEqual(schema.$defs.inputModifier.required, ['deviceGuid', 'inputPath'])
  for (const variant of schema.$defs.inputBinding.oneOf.slice(1)) {
    assert.equal(variant.properties.modifiers.$ref, '#/$defs/inputModifiers')
  }
})

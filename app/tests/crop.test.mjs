import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import {
  cropFillDistance,
  cropFillFadeDistance,
  cropFillGain,
  cropFillHeadDirection,
  cropFillKeptRect,
  cropFillMaxFadeDistance,
  cropFillPlaceholderSample,
  cropFillSmooth,
  cropFillTint,
  cropFillKeptField,
  cropFillOpeningDistance,
  cropFillOpeningOutline,
  cropFillOutlineClipPath,
  cropFillRounded,
  rasterizeCropFillEye,
  shadeCropFill,
} from '../src/lib/cropFill.ts'
import {
  createCropProfile,
  cropFillFits,
  cropFillLimits,
  cropFillStyles,
  cropLimits,
  cropPresetIds,
  cropPresets,
  cropRetained,
  defaultConfig,
  defaultCropFillSettings,
  defaultCropModule,
  defaultCropSettings,
  moduleStateForApplication,
  normalizeConfig,
  normalizeCropFillSettings,
  normalizeCropSettings,
} from '../src/lib/model.ts'
import { configWarnings, cropFillWarnings, cropQuadViewsOverlap, cropWarnings, turboFrameGenWarnings, validateConfig } from '../src/lib/validation.ts'

const schema = JSON.parse(readFileSync(new URL('../../config/vectorxr.schema.json', import.meta.url), 'utf8'))
const dcs = { id: 'dcs', name: 'DCS', enabled: true, match: { exe: 'DCS.exe' } }
const msfs = { id: 'msfs', name: 'MSFS', enabled: true, match: { exe: 'FlightSimulator.exe' } }
// The fill as the layer's contract has it when off.
const fillOff = { enabled: false, style: 'helmet', tint: '#FFFFFF', opacity: 100, brightness: 100, softness: 30, rounding: 0, imagePath: '', imageFit: 'stretch' }
const near = (actual, expected, message) => assert.ok(Math.abs(actual - expected) < 1e-9, `${message ?? ''} ${actual} != ${expected}`)

test('configs written before Performance Crop load with it off and no crop', () => {
  const config = defaultConfig()
  delete config.modules.crop
  const normalized = normalizeConfig(config)
  assert.deepEqual(normalized.modules.crop, defaultCropModule())
  assert.deepEqual(normalized.modules.crop.defaults, { top: 0, bottom: 0, outer: 0, inner: 0, linked: false, fill: fillOff })
  assert.deepEqual(validateConfig(normalized), [])
  // Defaults are fresh objects, never shared between calls.
  defaultCropModule().defaults.top = 9
  assert.equal(defaultCropSettings().top, 0)
})

test('the crop block round-trips through normalization unchanged', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.crop = {
    enabled: true,
    defaults: { top: 5, bottom: 8, outer: 5, inner: 0, linked: false, fill: { ...fillOff } },
    profiles: [{
      name: 'DCS', enabled: true, applicationIds: ['dcs'],
      settings: {
        top: 7.5, bottom: 7.5, outer: 10, inner: 2, linked: true,
        fill: { enabled: true, style: 'image', tint: '#FFD0A0', opacity: 80, brightness: 150, softness: 12.5, rounding: 60, imagePath: 'D:\\Pictures\\visor.png', imageFit: 'cover' },
      },
    }],
  }
  const saved = JSON.parse(JSON.stringify(config))
  const normalized = normalizeConfig(saved)
  assert.deepEqual(normalized.modules.crop, config.modules.crop)
  assert.deepEqual(validateConfig(normalized), [])
  // The layer's resolver: the profile turns it on for DCS.
  assert.equal(moduleStateForApplication(normalized, 'crop', 'dcs').kind, 'custom')
})

test('crop values clamp to 0-40 and keep one decimal; junk falls back', () => {
  assert.deepEqual(normalizeCropSettings({ top: -5, bottom: 55, outer: 12.345, inner: Number.NaN, linked: 'yes' }),
    { top: 0, bottom: 40, outer: 12.3, inner: 0, linked: false, fill: fillOff })
  assert.deepEqual(normalizeCropSettings({ top: '10', bottom: Infinity, outer: null, linked: true }),
    { top: 0, bottom: 0, outer: 0, inner: 0, linked: true, fill: fillOff })
  assert.deepEqual(normalizeCropSettings(null), defaultCropSettings())
  // Missing edges in a profile take the module's defaults, like Frame Generation.
  assert.deepEqual(normalizeCropSettings({ top: 4 }, { top: 1, bottom: 2, outer: 3, inner: 0, linked: true, fill: fillOff }),
    { top: 4, bottom: 2, outer: 3, inner: 0, linked: true, fill: fillOff })
})

test('retained fractions: kept width, height and pixels', () => {
  assert.deepEqual(cropRetained(defaultCropSettings()), { horizontal: 1, vertical: 1, pixels: 1 })
  const retained = cropRetained({ top: 10, bottom: 15, outer: 10, inner: 5 })
  assert.ok(Math.abs(retained.horizontal - 0.85) < 1e-9)
  assert.ok(Math.abs(retained.vertical - 0.75) < 1e-9)
  assert.ok(Math.abs(retained.pixels - 0.6375) < 1e-9)
  // Out-of-range values count as the layer clamps them.
  const clamped = cropRetained({ top: 90, bottom: -10, outer: Number.NaN, inner: 0 })
  assert.ok(Math.abs(clamped.vertical - 0.6) < 1e-9)
  assert.equal(clamped.horizontal, 1)
})

test('presets stay in range and keep the nose side uncropped', () => {
  assert.deepEqual([...cropPresetIds], ['mild', 'cockpit', 'simRacing'])
  for (const id of cropPresetIds) {
    const preset = cropPresets[id]
    for (const value of Object.values(preset)) {
      assert.ok(value >= cropLimits.min && value <= cropLimits.max, `${id}: ${value}`)
    }
    assert.equal(preset.inner, 0, id)
    const config = defaultConfig()
    config.modules.crop.defaults = { ...preset, linked: false, fill: defaultCropFillSettings() }
    assert.deepEqual(validateConfig(config), [], id)
    assert.ok(cropRetained(preset).pixels < 1, id)
  }
})

test('out-of-range crop values block saving with the field named', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.crop.defaults.top = 41
  config.modules.crop.profiles.push({ ...createCropProfile(defaultCropSettings(), ['dcs']), name: 'DCS' })
  config.modules.crop.profiles[0].settings.inner = -1
  config.modules.crop.profiles[0].settings.outer = Number.NaN
  const errors = validateConfig(config)
  assert.ok(errors.some((error) => error.includes('modules.crop.defaults.top')), errors.join('\n'))
  assert.ok(errors.some((error) => error.includes('modules.crop.profiles[0].settings.inner')), errors.join('\n'))
  assert.ok(errors.some((error) => error.includes('modules.crop.profiles[0].settings.outer')), errors.join('\n'))
  assert.equal(errors.length, 3)
})

test('crop profiles report unknown applications and conflicts', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.crop.profiles.push(
    { ...createCropProfile(defaultCropSettings(), ['dcs']), name: 'A' },
    { ...createCropProfile(defaultCropSettings(), ['dcs', 'ghost']), name: 'B' },
  )
  const errors = validateConfig(config)
  assert.ok(errors.some((error) => error.includes('modules.crop.profiles[1]') && error.includes('ghost')))
  assert.ok(errors.some((error) => error.includes('modules.crop.profiles[1] conflicts with profiles[0]')))
})

test('crop with Quadviews on for the same game warns without blocking', () => {
  const config = defaultConfig()
  config.applications.push(dcs, msfs)
  assert.deepEqual(cropWarnings(config), [])

  config.modules.crop.profiles.push({ ...createCropProfile(defaultCropSettings(), ['dcs']), name: 'DCS' })
  assert.deepEqual(cropWarnings(config), [])
  config.modules.quadviews.profiles.push({ name: 'DCS', enabled: true, applicationIds: ['dcs'], settings: { ...config.modules.quadviews.defaults } })
  assert.deepEqual(cropQuadViewsOverlap(config), { applications: ['DCS'], defaults: false })
  const [warning] = cropWarnings(config)
  assert.match(warning, /Performance Crop and Quadviews are both on for DCS\./)
  // The two work together where VectorXR makes the quad views; the advice says where they do not.
  assert.match(warning, /In Direct3D 11 or 12 games the crop trims the peripheral views\./)
  assert.match(warning, /stays off with a headset's own quad views/)
  assert.deepEqual(validateConfig(config), [])
  // Shown on the crop and Quadviews pages, not with Turbo's advice.
  assert.deepEqual(turboFrameGenWarnings(config), [])
  assert.deepEqual(configWarnings(config), [warning])

  // A disabled profile does not count; both default profiles do.
  config.modules.crop.profiles[0].enabled = false
  assert.deepEqual(cropWarnings(config), [])
  config.modules.crop.enabled = true
  config.modules.quadviews.enabled = true
  assert.match(cropWarnings(config)[0], /both on for DCS and applications without a custom profile\./)
})

test('schema describes the generated crop module and keeps it optional', () => {
  const crop = defaultConfig().modules.crop
  assert.equal(schema.$defs.modules.properties.crop.$ref, '#/$defs/cropModule')
  assert.ok(!schema.$defs.modules.required.includes('crop'))
  for (const key of Object.keys(crop)) assert.ok(key in schema.$defs.cropModule.properties, key)
  const profile = createCropProfile(defaultCropSettings(), ['dcs'])
  for (const key of Object.keys(profile)) assert.ok(key in schema.$defs.cropProfile.properties, key)
  for (const key of schema.$defs.cropProfile.required) assert.ok(key in profile, key)
  const settings = schema.$defs.cropSettings.properties
  for (const key of Object.keys(crop.defaults)) assert.ok(key in settings, key)
  for (const [key, value] of Object.entries(crop.defaults)) if (key !== 'fill') assert.equal(settings[key].default, value, key)
  assert.equal(settings.fill.$ref, '#/$defs/cropFillSettings')
  assert.ok(!('required' in schema.$defs.cropSettings))
  for (const key of ['top', 'bottom', 'outer', 'inner']) {
    assert.deepEqual([settings[key].minimum, settings[key].maximum], [cropLimits.min, cropLimits.max], key)
  }
})

test('the fill defaults to off and matches the layer\'s contract', () => {
  assert.deepEqual(defaultCropFillSettings(), fillOff)
  assert.deepEqual(defaultCropSettings().fill, fillOff)
  assert.deepEqual([...cropFillStyles], ['helmet', 'visor', 'halo', 'color', 'image'])
  assert.deepEqual([...cropFillFits], ['stretch', 'cover', 'contain'])
  assert.deepEqual(cropFillLimits, { opacity: { min: 0, max: 100 }, brightness: { min: 0, max: 200 }, softness: { min: 0, max: 100 }, rounding: { min: 0, max: 100 } })
  assert.deepEqual(validateConfig(defaultConfig()), [])
  // Fresh objects: nothing is shared between calls, defaults and profiles.
  defaultCropSettings().fill.enabled = true
  assert.equal(defaultCropSettings().fill.enabled, false)
  const defaults = defaultCropSettings()
  const profile = createCropProfile(defaults, ['dcs'])
  assert.deepEqual(profile.settings, defaults)
  assert.notEqual(profile.settings.fill, defaults.fill)
  profile.settings.fill.style = 'halo'
  assert.equal(defaults.fill.style, 'helmet')
})

test('fill values clamp, bad names fall back and the tint is normalized', () => {
  assert.deepEqual(
    normalizeCropFillSettings({ enabled: 'yes', style: 'bucket', tint: 'red', opacity: 140, brightness: -5, softness: 250, rounding: 101, imagePath: 7, imageFit: 'zoom' }),
    { ...fillOff, opacity: 100, brightness: 0, softness: 100, rounding: 100 },
  )
  assert.deepEqual(
    normalizeCropFillSettings({ enabled: true, style: 'visor', tint: ' #abCdeF ', opacity: 55.55, brightness: 200, softness: 0, rounding: 33.33, imagePath: '  D:\\a.png ', imageFit: 'contain' }),
    { enabled: true, style: 'visor', tint: '#ABCDEF', opacity: 55.6, brightness: 200, softness: 0, rounding: 33.3, imagePath: 'D:\\a.png', imageFit: 'contain' },
  )
  for (const tint of ['#FFF', 'FFFFFF', '#GGGGGG', '#FFFFFFFF', '', null, 0xffffff]) {
    assert.equal(normalizeCropFillSettings({ tint }).tint, '#FFFFFF', String(tint))
  }
  for (const value of ['50', Number.NaN, Infinity, null, undefined]) {
    assert.equal(normalizeCropFillSettings({ opacity: value, brightness: value, softness: value }).softness, 30, String(value))
    assert.equal(normalizeCropFillSettings({ rounding: value }).rounding, 0, String(value))
  }
  assert.deepEqual(normalizeCropFillSettings(null), fillOff)
  assert.deepEqual(normalizeCropFillSettings('helmet'), fillOff)
  // What a fill leaves out comes from the fallback.
  const fallback = { ...fillOff, enabled: true, style: 'halo', tint: '#102030', softness: 60, imagePath: 'D:\\b.png', imageFit: 'cover' }
  assert.deepEqual(normalizeCropFillSettings({ opacity: 40 }, fallback), { ...fallback, opacity: 40 })
  // Everything normalization writes passes validation.
  const config = defaultConfig()
  config.modules.crop.defaults.fill = normalizeCropFillSettings({ style: '?', tint: '?', opacity: 1e9, brightness: -1e9, softness: Number.NaN, imageFit: 3 })
  assert.deepEqual(validateConfig(config), [])
})

test('a profile without a fill takes the defaults\' as a copy of its own', () => {
  const config = defaultConfig()
  config.applications.push(dcs, msfs)
  const visor = { ...fillOff, enabled: true, style: 'visor', tint: '#80C0FF', softness: 45 }
  config.modules.crop = {
    enabled: true,
    defaults: { top: 5, bottom: 8, outer: 5, inner: 0, linked: false, fill: visor },
    profiles: [
      { name: 'DCS', enabled: true, applicationIds: ['dcs'], settings: { top: 10, bottom: 10, outer: 10, inner: 0, linked: true } },
      { name: 'MSFS', enabled: true, applicationIds: ['msfs'], settings: { top: 3, bottom: 3, outer: 3, inner: 0, linked: true, fill: { style: 'halo' } } },
    ],
  }
  const normalized = normalizeConfig(JSON.parse(JSON.stringify(config)))
  const { defaults, profiles } = normalized.modules.crop
  assert.deepEqual(defaults.fill, visor)
  assert.deepEqual(profiles[0].settings.fill, visor)
  assert.deepEqual(profiles[1].settings.fill, { ...visor, style: 'halo' })
  assert.notEqual(profiles[0].settings.fill, defaults.fill)
  assert.notEqual(profiles[1].settings.fill, profiles[0].settings.fill)
  profiles[0].settings.fill.opacity = 10
  assert.equal(defaults.fill.opacity, 100)
  assert.equal(profiles[1].settings.fill.opacity, 100)
  assert.deepEqual(validateConfig(normalized), [])
  // A config written before the fill: off everywhere.
  delete config.modules.crop.defaults.fill
  delete config.modules.crop.profiles[1].settings.fill
  const old = normalizeConfig(JSON.parse(JSON.stringify(config)))
  assert.deepEqual(old.modules.crop.defaults.fill, fillOff)
  assert.deepEqual(old.modules.crop.profiles.map((profile) => profile.settings.fill), [fillOff, fillOff])
  // A preset sets the edges alone, as the editor applies it.
  const settings = old.modules.crop.profiles[0].settings
  const fill = settings.fill
  Object.assign(settings, cropPresets.cockpit, { linked: false })
  assert.equal(settings.fill, fill)
  assert.deepEqual(settings.fill, fillOff)
})

test('fill values the layer rejects block saving with the field named', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.crop.profiles.push({ ...createCropProfile(defaultCropSettings(), ['dcs']), name: 'DCS' })
  const defaults = config.modules.crop.defaults.fill
  const profile = config.modules.crop.profiles[0].settings.fill
  defaults.enabled = 'on'
  defaults.style = 'bucket'
  defaults.tint = '#12345'
  defaults.opacity = 100.5
  defaults.imageFit = 'zoom'
  profile.brightness = 201
  profile.softness = -1
  profile.imagePath = 'visor.png'
  const errors = validateConfig(config)
  for (const field of ['defaults.fill.enabled', 'defaults.fill.style', 'defaults.fill.tint', 'defaults.fill.opacity', 'defaults.fill.imageFit',
    'profiles[0].settings.fill.brightness', 'profiles[0].settings.fill.softness', 'profiles[0].settings.fill.imagePath']) {
    assert.ok(errors.some((error) => error.includes(`modules.crop.${field} `)), `${field}\n${errors.join('\n')}`)
  }
  assert.equal(errors.length, 8)
  assert.ok(errors.includes('modules.crop.defaults.fill.opacity must be between 0 and 100'))
  assert.ok(errors.includes('modules.crop.profiles[0].settings.fill.brightness must be between 0 and 200'))
  assert.ok(errors.includes('modules.crop.defaults.fill.tint must be a color like #RRGGBB'))

  // The picture: a PNG's full path, or none.
  const paths = (imagePath) => {
    const fresh = defaultConfig()
    fresh.modules.crop.defaults.fill.imagePath = imagePath
    return validateConfig(fresh)
  }
  for (const good of ['', 'D:\\Pictures\\visor.png', 'c:/pictures/My Visor.PNG', '\\\\server\\share\\frames\\halo.Png']) {
    assert.deepEqual(paths(good), [], good)
  }
  for (const bad of ['visor.png', '..\\visor.png', 'D:\\Pictures\\visor.jpg', 'D:\\Pictures\\visor', 'D:\\Pictures\\vi|sor.png', ' ', 7, null]) {
    const [error, ...rest] = paths(bad)
    assert.match(error ?? '', /^modules\.crop\.defaults\.fill\.imagePath must be the full path of a PNG file/, String(bad))
    assert.equal(rest.length, 0)
  }
  // A crop block that lost its fill does not save: the layer would read it as off.
  const missing = defaultConfig()
  delete missing.modules.crop.defaults.fill
  assert.deepEqual(validateConfig(missing), ['modules.crop.defaults.fill is required'])
})

test('a fill set to the user\'s picture with none chosen warns without blocking', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.crop.profiles.push({ ...createCropProfile(defaultCropSettings(), ['dcs']), name: 'DCS' })
  const defaults = config.modules.crop.defaults.fill
  const profile = config.modules.crop.profiles[0].settings.fill
  assert.deepEqual(cropFillWarnings(config), [])

  Object.assign(profile, { enabled: true, style: 'image' })
  const [warning, ...rest] = cropFillWarnings(config)
  assert.match(warning, /^The Performance Crop fill is set to your own picture in DCS, but no PNG is chosen\./)
  assert.equal(rest.length, 0)
  assert.deepEqual(validateConfig(config), [])
  assert.deepEqual(configWarnings(config), [warning])
  // Not Quadviews' advice.
  assert.deepEqual(cropWarnings(config), [])

  // The Default Profile counts while it is on.
  Object.assign(defaults, { enabled: true, style: 'image' })
  assert.deepEqual(cropFillWarnings(config), [warning])
  config.modules.crop.enabled = true
  assert.match(cropFillWarnings(config)[0], /in the Default Profile and DCS, but/)

  // A chosen picture, another style, the fill off or the profile off: no advice.
  defaults.imagePath = 'D:\\Pictures\\visor.png'
  profile.style = 'helmet'
  assert.deepEqual(cropFillWarnings(config), [])
  Object.assign(profile, { style: 'image', enabled: false })
  assert.deepEqual(cropFillWarnings(config), [])
  profile.enabled = true
  config.modules.crop.profiles[0].enabled = false
  assert.deepEqual(cropFillWarnings(config), [])
})

// A small reader of the schema's own keywords, enough for the fill's block.
function schemaErrors(definition, value, path = 'fill') {
  if (definition.$ref) return schemaErrors(schema.$defs[definition.$ref.replace('#/$defs/', '')], value, path)
  const errors = []
  const typeOf = value === null ? 'null' : Array.isArray(value) ? 'array' : typeof value
  if (definition.type && typeOf !== definition.type) return [`${path}: ${typeOf}`]
  if (definition.enum && !definition.enum.includes(value)) errors.push(`${path}: enum`)
  if (definition.pattern && !new RegExp(definition.pattern).test(value)) errors.push(`${path}: pattern`)
  if (definition.minimum !== undefined && value < definition.minimum) errors.push(`${path}: minimum`)
  if (definition.maximum !== undefined && value > definition.maximum) errors.push(`${path}: maximum`)
  if (definition.type === 'object') {
    for (const [key, item] of Object.entries(value)) {
      if (key in (definition.properties ?? {})) errors.push(...schemaErrors(definition.properties[key], item, `${path}.${key}`))
      else if (definition.additionalProperties === false) errors.push(`${path}.${key}: additional`)
    }
    for (const key of definition.required ?? []) if (!(key in value)) errors.push(`${path}.${key}: required`)
  }
  return errors
}

test('schema describes the fill, accepts what the app writes and rejects what the layer does', () => {
  const definition = schema.$defs.cropFillSettings
  assert.equal(definition.additionalProperties, false)
  assert.deepEqual(Object.keys(definition.properties), Object.keys(fillOff))
  for (const [key, value] of Object.entries(fillOff)) assert.equal(definition.properties[key].default, value, key)
  assert.deepEqual(definition.properties.style.enum, [...cropFillStyles])
  assert.deepEqual(definition.properties.imageFit.enum, [...cropFillFits])
  for (const [key, { min, max }] of Object.entries(cropFillLimits)) {
    assert.deepEqual([definition.properties[key].minimum, definition.properties[key].maximum], [min, max], key)
  }

  const settings = schema.$defs.cropSettings
  assert.deepEqual(schemaErrors(settings, defaultCropSettings(), 'settings'), [])
  assert.deepEqual(schemaErrors(settings, { top: 5 }, 'settings'), [])
  assert.deepEqual(schemaErrors(settings, { top: 5, fill: {} }, 'settings'), [])
  const full = { enabled: true, style: 'image', tint: '#ffd0A0', opacity: 80, brightness: 150, softness: 12.5, rounding: 60, imagePath: 'D:\\Pictures\\visor.png', imageFit: 'cover' }
  assert.deepEqual(schemaErrors(definition, full), [])
  for (const style of cropFillStyles) assert.deepEqual(schemaErrors(definition, { ...full, style }), [], style)
  for (const imageFit of cropFillFits) assert.deepEqual(schemaErrors(definition, { ...full, imageFit }), [], imageFit)
  for (const [bad, error] of [
    [{ style: 'bucket' }, 'fill.style: enum'], [{ imageFit: 'zoom' }, 'fill.imageFit: enum'],
    [{ tint: '#FFF' }, 'fill.tint: pattern'], [{ tint: 'FFFFFF' }, 'fill.tint: pattern'], [{ tint: '#GGGGGG' }, 'fill.tint: pattern'],
    [{ opacity: 101 }, 'fill.opacity: maximum'], [{ opacity: -1 }, 'fill.opacity: minimum'],
    [{ brightness: 201 }, 'fill.brightness: maximum'], [{ softness: 100.5 }, 'fill.softness: maximum'],
    [{ rounding: 100.5 }, 'fill.rounding: maximum'], [{ rounding: -1 }, 'fill.rounding: minimum'],
    [{ enabled: 'yes' }, 'fill.enabled: string'], [{ opacity: '80' }, 'fill.opacity: string'], [{ imagePath: null }, 'fill.imagePath: null'],
    [{ color: '#FFFFFF' }, 'fill.color: additional'],
  ]) {
    assert.deepEqual(schemaErrors(definition, { ...full, ...bad }), [error], JSON.stringify(bad))
  }
  // The same values the app's own validation and normalization turn away.
  assert.deepEqual(schemaErrors(definition, normalizeCropFillSettings({ ...full, style: 'bucket', opacity: 101, tint: '#GGGGGG' })), [])
})

// The preview's picture: the same numbers as the layer's Shader::Shade.
const whole = { top: 0, bottom: 0, outer: 0, inner: 0 }
const cockpit = { top: 10, bottom: 20, outer: 15, inner: 5 }
const shown = { ...fillOff, enabled: true, softness: 0 }
const grey = (color) => { near(color.red, color.green); near(color.green, color.blue); return color.red }

test('preview: the kept rectangle follows the edges, mirrored between the eyes', () => {
  assert.deepEqual(cropFillKeptRect(whole, 0), { left: -1, right: 1, down: -1, up: 1 })
  const left = cropFillKeptRect(cockpit, 0)
  const right = cropFillKeptRect(cockpit, 1)
  near(left.left, -0.7); near(left.right, 0.9); near(left.down, -0.6); near(left.up, 0.8)
  near(right.left, -0.9); near(right.right, 0.7); near(right.down, -0.6); near(right.up, 0.8)
  // Out-of-range edges count as the layer clamps them.
  assert.deepEqual(cropFillKeptRect({ top: 90, bottom: -5, outer: Number.NaN, inner: 0 }, 0), { left: -1, right: 1, down: -1, up: 1 - 0.8 })

  const kept = { left: -0.5, right: 0.5, down: -0.25, up: 0.25 }
  assert.equal(cropFillDistance(kept, 0, 0), 0)
  assert.equal(cropFillDistance(kept, 0.5, 0.25), 0)
  near(cropFillDistance(kept, 0.7, 0), 0.2)
  near(cropFillDistance(kept, 0, -0.35), 0.1)
  near(cropFillDistance(kept, 0.8, 0.65), 0.5)

  // An uncanted eye: azimuth atan(x), elevation atan(y / hypot(x, 1)).
  assert.deepEqual(cropFillHeadDirection(0, 0), { azimuth: 0, elevation: 0 })
  near(cropFillHeadDirection(1, 0).azimuth, Math.PI / 4)
  near(cropFillHeadDirection(-1, 0).azimuth, -Math.PI / 4)
  near(cropFillHeadDirection(0, 1).elevation, Math.PI / 4)
  near(cropFillHeadDirection(1, 1).elevation, Math.atan(Math.SQRT1_2))
})

test('preview: black under the game\'s image, the fill outside it', () => {
  const kept = cropFillKeptRect(cockpit, 0)
  const black = { red: 0, green: 0, blue: 0 }
  for (const style of cropFillStyles) {
    const fill = { ...shown, style }
    assert.deepEqual(shadeCropFill(fill, kept, 0, 0, cropFillPlaceholderSample), black, style)
    assert.deepEqual(shadeCropFill(fill, kept, kept.right, kept.up, cropFillPlaceholderSample), black, style)
    assert.ok(grey(shadeCropFill(fill, kept, -0.9, 0, cropFillPlaceholderSample)) > 0, style)
  }
  // The user's picture: black without one, the sample with one.
  const image = { ...shown, style: 'image' }
  assert.deepEqual(shadeCropFill(image, kept, -0.9, 0), black)
  assert.deepEqual(shadeCropFill(image, kept, -0.9, 0, () => ({ red: 0.2, green: 0.4, blue: 0.6 })), { red: 0.2, green: 0.4, blue: 0.6 })
  assert.ok([0.3, 0.5].includes(grey(shadeCropFill(image, kept, -0.9, 0, cropFillPlaceholderSample))))
  // Opacity 0 or brightness 0: nothing shows.
  assert.deepEqual(shadeCropFill({ ...shown, opacity: 0 }, kept, -0.9, 0), black)
  assert.deepEqual(shadeCropFill({ ...shown, brightness: 0 }, kept, -0.9, 0), black)
})

test('preview: the styles draw as the layer does', () => {
  const kept = { left: -0.5, right: 0.5, down: -0.5, up: 0.5 }
  const at = (style, x, y) => grey(shadeCropFill({ ...shown, style }, kept, x, y))
  const smooth = cropFillSmooth

  // Helmet: a lit lip at the opening, brighter than the shell behind it.
  near(at('helmet', 0.504, 0), 0.85)
  const shell = (distance) => 0.16 + 0.26 * (1 - smooth(0.05, 0.45, distance))
  near(at('helmet', 0.6, 0), shell(0.1))
  near(at('helmet', 0.9, 0), shell(0.4))
  assert.ok(at('helmet', 0.504, 0) > at('helmet', 0.6, 0) && at('helmet', 0.6, 0) > at('helmet', 0.9, 0))
  near(at('helmet', 1, 0), 0.16)
  // Its seam darkens the shell by 35% at 0.14.
  near(at('helmet', 0.64, 0), shell(0.14) * 0.65)

  // Visor: a dark frame, one bright line at 0.035-0.05, heavier corners, ribs below.
  near(at('visor', 0.5425, 0), 0.9)
  near(at('visor', 0.7, 0), 0.10 + 0.12 * (1 - smooth(0, 0.5, 0.2)))
  near(at('visor', 0.7, 0.7) - (0.10 + 0.12 * (1 - smooth(0, 0.5, Math.hypot(0.2, 0.2)))), 0.05)
  const below = [...Array(40)].map((_, step) => at('visor', 0, -0.6 - step * 0.01) - (0.10 + 0.12 * (1 - smooth(0, 0.5, 0.1 + step * 0.01))))
  assert.ok(below.every((extra) => Math.abs(extra) < 1e-9 || Math.abs(extra - 0.07) < 1e-9))
  assert.ok(below.some((extra) => extra > 0.06) && below.some((extra) => extra < 0.01))
  const rib = Math.atan(-0.7) / (3.5 * Math.PI / 180)
  near(below[10], rib - Math.floor(rib) < 0.35 ? 0.07 : 0)

  // Halo: a dark cockpit and a bar over the opening, lit along its middle,
  // lowest straight ahead.
  near(at('halo', 0, 0.5 + 0.015 + 0.055), 0.8)
  near(at('halo', 0, 0.5 + 0.015 + 0.0275), 0.2 + 0.6 * 0.75)
  near(at('halo', 0, 0.51), 0.07 + 0.05 * (1 - smooth(0, 0.4, 0.01)))
  near(at('halo', 0, 0.7), 0.07 + 0.05 * (1 - smooth(0, 0.4, 0.2)))
  near(at('halo', 0, -0.7), 0.07 + 0.05 * (1 - smooth(0, 0.4, 0.2)))
  const azimuth = Math.atan(0.4)
  near(at('halo', 0.4, 0.5 + 0.015 + 0.10 * azimuth * azimuth + 0.055), 0.8)
  assert.ok(at('halo', 0.4, 0.5 + 0.015 + 0.055) < 0.8)

  // Plain colour: the tint alone, everywhere outside.
  near(at('color', 0.6, 0), 1)
  near(at('color', -1, -1), 1)
})

test('preview: softness fades the picture in from the game\'s edge', () => {
  near(cropFillMaxFadeDistance, 0.35)
  assert.equal(cropFillFadeDistance({ softness: 0 }), 0)
  near(cropFillFadeDistance({ softness: 30 }), 0.105)
  near(cropFillFadeDistance({ softness: 100 }), 0.35)
  near(cropFillFadeDistance({ softness: 400 }), 0.35)
  assert.equal(cropFillFadeDistance({ softness: Number.NaN }), 0)
  assert.equal(cropFillSmooth(0, 1, 0), 0)
  assert.equal(cropFillSmooth(0, 1, 0.5), 0.5)
  assert.equal(cropFillSmooth(0, 1, 1), 1)
  near(cropFillSmooth(0, 1, 0.25), 0.15625)
  assert.deepEqual([cropFillSmooth(0, 0, 0), cropFillSmooth(0, 0, 1e-9)], [0, 1])

  const kept = { left: -0.5, right: 0.5, down: -0.5, up: 0.5 }
  const fill = { ...shown, style: 'color', softness: 100 }
  const at = (distance) => grey(shadeCropFill(fill, kept, 0.5 + distance, 0))
  assert.equal(at(0), 0)
  near(at(0.175), 0.5)
  near(at(0.35), 1)
  near(at(0.5), 1)
  assert.ok(at(0.05) < at(0.1) && at(0.1) < at(0.175) && at(0.175) < at(0.3))
  // Softness 0: the picture starts at the edge.
  near(grey(shadeCropFill({ ...fill, softness: 0 }, kept, 0.5001, 0)), 1)
})

test('preview: opacity, brightness and tint scale the picture as in the layer', () => {
  near(cropFillGain({ opacity: 100, brightness: 100 }), 1)
  near(cropFillGain({ opacity: 50, brightness: 100 }), 0.5)
  near(cropFillGain({ opacity: 50, brightness: 200 }), 1)
  near(cropFillGain({ opacity: 100, brightness: 150 }), 1.5)
  near(cropFillGain({ opacity: 250, brightness: 900 }), 2)
  assert.equal(cropFillGain({ opacity: -3, brightness: 100 }), 0)
  assert.equal(cropFillGain({ opacity: Number.NaN, brightness: 100 }), 0)
  assert.deepEqual(cropFillTint('#FFFFFF'), [1, 1, 1])
  assert.deepEqual(cropFillTint('#ff8000'), [1, 128 / 255, 0])
  assert.deepEqual(cropFillTint('orange'), [1, 1, 1])

  const kept = { left: -0.5, right: 0.5, down: -0.5, up: 0.5 }
  const shell = grey(shadeCropFill({ ...shown, style: 'helmet' }, kept, 0.7, 0))
  near(grey(shadeCropFill({ ...shown, style: 'helmet', opacity: 50 }, kept, 0.7, 0)), shell * 0.5)
  near(grey(shadeCropFill({ ...shown, style: 'helmet', brightness: 150 }, kept, 0.7, 0)), shell * 1.5)
  near(grey(shadeCropFill({ ...shown, style: 'helmet', opacity: 40, brightness: 50 }, kept, 0.7, 0)), shell * 0.2)
  // Channels stop at 1.
  assert.equal(grey(shadeCropFill({ ...shown, style: 'color', brightness: 200 }, kept, 0.7, 0)), 1)
  const tinted = shadeCropFill({ ...shown, style: 'helmet', tint: '#FF8000', opacity: 50 }, kept, 0.7, 0)
  near(tinted.red, shell * 0.5)
  near(tinted.green, shell * 0.5 * 128 / 255)
  assert.equal(tinted.blue, 0)
})

test('preview: an eye rasterizes to opaque pixels, black where the game\'s image is', () => {
  const size = 20
  const fill = { ...shown, style: 'color', tint: '#336699' }
  const pixels = rasterizeCropFillEye(fill, { top: 10, bottom: 20, outer: 30, inner: 0 }, 0, size, size)
  assert.equal(pixels.length, size * size * 4)
  const pixel = (column, row) => [...pixels.slice((row * size + column) * 4, (row * size + column) * 4 + 4)]
  // Row 0 is the top; the left eye's outer edge is its left.
  assert.deepEqual(pixel(0, 0), [0x33, 0x66, 0x99, 255])
  assert.deepEqual(pixel(10, 1), [0x33, 0x66, 0x99, 255])
  assert.deepEqual(pixel(10, 2), [0, 0, 0, 255])
  assert.deepEqual(pixel(5, 10), [0x33, 0x66, 0x99, 255])
  assert.deepEqual(pixel(6, 10), [0, 0, 0, 255])
  assert.deepEqual(pixel(19, 10), [0, 0, 0, 255])
  assert.deepEqual(pixel(10, 15), [0, 0, 0, 255])
  assert.deepEqual(pixel(10, 16), [0x33, 0x66, 0x99, 255])
  // The right eye mirrors it.
  const right = rasterizeCropFillEye(fill, { top: 10, bottom: 20, outer: 30, inner: 0 }, 1, size, size)
  assert.deepEqual([...right.slice((10 * size + 14) * 4, (10 * size + 14) * 4 + 3)], [0x33, 0x66, 0x99])
  assert.deepEqual([...right.slice((10 * size + 13) * 4, (10 * size + 13) * 4 + 3)], [0, 0, 0])
  assert.deepEqual([...right.slice((10 * size) * 4, (10 * size) * 4 + 3)], [0, 0, 0])
  // No crop: all of it under the game's image.
  assert.ok(rasterizeCropFillEye(fill, whole, 0, 4, 4).every((value, index) => value === (index % 4 === 3 ? 255 : 0)))
})

// Corner rounding: the same shape and numbers as the layer's (crop_fill.cpp).
test('preview: corner rounding leaves one opening for both eyes, the box at 0 and an oval at 100', () => {
  const box = { azimuthMin: -0.8, azimuthMax: 0.6, elevationMin: -0.5, elevationMax: 0.3 }
  const at = (rounding, azimuth, elevation) => cropFillOpeningDistance(box, rounding, { azimuth, elevation })
  near(at(0, 0.7, -0.1), 0.1)
  near(at(0, 0.9, 0.7), 0.5)
  near(at(0, -0.1, -0.1), -0.4)
  for (const rounding of [0.25, 0.5, 1]) {
    near(at(rounding, 0.7, -0.1), 0.1)
    near(at(rounding, -0.8, -0.1), 0)
    near(at(rounding, -0.1, 0.3), 0)
    assert.ok(at(rounding, 0.599, 0.299) > 0, String(rounding))
    assert.ok(at(rounding, -0.1, -0.1) < 0, String(rounding))
  }
  // At 1 it is the ellipse inside the box.
  for (let i = 0; i < 16; i += 1) {
    const angle = 2 * Math.PI * (i + 0.37) / 16
    assert.ok(Math.abs(at(1, -0.1 + 0.7 * Math.cos(angle), -0.1 + 0.4 * Math.sin(angle))) < 1e-6)
  }

  // The preview's eyes look 5 degrees outward for this shape, so its ends
  // are on the eyes' outer edges as in a headset.
  const turn = 5 * Math.PI / 180
  const wide = cropFillKeptField(whole)
  near(wide.azimuthMin, -Math.PI / 4 - turn)
  near(wide.azimuthMax, Math.PI / 4 + turn)
  near(wide.elevationMax, Math.PI / 4)
  const opening = cropFillKeptField(cockpit)
  near(opening.azimuthMin, Math.atan(-0.7) - turn)
  near(opening.azimuthMax, Math.atan(0.7) + turn)
  assert.ok(opening.elevationMax < wide.elevationMax && opening.elevationMin > wide.elevationMin)

  const square = { ...shown, style: 'color' }
  const round = { ...square, rounding: 100 }
  const half = { ...square, rounding: 50 }
  let cornersFilled = 0
  let open = 0
  for (const eye of [0, 1]) {
    const kept = cropFillKeptRect(cockpit, eye)
    const rounded = { eye, opening }
    for (let row = 0; row < 40; row += 1) {
      for (let column = 0; column < 40; column += 1) {
        const x = -1 + (column + 0.5) / 20
        const y = -1 + (row + 0.5) / 20
        const plain = grey(shadeCropFill(square, kept, x, y))
        // Without the opening's box, and at rounding 0 with it, nothing changes.
        assert.equal(grey(shadeCropFill(round, kept, x, y)), plain)
        assert.equal(grey(shadeCropFill(square, kept, x, y, undefined, rounded)), plain)
        const full = grey(shadeCropFill(round, kept, x, y, undefined, rounded))
        const halfway = grey(shadeCropFill(half, kept, x, y, undefined, rounded))
        assert.ok(full >= halfway && halfway >= plain)
        const inRect = cropFillDistance(kept, x, y) <= 0
        assert.equal(full > 0, !inRect || cropFillRounded(round, opening, eye, x, y) > 0)
        if (inRect && full > 0) cornersFilled += 1
        if (inRect && full === 0) open += 1
        // The eyes mirror each other.
        near(full, grey(shadeCropFill(round, cropFillKeptRect(cockpit, 1 - eye), -x, y, undefined, { eye: 1 - eye, opening })))
      }
    }
  }
  assert.ok(cornersFilled > 100 && open > 800, `${cornersFilled} ${open}`)

  // The nose-side edge stays the crop's: the other eye sees farther that way.
  const kept = cropFillKeptRect(cockpit, 0)
  const left = { eye: 0, opening }
  assert.equal(grey(shadeCropFill(round, kept, kept.right - 1e-3, 0, undefined, left)), 0)
  assert.ok(grey(shadeCropFill(round, kept, kept.right + 1e-3, 0, undefined, left)) > 0)
  // The outer edge's corners are rounded away.
  assert.ok(grey(shadeCropFill(round, kept, kept.left + 0.02, kept.up - 0.02, undefined, left)) > 0)
  assert.equal(grey(shadeCropFill(round, kept, kept.right - 0.02, kept.up - 0.75, undefined, left)), 0)
  // The fade follows the rounded edge, in tangent units.
  const soft = { ...round, softness: 100 }
  // A point a little outside the curve, on the way from the kept corner to the middle.
  let corner = [kept.left, kept.down]
  for (let t = 0; t < 1 && cropFillRounded(soft, opening, 0, ...corner) > 0.05; t += 0.002) {
    corner = [kept.left + t * (0 - kept.left), kept.down + t * (0 - kept.down)]
  }
  const inCorner = cropFillRounded(soft, opening, 0, ...corner)
  assert.ok(inCorner > 0.02 && inCorner <= 0.05, String(inCorner))
  near(grey(shadeCropFill(soft, kept, ...corner, undefined, left)), cropFillSmooth(0, 0.35, inCorner))
  const step = 1e-3
  const slope = Math.hypot(
    (cropFillRounded(soft, opening, 0, corner[0] + step, corner[1]) - inCorner) / step,
    (cropFillRounded(soft, opening, 0, corner[0], corner[1] + step) - inCorner) / step,
  )
  assert.ok(slope > 0.9 && slope < 1.1, String(slope))

  // The raster takes the rounding from the settings.
  const size = 40
  const plainPixels = rasterizeCropFillEye(square, cockpit, 0, size, size)
  assert.deepEqual(rasterizeCropFillEye({ ...square, rounding: 0 }, cockpit, 0, size, size), plainPixels)
  const roundPixels = rasterizeCropFillEye(round, cockpit, 0, size, size)
  let more = 0
  for (let index = 0; index < plainPixels.length; index += 4) {
    assert.ok(roundPixels[index] >= plainPixels[index])
    if (roundPixels[index] > plainPixels[index]) more += 1
  }
  assert.ok(more > 50, String(more))
})

test('preview: the rounded opening\'s outline lies in the kept rectangle and shrinks with rounding', () => {
  assert.equal(cropFillOpeningOutline({ rounding: 0 }, cockpit, 0), null)
  assert.equal(cropFillOpeningOutline({ rounding: Number.NaN }, cockpit, 0), null)
  const area = (points) => Math.abs(points.reduce((sum, [x, y], index) => {
    const [nx, ny] = points[(index + 1) % points.length]
    return sum + x * ny - nx * y
  }, 0)) / 2
  let previous = 1
  for (const rounding of [10, 50, 100]) {
    for (const eye of [0, 1]) {
      const outline = cropFillOpeningOutline({ rounding }, cockpit, eye)
      assert.ok(outline.length > 20, `${rounding} ${eye}`)
      for (const [u, v] of outline) assert.ok(u >= 0 && u <= 1 && v >= 0 && v <= 1, `${u} ${v}`)
    }
    const left = area(cropFillOpeningOutline({ rounding }, cockpit, 0))
    assert.ok(Math.abs(left - area(cropFillOpeningOutline({ rounding }, cockpit, 1))) < 1e-6)
    assert.ok(left < previous && left > 0.5, `${rounding}: ${left}`)
    previous = left
  }
  assert.equal(cropFillOutlineClipPath([[0, 0], [1, 0.25], [0.5, 1]]), 'polygon(0.00% 0.00%, 100.00% 25.00%, 50.00% 100.00%)')
  assert.equal(cropFillOutlineClipPath([]), 'polygon(0 0)')
  // The left eye's nose side (its right) stays straight: the outline reaches it.
  const outline = cropFillOpeningOutline({ rounding: 100 }, cockpit, 0)
  assert.ok(outline.filter(([u]) => u === 1).length > 5)
  assert.ok(outline.every(([u, v]) => u > 0 || (v > 0.2 && v < 0.8)))
})

test('corner rounding is on the fill\'s editor, disabled with the reason while the fill is off', () => {
  const editor = readFileSync(new URL('../src/components/CropFillFields.vue', import.meta.url), 'utf8')
  assert.match(editor, /const levels: CropFillLevel\[\] = \['opacity', 'brightness', 'softness', 'rounding'\]/)
  const off = editor.slice(editor.indexOf('<template v-if="!fill.enabled">'), editor.indexOf('<template v-else>'))
  assert.ok(off.includes("t('crop.fill.rounding.needsFill')"))
  assert.equal((off.match(/ disabled /g) ?? []).length, 2)
  assert.ok(!off.includes('v-model'))
  assert.ok(editor.includes('fill.value.rounding'))
  const config = defaultConfig()
  config.modules.crop.defaults.fill.rounding = 101
  assert.ok(validateConfig(config).some((error) => error.includes('fill.rounding')))
})

test('the fill\'s editor is part of the shared crop editor and reads no local file', () => {
  const source = (name) => readFileSync(new URL(`../src/components/${name}`, import.meta.url), 'utf8')
  assert.match(source('CropSettingsFields.vue'), /<CropFillFields :settings="settings" \/>/)
  const editor = source('CropFillFields.vue')
  for (const key of ['crop.fill.heading', 'crop.fill.notes.live', 'crop.fill.notes.cropOnly', 'crop.fill.notes.layer', 'crop.fill.image.choose']) {
    assert.ok(editor.includes(`t('${key}')`), key)
  }
  // The fill applies live: no restart mark on it.
  assert.ok(!editor.includes('restart-required-mark'))
  assert.ok(!/convertFileSrc|asset:/.test(editor))
  const capabilities = readFileSync(new URL('../src-tauri/capabilities/default.json', import.meta.url), 'utf8')
  assert.ok(!/asset|fs:/.test(capabilities))
})

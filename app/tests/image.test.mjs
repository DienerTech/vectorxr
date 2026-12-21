import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import {
  createFrameGenProfile,
  createImageProfile,
  defaultConfig,
  defaultImageModule,
  defaultImageSettings,
  imageLimits,
  imageNeutral,
  imageSettingKeys,
  imageSettingsNeutral,
  moduleLabels,
  moduleStateForApplication,
  normalizeConfig,
  normalizeImageSettings,
} from '../src/lib/model.ts'
import { imageSessionStatus, sessionSharpening, sharpeningNotices } from '../src/lib/imageStatus.ts'
import { configWarnings, cropWarnings, turboFrameGenWarnings, validateConfig } from '../src/lib/validation.ts'

const schema = JSON.parse(readFileSync(new URL('../../config/vectorxr.schema.json', import.meta.url), 'utf8'))
const dcs = { id: 'dcs', name: 'DCS', enabled: true, match: { exe: 'DCS.exe' } }
const msfs = { id: 'msfs', name: 'MSFS', enabled: true, match: { exe: 'FlightSimulator.exe' } }
const neutral = { sharpness: 0, brightness: 50, contrast: 50, saturation: 50, gainRed: 50, gainGreen: 50, gainBlue: 50 }

test('configs written before Sharpening & Color load with it off and neutral', () => {
  const config = defaultConfig()
  delete config.modules.image
  const normalized = normalizeConfig(config)
  assert.deepEqual(normalized.modules.image, defaultImageModule())
  assert.deepEqual(normalized.modules.image, { enabled: false, defaults: neutral, profiles: [] })
  assert.deepEqual(validateConfig(normalized), [])
  assert.ok(imageSettingsNeutral(normalized.modules.image.defaults))
  // Defaults are fresh objects, never shared between calls.
  defaultImageModule().defaults.sharpness = 9
  defaultImageSettings().contrast = 9
  assert.deepEqual(defaultImageSettings(), neutral)
  assert.deepEqual({ ...imageNeutral }, neutral)
  assert.equal(moduleLabels.image, 'Sharpening & Color')
})

test('the image block round-trips through normalization unchanged', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.image = {
    enabled: true,
    defaults: { sharpness: 40, brightness: 55, contrast: 60, saturation: 45, gainRed: 50, gainGreen: 48, gainBlue: 52 },
    profiles: [{ name: 'DCS', enabled: true, applicationIds: ['dcs'], settings: { sharpness: 100, brightness: 0, contrast: 50, saturation: 0, gainRed: 0, gainGreen: 100, gainBlue: 50 } }],
  }
  const saved = JSON.parse(JSON.stringify(config))
  const normalized = normalizeConfig(saved)
  assert.deepEqual(normalized.modules.image, config.modules.image)
  assert.deepEqual(validateConfig(normalized), [])
  // The layer's resolver: the profile turns it on for DCS, the Default Profile for the rest.
  assert.equal(moduleStateForApplication(normalized, 'image', 'dcs').kind, 'custom')
  assert.equal(moduleStateForApplication(normalized, 'image', 'other').kind, 'default')
  // The app never writes the legacy profile mode.
  assert.ok(!('mode' in normalized.modules.image.profiles[0]))
})

test('image values clamp to whole numbers in 0-100; junk falls back to neutral', () => {
  assert.deepEqual(
    normalizeImageSettings({ sharpness: -5, brightness: 155, contrast: 12.6, saturation: Number.NaN, gainRed: '70', gainGreen: null, gainBlue: Infinity }),
    { sharpness: 0, brightness: 100, contrast: 13, saturation: 50, gainRed: 50, gainGreen: 50, gainBlue: 50 },
  )
  assert.deepEqual(normalizeImageSettings(null), neutral)
  assert.deepEqual(normalizeImageSettings({}), neutral)
  // Missing values in a profile take the module's defaults, like Performance Crop.
  const defaults = { ...neutral, sharpness: 30, saturation: 60 }
  assert.deepEqual(normalizeImageSettings({ sharpness: 80 }, defaults), { ...defaults, sharpness: 80 })
  // What a saved file holds is always something the layer accepts.
  const config = defaultConfig()
  config.modules.image.defaults = { ...neutral, sharpness: 250, gainBlue: -3 }
  const normalized = normalizeConfig(JSON.parse(JSON.stringify(config)))
  assert.deepEqual(normalized.modules.image.defaults, { ...neutral, sharpness: 100, gainBlue: 0 })
  assert.deepEqual(validateConfig(normalized), [])
})

test('neutral settings are recognised whatever the Default Profile switch says', () => {
  assert.ok(imageSettingsNeutral(neutral))
  for (const key of imageSettingKeys) {
    assert.ok(!imageSettingsNeutral({ ...neutral, [key]: neutral[key] + 1 }), key)
    assert.ok(imageNeutral[key] >= imageLimits.min && imageNeutral[key] <= imageLimits.max, key)
  }
  assert.deepEqual([...imageSettingKeys], Object.keys(neutral))
})

test('out-of-range image values block saving with the field named', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.image.defaults.sharpness = 101
  config.modules.image.profiles.push({ ...createImageProfile(defaultImageSettings(), ['dcs']), name: 'DCS' })
  config.modules.image.profiles[0].settings.gainRed = -1
  config.modules.image.profiles[0].settings.contrast = Number.NaN
  const errors = validateConfig(config)
  assert.ok(errors.some((error) => error.includes('modules.image.defaults.sharpness')), errors.join('\n'))
  assert.ok(errors.some((error) => error.includes('modules.image.profiles[0].settings.gainRed')), errors.join('\n'))
  assert.ok(errors.some((error) => error.includes('modules.image.profiles[0].settings.contrast')), errors.join('\n'))
  assert.equal(errors.length, 3)
  // The limits themselves are fine.
  config.modules.image.defaults.sharpness = 100
  config.modules.image.profiles[0].settings.gainRed = 0
  config.modules.image.profiles[0].settings.contrast = 50
  assert.deepEqual(validateConfig(config), [])
})

test('image profiles report unknown applications and conflicts', () => {
  const config = defaultConfig()
  config.applications.push(dcs)
  config.modules.image.profiles.push(
    { ...createImageProfile(defaultImageSettings(), ['dcs']), name: 'A' },
    { ...createImageProfile(defaultImageSettings(), ['dcs', 'ghost']), name: 'B' },
    { ...createImageProfile(defaultImageSettings(), []), name: ' ' },
  )
  const errors = validateConfig(config)
  assert.ok(errors.some((error) => error.includes('modules.image.profiles[1]') && error.includes('ghost')))
  assert.ok(errors.some((error) => error.includes('modules.image.profiles[1] conflicts with profiles[0]')))
  assert.ok(errors.some((error) => error.includes('modules.image.profiles[2].name')))
  // A new profile copies the settings; it never shares them with the defaults.
  const profile = createImageProfile(config.modules.image.defaults, ['dcs'])
  profile.settings.sharpness = 70
  assert.equal(config.modules.image.defaults.sharpness, 0)
})

test('sharpening with Frame Generation on for the same game is fine: the image is processed before it', () => {
  const config = defaultConfig()
  config.applications.push(dcs, msfs)
  assert.deepEqual(configWarnings(config), [])

  // Sharpening and colour for a game Frame Generation runs in: nothing to warn about, nothing blocks Save.
  config.modules.image.profiles.push({ ...createImageProfile({ ...neutral, sharpness: 40, saturation: 60 }, ['dcs']), name: 'DCS' })
  config.modules.framegen.profiles.push({ ...createFrameGenProfile(config.modules.framegen.defaults, ['dcs']), name: 'DCS' })
  assert.deepEqual(configWarnings(config), [])
  assert.deepEqual(validateConfig(config), [])

  // Both default profiles on, the defaults sharpening: likewise.
  config.modules.image.enabled = true
  config.modules.framegen.enabled = true
  config.modules.image.defaults.sharpness = 20
  assert.deepEqual(configWarnings(config), [])
  assert.deepEqual(turboFrameGenWarnings(config), [])
  assert.deepEqual(cropWarnings(config), [])
  assert.deepEqual(validateConfig(config), [])
})

test('the page says how Sharpening & Color works with Frame Generation, in every language', async () => {
  const { readdir, readFile } = await import('node:fs/promises')
  const locales = new URL('../src/i18n/locales/', import.meta.url)
  for (const entry of await readdir(locales, { withFileTypes: true })) {
    if (!entry.isDirectory()) continue
    const image = JSON.parse(await readFile(new URL(`${entry.name}/image.json`, locales), 'utf8'))
    const validation = JSON.parse(await readFile(new URL(`${entry.name}/validation.json`, locales), 'utf8'))
    // The notes name Frame Generation composing Quadviews' views, where it applies the settings itself; the old warning is gone.
    for (const text of [image.notes.framegen.body, image.fields.frameGenNote]) {
      assert.match(text, /Frame Generation/, entry.name)
      assert.match(text, /Quadviews/, entry.name)
    }
    // The status of a game Frame Generation composes Quadviews' views for, with and without sharpening there.
    assert.match(image.session.framegen, /Frame Generation/, entry.name)
    assert.match(image.session.framegenNoSharpening, /Frame Generation/, entry.name)
    assert.notEqual(image.session.framegen, image.session.framegenNoSharpening, entry.name)
    // The note beside the Sharpness slider names the game and gives the layer's reason.
    assert.match(image.fields.sharpeningUnavailable, /\{application\}/, entry.name)
    assert.match(image.fields.sharpeningUnavailable, /\{reason\}/, entry.name)
    assert.match(image.fields.sharpeningUnavailableNoReason, /\{application\}/, entry.name)
    assert.doesNotMatch(image.fields.sharpeningUnavailableNoReason, /\{reason\}/, entry.name)
    assert.match(image.notes.framegen.body, /^\{label\} /, entry.name)
    assert.match(image.notes.screenshots.body, /^\{label\} /, entry.name)
    assert.doesNotMatch(image.notes.screenshots.body, /Frame Generation/, entry.name)
    assert.ok(!('imageFrameGenOverlap' in validation.warnings), entry.name)
  }
  const english = JSON.parse(await readFile(new URL('en/image.json', locales), 'utf8'))
  assert.match(english.notes.framegen.body, /before Frame Generation gets it/)
  assert.match(english.fields.frameGenNote, /^Works with Frame Generation too,/)
  // Nothing on the page says sharpening is left out with Quadviews any more.
  for (const text of [english.notes.framegen.body, english.fields.frameGenNote, english.session.framegen]) {
    assert.doesNotMatch(text, /left out|isn't applied|no sharpening/)
  }
  assert.match(english.notes.framegen.body, /applies the same sharpening and color/)
  assert.equal(english.session.framegenNoSharpening, 'Color applied by Frame Generation · no sharpening')
  assert.equal(english.fields.sharpeningUnavailable, "Sharpening isn't applied in {application} right now: {reason}")
})

test('the session status follows what the layer reports about sharpening', () => {
  // This layer, Frame Generation composing Quadviews' views: it applies the sharpening too.
  const applied = { imageState: 'framegen', imageReason: 'Frame Generation applies the sharpening and color to the quad views it composes', imageSharpening: 'on' }
  assert.equal(sessionSharpening(applied), 'on')
  assert.deepEqual(imageSessionStatus(applied), { label: 'image.session.framegen', chip: 'chip-accent', reason: applied.imageReason })
  // Color only there: nothing about sharpening to say.
  const colorOnly = { imageState: 'framegen', imageReason: 'Frame Generation applies the color to the quad views it composes', imageSharpening: 'off' }
  assert.equal(sessionSharpening(colorOnly), 'off')
  assert.equal(imageSessionStatus(colorOnly).label, 'image.session.framegen')

  // An older layer that leaves sharpening out there says so in its reason only.
  const older = { imageState: 'framegen', imageReason: "Frame Generation applies the color to the quad views it composes; sharpening isn't applied while Frame Generation composes quad views" }
  assert.equal(sessionSharpening(older), 'unavailable')
  assert.deepEqual(imageSessionStatus(older), { label: 'image.session.framegenNoSharpening', chip: 'chip-warning', reason: older.imageReason })
  // ...and with color alone it had nothing to leave out.
  const olderColorOnly = { imageState: 'framegen', imageReason: 'Frame Generation applies the color to the quad views it composes' }
  assert.equal(sessionSharpening(olderColorOnly), undefined)
  assert.equal(imageSessionStatus(olderColorOnly).label, 'image.session.framegen')
  // A layer that reports it wins over the reason's wording.
  assert.equal(sessionSharpening({ ...older, imageSharpening: 'on' }), 'on')
  assert.equal(imageSessionStatus({ ...applied, imageSharpening: 'unavailable' }).label, 'image.session.framegenNoSharpening')

  // The other states keep their labels; the reason is shown as it reads.
  assert.deepEqual(imageSessionStatus({ imageState: 'active', imageReason: ' sharpening on 4608x3748 per eye ', imageSharpening: 'on' }),
    { label: 'image.session.active', chip: 'chip-success', reason: 'sharpening on 4608x3748 per eye' })
  assert.equal(imageSessionStatus({ imageState: 'pending', imageSharpening: 'pending' }).label, 'image.session.pending')
  assert.equal(imageSessionStatus({ imageState: 'unsupported', imageSharpening: 'unavailable' }).chip, 'chip-warning')
  assert.equal(imageSessionStatus({ imageState: 'failed' }).label, 'image.session.failed')
  assert.equal(imageSessionStatus({ imageState: 'off', imageSharpening: 'off' }).label, 'image.session.off')
  assert.deepEqual(imageSessionStatus({}), { label: 'image.session.needsLayer', chip: 'chip-idle', reason: '' })
  assert.deepEqual(imageSessionStatus({ imageState: '', imageReason: 'ignored' }), { label: 'image.session.needsLayer', chip: 'chip-idle', reason: '' })
  assert.equal(imageSessionStatus({ imageState: 'later' }).label, 'image.session.unknown')
  // Junk in the new field is not a state.
  assert.equal(sessionSharpening({ imageState: 'active', imageSharpening: 'maybe' }), undefined)
  assert.equal(sessionSharpening({ imageState: 'active' }), undefined)
})

test('a game in which sharpening cannot be applied is named beside the Sharpness slider', () => {
  const sessions = [
    { application: 'DCS.exe', state: { imageState: 'active', imageReason: 'sharpening on 4608x3748 per eye', imageSharpening: 'on' } },
    { application: 'Vulkan.exe', state: { imageState: 'unsupported', imageReason: "this graphics API's images cannot be processed", imageSharpening: 'unavailable' } },
    { application: 'Vulkan.exe', state: { imageState: 'unsupported', imageReason: 'a second session of the same game', imageSharpening: 'unavailable' } },
    { application: 'Old.exe', state: { imageState: 'framegen', imageReason: "sharpening isn't applied while Frame Generation composes quad views" } },
    { application: 'ColorOnly.exe', state: { imageState: 'unsupported', imageReason: "this graphics API's images cannot be processed", imageSharpening: 'off' } },
    { application: 'Waiting.exe', state: { imageState: 'pending', imageSharpening: 'pending' } },
    { application: 'NoReason.exe', state: { imageState: 'failed', imageSharpening: 'unavailable' } },
    { application: 'Absent.exe', state: {} },
  ]
  assert.deepEqual(sharpeningNotices(sessions), [
    { application: 'Vulkan.exe', reason: "this graphics API's images cannot be processed" },
    { application: 'Old.exe', reason: "sharpening isn't applied while Frame Generation composes quad views" },
    { application: 'NoReason.exe', reason: '' },
  ])
  assert.deepEqual(sharpeningNotices([]), [])
  // With this layer, Quadviews with Frame Generation gives no notice: sharpening is applied.
  assert.deepEqual(sharpeningNotices([
    { application: 'DCS.exe', state: { imageState: 'framegen', imageReason: 'Frame Generation applies the sharpening and color to the quad views it composes', imageSharpening: 'on' } },
  ]), [])

  // The page shows them: the tab passes the notices to every Sharpness slider.
  const tab = readFileSync(new URL('../src/components/tabs/ImageTab.vue', import.meta.url), 'utf8')
  const fields = readFileSync(new URL('../src/components/ImageSettingsFields.vue', import.meta.url), 'utf8')
  assert.equal(tab.match(/:sharpening-unavailable="sharpeningUnavailable"/g)?.length, 2)
  assert.match(tab, /image\.fields\.sharpeningUnavailable'/)
  assert.match(fields, /v-for="notice in sharpeningUnavailable \?\? \[\]"/)
})

test('schema describes the generated image module and keeps it optional', () => {
  const image = defaultConfig().modules.image
  assert.equal(schema.$defs.modules.properties.image.$ref, '#/$defs/imageModule')
  assert.ok(!schema.$defs.modules.required.includes('image'))
  for (const key of Object.keys(image)) assert.ok(key in schema.$defs.imageModule.properties, key)
  const profile = createImageProfile(defaultImageSettings(), ['dcs'])
  for (const key of Object.keys(profile)) assert.ok(key in schema.$defs.imageProfile.properties, key)
  for (const key of schema.$defs.imageProfile.required) assert.ok(key in profile, key)
  const settings = schema.$defs.imageSettings.properties
  assert.deepEqual(Object.keys(settings), [...imageSettingKeys])
  for (const [key, value] of Object.entries(image.defaults)) {
    assert.equal(settings[key].default, value, key)
    assert.deepEqual([settings[key].minimum, settings[key].maximum], [imageLimits.min, imageLimits.max], key)
  }
})

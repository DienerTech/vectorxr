import assert from 'node:assert/strict'
import test from 'node:test'
import { buildHealthSummary, findVectorXrLayer } from '../src/lib/health.ts'
import { defaultConfig } from '../src/lib/model.ts'

function layer(slice, manifestPath, enabled, overrides = {}) {
  return {
    slice, manifestPath, layerName: 'XR_APILAYER_DIENERTECH_vectorxr', description: '', enabled, order: 1,
    signatureStatus: 'unknown', signatureStatusDescription: '', isVectorXr: true,
    manifestExists: true, libraryExists: true, ...overrides,
  }
}

function snapshot(layers) {
  return {
    processElevated: false,
    slices: ['hklm64', 'hkcu64'].map((id) => ({
      id, label: id, registryPath: '', recommended: id === 'hklm64', uncommon: id !== 'hklm64',
      requiresElevationForWrites: id === 'hklm64', layers: layers.filter((entry) => entry.slice === id),
    })),
  }
}

function summary(layers) {
  return buildHealthSummary({
    config: defaultConfig(), configPath: 'settings.json', logSnapshot: null,
    openXrLayerSnapshot: snapshot(layers), openXrLayersLoading: false, seenApps: [],
  })
}

test('Home and Health report the VectorXR registration OpenXR apps will load', () => {
  const stale = layer('hklm64', 'C:\\old\\XR_APILAYER_DIENERTECH_VECTORXR.json', false, { libraryExists: false })
  const active = layer('hklm64', 'C:\\Program Files\\VectorXR\\XR_APILAYER_DIENERTECH_VECTORXR.json', true)
  assert.equal(findVectorXrLayer(snapshot([stale, active])), active)
  const health = summary([stale, active])
  assert.equal(health.vectorXrLayer, active)
  assert.equal(health.checks.find((check) => check.id === 'layer-enabled').state, 'pass')
  assert.equal(health.checks.find((check) => check.id === 'layer-files').state, 'pass')
  assert.equal(health.checks.some((check) => check.id === 'layer-duplicates'), false)

  // With nothing enabled the first registration still explains why.
  assert.equal(findVectorXrLayer(snapshot([stale])), stale)
  assert.equal(findVectorXrLayer(snapshot([])), null)
})

test('Health fails when two VectorXR registrations are enabled', () => {
  const machine = layer('hklm64', 'C:\\Program Files\\VectorXR\\XR_APILAYER_DIENERTECH_VECTORXR.json', true)
  const perUser = layer('hkcu64', 'C:\\dev\\XR_APILAYER_DIENERTECH_VECTORXR.json', true)
  const health = summary([machine, perUser])
  const duplicate = health.checks.find((check) => check.id === 'layer-duplicates')
  assert.equal(duplicate?.state, 'fail')
  assert.match(duplicate.detail, /2 VectorXR registrations are enabled/)
  assert.equal(health.overall, 'inactive')
})

test('Health warns when OFXR-Bridge or misordered OpenXR Toolkit is enabled alongside VectorXR', () => {
  const vxr = layer('hklm64', 'C:\\Program Files\\VectorXR\\XR_APILAYER_DIENERTECH_VECTORXR.json', true, { order: 1 })
  const ofxr = layer('hklm64', 'C:\\ofxr\\XR_APILAYER_XRFrameBridge_diagnostic.json', true, {
    layerName: 'XR_APILAYER_XRFrameBridge_diagnostic',
    isVectorXr: false,
    order: 2,
  })
  const h1 = summary([vxr, ofxr])
  const conflict = h1.checks.find((check) => check.id === 'layer-conflicts')
  assert.equal(conflict?.state, 'warn')
  assert.match(conflict.detail, /XR_APILAYER_XRFrameBridge_diagnostic/)
  assert.equal(h1.overall, 'attention')

  const disabledOfxr = { ...ofxr, enabled: false }
  const h2 = summary([vxr, disabledOfxr])
  assert.equal(h2.checks.some((check) => check.id === 'layer-conflicts'), false)

  const cfg = defaultConfig()
  cfg.modules.framegen.enabled = true
  const oxrtk = layer('hklm64', 'C:\\oxrtk\\XR_APILAYER_MBUCCHIA_toolkit.json', true, {
    layerName: 'XR_APILAYER_MBUCCHIA_toolkit',
    isVectorXr: false,
    order: 2,
  })
  const h3 = buildHealthSummary({
    config: cfg, configPath: 'settings.json', logSnapshot: null,
    openXrLayerSnapshot: snapshot([vxr, oxrtk]), openXrLayersLoading: false, seenApps: [],
  })
  assert.equal(h3.checks.find((check) => check.id === 'layer-conflicts')?.state, 'warn')
})

export type LogLevel = 'info' | 'debug'
export type ActivationMode = 'toggle' | 'hold' | 'alwaysOn'
export type PivotActivationBehavior = 'toggle' | 'hold'
export type PivotResponseMode = 'continuous' | 'stepped'
export type PivotStepGlideMode = 'instant' | 'glide'
export type PivotProfileBehavior = 'enhancedMotion' | 'snapViews'
export type QuadViewsTrackingMode = 'head' | 'eye'
import { formatList, t } from '../i18n/index.ts'
import { isLocaleCode, type LocaleCode } from '../i18n/locales.ts'
import { en } from '../i18n/locales/en/index.ts'

export type AppTab = 'osd' | 'home' | 'core' | 'registry' | 'discovery' | 'layers' | 'guides' | 'supporters' | 'about' | 'depthxr' | 'pivotxr' | 'quadviews' | 'turbo' | 'framegen' | 'screenshots' | 'mirror'
// Option values are key names saved in chords; labels are read when shown, so
// a change of language applies.
export const keyboardBindingKeyGroups = [
  {
    get label() { return t('model.keyGroups.function') },
    options: Array.from({ length: 12 }, (_, index) => `F${index + 1}`),
  },
  {
    get label() { return t('model.keyGroups.letter') },
    options: 'ABCDEFGHIJKLMNOPQRSTUVWXYZ'.split(''),
  },
  {
    get label() { return t('model.keyGroups.number') },
    options: '0123456789'.split(''),
  },
  {
    get label() { return t('model.keyGroups.numpad') },
    options: Array.from({ length: 10 }, (_, index) => `Numpad${index}`),
  },
  {
    get label() { return t('model.keyGroups.special') },
    options: ['Space'], // i18n-ignore
  },
] as const

export const keyboardModifierKeys = ['Ctrl', 'Alt', 'Shift'] as const // i18n-ignore

// How a key name saved in a chord (Ctrl, Numpad5, F8, A) is shown.
export function keyboardKeyLabel(key: string): string {
  if (key === 'Ctrl') return t('model.keys.ctrl')
  if (key === 'Alt') return t('model.keys.alt')
  if (key === 'Shift') return t('model.keys.shift')
  if (key === 'Space') return t('model.keys.space')
  const numpad = /^Numpad([0-9])$/.exec(key)
  if (numpad) return t('model.keys.numpad', { digit: numpad[1] })
  return key
}

// Optional audible feedback played when a binding's action activates or
// deactivates. An empty sound path means "use the bundled default WAV".
export interface SoundFeedback {
  enabled: boolean
  activateSound: string
  deactivateSound: string
}

// A device button declared a binding modifier (core.modifiers), like a
// HOTAS's shift button, or one a binding requires held. A binding acts only
// with the modifiers it requires held, and not while another declared
// modifier is held; a declared modifier has no action of its own.
export interface InputModifier {
  deviceGuid: string
  inputPath: string
  productGuid?: string
  deviceName?: string
  inputLabel?: string
}

// How a binding's input must be pressed: held past the long-press threshold,
// or pressed twice within the double-press window (Settings > Core). Absent:
// a normal press. Part of the binding's identity, like its modifiers: B, B
// long and Shift + B double are three bindings. A normal binding on an input
// that also has a long or double binding waits to know which press it was,
// then acts as a short press (it can no longer be held).
export type PressKind = 'long' | 'double'
export const pressKinds: readonly PressKind[] = ['long', 'double']

export const defaultLongPressMs = 500
export const defaultDoublePressMs = 300
export const longPressMsRange = { min: 200, max: 2000 } as const
export const doublePressMsRange = { min: 100, max: 1000 } as const

export interface KeyboardBinding {
  type: 'keyboard'
  chord: string[]
  sound?: SoundFeedback
  // The declared modifiers it requires held; absent: none.
  modifiers?: InputModifier[]
  pressKind?: PressKind
}

export interface DeviceBinding {
  type: 'device'
  deviceGuid: string
  inputPath: string
  productGuid?: string
  deviceName?: string
  inputLabel?: string
  sound?: SoundFeedback
  modifiers?: InputModifier[]
  pressKind?: PressKind
}

export interface NoneBinding {
  type: 'none'
}

export type InputBinding = NoneBinding | KeyboardBinding | DeviceBinding

// Replacing the physical input must not reset per-binding audio preferences,
// nor the modifiers the binding requires, nor its press kind.
export function preserveBindingSound<T extends InputBinding>(current: InputBinding, replacement: T): T {
  if (current.type === 'none' || replacement.type === 'none') {
    return replacement
  }

  const next = { ...replacement } as T & { sound?: SoundFeedback; modifiers?: InputModifier[]; pressKind?: PressKind }
  if (current.sound) next.sound = { ...current.sound }
  if (current.modifiers?.length) next.modifiers = current.modifiers.map((modifier) => ({ ...modifier }))
  if (current.pressKind) next.pressKind = current.pressKind
  return next
}

// The binding with `kind` as its press kind; no key for a normal press.
export function withPressKind<T extends KeyboardBinding | DeviceBinding>(binding: T, kind: PressKind | undefined): T {
  const next = { ...binding }
  if (kind) next.pressKind = kind
  else delete next.pressKind
  return next
}

export function normalizePressKind(value: unknown): PressKind | undefined {
  return pressKinds.includes(value as PressKind) ? (value as PressKind) : undefined
}

function samePressKind(left: KeyboardBinding | DeviceBinding, right: KeyboardBinding | DeviceBinding): boolean {
  return (left.pressKind ?? null) === (right.pressKind ?? null)
}

// The same physical input: device GUIDs compare without regard to case.
export function sameModifierInput(left: { deviceGuid: string; inputPath: string }, right: { deviceGuid: string; inputPath: string }): boolean {
  return left.deviceGuid.trim().toLowerCase() === right.deviceGuid.trim().toLowerCase() &&
    left.inputPath.trim().toLowerCase() === right.inputPath.trim().toLowerCase()
}

// The binding's own input is a declared modifier (it then never acts).
export function isDeclaredModifier(binding: InputBinding, declared: InputModifier[]): boolean {
  return binding.type === 'device' && binding.deviceGuid.trim() !== '' && declared.some((modifier) => sameModifierInput(modifier, binding))
}

export function bindingRequiresModifier(binding: InputBinding, modifier: InputModifier): boolean {
  return binding.type !== 'none' && (binding.modifiers ?? []).some((required) => sameModifierInput(required, modifier))
}

// The binding with `modifier` required (enabled) or not; no list when none.
export function withBindingModifier<T extends KeyboardBinding | DeviceBinding>(binding: T, modifier: InputModifier, enabled: boolean): T {
  const others = (binding.modifiers ?? []).filter((required) => !sameModifierInput(required, modifier))
  const modifiers = enabled ? [...others, { ...modifier }] : others
  const next = { ...binding }
  if (modifiers.length > 0) next.modifiers = modifiers
  else delete next.modifiers
  return next
}

// A modifier as the device binding that reads its button (the modifiers
// list edits each with DeviceBindingEditor), and back.
export function modifierAsDeviceBinding(modifier: InputModifier): DeviceBinding {
  return { type: 'device', deviceGuid: modifier.deviceGuid, inputPath: modifier.inputPath, productGuid: modifier.productGuid ?? '', deviceName: modifier.deviceName ?? '', inputLabel: modifier.inputLabel ?? '' }
}

export function deviceBindingAsModifier(binding: DeviceBinding): InputModifier {
  return { deviceGuid: binding.deviceGuid, inputPath: binding.inputPath, productGuid: binding.productGuid ?? '', deviceName: binding.deviceName ?? '', inputLabel: binding.inputLabel ?? '' }
}

export function modifierLabel(modifier: InputModifier): string {
  return bindingLabel(modifierAsDeviceBinding(modifier))
}

// Visits every binding under `value`, wherever it sits (the objects whose
// type is keyboard or device); `visit` may return a replacement.
export function forEachConfigBinding(value: unknown, visit: (binding: KeyboardBinding | DeviceBinding) => KeyboardBinding | DeviceBinding | void): void {
  const isBinding = (item: unknown) => isRecord(item) && (item.type === 'keyboard' || item.type === 'device')
  if (Array.isArray(value)) {
    value.forEach((item, index) => {
      if (isBinding(item)) {
        const replaced = visit(item as KeyboardBinding | DeviceBinding)
        if (replaced) value[index] = replaced
      } else {
        forEachConfigBinding(item, visit)
      }
    })
    return
  }
  if (!isRecord(value)) return
  for (const [key, item] of Object.entries(value)) {
    if (isBinding(item)) {
      const replaced = visit(item as KeyboardBinding | DeviceBinding)
      if (replaced) value[key] = replaced
    } else {
      forEachConfigBinding(item, visit)
    }
  }
}

// Undeclares a modifier; no binding requires it any more.
export function removeDeclaredModifier(config: VectorXRConfig, modifier: InputModifier): void {
  const remaining = (config.core.modifiers ?? []).filter((declared) => !sameModifierInput(declared, modifier))
  if (remaining.length > 0) config.core.modifiers = remaining
  else delete config.core.modifiers
  const drop = (binding: KeyboardBinding | DeviceBinding) => (bindingRequiresModifier(binding, modifier) ? withBindingModifier(binding, modifier, false) : undefined)
  forEachConfigBinding(config.core, drop)
  forEachConfigBinding(config.modules, drop)
}

export interface PivotActivationBinding {
  behavior: PivotActivationBehavior
  binding: InputBinding
}

export interface PivotNudgeSettings {
  yawStepDegrees: number
  pitchStepDegrees: number
  transitionSeconds: number
  yawLeftBindings: InputBinding[]
  yawRightBindings: InputBinding[]
  pitchUpBindings: InputBinding[]
  pitchDownBindings: InputBinding[]
  centerBindings: InputBinding[]
}

export interface PivotNudgeSet {
  id: string
  name: string
  allowWhileInactive: boolean
  settings: PivotNudgeSettings
}

export interface PivotQuickView {
  id: string
  name: string
  yawDegrees: number
  pitchDegrees: number
  positionRightCm: number
  positionUpCm: number
  positionForwardCm: number
  transitionSeconds: number
  activationBindings: PivotActivationBinding[]
}

export interface PivotViewControls {
  nudges: PivotNudgeSettings
  quickViews: PivotQuickView[]
}

// Global feedback-sound settings shared by every binding's activate/deactivate cue.
export interface SoundSettings {
  volume: number
}

// Default expanded-row order. Saved orders missing a row get it appended at
// the end (the layer does the same), so new rows never reorder existing ones.
export const osdBodyRows = ['graph', 'performance', 'turbo', 'framegen', 'pivot', 'modules'] as const
export type OsdBodyRow = typeof osdBodyRows[number]
export type OsdLayout = Omit<OsdSettings, 'enabled' | 'visibleOnStart' | 'toggleBindings' | 'cycleBindings' | 'customPresets' | 'language'>
export interface OsdPreset { name: string; settings: OsdLayout }
export const osdAccentColors = { teal: '#51ddbd', copper: '#f5ae78', blue: '#6facff', violet: '#bd9aff', rose: '#ff91b2' } as const

export function osdLayout(settings: OsdSettings): OsdLayout {
  const { enabled, visibleOnStart, toggleBindings, cycleBindings, customPresets, language, ...layout } = settings
  return { ...layout, bodyOrder: [...layout.bodyOrder] }
}

export interface OsdSettings {
  enabled: boolean
  visibleOnStart: boolean
  compact: boolean
  horizontalDegrees: number
  verticalDegrees: number
  distanceMeters: number
  scale: number
  opacity: number
  updateHz: number
  showGraph: boolean
  showRuntime: boolean
  showBrand: boolean
  showApp: boolean
  showTurbo: boolean
  showModules: boolean
  showClock: boolean
  showPivot: boolean
  showFramegen: boolean
  // Both layouts, in sessions with Frame Generation on: its state (FG ON,
  // STBY, OFF...) and the frames per second the headset shows, beside FPS.
  showFramegenFps: boolean
  // The PERFORMANCE row: CPU and GPU headroom against the frame budget, and
  // video memory with Frame Generation's share. The layer samples only while
  // a layout shows it.
  showPerformance: boolean
  compactShowRuntime: boolean
  compactShowBrand: boolean
  compactShowApp: boolean
  compactMetrics: 'all' | 'fps' | 'frameTime' | 'none'
  compactShowClock: boolean
  compactShowTurbo: boolean
  compactShowPivot: boolean
  compactShowFramegen: boolean
  compactShowPerformance: boolean
  clockFormat: '12' | '24'
  bodyOrder: OsdBodyRow[]
  accent: keyof typeof osdAccentColors | 'custom'
  customColor: string
  customPresets: OsdPreset[]
  // The language the headset display draws in: 'app' follows the app's
  // (saved beside it as appLanguage, saveConfigEnvelope). Not part of a
  // layout preset.
  language: 'app' | LocaleCode
  // Any one of a list's bindings acts (one per device, say a HOTAS's and a HOSAS's).
  toggleBindings: InputBinding[]
  cycleBindings: InputBinding[]
}

export function defaultOsdSettings(): OsdSettings {
  return { enabled: false, visibleOnStart: true, compact: false,
    horizontalDegrees: 20, verticalDegrees: -12, distanceMeters: 1.2, scale: 100, opacity: 90, updateHz: 5,
    showGraph: true, showRuntime: true, showTurbo: true, showModules: true, showClock: true, showPivot: true,
    showFramegen: true, showFramegenFps: true, showPerformance: true, showBrand: true, showApp: true,
    compactShowRuntime: true, compactShowClock: true, compactShowTurbo: false, compactShowPivot: false, compactShowFramegen: false,
    compactShowPerformance: false,
    compactShowBrand: true, compactShowApp: true, compactMetrics: 'all',
    clockFormat: '24', bodyOrder: [...osdBodyRows], accent: 'teal', customColor: '#51ddbd', customPresets: [], language: 'app',
    toggleBindings: [{ type: 'keyboard', chord: ['Ctrl', 'Alt', 'F10'] }], // i18n-ignore
    cycleBindings: [{ type: 'keyboard', chord: ['Ctrl', 'Alt', 'F11'] }] } // i18n-ignore
}

// The rows 0.19.0-0.19.2 layers know. They reject a config whose bodyOrder
// names any other row, so saved files keep bodyOrder to these and put the
// full order in rowOrder, which they ignore (the app's backend splits it on
// save; Export Config does the same).
const legacyOsdBodyRows: readonly string[] = ['graph', 'turbo', 'framegen', 'pivot', 'modules']

function savedRowOrder(input: Record<string, unknown>): unknown[] {
  return Array.isArray(input.rowOrder) ? input.rowOrder : Array.isArray(input.bodyOrder) ? input.bodyOrder : []
}

// An OSD layout as written to a file: bodyOrder readable by older layers,
// rowOrder with the full order when it names a newer row.
export function savedOsdRowOrder<T extends { bodyOrder: string[] }>(layout: T): T & { rowOrder?: string[] } {
  const legacy = layout.bodyOrder.filter(row => legacyOsdBodyRows.includes(row))
  return legacy.length === layout.bodyOrder.length
    ? { ...layout, bodyOrder: legacy }
    : { ...layout, bodyOrder: legacy, rowOrder: [...layout.bodyOrder] }
}

export function normalizeOsdSettings(value: unknown): OsdSettings {
  const input = isRecord(value) ? value : {}
  const fallback = defaultOsdSettings()
  const number = (key: keyof OsdSettings, low: number, high: number, integer = false): number => {
    const value = input[key]
    return typeof value === 'number' && Number.isFinite(value) && value >= low && value <= high &&
      (!integer || Number.isInteger(value)) ? value : fallback[key] as number
  }
  return { ...fallback,
    ...Object.fromEntries(['enabled', 'visibleOnStart', 'compact', 'showGraph', 'showRuntime', 'showBrand', 'showApp', 'showTurbo', 'showModules', 'showClock', 'showPivot', 'showFramegen', 'showFramegenFps', 'showPerformance', 'compactShowRuntime', 'compactShowClock', 'compactShowTurbo', 'compactShowPivot', 'compactShowFramegen', 'compactShowPerformance', 'compactShowBrand', 'compactShowApp']
      .map(key => [key, typeof input[key] === 'boolean' ? input[key] : fallback[key as keyof OsdSettings]])),
    compactMetrics: ['all', 'fps', 'frameTime', 'none'].includes(input.compactMetrics as string) ? input.compactMetrics as OsdSettings['compactMetrics'] : 'all',
    horizontalDegrees: number('horizontalDegrees', -40, 40), verticalDegrees: number('verticalDegrees', -35, 35),
    distanceMeters: number('distanceMeters', .5, 3), scale: number('scale', 25, 150),
    opacity: number('opacity', 30, 100, true), updateHz: number('updateHz', 1, 20, true),
    accent: typeof input.accent === 'string' && (Object.prototype.hasOwnProperty.call(osdAccentColors, input.accent) || input.accent === 'custom') ? input.accent as OsdSettings['accent'] : 'teal',
    customColor: typeof input.customColor === 'string' && /^#[0-9a-f]{6}$/i.test(input.customColor) ? input.customColor : fallback.customColor,
    clockFormat: input.clockFormat === '12' ? '12' : '24',
    language: isLocaleCode(input.language) ? input.language : 'app',
    bodyOrder: [...new Set([...savedRowOrder(input).filter((row): row is OsdBodyRow => osdBodyRows.includes(row as OsdBodyRow)), ...osdBodyRows])],
    customPresets: Array.isArray(input.customPresets) ? input.customPresets.filter(item => isRecord(item) && typeof item.name === 'string' && item.name.trim() && isRecord(item.settings)).slice(0, 50)
      .map(item => ({ name: item.name.trim().slice(0, 60), settings: osdLayout(normalizeOsdSettings({ ...item.settings, customPresets: [] })) })) : [],
    toggleBindings: normalizeToggleBindings(input.toggleBindings, input.toggleBinding, fallback.toggleBindings),
    cycleBindings: normalizeToggleBindings(input.cycleBindings, input.cycleBinding, fallback.cycleBindings),
  }
}

// Full-resolution screenshots (Screenshots page): a binding that works in every
// game saves each eye's image as the game rendered it. `folder` is an
// absolute path; absent means Pictures\VectorXR. The layer adds a folder per
// game under either.
export const screenshotEyes = ['both', 'left', 'right'] as const
export type ScreenshotEyes = typeof screenshotEyes[number]

export interface ScreenshotSettings {
  bindings: InputBinding[]
  eyes: ScreenshotEyes
  folder?: string
}

export function defaultScreenshotSettings(): ScreenshotSettings {
  return { bindings: [], eyes: 'both' }
}

// Optional: configs written before screenshots have no screenshot block.
export function normalizeScreenshotSettings(value: unknown): ScreenshotSettings {
  const input = isRecord(value) ? value : {}
  const folder = typeof input.folder === 'string' ? input.folder.trim() : ''
  return {
    bindings: normalizeInputBindings(input.bindings),
    eyes: screenshotEyes.includes(input.eyes as ScreenshotEyes) ? input.eyes as ScreenshotEyes : 'both',
    ...(folder ? { folder } : {}),
  }
}

export interface CoreConfig {
  osd: OsdSettings
  screenshot: ScreenshotSettings
  enabled: boolean
  logLevel: LogLevel
  logRetentionFiles: number
  trackSeenApps: boolean
  sound: SoundSettings
  // Device buttons declared binding modifiers; absent: none.
  modifiers?: InputModifier[]
  // Long-press threshold and double-press window, in ms; absent: the
  // defaults (defaultLongPressMs, defaultDoublePressMs).
  longPressMs?: number
  doublePressMs?: number
}

export interface RegisteredApplication {
  id: string
  name: string
  enabled: boolean
  match: {
    exe: string
  }
}

export interface DepthXRSettings {
  stereoBoost: number
  convergence: number
  depthAnchor: boolean
}

export interface DepthXRProfileConfig {
  name: string
  enabled: boolean
  applicationIds: string[]
  settings: DepthXRSettings
}

// Any one of a list's bindings toggles.
export interface DepthXRBindings {
  toggleEnabledBindings: InputBinding[]
  toggleAnchorBindings: InputBinding[]
}

export interface DepthXRModuleConfig {
  enabled: boolean
  defaults: DepthXRSettings
  bindings: DepthXRBindings
  profiles: DepthXRProfileConfig[]
}

// Per-direction tuning used when advanced axes are enabled. "Left"/"up" are
// the positive yaw/pitch rotation directions.
export interface PivotAxisTuning {
  rotationMultiplier: number
  deadzoneDegrees: number
  maxExtraDegrees: number
  deadzoneTransitionDegrees: number
}
export interface PivotStepTuning {
  deadzoneDegrees: number
  triggerDegrees: number
  amountDegrees: number
  hysteresisDegrees: number
  maxExtraDegrees: number
}

export interface PivotPositionDirection {
  rightCm: number
  upCm: number
  forwardCm: number
  startAngleDegrees: number
  fullAngleDegrees: number
}

export interface PivotPositionAssist {
  enabled: boolean
  advancedDirections: boolean
  yaw: PivotPositionDirection
  yawLeft: PivotPositionDirection
  yawRight: PivotPositionDirection
  pitchUp: PivotPositionDirection
  pitchDown: PivotPositionDirection
}

export function defaultPivotPositionDirection(): PivotPositionDirection {
  return { rightCm: 0, upCm: 0, forwardCm: 0, startAngleDegrees: 15, fullAngleDegrees: 60 }
}

export function defaultPivotPositionAssist(): PivotPositionAssist {
  return {
    enabled: false,
    advancedDirections: false,
    yaw: defaultPivotPositionDirection(),
    yawLeft: defaultPivotPositionDirection(),
    yawRight: defaultPivotPositionDirection(),
    pitchUp: defaultPivotPositionDirection(),
    pitchDown: defaultPivotPositionDirection(),
  }
}

export type PivotPositionAssistPreset = 'none' | 'gentle' | 'strong'

// Starting points for Position Assist. They describe turning only: lean toward
// the turn plus a little height, to see past the seat when checking six. Advanced
// directions get the same turn mirrored left/right, and no pitch movement.
const pivotPositionAssistPresets: Record<PivotPositionAssistPreset, PivotPositionDirection> = {
  none: defaultPivotPositionDirection(),
  gentle: { rightCm: 12, upCm: 4, forwardCm: 0, startAngleDegrees: 20, fullAngleDegrees: 70 },
  strong: { rightCm: 20, upCm: 8, forwardCm: 0, startAngleDegrees: 15, fullAngleDegrees: 60 },
}

function leftTurn(turn: PivotPositionDirection): PivotPositionDirection {
  return { ...turn, rightCm: -turn.rightCm || 0 }
}

function samePositionDirection(lhs: PivotPositionDirection, rhs: PivotPositionDirection): boolean {
  return lhs.rightCm === rhs.rightCm && lhs.upCm === rhs.upCm && lhs.forwardCm === rhs.forwardCm &&
    lhs.startAngleDegrees === rhs.startAngleDegrees && lhs.fullAngleDegrees === rhs.fullAngleDegrees
}

export function applyPivotPositionAssistPreset(settings: PivotPositionAssist, preset: PivotPositionAssistPreset): void {
  const turn = pivotPositionAssistPresets[preset]
  settings.yaw = { ...turn }
  settings.yawRight = { ...turn }
  settings.yawLeft = leftTurn(turn)
  settings.pitchUp = defaultPivotPositionDirection()
  settings.pitchDown = defaultPivotPositionDirection()
}

// The preset the visible directions match, or null once tuned by hand.
export function matchingPivotPositionAssistPreset(settings: PivotPositionAssist): PivotPositionAssistPreset | null {
  const presets = Object.keys(pivotPositionAssistPresets) as PivotPositionAssistPreset[]
  return presets.find((preset) => {
    const turn = pivotPositionAssistPresets[preset]
    if (!settings.advancedDirections) return samePositionDirection(settings.yaw, turn)
    const still = defaultPivotPositionDirection()
    return samePositionDirection(settings.yawRight, turn) && samePositionDirection(settings.yawLeft, leftTurn(turn)) &&
      samePositionDirection(settings.pitchUp, still) && samePositionDirection(settings.pitchDown, still)
  }) ?? null
}

const maxPivotPositionAssistCm = 100

function clampPositionCm(value: unknown): number {
  return Math.min(maxPivotPositionAssistCm, Math.max(-maxPivotPositionAssistCm, normalizeNumber(value, 0)))
}

function normalizePivotPositionDirection(value: unknown): PivotPositionDirection {
  const source = isRecord(value) ? value : {}
  const startAngleDegrees = Math.min(179, Math.max(0, normalizeNumber(source.startAngleDegrees, 15)))
  return {
    rightCm: clampPositionCm(source.rightCm),
    upCm: clampPositionCm(source.upCm),
    forwardCm: clampPositionCm(source.forwardCm),
    startAngleDegrees,
    fullAngleDegrees: Math.min(180, Math.max(startAngleDegrees + 0.1, normalizeNumber(source.fullAngleDegrees, 60))),
  }
}

function normalizePivotPositionAssist(value: unknown): PivotPositionAssist {
  const source = isRecord(value) ? value : {}
  return {
    enabled: normalizeBoolean(source.enabled, false),
    advancedDirections: normalizeBoolean(source.advancedDirections, false),
    yaw: normalizePivotPositionDirection(source.yaw),
    yawLeft: normalizePivotPositionDirection(source.yawLeft),
    yawRight: normalizePivotPositionDirection(source.yawRight),
    pitchUp: normalizePivotPositionDirection(source.pitchUp),
    pitchDown: normalizePivotPositionDirection(source.pitchDown),
  }
}

function normalizeDeadzoneTransitionDegrees(value: unknown): number {
  return Math.min(180, Math.max(0, normalizeNumber(value, 0)))
}

// Whether any Snap View can be selected in some application; the OSD only
// reserves a Snap View line in that case.
export function pivotSnapViewsConfigured(config: VectorXRConfig): boolean {
  const pivot = config.modules.pivotxr
  return (pivot.behavior === 'snapViews' && pivot.viewControls.quickViews.length > 0) ||
    pivot.profiles.some((profile) => profile.enabled && profile.behavior === 'snapViews' && profile.viewControls.quickViews.length > 0)
}

export interface PivotSnapStackingStatus {
  available: boolean
  message: string
}

// Stacking Enhanced Motion on Snap Views needs a custom Enhanced Motion profile
// and a custom Snap Views profile for the same application. The Default
// profile is one behavior at a time and any custom profile for an application
// replaces it, so it can never stack.
export function pivotSnapStackingStatus(config: VectorXRConfig, target: 'default' | number): PivotSnapStackingStatus {
  if (target === 'default') {
    return {
      available: false,
      message: t('model.snapViews.defaultProfileUnavailable'),
    }
  }
  const profiles = config.modules.pivotxr.profiles
  const profile = profiles[target]
  const hasSnapPartner = !!profile && profiles.some((candidate) =>
    candidate.enabled &&
    candidate.behavior === 'snapViews' &&
    candidate.applicationIds.some((applicationId) => profile.applicationIds.includes(applicationId)))
  return {
    available: true,
    message: hasSnapPartner ? '' : t('model.snapViews.noSnapPartner'),
  }
}

// The Snap Views side of stacking: which enabled Enhanced Motion profiles keep
// working inside this Snap Views profile's views.
export function pivotSnapViewMotionNote(config: VectorXRConfig, target: 'default' | number): string {
  if (target === 'default') {
    return pivotSnapStackingStatus(config, 'default').message
  }
  const profiles = config.modules.pivotxr.profiles
  const profile = profiles[target]
  const sources = profile
    ? profiles.filter((candidate) =>
      candidate.enabled &&
      candidate.behavior === 'enhancedMotion' &&
      candidate.settings.applyMotionToSnapViews &&
      candidate.applicationIds.some((applicationId) => profile.applicationIds.includes(applicationId)))
    : []
  if (sources.length === 0) {
    return t('model.snapViews.motionNoteNone')
  }
  return t('model.snapViews.motionNoteSources', { profiles: formatList(sources.map((source) => source.name)) })
}

export interface PivotXRSettings {
  applyMotionToSnapViews: boolean
  positionAssist: PivotPositionAssist
  deadzoneTransitionDegrees: number
  pitchDeadzoneTransitionDegrees: number
  smoothing: number
  activationRampSeconds: number
  rotationMultiplier: number
  deadzoneDegrees: number
  maxExtraYawDegrees: number
  pitchRotationMultiplier: number
  pitchDeadzoneDegrees: number
  maxExtraPitchDegrees: number
  responseMode: PivotResponseMode
  stepGlideMode: PivotStepGlideMode
  stepGlideSeconds: number
  yawStep: PivotStepTuning
  pitchStep: PivotStepTuning
  // Shared by Continuous and Stepped. Each mode keeps its own direction data.
  advancedAxes: boolean
  yawLeft: PivotAxisTuning
  yawRight: PivotAxisTuning
  pitchUp: PivotAxisTuning
  pitchDown: PivotAxisTuning
  yawLeftStep: PivotStepTuning
  yawRightStep: PivotStepTuning
  pitchUpStep: PivotStepTuning
  pitchDownStep: PivotStepTuning
}

export interface PivotXRProfileConfig {
  // Stable identifier: keeps list rendering and profile references intact when
  // profiles are reordered (array order is runtime priority order).
  id: string
  name: string
  enabled: boolean
  applicationIds: string[]
  behavior: PivotProfileBehavior
  nudgeSetId: string
  alwaysActive: boolean
  activationBindings: PivotActivationBinding[]
  // Optional origin bindings: set-origin captures the current head yaw/pitch as
  // Pivot's neutral forward (bind it alongside the game's own recenter);
  // release-origin restores the default HMD origin.
  setOriginBindings: InputBinding[]
  releaseOriginBindings: InputBinding[]
  settings: PivotXRSettings
  viewControls: PivotViewControls
}

export interface PivotXRModuleConfig {
  enabled: boolean
  defaults: PivotXRSettings
  behavior: PivotProfileBehavior
  nudgeSetId: string
  nudgeSets: PivotNudgeSet[]
  alwaysActive: boolean
  activationBindings: PivotActivationBinding[]
  setOriginBindings: InputBinding[]
  releaseOriginBindings: InputBinding[]
  viewControls: PivotViewControls
  profiles: PivotXRProfileConfig[]
}

export interface QuadViewsSettings {
  eyeTrackingCorrection: 'default' | 'flip-z'
  trackingMode: QuadViewsTrackingMode
  focusHorizontalSizePercent: number
  focusVerticalSizePercent: number
  focusScale: number
  peripheralScale: number
  foveateSharpness: number
  transitionThicknessPercent: number
  horizontalOffsetDegrees: number
  verticalOffsetDegrees: number
  gazeSmoothing: number
  gazeDeadzoneDegrees: number
}

export interface QuadViewsProfileConfig {
  name: string
  enabled: boolean
  applicationIds: string[]
  settings: QuadViewsSettings
}

export interface QuadViewsModuleConfig {
  enabled: boolean
  diagnosticVisualizationBinding: InputBinding
  defaults: QuadViewsSettings
  profiles: QuadViewsProfileConfig[]
}

// Turbo mode: overrides runtime frame pacing. Binary per application —
// profiles enable Turbo for applications and may opt out of persistent safety blocks.
export interface TurboProfileConfig {
  experimental: TurboExperimentalSettings
  id: string
  name: string
  enabled: boolean
  applicationIds: string[]
  disableSafety: boolean
}

// How turbo sequences the real xrWaitFrame against the frame submit.
// 'async' overlaps the wait with the app's next-frame work; 'sequenced' joins
// it inside EndFrame right after the submit (safe on runtimes that interlock
// the wait with submission: Oculus, Varjo, PiOpenXR).
export type TurboPacingMode = 'async' | 'sequenced'
// 'auto' discovers the right mode per runtime and remembers the verdict in
// the layer-written runtime-pacing sidecar; forced modes disable discovery
// and runtime pins entirely.
export type TurboPacingSetting = 'auto' | TurboPacingMode

// When the layer captures frame-pacing metrics: 'always' whenever turbo
// applies to the running app, 'binding' only while the capture binding is
// armed (cuts loading screens/menus out of the data), 'off' never.
export type TurboMetricsMode = 'off' | 'always' | 'binding'

export interface TurboExperimentalSettings {
  enabled: boolean
  applicationIds: string[]
  waitForSubmit: boolean
  predictionPercent: number
  frameLimit: number
}

export function defaultTurboExperimental(): TurboExperimentalSettings {
  return { enabled: false, applicationIds: [], waitForSubmit: false,
    predictionPercent: 100, frameLimit: 0 }
}

export function toolkitInspiredTurboExperimental(applicationIds: string[] = []): TurboExperimentalSettings {
  return { ...defaultTurboExperimental(), applicationIds: [...applicationIds], enabled: true,
    waitForSubmit: true }
}

export function normalizeTurboExperimental(value: unknown): TurboExperimentalSettings {
  const input = isRecord(value) ? value : {}
  const integer = (value: unknown, min: number, max: number, fallback: number) =>
    typeof value === 'number' && Number.isInteger(value) && value >= min && value <= max ? value : fallback
  return {
    enabled: input.enabled === true,
    applicationIds: Array.isArray(input.applicationIds) ? [...new Set(input.applicationIds.filter((id): id is string => typeof id === 'string' && id.length > 0))] : [],
    waitForSubmit: input.waitForSubmit === true,
    predictionPercent: integer(input.predictionPercent, 50, 100, 100),
    frameLimit: integer(input.frameLimit, 20, 240, 0),
  }
}

export interface TurboModuleConfig {
  experimental: TurboExperimentalSettings
  enabled: boolean
  interruptedSessionRecovery: boolean
  toggleBindings: InputBinding[]
  pacingMode: TurboPacingSetting
  // Per-runtime user overrides keyed by the exact OpenXR runtime name.
  // Only consulted when pacingMode is 'auto'.
  runtimePins: Record<string, TurboPacingMode>
  metricsMode: TurboMetricsMode
  metricsBindings: InputBinding[]
  profiles: TurboProfileConfig[]
}

// Frame Generation: the layer synthesizes frames between the application's
// frames so the headset gets a frame every refresh. Enablement is
// session-latched; every other setting applies live.
// 'interpolate' blends between the previous and newest real frame (fewest
// artifacts, a little added latency); 'extrapolate' pushes the newest real
// frame forward along its motion (lowest latency, more edge artifacts).
export const frameGenSynthesisModes = ['interpolate', 'extrapolate'] as const
export type FrameGenSynthesisMode = typeof frameGenSynthesisModes[number]
// Optical-flow resolution relative to the eye image: 1/16, 1/8, or 1/4.
export const frameGenFlowQualities = ['performance', 'balanced', 'quality'] as const
export type FrameGenFlowQuality = typeof frameGenFlowQualities[number]
// How motion is measured: 'shader' block matching (any GPU) or 'hardware',
// the optical flow accelerator of NVIDIA RTX GPUs (the layer falls back to
// shader where it cannot be used).
export const frameGenMotionEstimations = ['shader', 'hardware'] as const
export type FrameGenMotionEstimation = typeof frameGenMotionEstimations[number]
export const frameGenInterpolateFlows = ['auto', 'hardware', 'shader'] as const
export type FrameGenInterpolateFlow = typeof frameGenInterpolateFlows[number]
// Headset frames per real application frame. 'dynamic' (the default) holds
// nothing: the application runs at its own rate and generated frames fill the
// refreshes between its frames (the layer treats it as 'auto' where it cannot
// present from its own thread). The fixed rates hold the application at a
// fraction of the refresh rate: 2x at 1/2, 3x at 1/3, 4x at 1/4, and 'auto'
// picks among them, passing frames through while the application holds the
// refresh rate on its own.
export const frameGenFrameMultipliers = ['auto', 'dynamic', '2x', '3x', '4x'] as const
export type FrameGenFrameMultiplier = typeof frameGenFrameMultipliers[number]
// The fixed rates, as the settings page groups them under "Fixed".
export const frameGenFixedMultipliers = ['auto', '2x', '3x', '4x'] as const satisfies readonly FrameGenFrameMultiplier[]
export type FrameGenFixedMultiplier = typeof frameGenFixedMultipliers[number]
// Module-level overlay drawn into generated frames only.
export const frameGenDiagnosticViews = ['off', 'flow', 'confidence', 'tint'] as const
export type FrameGenDiagnosticView = typeof frameGenDiagnosticViews[number]

// Integer ranges used by the normalizer and editor; validation.ts, the public
// schema, and the layer parser mirror them.
export const frameGenLimits = {
  artifactSuppression: { min: 0, max: 100 },
  motionLimitPercent: { min: 2, max: 25 },
} as const

export interface FrameGenSettings {
  synthesisMode: FrameGenSynthesisMode
  flowQuality: FrameGenFlowQuality
  motionEstimation: FrameGenMotionEstimation
  interpolateFlow: FrameGenInterpolateFlow
  frameMultiplier: FrameGenFrameMultiplier
  // 0-100: higher falls back to the real image sooner where motion is uncertain.
  artifactSuppression: number
  // 2-25: largest content shift, in % of view width, a generated frame may apply.
  motionLimitPercent: number
  // Carry the head's turn over the display time the runtime does not predict.
  // Present only when on; absent means off here and in the layer, so a
  // profile never inherits it from the defaults.
  extendHeadPrediction?: boolean
  // Edge fill: frames Frame Generation writes reach a few degrees past the
  // game's field of view, the margin repeating the frame's edge. Present only
  // when on, like extendHeadPrediction; not in the app's pages until it has
  // flown (set in settings.json), but kept when the app saves.
  edgeFill?: boolean
  // Fixed Auto's lowest rate (stored only when set): with '2x' Auto keeps
  // generating even while the game could hold the refresh rate by itself.
  // Read by the layer only while frameMultiplier is 'auto'.
  autoLowestRate?: '2x'
  // Use the game's depth. Present only when off (absent means on, here and
  // in the layer). Off, Frame Generation works without depth and the bridges
  // keep a Direct3D 11 or Vulkan game's depth to themselves; the bridges read
  // it when the game's VR session starts.
  useGameDepth?: boolean
}

export interface FrameGenProfileConfig {
  name: string
  enabled: boolean
  applicationIds: string[]
  settings: FrameGenSettings
}

export interface FrameGenModuleConfig {
  enabled: boolean
  // Optional in-session A/B toggle (any one of the list's bindings). Only
  // effective in sessions that started with Frame Generation enabled.
  toggleBindings: InputBinding[]
  diagnosticView: FrameGenDiagnosticView
  defaults: FrameGenSettings
  profiles: FrameGenProfileConfig[]
}

export function defaultFrameGenSettings(): FrameGenSettings {
  return {
    synthesisMode: 'interpolate',
    flowQuality: 'balanced',
    motionEstimation: 'shader',
    interpolateFlow: 'auto',
    frameMultiplier: 'dynamic',
    artifactSuppression: 10,
    motionLimitPercent: 10,
  }
}

export function defaultFrameGenModule(): FrameGenModuleConfig {
  return {
    enabled: false,
    toggleBindings: [],
    diagnosticView: 'off',
    defaults: defaultFrameGenSettings(),
    profiles: [],
  }
}

function normalizeFrameGenInteger(value: unknown, limits: { min: number; max: number }, fallback: number): number {
  if (typeof value !== 'number' || !Number.isFinite(value)) {
    return fallback
  }
  return Math.min(limits.max, Math.max(limits.min, Math.round(value)))
}

const frameGenSettingKeys = [
  'synthesisMode',
  'flowQuality',
  'motionEstimation',
  'interpolateFlow',
  'frameMultiplier',
  'artifactSuppression',
  'motionLimitPercent',
  'extendHeadPrediction',
  'edgeFill',
  'autoLowestRate',
  'useGameDepth',
] as const satisfies readonly (keyof FrameGenSettings)[]

export function normalizeFrameGenSettings(value: unknown, fallback: FrameGenSettings = defaultFrameGenSettings()): FrameGenSettings {
  const source = isRecord(value) ? value : {}
  return {
    ...unknownEntries(source, frameGenSettingKeys),
    synthesisMode: frameGenSynthesisModes.includes(source.synthesisMode as FrameGenSynthesisMode)
      ? source.synthesisMode as FrameGenSynthesisMode
      : fallback.synthesisMode,
    flowQuality: frameGenFlowQualities.includes(source.flowQuality as FrameGenFlowQuality)
      ? source.flowQuality as FrameGenFlowQuality
      : fallback.flowQuality,
    motionEstimation: frameGenMotionEstimations.includes(source.motionEstimation as FrameGenMotionEstimation)
      ? source.motionEstimation as FrameGenMotionEstimation
      : fallback.motionEstimation,
    interpolateFlow: frameGenInterpolateFlows.includes(source.interpolateFlow as FrameGenInterpolateFlow)
      ? source.interpolateFlow as FrameGenInterpolateFlow
      : fallback.interpolateFlow,
    frameMultiplier: frameGenFrameMultipliers.includes(source.frameMultiplier as FrameGenFrameMultiplier)
      ? source.frameMultiplier as FrameGenFrameMultiplier
      : fallback.frameMultiplier,
    artifactSuppression: normalizeFrameGenInteger(source.artifactSuppression, frameGenLimits.artifactSuppression, fallback.artifactSuppression),
    motionLimitPercent: normalizeFrameGenInteger(source.motionLimitPercent, frameGenLimits.motionLimitPercent, fallback.motionLimitPercent),
    // Absent means off, as in the layer: a profile does not inherit it from
    // the defaults (new profiles copy the defaults' value when created).
    ...(source.extendHeadPrediction === true ? { extendHeadPrediction: true } : {}),
    ...(source.edgeFill === true ? { edgeFill: true } : {}),
    ...(source.autoLowestRate === '2x' ? { autoLowestRate: '2x' as const } : {}),
    ...(source.useGameDepth === false ? { useGameDepth: false } : {}),
  }
}

export function normalizeFrameGenDiagnosticView(value: unknown): FrameGenDiagnosticView {
  return frameGenDiagnosticViews.includes(value as FrameGenDiagnosticView) ? value as FrameGenDiagnosticView : 'off'
}

// Stabilized mirror window (Stabilized Mirror page): the layer opens its own desktop
// window in the game's process showing one eye's image with head shake
// smoothed out, for streaming and recording. The headset picture is unchanged.
// smoothing is 0-100 (0 = a plain mirror), margin 0-40 percent (how far the
// picture is zoomed in so the stabilized edges stay filled), width 320-3840
// pixels (the picture's width when the window first opens; the height follows
// the aspect), frameRate 15-120 (the most frames per second the window shows).
// fillMonitor makes the picture fill a monitor, borderless, instead of sitting
// in a resizable window; monitor is that monitor's device name exactly as the
// system reports it (\\.\DISPLAY2), empty for none chosen, 64 characters at
// most. A monitor that is not connected is not an error: the layer opens the
// normal window. The layer rejects a file with a number out of range or an eye
// or aspect it does not know, so values are clamped to whole numbers in range
// on load.
export const mirrorEyes = ['left', 'right'] as const
export type MirrorEye = typeof mirrorEyes[number]
export const mirrorAspects = ['16:9', '16:10', '4:3', '1:1', '21:9'] as const
export type MirrorAspect = typeof mirrorAspects[number]
export const mirrorLimits = {
  smoothing: { min: 0, max: 100 },
  margin: { min: 0, max: 40 },
  width: { min: 320, max: 3840 },
  frameRate: { min: 15, max: 120 },
} as const
export const mirrorMonitorMaxLength = 64
export type MirrorNumberKey = keyof typeof mirrorLimits
export const mirrorNumberKeys = Object.keys(mirrorLimits) as MirrorNumberKey[]

export interface MirrorSettings {
  smoothing: number
  levelHorizon: boolean
  eye: MirrorEye
  margin: number
  aspect: MirrorAspect
  width: number
  frameRate: number
  fillMonitor: boolean
  monitor: string
}

export interface MirrorProfileConfig {
  name: string
  enabled: boolean
  applicationIds: string[]
  settings: MirrorSettings
}

export interface MirrorModuleConfig {
  enabled: boolean
  // Module-wide: any one shows or hides the window in the running game.
  bindings: InputBinding[]
  defaults: MirrorSettings
  profiles: MirrorProfileConfig[]
}

export function defaultMirrorSettings(): MirrorSettings {
  return { smoothing: 60, levelHorizon: false, eye: 'left', margin: 15, aspect: '16:9', width: 1280, frameRate: 60, fillMonitor: false, monitor: '' }
}

export function defaultMirrorModule(): MirrorModuleConfig {
  return { enabled: false, bindings: [], defaults: defaultMirrorSettings(), profiles: [] }
}

// Clamps to the setting's range and rounds to a whole number. Not a number: the fallback.
export function normalizeMirrorNumber(key: MirrorNumberKey, value: unknown, fallback: number): number {
  if (typeof value !== 'number' || !Number.isFinite(value)) {
    return fallback
  }
  const { min, max } = mirrorLimits[key]
  return Math.round(Math.min(max, Math.max(min, value)))
}

export function normalizeMirrorSettings(value: unknown, fallback: MirrorSettings = defaultMirrorSettings()): MirrorSettings {
  const source = isRecord(value) ? value : {}
  return {
    smoothing: normalizeMirrorNumber('smoothing', source.smoothing, fallback.smoothing),
    levelHorizon: normalizeBoolean(source.levelHorizon, fallback.levelHorizon),
    eye: mirrorEyes.includes(source.eye as MirrorEye) ? source.eye as MirrorEye : fallback.eye,
    margin: normalizeMirrorNumber('margin', source.margin, fallback.margin),
    aspect: mirrorAspects.includes(source.aspect as MirrorAspect) ? source.aspect as MirrorAspect : fallback.aspect,
    width: normalizeMirrorNumber('width', source.width, fallback.width),
    frameRate: normalizeMirrorNumber('frameRate', source.frameRate, fallback.frameRate),
    fillMonitor: normalizeBoolean(source.fillMonitor, fallback.fillMonitor),
    monitor: normalizeMirrorMonitor(source.monitor, fallback.monitor),
  }
}

// A monitor's device name is kept exactly as written. Not text, or longer than
// the layer accepts: the fallback.
export function normalizeMirrorMonitor(value: unknown, fallback = ''): string {
  return typeof value === 'string' && value.length <= mirrorMonitorMaxLength ? value : fallback
}

// A monitor's device name as shown: \\.\DISPLAY2 reads DISPLAY2. The full
// name is what is saved.
export function monitorDisplayName(name: string): string {
  return name.startsWith('\\\\.\\') ? name.slice(4) : name
}

// True when the picture fills a monitor: Fill a monitor is on and one is chosen.
// The window's aspect and width are then not used.
export function mirrorFillsMonitor(settings: Pick<MirrorSettings, 'fillMonitor' | 'monitor'>): boolean {
  return settings.fillMonitor === true && typeof settings.monitor === 'string' && settings.monitor.trim() !== ''
}

// The window's picture size when first opened: the width, and the height the
// aspect gives it.
export function mirrorWindowSize(settings: Pick<MirrorSettings, 'aspect' | 'width'>): { width: number; height: number } {
  const [horizontal, vertical] = settings.aspect.split(':').map(Number)
  const height = horizontal > 0 && vertical > 0 ? Math.round(settings.width * vertical / horizontal) : settings.width
  return { width: settings.width, height }
}

// One row of the layer-written runtime-pacing.json sidecar: what Auto pacing
// learned about a runtime. Read-only facts; user intent lives in the config.
export interface RuntimePacingObservation {
  testStartedAt?: number
  runtimeName: string
  runtimeVersion: string
  systemName: string
  vendorId: number
  graphicsApi: string
  mode: TurboPacingMode | 'unsupported'
  source: 'preset' | 'discovered'
  layerVersion: string
  firstUsedUnixSeconds: number
  lastUsedUnixSeconds: number
  probeTimeouts: number
  stableSeconds: number
}

// One state's aggregate within a layer-written turbo-metrics session:
// display-ready frame pacing stats for turbo off / async / sequenced.
export interface TurboMetricsBucket {
  state: 'off' | 'async' | 'sequenced' | string
  frames: number
  seconds: number
  avgFps: number
  avgFrameMs: number
  p99FrameMs: number
  maxFrameMs: number
  avgWaitBlockMs: number
  fabricatedWaits: number
  drainTimeouts: number
  discardedFrames: number
}

// One capture session from the layer-written turbo-metrics.json sidecar.
// Sessions arrive newest-first with a small retention cap.
export interface TurboMetricsSession {
  timingConfiguration?: string
  sessionId: string
  appName: string
  runtimeName: string
  layerVersion: string
  collectionMode: string
  live: boolean
  startedUnixSeconds: number
  updatedUnixSeconds: number
  buckets: TurboMetricsBucket[]
}

export interface VectorXRConfig {
  version: 3
  core: CoreConfig
  applications: RegisteredApplication[]
  modules: {
    depthxr: DepthXRModuleConfig
    pivotxr: PivotXRModuleConfig
    quadviews: QuadViewsModuleConfig
    turbo: TurboModuleConfig
    framegen: FrameGenModuleConfig
    mirror: MirrorModuleConfig
  }
}

export interface ConfigEnvelope {
  path: string
  config: VectorXRConfig
}

type UnknownRecord = Record<string, unknown>

function isRecord(value: unknown): value is UnknownRecord {
  return typeof value === 'object' && value !== null
}

// A record's keys this app does not know, as they are: settings another
// edition of VectorXR (or a later version) writes are kept when this app
// saves, not dropped.
function unknownEntries(source: UnknownRecord, known: readonly string[]): UnknownRecord {
  const extra: UnknownRecord = {}
  for (const [key, value] of Object.entries(source)) {
    if (!known.includes(key)) extra[key] = value
  }
  return extra
}

function normalizeLogLevel(value: unknown): LogLevel {
  if (value === 'info' || value === 'debug') {
    return value
  }

  if (value === 'none' || value === 'off' || value === 'error') {
    return 'info'
  }

  return 'info'
}

function normalizeBoolean(value: unknown, fallback: boolean): boolean {
  return typeof value === 'boolean' ? value : fallback
}

function normalizeNumber(value: unknown, fallback: number): number {
  return typeof value === 'number' && Number.isFinite(value) ? value : fallback
}

function normalizeString(value: unknown, fallback: string): string {
  return typeof value === 'string' ? value : fallback
}

function normalizeTurboPacingSetting(value: unknown): TurboPacingSetting {
  return value === 'async' || value === 'sequenced' ? value : 'auto'
}

function normalizeTurboMetricsMode(value: unknown): TurboMetricsMode {
  return value === 'off' || value === 'binding' ? value : 'always'
}

function normalizeTurboRuntimePins(value: unknown): Record<string, TurboPacingMode> {
  if (!isRecord(value)) {
    return {}
  }
  const pins: Record<string, TurboPacingMode> = {}
  for (const [runtimeName, pin] of Object.entries(value)) {
    if (runtimeName && (pin === 'async' || pin === 'sequenced')) {
      pins[runtimeName] = pin
    }
  }
  return pins
}

export function defaultCoreConfig(): CoreConfig {
  return {
    enabled: true,
    logLevel: 'info',
    logRetentionFiles: 7,
    trackSeenApps: true,
    sound: { volume: 100 },
    osd: defaultOsdSettings(),
    screenshot: defaultScreenshotSettings(),
  }
}

function normalizeVolume(value: unknown): number {
  if (typeof value !== 'number' || !Number.isFinite(value)) {
    return 100
  }

  return Math.min(100, Math.max(0, Math.round(value)))
}

export function defaultDepthXRSettings(): DepthXRSettings {
  return {
    stereoBoost: 1.0,
    convergence: 0,
    depthAnchor: true,
  }
}

export function defaultDepthXRBindings(): DepthXRBindings {
  return {
    toggleEnabledBindings: [],
    toggleAnchorBindings: [],
  }
}

export function sanitizeApplicationId(value: string): string {
  const normalized = value
    .trim()
    .toLowerCase()
    .replace(/\.[^.]+$/, '')
    .replace(/[^a-z0-9]+/g, '-')
    .replace(/^-+|-+$/g, '')

  return normalized || 'application'
}

export function uniqueApplicationId(base: string, applications: RegisteredApplication[]): string {
  const stem = sanitizeApplicationId(base)
  const existing = new Set(applications.map((application) => application.id.toLowerCase()))

  if (!existing.has(stem)) {
    return stem
  }

  let index = 2
  while (existing.has(`${stem}-${index}`)) {
    index += 1
  }

  return `${stem}-${index}`
}

export function createApplication(exe = 'Game.exe', applications: RegisteredApplication[] = []): RegisteredApplication {
  const name = sanitizeProfileName(exe)

  return {
    id: uniqueApplicationId(name, applications),
    name,
    enabled: true,
    match: {
      exe,
    },
  }
}

export function defaultPivotAxisTuning(): PivotAxisTuning {
  return {
    rotationMultiplier: 1.5,
    deadzoneDegrees: 8,
    maxExtraDegrees: 120,
    deadzoneTransitionDegrees: 0,
  }
}

export function defaultPivotStepTuning(): PivotStepTuning {
  return {
    deadzoneDegrees: 8,
    triggerDegrees: 10,
    amountDegrees: 10,
    hysteresisDegrees: 4,
    maxExtraDegrees: 120,
  }
}

export function defaultPivotXRSettings(): PivotXRSettings {
  return {
    applyMotionToSnapViews: false,
    positionAssist: defaultPivotPositionAssist(),
    deadzoneTransitionDegrees: 0,
    pitchDeadzoneTransitionDegrees: 0,
    smoothing: 0.2,
    activationRampSeconds: 0.35,
    rotationMultiplier: 1.5,
    deadzoneDegrees: 8,
    maxExtraYawDegrees: 120,
    pitchRotationMultiplier: 1.5,
    pitchDeadzoneDegrees: 8,
    maxExtraPitchDegrees: 120,
    responseMode: 'continuous',
    stepGlideMode: 'glide',
    stepGlideSeconds: 0.12,
    yawStep: defaultPivotStepTuning(),
    pitchStep: defaultPivotStepTuning(),
    advancedAxes: false,
    yawLeft: defaultPivotAxisTuning(),
    yawRight: defaultPivotAxisTuning(),
    pitchUp: defaultPivotAxisTuning(),
    pitchDown: defaultPivotAxisTuning(),
    yawLeftStep: defaultPivotStepTuning(),
    yawRightStep: defaultPivotStepTuning(),
    pitchUpStep: defaultPivotStepTuning(),
    pitchDownStep: defaultPivotStepTuning(),
  }
}

export function defaultPivotNudgeSettings(): PivotNudgeSettings {
  return {
    yawStepDegrees: 30,
    pitchStepDegrees: 20,
    transitionSeconds: 0.12,
    yawLeftBindings: [],
    yawRightBindings: [],
    pitchUpBindings: [],
    pitchDownBindings: [],
    centerBindings: [],
  }
}

export function newPivotNudgeSetId(): string {
  return `pivot-nudges-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`
}

export function createPivotNudgeSet(name = t('model.defaults.standardNudges'), settings = defaultPivotNudgeSettings(), allowWhileInactive = false): PivotNudgeSet {
  return {
    id: newPivotNudgeSetId(),
    name,
    allowWhileInactive,
    settings: normalizePivotNudgeSettings(settings, defaultPivotNudgeSettings()),
  }
}

export function newPivotQuickViewId(): string {
  return `pivot-view-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`
}

export function createPivotQuickView(name = t('model.defaults.newQuickView')): PivotQuickView {
  return {
    id: newPivotQuickViewId(),
    name,
    yawDegrees: 0,
    pitchDegrees: 0,
    positionRightCm: 0,
    positionUpCm: 0,
    positionForwardCm: 0,
    transitionSeconds: 0.18,
    activationBindings: [],
  }
}

export function defaultPivotViewControls(): PivotViewControls {
  return {
    nudges: defaultPivotNudgeSettings(),
    quickViews: [],
  }
}

export function defaultQuadViewsSettings(): QuadViewsSettings {
  return {
    eyeTrackingCorrection: 'default',
    trackingMode: 'eye',
    focusHorizontalSizePercent: 40,
    focusVerticalSizePercent: 40,
    focusScale: 1.1,
    peripheralScale: 0.35,
    foveateSharpness: 50,
    transitionThicknessPercent: 25,
    horizontalOffsetDegrees: 0,
    verticalOffsetDegrees: 0,
    gazeSmoothing: 0.15,
    gazeDeadzoneDegrees: 1.5,
  }
}

export function defaultSoundFeedback(): SoundFeedback {
  return {
    enabled: false,
    activateSound: '',
    deactivateSound: '',
  }
}

export function defaultNoneBinding(): NoneBinding {
  return {
    type: 'none',
  }
}

export function defaultKeyboardBinding(primaryKey = 'F8'): KeyboardBinding {
  return {
    type: 'keyboard',
    chord: [primaryKey],
  }
}

export function defaultDeviceBinding(): DeviceBinding {
  return {
    type: 'device',
    deviceGuid: '',
    inputPath: 'button-1',
    productGuid: '',
    deviceName: '',
    inputLabel: t('model.defaults.deviceButton', { number: 1 }),
  }
}

export function defaultConfig(): VectorXRConfig {
  return {
    version: 3,
    core: defaultCoreConfig(),
    applications: [],
    modules: {
      depthxr: {
        enabled: false,
        defaults: defaultDepthXRSettings(),
        bindings: defaultDepthXRBindings(),
        profiles: [],
      },
      pivotxr: {
        enabled: false,
        defaults: defaultPivotXRSettings(),
        behavior: 'enhancedMotion',
        nudgeSetId: 'pivot-nudges-standard',
        nudgeSets: [{ id: 'pivot-nudges-standard', name: t('model.defaults.standardNudges'), allowWhileInactive: false, settings: defaultPivotNudgeSettings() }],
        alwaysActive: false,
        activationBindings: [],
        setOriginBindings: [],
        releaseOriginBindings: [],
        viewControls: defaultPivotViewControls(),
        profiles: [],
      },
      quadviews: {
        enabled: false,
        diagnosticVisualizationBinding: defaultNoneBinding(),
        defaults: defaultQuadViewsSettings(),
        profiles: [],
      },
      turbo: {
        enabled: false,
        toggleBindings: [],
        interruptedSessionRecovery: true,
        experimental: defaultTurboExperimental(),
        pacingMode: 'auto',
        runtimePins: {},
        metricsMode: 'always',
        metricsBindings: [],
        profiles: [],
      },
      framegen: defaultFrameGenModule(),
      mirror: defaultMirrorModule(),
    },
  }
}

export function defaultProfileName(): string {
  return t('model.defaults.newProfile')
}

// Whether a profile still has the name it was created with, in English or in
// the language shown now, so picking an application can rename it.
export function isDefaultProfileName(name: string): boolean {
  return name === en.model.defaults.newProfile || name === defaultProfileName()
}

export function sanitizeProfileName(exe: string): string {
  const trimmed = exe.trim()
  if (!trimmed) {
    return defaultProfileName()
  }

  const basename = trimmed.split(/[/\\]/).pop() ?? trimmed
  const dot = basename.lastIndexOf('.')
  if (dot > 0) {
    return basename.slice(0, dot)
  }

  return basename
}

export function createProfile(defaultSettings: DepthXRSettings, applicationIds: string[] = []): DepthXRProfileConfig {
  return {
    name: defaultProfileName(),
    enabled: true,
    applicationIds,
    settings: { ...defaultSettings },
  }
}

export function newPivotProfileId(): string {
  return `pivot-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`
}

export function createPivotProfile(
  defaultSettings: PivotXRSettings,
  applicationIds: string[] = [],
  alwaysActive = false,
  activationBindings: PivotActivationBinding[] = [],
  defaultViewControls: PivotViewControls = defaultPivotViewControls(),
  behavior: PivotProfileBehavior = 'enhancedMotion',
  nudgeSetId = 'pivot-nudges-standard',
): PivotXRProfileConfig {
  return {
    id: newPivotProfileId(),
    name: defaultProfileName(),
    enabled: true,
    applicationIds,
    behavior,
    nudgeSetId,
    alwaysActive,
    activationBindings: normalizePivotActivationBindings(activationBindings),
    setOriginBindings: [],
    releaseOriginBindings: [],
    settings: normalizePivotXRSettings(defaultSettings, defaultPivotXRSettings()),
    viewControls: normalizePivotViewControls(defaultViewControls, defaultPivotViewControls()),
  }
}

// A deep copy with fresh ids, so the copy's bindings and Quick Views are keyed
// apart from the source. The nudge set stays shared, like any other profile.
export function duplicatePivotProfile(source: PivotXRProfileConfig): PivotXRProfileConfig {
  const copy = JSON.parse(JSON.stringify(source)) as PivotXRProfileConfig
  copy.id = newPivotProfileId()
  copy.name = t('pivot.tab.profileCopyName', { name: source.name })
  copy.viewControls.quickViews = copy.viewControls.quickViews.map((view) => ({ ...view, id: newPivotQuickViewId() }))
  return copy
}

export function createQuadViewsProfile(defaultSettings: QuadViewsSettings, applicationIds: string[] = []): QuadViewsProfileConfig {
  return {
    name: defaultProfileName(),
    enabled: true,
    applicationIds,
    settings: { ...defaultSettings },
  }
}

export function createFrameGenProfile(defaultSettings: FrameGenSettings, applicationIds: string[] = []): FrameGenProfileConfig {
  return {
    name: defaultProfileName(),
    enabled: true,
    applicationIds,
    settings: { ...defaultSettings },
  }
}

export function createMirrorProfile(defaultSettings: MirrorSettings, applicationIds: string[] = []): MirrorProfileConfig {
  return {
    name: defaultProfileName(),
    enabled: true,
    applicationIds,
    settings: { ...defaultSettings },
  }
}

export function newTurboProfileId(): string {
  return `turbo-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`
}

export function createTurboProfile(applicationIds: string[] = []): TurboProfileConfig {
  return {
    disableSafety: false,
    experimental: defaultTurboExperimental(),
    id: newTurboProfileId(),
    name: defaultProfileName(),
    enabled: true,
    applicationIds,
  }
}

function isVectorXRConfig(value: unknown): value is VectorXRConfig {
  return isRecord(value) && value.version === 3 && 'core' in value && 'modules' in value
}

function normalizeDepthXRSettings(value: unknown, fallback: DepthXRSettings): DepthXRSettings {
  const source = isRecord(value) ? value : {}

  return {
    stereoBoost: normalizeNumber(source.stereoBoost, fallback.stereoBoost),
    convergence: normalizeNumber(source.convergence, fallback.convergence),
    // Depth Lock is on for new profiles, but configs written before 0.14.0 did
    // not have this field. Preserve their rendered image instead of silently
    // changing it during an upgrade.
    depthAnchor: Object.prototype.hasOwnProperty.call(source, 'depthAnchor')
      ? normalizeBoolean(source.depthAnchor, fallback.depthAnchor)
      : false,
  }
}

function normalizePivotAxisTuning(value: unknown, fallback: PivotAxisTuning): PivotAxisTuning {
  const source = isRecord(value) ? value : {}

  return {
    deadzoneTransitionDegrees: normalizeDeadzoneTransitionDegrees(source.deadzoneTransitionDegrees),
    rotationMultiplier: normalizeNumber(source.rotationMultiplier, fallback.rotationMultiplier),
    deadzoneDegrees: normalizeNumber(source.deadzoneDegrees, fallback.deadzoneDegrees),
    maxExtraDegrees: normalizeNumber(source.maxExtraDegrees, fallback.maxExtraDegrees),
  }
}

function normalizePivotStepTuning(value: unknown, fallback: PivotStepTuning): PivotStepTuning {
  const source = isRecord(value) ? value : {}
  return {
    deadzoneDegrees: normalizeNumber(source.deadzoneDegrees, fallback.deadzoneDegrees),
    triggerDegrees: normalizeNumber(source.triggerDegrees, fallback.triggerDegrees),
    amountDegrees: normalizeNumber(source.amountDegrees, fallback.amountDegrees),
    hysteresisDegrees: normalizeNumber(source.hysteresisDegrees, fallback.hysteresisDegrees),
    maxExtraDegrees: normalizeNumber(source.maxExtraDegrees, fallback.maxExtraDegrees),
  }
}

function migratedStepGlideSeconds(smoothing: number): number {
  if (smoothing <= 0) return 0
  // Match the old 90 Hz exponential response through its 99.9% settle point.
  const perFrameError = Math.min(Math.max(smoothing, 0.000001), 0.95)
  const seconds = Math.log(0.001) / (90 * Math.log(perFrameError))
  const bounded = Math.min(2, Math.max(0.01, seconds))
  return Math.round(bounded * 100) / 100
}

function normalizePivotXRSettings(value: unknown, fallback: PivotXRSettings): PivotXRSettings {
  const source = isRecord(value) ? value : {}
  const smoothing = normalizeNumber(source.smoothing, fallback.smoothing)
  const legacyTrigger = normalizeNumber(source.stepTriggerDegrees, fallback.yawStep.triggerDegrees)
  const legacyAmount = normalizeNumber(source.stepAmountDegrees, fallback.yawStep.amountDegrees)
  const legacyHysteresis = normalizeNumber(source.stepHysteresisDegrees, fallback.yawStep.hysteresisDegrees)
  const yawStepFallback: PivotStepTuning = {
    deadzoneDegrees: normalizeNumber(source.deadzoneDegrees, fallback.deadzoneDegrees),
    triggerDegrees: legacyTrigger,
    amountDegrees: legacyAmount,
    hysteresisDegrees: legacyHysteresis,
    maxExtraDegrees: normalizeNumber(source.maxExtraYawDegrees, fallback.maxExtraYawDegrees),
  }
  const pitchStepFallback: PivotStepTuning = {
    deadzoneDegrees: normalizeNumber(source.pitchDeadzoneDegrees, fallback.pitchDeadzoneDegrees),
    triggerDegrees: legacyTrigger,
    amountDegrees: legacyAmount,
    hysteresisDegrees: legacyHysteresis,
    maxExtraDegrees: normalizeNumber(source.maxExtraPitchDegrees, fallback.maxExtraPitchDegrees),
  }
  const yawStep = normalizePivotStepTuning(source.yawStep, yawStepFallback)
  const pitchStep = normalizePivotStepTuning(source.pitchStep, pitchStepFallback)
  const hasCanonicalGlide = source.stepGlideMode === 'instant' || source.stepGlideMode === 'glide'
  const stepGlideMode = hasCanonicalGlide
    ? source.stepGlideMode as PivotStepGlideMode
    : smoothing <= 0 ? 'instant' : 'glide'
  const rawStepGlideSeconds = source.stepGlideSeconds !== undefined
    ? normalizeNumber(source.stepGlideSeconds, fallback.stepGlideSeconds)
    : hasCanonicalGlide ? fallback.stepGlideSeconds : migratedStepGlideSeconds(smoothing)
  const stepGlideSeconds = Math.round(rawStepGlideSeconds * 100) / 100

  return {
    smoothing,
    applyMotionToSnapViews: normalizeBoolean(source.applyMotionToSnapViews, false),
    positionAssist: normalizePivotPositionAssist(source.positionAssist),
    deadzoneTransitionDegrees: normalizeDeadzoneTransitionDegrees(source.deadzoneTransitionDegrees),
    pitchDeadzoneTransitionDegrees: normalizeDeadzoneTransitionDegrees(source.pitchDeadzoneTransitionDegrees),
    activationRampSeconds: normalizeNumber(source.activationRampSeconds, fallback.activationRampSeconds),
    rotationMultiplier: normalizeNumber(source.rotationMultiplier, fallback.rotationMultiplier),
    deadzoneDegrees: normalizeNumber(source.deadzoneDegrees, fallback.deadzoneDegrees),
    maxExtraYawDegrees: normalizeNumber(source.maxExtraYawDegrees, fallback.maxExtraYawDegrees),
    pitchRotationMultiplier: normalizeNumber(source.pitchRotationMultiplier, fallback.pitchRotationMultiplier),
    pitchDeadzoneDegrees: normalizeNumber(source.pitchDeadzoneDegrees, fallback.pitchDeadzoneDegrees),
    maxExtraPitchDegrees: normalizeNumber(source.maxExtraPitchDegrees, fallback.maxExtraPitchDegrees),
    responseMode: source.responseMode === 'continuous' || source.responseMode === 'stepped'
      ? source.responseMode
      : fallback.responseMode,
    stepGlideMode,
    stepGlideSeconds,
    yawStep,
    pitchStep,
    advancedAxes: normalizeBoolean(source.advancedAxes, fallback.advancedAxes),
    yawLeft: normalizePivotAxisTuning(source.yawLeft, fallback.yawLeft),
    yawRight: normalizePivotAxisTuning(source.yawRight, fallback.yawRight),
    pitchUp: normalizePivotAxisTuning(source.pitchUp, fallback.pitchUp),
    pitchDown: normalizePivotAxisTuning(source.pitchDown, fallback.pitchDown),
    yawLeftStep: normalizePivotStepTuning(source.yawLeftStep, yawStep),
    yawRightStep: normalizePivotStepTuning(source.yawRightStep, yawStep),
    pitchUpStep: normalizePivotStepTuning(source.pitchUpStep, pitchStep),
    pitchDownStep: normalizePivotStepTuning(source.pitchDownStep, pitchStep),
  }
}

function normalizePivotNudgeSettings(value: unknown, fallback: PivotNudgeSettings): PivotNudgeSettings {
  const source = isRecord(value) ? value : {}
  return {
    yawStepDegrees: normalizeNumber(source.yawStepDegrees, fallback.yawStepDegrees),
    pitchStepDegrees: normalizeNumber(source.pitchStepDegrees, fallback.pitchStepDegrees),
    transitionSeconds: normalizeNumber(source.transitionSeconds, fallback.transitionSeconds),
    yawLeftBindings: normalizeInputBindings(source.yawLeftBindings ?? fallback.yawLeftBindings),
    yawRightBindings: normalizeInputBindings(source.yawRightBindings ?? fallback.yawRightBindings),
    pitchUpBindings: normalizeInputBindings(source.pitchUpBindings ?? fallback.pitchUpBindings),
    pitchDownBindings: normalizeInputBindings(source.pitchDownBindings ?? fallback.pitchDownBindings),
    centerBindings: normalizeInputBindings(source.centerBindings ?? fallback.centerBindings),
  }
}

function normalizePivotQuickView(value: unknown, fallbackName: string): PivotQuickView {
  const source = isRecord(value) ? value : {}
  return {
    id: normalizeString(source.id, '').trim() || newPivotQuickViewId(),
    name: normalizeString(source.name, fallbackName),
    yawDegrees: normalizeNumber(source.yawDegrees, 0),
    pitchDegrees: normalizeNumber(source.pitchDegrees, 0),
    positionRightCm: normalizeNumber(source.positionRightCm, 0),
    positionUpCm: normalizeNumber(source.positionUpCm, 0),
    positionForwardCm: normalizeNumber(source.positionForwardCm, 0),
    transitionSeconds: normalizeNumber(source.transitionSeconds, 0.18),
    activationBindings: normalizePivotActivationBindings(source.activationBindings),
  }
}

function normalizePivotViewControls(value: unknown, fallback: PivotViewControls): PivotViewControls {
  const source = isRecord(value) ? value : {}
  const quickViews = Array.isArray(source.quickViews) ? source.quickViews : fallback.quickViews
  return {
    nudges: normalizePivotNudgeSettings(source.nudges, fallback.nudges),
    quickViews: quickViews.map((quickView, index) => normalizePivotQuickView(quickView, t('model.defaults.quickViewNumbered', { number: index + 1 }))),
  }
}

function normalizeActivationMode(value: unknown): ActivationMode {
  if (value === 'hold' || value === 'alwaysOn') {
    return value
  }
  return 'toggle'
}

function normalizeQuadViewsTrackingMode(value: unknown, fallback: QuadViewsTrackingMode): QuadViewsTrackingMode {
  return value === 'eye' || value === 'head' ? value : fallback
}

function normalizeQuadViewsSettings(value: unknown, fallback: QuadViewsSettings): QuadViewsSettings {
  const source = isRecord(value) ? value : {}

  return {
    eyeTrackingCorrection: source.eyeTrackingCorrection === 'flip-z' ? 'flip-z' : source.eyeTrackingCorrection === 'default' ? 'default' : fallback.eyeTrackingCorrection,
    trackingMode: normalizeQuadViewsTrackingMode(source.trackingMode, fallback.trackingMode),
    focusHorizontalSizePercent: normalizeNumber(source.focusHorizontalSizePercent, fallback.focusHorizontalSizePercent),
    focusVerticalSizePercent: normalizeNumber(source.focusVerticalSizePercent, fallback.focusVerticalSizePercent),
    focusScale: normalizeNumber(source.focusScale, fallback.focusScale),
    peripheralScale: normalizeNumber(source.peripheralScale, fallback.peripheralScale),
    foveateSharpness: normalizeNumber(source.foveateSharpness, fallback.foveateSharpness),
    transitionThicknessPercent: normalizeNumber(source.transitionThicknessPercent, fallback.transitionThicknessPercent),
    horizontalOffsetDegrees: normalizeNumber(source.horizontalOffsetDegrees, fallback.horizontalOffsetDegrees),
    verticalOffsetDegrees: normalizeNumber(source.verticalOffsetDegrees, fallback.verticalOffsetDegrees),
    gazeSmoothing: normalizeNumber(source.gazeSmoothing, fallback.gazeSmoothing),
    gazeDeadzoneDegrees: normalizeNumber(source.gazeDeadzoneDegrees, fallback.gazeDeadzoneDegrees),
  }
}

export function normalizeKeyboardKey(value: unknown, fallback: string): string {
  if (typeof value !== 'string') {
    return fallback
  }

  const trimmed = value.trim()
  if (/^[a-z]$/i.test(trimmed)) {
    return trimmed.toUpperCase()
  }

  if (/^\d$/.test(trimmed)) {
    return trimmed
  }

  if (/^f([1-9]|1[0-2])$/i.test(trimmed)) {
    return `F${trimmed.slice(1)}`
  }

  if (/^numpad[0-9]$/i.test(trimmed)) {
    return `Numpad${trimmed.slice(-1)}` // i18n-ignore
  }

  if (/^(ctrl|control)$/i.test(trimmed)) {
    return 'Ctrl' // i18n-ignore
  }

  if (/^alt$/i.test(trimmed)) {
    return 'Alt'
  }

  if (/^shift$/i.test(trimmed)) {
    return 'Shift' // i18n-ignore
  }

  if (/^space$/i.test(trimmed)) {
    return 'Space' // i18n-ignore
  }

  return fallback
}

function normalizeKeyboardChord(value: unknown, fallback: string[]): string[] {
  const source = Array.isArray(value) ? value : fallback
  const normalized: string[] = []

  for (const item of source) {
    const key = normalizeKeyboardKey(item, '')
    if (key && !normalized.includes(key)) {
      normalized.push(key)
    }
  }

  return normalized.length > 0 ? normalized : fallback
}

function normalizeSoundFeedback(value: unknown): SoundFeedback | undefined {
  if (!isRecord(value)) {
    return undefined
  }

  return {
    enabled: normalizeBoolean(value.enabled, false),
    activateSound: normalizeString(value.activateSound, ''),
    deactivateSound: normalizeString(value.deactivateSound, ''),
  }
}

// Drops sound feedback that carries no signal, so configs that never use it stay clean.
function withOptionalSound<T extends KeyboardBinding | DeviceBinding>(binding: T, sound: SoundFeedback | undefined): T {
  if (!sound || (!sound.enabled && !sound.activateSound && !sound.deactivateSound)) {
    return binding
  }

  return { ...binding, sound }
}

export function normalizeInputBinding(value: unknown, fallback: InputBinding): InputBinding {
  const source = isRecord(value) ? value : {}
  if (source.type !== 'none' && source.type !== 'keyboard' && source.type !== 'device') {
    return normalizeInputBinding(fallback, defaultNoneBinding())
  }

  if (source.type === 'none') {
    return defaultNoneBinding()
  }

  const sound = normalizeSoundFeedback(source.sound)

  const modifiers = normalizeInputModifiers(source.modifiers ?? (fallback.type !== 'none' ? fallback.modifiers : undefined))
  const pressKind = normalizePressKind(source.pressKind ?? (fallback.type !== 'none' ? fallback.pressKind : undefined))

  if (source.type === 'device') {
    return withOptionalPressKind(withOptionalModifiers(withOptionalSound({
      type: 'device',
      deviceGuid: normalizeString(source.deviceGuid, fallback.type === 'device' ? fallback.deviceGuid : ''),
      inputPath: normalizeString(source.inputPath, fallback.type === 'device' ? fallback.inputPath : 'button-1'),
      productGuid: normalizeString(source.productGuid, fallback.type === 'device' ? fallback.productGuid ?? '' : ''),
      deviceName: normalizeString(source.deviceName, fallback.type === 'device' ? fallback.deviceName ?? '' : ''),
      inputLabel: normalizeString(source.inputLabel, fallback.type === 'device' ? fallback.inputLabel ?? '' : ''),
    }, sound), modifiers), pressKind)
  }

  return withOptionalPressKind(withOptionalModifiers(withOptionalSound({
    type: 'keyboard',
    chord: normalizeKeyboardChord(source.chord, fallback.type === 'keyboard' ? fallback.chord : ['F8']),
  }, sound), modifiers), pressKind)
}

// A normal press keeps no `pressKind` key, so configs stay as they were.
function withOptionalPressKind<T extends KeyboardBinding | DeviceBinding>(binding: T, pressKind: PressKind | undefined): T {
  return pressKind ? { ...binding, pressKind } : binding
}

// Bindings without modifiers keep no `modifiers` list, so configs that never
// use them stay as they were.
function withOptionalModifiers<T extends KeyboardBinding | DeviceBinding>(binding: T, modifiers: InputModifier[]): T {
  return modifiers.length > 0 ? { ...binding, modifiers } : binding
}

// A modifier list as a config holds it: entries without a device or an input
// are dropped, and a modifier listed twice counts once.
export function normalizeInputModifiers(value: unknown): InputModifier[] {
  if (!Array.isArray(value)) return []
  const modifiers: InputModifier[] = []
  for (const item of value) {
    if (!isRecord(item)) continue
    const modifier: InputModifier = {
      deviceGuid: normalizeString(item.deviceGuid, '').trim(),
      inputPath: normalizeString(item.inputPath, '').trim(),
    }
    for (const key of ['productGuid', 'deviceName', 'inputLabel'] as const) {
      const text = normalizeString(item[key], '')
      if (text) modifier[key] = text
    }
    if (!modifier.deviceGuid || !modifier.inputPath || modifiers.some((other) => sameModifierInput(other, modifier))) continue
    modifiers.push(modifier)
  }
  return modifiers
}

// A toggle's bindings: its list, or the single binding configs keep for one
// (and configs from before lists); neither present: `fallback` (the OSD's
// default keys, say).
export function normalizeToggleBindings(value: unknown, legacyValue: unknown, fallback: InputBinding[]): InputBinding[] {
  if (value === undefined && legacyValue === undefined) {
    return fallback.map((binding) => normalizeInputBinding(binding, defaultNoneBinding()))
  }
  // As the desktop app's Rust side reads a file holding both keys: the legacy
  // binding first, then the list (the layer itself rejects such a file).
  const list = Array.isArray(value) ? value : value !== undefined ? [value] : []
  return [...(legacyValue !== undefined ? [legacyValue] : []), ...list]
    .map((binding) => normalizeInputBinding(binding, defaultNoneBinding()))
    .filter((binding) => binding.type !== 'none')
}

export function normalizeInputBindings(value: unknown, legacyValue?: unknown): InputBinding[] {
  const source = Array.isArray(value)
    ? value
    : value !== undefined
      ? [value]
      : legacyValue !== undefined
        ? [legacyValue]
        : []

  return source
    .map((binding) => normalizeInputBinding(binding, defaultNoneBinding()))
    .filter((binding) => binding.type !== 'none')
}

export function normalizePivotActivationBindings(
  value: unknown,
  legacyValue?: unknown,
  legacyMode: ActivationMode = 'toggle',
): PivotActivationBinding[] {
  const source = Array.isArray(value)
    ? value
    : value !== undefined
      ? [value]
      : legacyValue !== undefined
        ? [legacyValue]
        : []

  return source.flatMap((item) => {
    const wrapper = isRecord(item) && 'binding' in item
    const binding = normalizeInputBinding(wrapper ? item.binding : item, defaultNoneBinding())
    if (binding.type === 'none') return []
    const behavior: PivotActivationBehavior = wrapper && item.behavior === 'hold'
      ? 'hold'
      : wrapper && item.behavior === 'toggle'
        ? 'toggle'
        : legacyMode === 'hold' ? 'hold' : 'toggle'
    return [{ behavior, binding }]
  })
}

export function bindingsShareInput(left: InputBinding, right: InputBinding): boolean {
  if (left.type === 'none' || right.type === 'none' || left.type !== right.type) {
    return false
  }

  // B and Shift+B never act together, nor do B and B long.
  if (!sameModifierSet(left.modifiers ?? [], right.modifiers ?? []) || !samePressKind(left, right)) {
    return false
  }

  if (left.type === 'keyboard' && right.type === 'keyboard') {
    const leftChord = left.chord.map((key) => key.toLowerCase()).sort()
    const rightChord = right.chord.map((key) => key.toLowerCase()).sort()
    if (leftChord.length === 0 || rightChord.length === 0) {
      return false
    }

    return leftChord.length === rightChord.length && leftChord.every((key, index) => key === rightChord[index])
  }

  if (left.type === 'device' && right.type === 'device') {
    if (!left.deviceGuid.trim() || !right.deviceGuid.trim()) {
      return false
    }

    return left.deviceGuid.trim().toLowerCase() === right.deviceGuid.trim().toLowerCase()
      && left.inputPath.trim().toLowerCase() === right.inputPath.trim().toLowerCase()
  }

  return false
}

// Mirrors settings_resolver.cpp's activation arbitration exactly. Keep this
// separate from bindingsShareInput: physical chords are order-independent, but
// changing the runtime's serialized-order behavior would alter existing profile
// priority for ambiguous hand-authored configurations.
export function bindingsMatchRuntimeActivation(left: InputBinding, right: InputBinding): boolean {
  if (left.type === 'none' || right.type === 'none' || left.type !== right.type) {
    return false
  }
  // B, Shift+B and B long are three activations, as the layer reads them.
  if (!sameModifierSet(left.modifiers ?? [], right.modifiers ?? []) || !samePressKind(left, right)) {
    return false
  }

  if (left.type === 'keyboard' && right.type === 'keyboard') {
    return left.chord.length === right.chord.length
      && left.chord.every((key, index) => key === right.chord[index])
  }

  if (left.type === 'device' && right.type === 'device') {
    return left.deviceGuid === right.deviceGuid
      && left.inputPath === right.inputPath
  }

  return false
}

export function sameModifierSet(left: InputModifier[], right: InputModifier[]): boolean {
  return left.every((modifier) => right.some((other) => sameModifierInput(other, modifier))) &&
    right.every((modifier) => left.some((other) => sameModifierInput(other, modifier)))
}

// The binding's label, the modifiers it requires first and its press kind
// after (Shift + B (long press)).
export function bindingLabel(binding: InputBinding): string {
  if (binding.type === 'none') return inputOnlyLabel(binding)
  const label = binding.modifiers?.length
    ? t('model.binding.withModifiers', { modifiers: binding.modifiers.map(modifierLabel).join(' + '), binding: inputOnlyLabel(binding) })
    : inputOnlyLabel(binding)
  if (binding.pressKind === 'long') return t('model.binding.longPress', { binding: label })
  if (binding.pressKind === 'double') return t('model.binding.doublePress', { binding: label })
  return label
}

function inputOnlyLabel(binding: InputBinding): string {
  if (binding.type === 'device') {
    const device = binding.deviceName?.trim() || binding.deviceGuid.trim() || t('model.binding.unassignedDevice')
    const input = binding.inputLabel?.trim() || binding.inputPath.trim() || t('model.binding.unassignedInput')
    return t('model.binding.device', { device, input })
  }

  if (binding.type === 'none') {
    return t('model.binding.none')
  }

  return binding.chord.map(keyboardKeyLabel).join('+')
}

export function bindingListLabel(bindings: InputBinding[]): string {
  if (bindings.length === 0) return t('model.binding.none')
  if (bindings.length <= 2) return formatList(bindings.map(bindingLabel), 'disjunction')

  return t('model.binding.listMore', { first: bindingLabel(bindings[0]), count: bindings.length - 1 })
}

export interface PivotBindingWarning {
  title: string
  message: string
}

interface SavedBindingAssignment {
  id: string
  label: string
  binding: InputBinding
  // Acts while held (a Pivot or Quick View activation set to Hold).
  hold?: boolean
}

function pushBindingAssignments(
  assignments: SavedBindingAssignment[],
  id: string,
  label: string,
  bindings: InputBinding[],
  holds: boolean[] = [],
) {
  bindings.forEach((binding, index) => {
    assignments.push({
      id: `${id}.${index}`,
      label: bindings.length > 1 ? t('model.binding.numbered', { label, number: index + 1 }) : label,
      binding,
      ...(holds[index] ? { hold: true } : {}),
    })
  })
}

function pushActivationAssignments(assignments: SavedBindingAssignment[], id: string, label: string, activations: PivotActivationBinding[]) {
  pushBindingAssignments(assignments, id, label, activations.map((item) => item.binding), activations.map((item) => item.behavior === 'hold'))
}


function savedBindingAssignments(config: VectorXRConfig): SavedBindingAssignment[] {
  const assignments: SavedBindingAssignment[] = [
    { id: 'quadviews.diagnostics', label: t('model.actions.quadviewsDiagnostics'), binding: config.modules.quadviews.diagnosticVisualizationBinding },
  ]
  pushBindingAssignments(assignments, 'depth.toggle', t('model.actions.depthToggle'), config.modules.depthxr.bindings.toggleEnabledBindings)
  pushBindingAssignments(assignments, 'depth.lock', t('model.actions.depthLock'), config.modules.depthxr.bindings.toggleAnchorBindings)
  pushBindingAssignments(assignments, 'osd.toggle', t('model.actions.osdToggle'), config.core.osd.toggleBindings)
  pushBindingAssignments(assignments, 'osd.cycle', t('model.actions.osdCycle'), config.core.osd.cycleBindings)
  pushBindingAssignments(assignments, 'screenshot', t('model.actions.screenshot'), config.core.screenshot.bindings)
  pushBindingAssignments(assignments, 'mirror.toggle', t('model.actions.mirrorToggle'), config.modules.mirror.bindings)
  pushBindingAssignments(assignments, 'turbo.toggle', t('model.actions.turboToggle'), config.modules.turbo.toggleBindings)
  pushBindingAssignments(assignments, 'turbo.metrics', t('model.actions.turboMetrics'), config.modules.turbo.metricsBindings)
  pushBindingAssignments(assignments, 'framegen.toggle', t('model.actions.framegenToggle'), config.modules.framegen.toggleBindings)

  const pivot = config.modules.pivotxr
  pivot.nudgeSets.forEach((set) => {
    const prefix = `pivot.nudge-set.${set.id}`
    const params = { set: set.name }
    pushBindingAssignments(assignments, `${prefix}.left`, t('model.actions.nudgeLeft', params), set.settings.yawLeftBindings)
    pushBindingAssignments(assignments, `${prefix}.right`, t('model.actions.nudgeRight', params), set.settings.yawRightBindings)
    pushBindingAssignments(assignments, `${prefix}.up`, t('model.actions.nudgeUp', params), set.settings.pitchUpBindings)
    pushBindingAssignments(assignments, `${prefix}.down`, t('model.actions.nudgeDown', params), set.settings.pitchDownBindings)
    pushBindingAssignments(assignments, `${prefix}.center`, t('model.actions.nudgeCenter', params), set.settings.centerBindings)
  })
  pushActivationAssignments(assignments, 'pivot.default.activate', t('model.actions.defaultActivate'), pivot.activationBindings)
  pushBindingAssignments(assignments, 'pivot.default.set-origin', t('model.actions.defaultSetOrigin'), pivot.setOriginBindings)
  pushBindingAssignments(assignments, 'pivot.default.release-origin', t('model.actions.defaultReleaseOrigin'), pivot.releaseOriginBindings)

  pivot.viewControls.quickViews.forEach((quickView) => {
    pushActivationAssignments(assignments, `pivot.default.quick-view.${quickView.id}`, t('model.actions.defaultQuickView', { view: quickView.name }), quickView.activationBindings)
  })

  pivot.profiles.forEach((profile, index) => {
    const context = profile.name.trim() || t('model.actions.profileNumbered', { number: index + 1 })
    const params = { profile: context }
    pushActivationAssignments(assignments, `pivot.${profile.id}.activate`, t('model.actions.profileActivate', params), profile.activationBindings)
    pushBindingAssignments(assignments, `pivot.${profile.id}.set-origin`, t('model.actions.profileSetOrigin', params), profile.setOriginBindings)
    pushBindingAssignments(assignments, `pivot.${profile.id}.release-origin`, t('model.actions.profileReleaseOrigin', params), profile.releaseOriginBindings)

    profile.viewControls.quickViews.forEach((quickView) => {
      pushActivationAssignments(assignments, `pivot.${profile.id}.quick-view.${quickView.id}`, t('model.actions.profileQuickView', { profile: context, view: quickView.name }), quickView.activationBindings)
    })
  })

  return assignments
}

// One key per binding: B, Shift + B and B long are three.
function bindingInputKey(binding: InputBinding): string | null {
  const input = pressInputKey(binding)
  if (!input || binding.type === 'none' || !binding.pressKind) return input
  return `${input}#${binding.pressKind}`
}

// One key per input as the press kinds share it: its input and the modifiers
// it requires (B and B long share one; Shift + B has another).
function pressInputKey(binding: InputBinding): string | null {
  if (binding.type === 'none') return null
  // B and Shift+B are two inputs.
  const modifiers = (binding.modifiers ?? [])
    .map((modifier) => `${modifier.deviceGuid.trim().toLowerCase()}:${modifier.inputPath.trim().toLowerCase()}`)
    .sort()
  const prefix = modifiers.length > 0 ? `[${modifiers.join(',')}]` : ''
  if (binding.type === 'keyboard') {
    const chord = binding.chord.map((key) => key.trim().toLowerCase()).filter(Boolean).sort()
    return chord.length > 0 ? `${prefix}keyboard:${chord.join('+')}` : null
  }
  const guid = binding.deviceGuid.trim().toLowerCase()
  const path = binding.inputPath.trim().toLowerCase()
  return guid && path ? `${prefix}device:${guid}:${path}` : null
}

export function savedBindingConflictWarnings(
  config: VectorXRConfig,
  focusBindings: InputBinding[],
  options: { suppressFocusOnlyConflicts?: boolean } = {},
): PivotBindingWarning[] {
  const focusBindingSet = new Set(focusBindings)
  const focusKeys = new Set(focusBindings.map(bindingInputKey).filter((key): key is string => key !== null))
  if (focusKeys.size === 0) return []

  const groups = new Map<string, SavedBindingAssignment[]>()
  for (const assignment of savedBindingAssignments(config)) {
    const key = bindingInputKey(assignment.binding)
    if (!key) continue
    groups.set(key, [...(groups.get(key) ?? []), assignment])
  }

  const shared = [...groups.entries()]
    .filter(([key, assignments]) => (
      focusKeys.has(key) &&
      assignments.length > 1 &&
      (!options.suppressFocusOnlyConflicts ||
        !assignments.every((assignment) => focusBindingSet.has(assignment.binding)))
    ))
    .map(([, assignments]) => ({
      title: t('model.conflicts.sharedTitle', { binding: bindingLabel(assignments[0].binding) }),
      message: t('model.conflicts.sharedMessage', { actions: formatList(assignments.map((assignment) => assignment.label)) }),
    }))
  return [...shared, ...holdPressKindWarnings(config, focusBindings)]
}

// A binding set to Hold on an input that also has a long or double binding
// can no longer be held: it waits to know which press it was, then acts as a
// short press. Shown where the hold or one of those bindings is edited.
export function holdPressKindWarnings(config: VectorXRConfig, focusBindings: InputBinding[]): PivotBindingWarning[] {
  const focusBindingSet = new Set(focusBindings)
  const byInput = new Map<string, SavedBindingAssignment[]>()
  for (const assignment of savedBindingAssignments(config)) {
    const key = pressInputKey(assignment.binding)
    if (!key) continue
    byInput.set(key, [...(byInput.get(key) ?? []), assignment])
  }

  const warnings: PivotBindingWarning[] = []
  for (const assignments of byInput.values()) {
    const variants = assignments.filter((assignment) => assignment.binding.type !== 'none' && assignment.binding.pressKind)
    if (variants.length === 0) continue
    const holds = assignments.filter((assignment) => assignment.hold && assignment.binding.type !== 'none' && !assignment.binding.pressKind)
    for (const hold of holds) {
      if (!focusBindingSet.has(hold.binding) && !variants.some((variant) => focusBindingSet.has(variant.binding))) continue
      warnings.push({
        title: t('model.conflicts.holdPressKindTitle', { binding: bindingLabel(hold.binding) }),
        message: t('model.conflicts.holdPressKindMessage', {
          action: hold.label,
          bindings: formatList(variants.map((variant) => bindingLabel(variant.binding))),
        }),
      })
    }
  }
  return warnings
}

function firstSharedBinding(left: InputBinding[], right: InputBinding[]): InputBinding | undefined {
  for (const binding of left) {
    const match = right.find((candidate) => bindingsShareInput(binding, candidate))
    if (match) return binding
  }
  return undefined
}

function duplicateBindingWarnings(actionLabel: string, bindings: InputBinding[]): PivotBindingWarning[] {
  const seen = new Set<string>()
  const warnings: PivotBindingWarning[] = []
  for (const binding of bindings) {
    const key = bindingInputKey(binding)
    if (!key) continue
    if (seen.has(key)) {
      warnings.push({
        title: t('model.conflicts.duplicateTitle', { binding: bindingLabel(binding) }),
        message: t('model.conflicts.duplicateMessage', { action: actionLabel }),
      })
    } else {
      seen.add(key)
    }
  }
  return warnings
}

export function pivotBindingConflictWarnings(
  alwaysActive: boolean,
  activationBindings: PivotActivationBinding[],
  setOriginBindings: InputBinding[],
  releaseOriginBindings: InputBinding[],
): PivotBindingWarning[] {
  const physicalActivationBindings = activationBindings.map((item) => item.binding)
  const activationSetsOrigin = firstSharedBinding(physicalActivationBindings, setOriginBindings)
  const activationReleasesOrigin = firstSharedBinding(physicalActivationBindings, releaseOriginBindings)
  const setAlsoReleasesOrigin = firstSharedBinding(setOriginBindings, releaseOriginBindings)
  const press = alwaysActive ? t('model.conflicts.everySuspendPress') : t('model.conflicts.everyActivationPress')

  if (activationSetsOrigin && activationReleasesOrigin
      && bindingsShareInput(activationSetsOrigin, activationReleasesOrigin)) {
    return [{
      title: t('model.conflicts.allThreeTitle'),
      message: t('model.conflicts.allThreeMessage', { binding: bindingLabel(activationSetsOrigin), press }),
    }]
  }

  const warnings: PivotBindingWarning[] = [
    ...duplicateBindingWarnings(t(alwaysActive ? 'model.conflicts.duplicateActions.suspendControls' : 'model.conflicts.duplicateActions.activation'), physicalActivationBindings),
    ...duplicateBindingWarnings(t('model.conflicts.duplicateActions.setOrigin'), setOriginBindings),
    ...duplicateBindingWarnings(t('model.conflicts.duplicateActions.releaseOrigin'), releaseOriginBindings),
  ]
  if (activationSetsOrigin) {
    warnings.push({
      title: t('model.conflicts.setsOriginTitle'),
      message: t('model.conflicts.setsOriginMessage', { binding: bindingLabel(activationSetsOrigin), press }),
    })
  }

  if (activationReleasesOrigin) {
    warnings.push({
      title: t('model.conflicts.releasesOriginTitle'),
      message: t('model.conflicts.releasesOriginMessage', { binding: bindingLabel(activationReleasesOrigin), press }),
    })
  }

  if (setAlsoReleasesOrigin) {
    warnings.push({
      title: t('model.conflicts.setCanceledTitle'),
      message: t('model.conflicts.setCanceledMessage', { binding: bindingLabel(setAlsoReleasesOrigin) }),
    })
  }

  return warnings
}

function normalizeApplication(value: unknown, fallbackId: string, existing: RegisteredApplication[]): RegisteredApplication {
  const source = isRecord(value) ? value : {}
  const match = isRecord(source.match) ? source.match : {}
  const exe = normalizeString(match.exe, 'Game.exe')
  const name = normalizeString(source.name, sanitizeProfileName(exe))
  const id = normalizeString(source.id, fallbackId).trim() || fallbackId

  return {
    id: uniqueApplicationId(id, existing),
    name,
    enabled: true,
    match: {
      exe,
    },
  }
}

export function normalizeExeName(value: string): string {
  return value
    .trim()
    .split(/[/\\]/)
    .pop()
    ?.toLowerCase() ?? ''
}

function findApplicationIdByExe(applications: RegisteredApplication[], exe: string): string | null {
  const normalizedExe = normalizeExeName(exe)
  if (!normalizedExe) {
    return null
  }

  return applications.find((application) => normalizeExeName(application.match.exe) === normalizedExe)?.id ?? null
}

function createImportedApplication(exe: string, profileName: unknown, applications: RegisteredApplication[]): RegisteredApplication {
  const application = createApplication(exe, applications)
  const normalizedName = normalizeString(profileName, '').trim()
  if (normalizedName && !isDefaultProfileName(normalizedName)) {
    application.name = normalizedName
    application.id = uniqueApplicationId(normalizedName, applications)
  }
  return application
}

function applicationIdsFromProfile(profile: UnknownRecord, applications: RegisteredApplication[]): string[] {
  const applicationIds = Array.isArray(profile.applicationIds)
    ? profile.applicationIds.filter((id): id is string => typeof id === 'string' && id.trim().length > 0)
    : []

  if (applicationIds.length > 0) {
    return applicationIds
  }

  const match = isRecord(profile.match) ? profile.match : {}
  const exe = normalizeString(match.exe, '').trim()
  if (!exe) {
    return []
  }

  const existingId = findApplicationIdByExe(applications, exe)
  if (existingId) {
    return [existingId]
  }

  const application = createImportedApplication(exe, profile.name, applications)
  applications.push(application)
  return [application.id]
}

function normalizeVectorXRConfig(value: unknown): VectorXRConfig {
  const fallback = defaultConfig()
  const source = isRecord(value) ? value : {}
  const core = isRecord(source.core) ? source.core : {}
  const modules = isRecord(source.modules) ? source.modules : {}
  const depthxr = isRecord(modules.depthxr) ? modules.depthxr : {}
  const pivotxr = isRecord(modules.pivotxr) ? modules.pivotxr : {}
  const quadviews = isRecord(modules.quadviews) ? modules.quadviews : {}
  const turbo = isRecord(modules.turbo) ? modules.turbo : {}
  // Optional: configs written before Frame Generation have no framegen block.
  const framegen = isRecord(modules.framegen) ? modules.framegen : {}
  // Optional: configs written before the stabilized mirror window have no mirror block.
  const mirror = isRecord(modules.mirror) ? modules.mirror : {}
  const depthProfileValues = Array.isArray(depthxr.profiles) ? depthxr.profiles : []
  const pivotProfileValues = Array.isArray(pivotxr.profiles) ? pivotxr.profiles : []
  const quadViewsProfileValues = Array.isArray(quadviews.profiles) ? quadviews.profiles : []
  const turboProfileValues = Array.isArray(turbo.profiles) ? turbo.profiles : []
  const frameGenProfileValues = Array.isArray(framegen.profiles) ? framegen.profiles : []
  const mirrorProfileValues = Array.isArray(mirror.profiles) ? mirror.profiles : []
  const legacyTurboExperimental = normalizeTurboExperimental(turbo.experimental)
  const applicationValues = Array.isArray(source.applications) ? source.applications : []
  const applications: RegisteredApplication[] = []

  applicationValues.forEach((applicationValue, index) => {
    applications.push(normalizeApplication(applicationValue, `application-${index + 1}`, applications))
  })

  const pivotDefaults = normalizePivotXRSettings(pivotxr.defaults, fallback.modules.pivotxr.defaults)
  const pivotViewControls = normalizePivotViewControls(pivotxr.viewControls, fallback.modules.pivotxr.viewControls)
  const nudgeSetValues = Array.isArray(pivotxr.nudgeSets) ? pivotxr.nudgeSets : []
  const pivotNudgeSets: PivotNudgeSet[] = nudgeSetValues.map((value, index) => {
    const set = isRecord(value) ? value : {}
    return {
      id: normalizeString(set.id, `pivot-nudges-${index + 1}`),
      name: normalizeString(set.name, t('model.defaults.nudgeSetNumbered', { number: index + 1 })),
      allowWhileInactive: normalizeBoolean(set.allowWhileInactive, false),
      settings: normalizePivotNudgeSettings(set.settings, defaultPivotNudgeSettings()),
    }
  })
  if (pivotNudgeSets.length === 0) {
    pivotNudgeSets.push({ id: 'pivot-nudges-standard', name: t('model.defaults.standardNudges'), allowWhileInactive: false, settings: pivotViewControls.nudges })
  }
  const requestedDefaultNudgeSetId = normalizeString(pivotxr.nudgeSetId, '')
  const defaultNudgeSetId = requestedDefaultNudgeSetId === 'none'
    ? 'none'
    : pivotNudgeSets.some((set) => set.id === requestedDefaultNudgeSetId)
      ? requestedDefaultNudgeSetId
      : pivotNudgeSets[0].id
  if (normalizeBoolean(pivotxr.allowInactiveNudges, false)) {
    const defaultSet = pivotNudgeSets.find((set) => set.id === defaultNudgeSetId)
    if (defaultSet) defaultSet.allowWhileInactive = true
  }
  const quadViewsDefaults = normalizeQuadViewsSettings(quadviews.defaults, fallback.modules.quadviews.defaults)
  const frameGenDefaults = normalizeFrameGenSettings(framegen.defaults, fallback.modules.framegen.defaults)
  const mirrorDefaults = normalizeMirrorSettings(mirror.defaults, fallback.modules.mirror.defaults)

  return {
    ...unknownEntries(source, ['version', 'core', 'applications', 'modules']),
    version: 3,
    core: {
      enabled: normalizeBoolean(core.enabled, fallback.core.enabled),
      logLevel: normalizeLogLevel(core.logLevel),
      logRetentionFiles: normalizeNumber(core.logRetentionFiles, fallback.core.logRetentionFiles),
      trackSeenApps: normalizeBoolean(core.trackSeenApps, fallback.core.trackSeenApps),
      sound: { volume: normalizeVolume(isRecord(core.sound) ? core.sound.volume : undefined) },
      osd: normalizeOsdSettings(core.osd),
      screenshot: normalizeScreenshotSettings(core.screenshot),
      ...optionalModifiers(normalizeInputModifiers(core.modifiers)),
      ...optionalDuration('longPressMs', core.longPressMs, longPressMsRange),
      ...optionalDuration('doublePressMs', core.doublePressMs, doublePressMsRange),
    },
    applications,
    modules: {
      ...unknownEntries(modules, ['depthxr', 'pivotxr', 'quadviews', 'turbo', 'framegen', 'mirror']),
      depthxr: {
        enabled: normalizeBoolean(depthxr.enabled, fallback.modules.depthxr.enabled),
        defaults: normalizeDepthXRSettings(depthxr.defaults, fallback.modules.depthxr.defaults),
        bindings: {
          toggleEnabledBindings: normalizeToggleBindings(
            isRecord(depthxr.bindings) ? depthxr.bindings.toggleEnabledBindings : undefined,
            isRecord(depthxr.bindings) ? depthxr.bindings.toggleEnabled : undefined,
            fallback.modules.depthxr.bindings.toggleEnabledBindings,
          ),
          toggleAnchorBindings: normalizeToggleBindings(
            isRecord(depthxr.bindings) ? depthxr.bindings.toggleAnchorBindings : undefined,
            isRecord(depthxr.bindings) ? depthxr.bindings.toggleAnchor : undefined,
            fallback.modules.depthxr.bindings.toggleAnchorBindings,
          ),
        },
        profiles: depthProfileValues.map((profileValue) => {
          const profile = isRecord(profileValue) ? profileValue : {}
          const settings = normalizeDepthXRSettings(profile.settings, fallback.modules.depthxr.defaults)
          const applicationIds = applicationIdsFromProfile(profile, applications)

          return {
            name: normalizeString(profile.name, defaultProfileName()),
            enabled: normalizeBoolean(profile.enabled, true),
            applicationIds,
            settings,
          }
        }),
      },
      pivotxr: {
        enabled: normalizeBoolean(pivotxr.enabled, fallback.modules.pivotxr.enabled),
        defaults: pivotDefaults,
        behavior: pivotxr.behavior === 'snapViews' ? 'snapViews' : 'enhancedMotion',
        nudgeSetId: defaultNudgeSetId,
        nudgeSets: pivotNudgeSets,
        alwaysActive: normalizeBoolean(pivotxr.alwaysActive, normalizeActivationMode(pivotxr.activationMode) === 'alwaysOn'),
        activationBindings: normalizePivotActivationBindings(pivotxr.activationBindings, pivotxr.activationBinding, normalizeActivationMode(pivotxr.activationMode)),
        setOriginBindings: normalizeInputBindings(pivotxr.setOriginBindings, pivotxr.setOriginBinding),
        releaseOriginBindings: normalizeInputBindings(pivotxr.releaseOriginBindings, pivotxr.releaseOriginBinding),
        viewControls: pivotViewControls,
        profiles: pivotProfileValues.map((profileValue) => {
          const profile = isRecord(profileValue) ? profileValue : {}
          const settings = normalizePivotXRSettings(profile.settings, pivotDefaults)
          const applicationIds = applicationIdsFromProfile(profile, applications)
          const activationMode = normalizeActivationMode(profile.activationMode)
          const id = normalizeString(profile.id, '').trim() || newPivotProfileId()
          const viewControls = normalizePivotViewControls(profile.viewControls, pivotViewControls)
          let nudgeSetId = normalizeString(profile.nudgeSetId, '').trim()
          if (nudgeSetId !== 'none' && !pivotNudgeSets.some((set) => set.id === nudgeSetId)) {
            const sharesDefault = JSON.stringify(viewControls.nudges) === JSON.stringify(pivotViewControls.nudges)
            nudgeSetId = sharesDefault ? defaultNudgeSetId : `${id}-nudges`
            if (!sharesDefault) {
              pivotNudgeSets.push({ id: nudgeSetId, name: t('model.defaults.profileNudges', { profile: normalizeString(profile.name, t('model.defaults.profile')) }), allowWhileInactive: false, settings: viewControls.nudges })
            }
          }

          if (normalizeBoolean(profile.allowInactiveNudges, false)) {
            const legacySet = pivotNudgeSets.find((set) => set.id === nudgeSetId)
            if (legacySet) legacySet.allowWhileInactive = true
          }

          const normalized: PivotXRProfileConfig = {
            id,
            name: normalizeString(profile.name, defaultProfileName()),
            enabled: normalizeBoolean(profile.enabled, true),
            applicationIds,
            behavior: profile.behavior === 'snapViews' ? 'snapViews' : 'enhancedMotion',
            nudgeSetId,
            alwaysActive: normalizeBoolean(profile.alwaysActive, activationMode === 'alwaysOn'),
            activationBindings: normalizePivotActivationBindings(profile.activationBindings, profile.activationBinding, activationMode),
            setOriginBindings: normalizeInputBindings(profile.setOriginBindings, profile.setOriginBinding),
            releaseOriginBindings: normalizeInputBindings(profile.releaseOriginBindings, profile.releaseOriginBinding),
            settings,
            viewControls,
          }
          return normalized
        }),
      },
      quadviews: {
        enabled: normalizeBoolean(quadviews.enabled, fallback.modules.quadviews.enabled),
        diagnosticVisualizationBinding: normalizeInputBinding(
          quadviews.diagnosticVisualizationBinding,
          fallback.modules.quadviews.diagnosticVisualizationBinding,
        ),
        defaults: quadViewsDefaults,
        profiles: quadViewsProfileValues.map((profileValue) => {
          const profile = isRecord(profileValue) ? profileValue : {}
          const settings = normalizeQuadViewsSettings(profile.settings, quadViewsDefaults)
          const applicationIds = applicationIdsFromProfile(profile, applications)

          return {
            name: normalizeString(profile.name, defaultProfileName()),
            enabled: normalizeBoolean(profile.enabled, true),
            applicationIds,
            settings,
          }
        }),
      },
      turbo: {
        enabled: normalizeBoolean(turbo.enabled, fallback.modules.turbo.enabled),
        toggleBindings: normalizeToggleBindings(turbo.toggleBindings, turbo.toggleBinding, fallback.modules.turbo.toggleBindings),
        interruptedSessionRecovery: typeof turbo.interruptedSessionRecovery === 'boolean' ? turbo.interruptedSessionRecovery : true,
        // Consume old assignments after migration so deleting a profile cannot
        // resurrect it. Preserve unassigned/orphaned values for explicit reuse.
        experimental: legacyTurboExperimental.applicationIds.length && legacyTurboExperimental.applicationIds.every(id => applications.some(app => app.id === id))
          ? defaultTurboExperimental() : { ...legacyTurboExperimental, applicationIds: [] },
        pacingMode: normalizeTurboPacingSetting(turbo.pacingMode),
        runtimePins: normalizeTurboRuntimePins(turbo.runtimePins),
        metricsMode: normalizeTurboMetricsMode(turbo.metricsMode),
        metricsBindings: normalizeToggleBindings(turbo.metricsBindings, turbo.metricsBinding, fallback.modules.turbo.metricsBindings),
        profiles: turboProfileValues.flatMap((profileValue) => {
          const profile = isRecord(profileValue) ? profileValue : {}
          const applicationIds = applicationIdsFromProfile(profile, applications)
          const id = normalizeString(profile.id, '').trim() || newTurboProfileId()

          const base = {
            experimental: { ...normalizeTurboExperimental(profile.experimental), applicationIds: [] },
            disableSafety: normalizeBoolean(profile.disableSafety, false),
            id,
            name: normalizeString(profile.name, defaultProfileName()),
            enabled: normalizeBoolean(profile.enabled, true),
            applicationIds,
          }
          if (isRecord(profile.experimental)) return [base]
          const legacy = legacyTurboExperimental
          const scoped = applicationIds.filter(id => legacy.applicationIds.includes(id))
          if (!scoped.length) return [base]
          const migrated = { ...base, experimental: { ...legacy, applicationIds: [] }, applicationIds: scoped }
          const remaining = applicationIds.filter(id => !scoped.includes(id))
          return remaining.length ? [{ ...base, applicationIds: remaining }, { ...migrated, id: newTurboProfileId(), name: t('model.defaults.turboTimingProfile', { name: base.name }) }] : [migrated]

        }).concat(legacyTurboExperimental.applicationIds
          .filter(id => applications.some(app => app.id === id) && !turboProfileValues.some(value => isRecord(value) && applicationIdsFromProfile(value, applications).includes(id)))
          .map(id => ({ ...createTurboProfile([id]), name: t('model.defaults.turboTimingProfile', { name: applications.find(app => app.id === id)?.name ?? id }),
            enabled: normalizeBoolean(turbo.enabled, false), experimental: { ...legacyTurboExperimental, applicationIds: [] } }))),
      },
      framegen: {
        enabled: normalizeBoolean(framegen.enabled, fallback.modules.framegen.enabled),
        toggleBindings: normalizeToggleBindings(framegen.toggleBindings, framegen.toggleBinding, fallback.modules.framegen.toggleBindings),
        diagnosticView: normalizeFrameGenDiagnosticView(framegen.diagnosticView),
        defaults: frameGenDefaults,
        profiles: frameGenProfileValues.map((profileValue) => {
          const profile = isRecord(profileValue) ? profileValue : {}
          const settings = normalizeFrameGenSettings(profile.settings, frameGenDefaults)
          const applicationIds = applicationIdsFromProfile(profile, applications)

          return {
            name: normalizeString(profile.name, defaultProfileName()),
            enabled: normalizeBoolean(profile.enabled, true),
            applicationIds,
            settings,
          }
        }),
      },
      mirror: {
        enabled: normalizeBoolean(mirror.enabled, fallback.modules.mirror.enabled),
        bindings: normalizeInputBindings(mirror.bindings),
        defaults: mirrorDefaults,
        profiles: mirrorProfileValues.map((profileValue) => {
          const profile = isRecord(profileValue) ? profileValue : {}
          const settings = normalizeMirrorSettings(profile.settings, mirrorDefaults)
          const applicationIds = applicationIdsFromProfile(profile, applications)

          return {
            name: normalizeString(profile.name, defaultProfileName()),
            enabled: normalizeBoolean(profile.enabled, true),
            applicationIds,
            settings,
          }
        }),
      },
    },
  }
}

export function normalizeConfig(config: unknown): VectorXRConfig {
  if (isVectorXRConfig(config)) {
    return normalizeVectorXRConfig(config)
  }

  return defaultConfig()
}

function optionalModifiers(modifiers: InputModifier[]): { modifiers?: InputModifier[] } {
  return modifiers.length > 0 ? { modifiers } : {}
}

// A press duration as the layer bounds it; absent (the default) when unset.
function optionalDuration<K extends 'longPressMs' | 'doublePressMs'>(key: K, value: unknown, range: { min: number; max: number }): Partial<Record<K, number>> {
  if (typeof value !== 'number' || !Number.isFinite(value)) return {}
  return { [key]: Math.min(range.max, Math.max(range.min, Math.round(value))) } as Partial<Record<K, number>>
}

export function cloneConfig(config: VectorXRConfig): VectorXRConfig {
  return JSON.parse(JSON.stringify(config)) as VectorXRConfig
}

export type ModuleId = 'depthxr' | 'pivotxr' | 'quadviews' | 'turbo' | 'framegen'

// Read when shown, so a change of language applies.
export const moduleLabels: Readonly<Record<ModuleId, string>> = {
  get depthxr() { return t('model.modules.depthxr') },
  get pivotxr() { return t('model.modules.pivotxr') },
  get quadviews() { return t('model.modules.quadviews') },
  get turbo() { return t('model.modules.turbo') },
  get framegen() { return t('model.modules.framegen') },
}

export interface ModuleApplicationState {
  kind: 'default-off' | 'default' | 'custom'
  profileName?: string
  profileIndex?: number
}

// Mirrors the layer's resolver: the first enabled profile targeting the app wins.
export function moduleStateForApplication(config: VectorXRConfig, moduleId: ModuleId, applicationId: string): ModuleApplicationState {
  const module = config.modules[moduleId]

  const profiles: Array<DepthXRProfileConfig | PivotXRProfileConfig | QuadViewsProfileConfig | TurboProfileConfig | FrameGenProfileConfig> = module.profiles
  for (const [index, profile] of profiles.entries()) {
    if (!profile.enabled || !profile.applicationIds.includes(applicationId)) {
      continue
    }

    return {
      kind: 'custom',
      profileName: profile.name,
      profileIndex: index,
    }
  }

  return module.enabled ? { kind: 'default' } : { kind: 'default-off' }
}
